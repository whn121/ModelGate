"""Cross-check POST retries using wire receipts, Redis balances and durable rows by ID."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from copy import deepcopy
import hashlib
from http.client import HTTPException
from http.server import ThreadingHTTPServer
import json
import socket
from socketserver import StreamRequestHandler, ThreadingTCPServer
import subprocess
from tempfile import TemporaryDirectory
from threading import Barrier, Event, Thread
import time

from integration_stream_async import Upstream
from integration_tenant_platform import BATCH, STREAM, USAGE, configure, gateway
from support import KEY, Processes, call, chat, eventually, services


class Witness(Upstream):
    receipts = []
    release_json = Event()
    release_crash = Event()
    release_sse = Event()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        case = body['test_case']
        self.receipts.append((case, self.headers.get('X-ModelGate-Request-Id'),
                              self.headers.get('X-ModelGate-Attempt-No'), self.headers.get('Idempotency-Key')))
        if case == 'race':
            self.release_json.wait(8)
        if case == 'crash':
            self.release_crash.wait(8)
        if case == 'sse':
            self.release_sse.wait(8)
        if case in ('http', 'throttled'):
            self.send_response(500 if case == 'http' else 429)
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        try:
            if body.get('stream'):
                self.reply(STREAM, 'text/event-stream')
            else:
                self.reply(json.dumps({'choices': ['private'], 'usage': USAGE}).encode(), 'application/json')
        except OSError:
            pass


class LoseReceipt(StreamRequestHandler):
    """Forward SELECT and EVAL. Close only after a successful Redis reservation."""
    lost = []

    def handle(self):
        with socket.create_connection(('127.0.0.1', self.server.redis), timeout=3) as upstream:
            self.connection.settimeout(3)
            for command in (b'SELECT', b'EVAL'):
                frame = self.rfile.readline()
                args = []
                for _ in range(int(frame[1:])):
                    length = self.rfile.readline()
                    arg = self.rfile.read(int(length[1:]) + 2)
                    frame += length + arg
                    args.append(arg[:-2])
                assert args[0] == command
                upstream.sendall(frame)
                if command == b'SELECT':
                    self.wfile.write(upstream.recv(5, socket.MSG_WAITALL))
                else:
                    expected = b'*2\r\n$2\r\nOK\r\n:0\r\n'
                    assert upstream.recv(len(expected), socket.MSG_WAITALL) == expected
                    self.lost.append(args[3].decode().split(':')[-1])


@contextmanager
def serve(server):
    with server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server.server_address[1]
        finally:
            server.shutdown()
            thread.join()


def run(proc, db, up):
    def sql(query):
        return db['sql']('USE modelgate; ' + query)

    def redis(*args):
        return subprocess.check_output(['redis-cli', '--raw', '-p', str(db['redis']), *args],
                                       text=True, timeout=3).strip()

    prefix = 'idem:{quota}:'
    bucket = prefix + 'global:bucket'
    # Pin refill timestamp ahead of this short test: exact debits, no timing tolerance.
    redis('HSET', bucket, 'at', str(int(time.time()*1000) + 120000), 'rl', '60', 'tl', '600',
          'r', str(60*60000), 't', str(600*60000))

    def balances(admissions, tokens):
        pair = redis('HMGET', bucket, 'r', 't').splitlines()
        assert pair == [str((60-admissions)*60000), str((600-tokens)*60000)], pair
        print('cumulative admissions, tokens:', admissions, tokens, 'redis units:', pair, flush=True)

    cfg = configure(up, db['redis'], 'idem', isolated=False)
    cfg['listen'].update(work_threads=4, rpm_limit=60, tpm_limit=600)
    cfg['traffic'].update(rpm_burst=60, request_timeout_ms=3500, dispatch_slots=2, dispatch_queue=4)
    cfg['upstreams'].append(dict(cfg['upstreams'][0], name='up-b'))
    cfg.update(mysql=db['mysql_config'], audit={'usage_ledger': True, 'idempotency_retention_hours': 48})
    alternate = 'test-only-rotated-' + 'e'*32
    cfg['agents'][0]['keys'].append({'key_id': 'rotated', 'digest': hashlib.sha256(alternate.encode()).hexdigest()})
    a, p = gateway(proc, cfg, 'a')
    b, q = gateway(proc, cfg, 'b')
    header = 'Idempotency-Key'
    body = chat(test_case='race', modelgate_token_budget=20, max_tokens=5)

    def post(addr, key, payload=body, agent=KEY, suffix=''):
        return call(addr, '/v1/chat/completions' + suffix, body=payload, key=agent, headers={header: key})

    def check(result, code, rid=None):
        status, headers, data = result
        assert status == (503 if code == 'UNAVAILABLE' else 409), result
        assert json.loads(data)['error']['code'] == 'IDEMPOTENCY_' + code, result
        assert headers.get('X-Request-Id') == rid and headers['Cache-Control'] == 'no-store', result
        assert b'private' not in data and b'choices' not in data and b'data:' not in data

    def evidence(rid, case, claimed=True):
        assert redis('GET', prefix + 'seen:' + rid) == rid
        count = sql(f"SELECT COUNT(*) FROM client_request_claims WHERE request_id='{rid}'")
        assert int(count) == int(claimed)
        eventually(lambda: sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{rid}'") == 'confirmed')
        assert sql(f"SELECT total_tokens FROM usage_records WHERE request_id='{rid}'") == '3'
        if claimed:
            assert [r for r in Witness.receipts if r[1] == rid] == [(case, rid, '1', None)]
        print(case, rid, 'redis seen, claims:', count, 'confirmed usage: 3', flush=True)

    for option in ('auth', 'mysql'):
        disabled = deepcopy(cfg)
        disabled['audit'] = {}
        disabled[option] = {'enabled': False}
        gate, addr = gateway(proc, disabled, option + '-off')
        check(post(addr, 'race'), 'UNAVAILABLE')
        proc.stop(gate)
    for bad in ('', 'a b', 'a,b', 'a'*129):
        assert post(p, bad)[0] == 400
    assert call(p, body=body, headers={header: 'a', header.lower(): 'b'})[0] == 400
    assert post(p, 'race', agent='invalid')[0] == 401
    task = {'X-ModelGate-Version': '1', 'X-ModelGate-Task-Id': 'T', 'X-ModelGate-Attempt-Id': 'A',
            'X-ModelGate-Retries': '0', 'X-ModelGate-Deadline-Ms': str(int(time.time()*1000)+30000)}
    assert call(p, body=body, headers={**task, header: 'race'})[0] == 400
    sql('RENAME TABLE client_request_claims TO offline_claims')
    check(post(p, 'race'), 'UNAVAILABLE')
    sql('RENAME TABLE offline_claims TO client_request_claims')
    assert sql('SELECT COUNT(*) FROM client_request_claims') == '0' and not Witness.receipts
    balances(0, 0)

    barrier = Barrier(8)

    def race(i):
        barrier.wait(5)
        return post([p, q][i % 2], 'race', suffix='?trace=1' if i % 2 else '')

    with ThreadPoolExecutor(8) as pool:
        jobs = [pool.submit(race, i) for i in range(8)]
        try:
            eventually(lambda: len(Witness.receipts) and sum(j.done() for j in jobs) == 7, 3)
            rid = Witness.receipts[0][1]
            for j in jobs:
                if j.done():
                    check(j.result(), 'PROCESSING', rid)
            for change in (dict(modelgate_token_budget=21), dict(stream=True), dict(temperature=.5)):
                check(post(p, 'race', dict(body, **change)), 'CONFLICT')
            assert redis('GET', prefix+'lease:'+rid) == rid
            balances(1, 20)
        finally:
            Witness.release_json.set()
        assert [j.result()[0] for j in jobs].count(200) == 1
    evidence(rid, 'race')
    balances(1, 3)
    check(post(q, 'race', dict(reversed(list(body.items())))), 'COMPLETED', rid)
    check(post(q, 'race', agent=alternate), 'COMPLETED', rid)
    assert post(q, 'race', agent='invalid')[0] == 401
    result = post(q, 'race', agent=BATCH)
    assert result[0] == 200 and result[1]['X-Request-Id'] != rid
    evidence(result[1]['X-Request-Id'], 'race')
    eventually(lambda: sql("SELECT COUNT(DISTINCT agent_id) FROM client_request_claims WHERE "
                           "retain_until > UTC_TIMESTAMP() + INTERVAL 47 HOUR") == '2')
    stream = dict(body, test_case='sse', stream=True)
    with ThreadPoolExecutor(1) as pool:
        job = pool.submit(post, p, 's'*128, stream)
        try:
            eventually(lambda: Witness.receipts[-1][0] == 'sse')
            check(post(q, 's'*128, stream), 'PROCESSING', Witness.receipts[-1][1])
        finally:
            Witness.release_sse.set()
        result = job.result()
    assert result[0] == 200 and result[2] == STREAM, result
    event = result[1]['X-Request-Id']
    evidence(event, 'sse')
    check(post(q, 's'*128, stream), 'COMPLETED', event)
    legacy = dict(body, test_case='legacy')
    for addr in [p, q]:
        result = call(addr, body=legacy)
        assert result[0] == 200
        evidence(result[1]['X-Request-Id'], 'legacy', claimed=False)
    assert Witness.receipts[-2:] == [('legacy', None, None, None)]*2
    balances(5, 15)

    proxy = ThreadingTCPServer(('127.0.0.1', 0), LoseReceipt)
    proxy.redis = db['redis']
    with serve(proxy) as port:
        lossy = deepcopy(cfg)
        lossy['redis']['port'] = port
        victim, addr = gateway(proc, lossy, 'loss')
        result = post(addr, 'loss')
        assert result[0] == 503 and json.loads(result[2])['error']['code'] == 'REDIS_UNAVAILABLE', result
        lost = result[1]['X-Request-Id']
        assert LoseReceipt.lost == [lost] and redis('GET', prefix+'lease:'+lost) == lost
        eventually(lambda: sql(f"SELECT http_status FROM request_audits WHERE request_id='{lost}'") == '503')
        proc.stop(victim)
    balances(6, 35)
    check(post(q, 'loss'), 'UNKNOWN', lost)
    assert sql(f"SELECT COUNT(*) FROM usage_attempts WHERE request_id='{lost}'") == '0'
    print('dropped Redis OK:', lost, 'no intent or wire request', flush=True)

    crash = dict(body, test_case='crash')
    with ThreadPoolExecutor(1) as pool:
        job = pool.submit(post, p, 'crash', crash)
        eventually(lambda: Witness.receipts[-1][0] == 'crash')
        pending = Witness.receipts[-1][1]
        proc.stop(a, kill=True)
        Witness.release_crash.set()
        assert isinstance(job.exception(), (OSError, HTTPException))
    proc.stop(b)
    _, p = gateway(proc, cfg, 'restart')
    eventually(lambda: sql(f"SELECT processing_until < UTC_TIMESTAMP(3) FROM client_request_claims "
                           f"WHERE request_id='{pending}'") == '1')
    for owner in (pending, lost):
        assert not redis('GET', prefix+'lease:'+owner)
        redis('DEL', prefix+'seen:'+owner)  # Simulate loss of the short-lived Redis tombstone too.
    check(post(p, 'crash', crash), 'UNKNOWN', pending)
    check(post(p, 'loss'), 'UNKNOWN', lost)
    check(post(p, 'race'), 'COMPLETED', rid)
    assert sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{pending}'") == 'pending'
    assert sql(f"SELECT COUNT(*) FROM request_audits WHERE request_id='{pending}'") == '0'
    assert sql("SELECT SUM(total_tokens),COUNT(total_tokens) FROM usage_records") == '15\t5'
    assert len(Witness.receipts) == 6 and sql('SELECT COUNT(*) FROM usage_attempts') == '6'
    assert sql('SELECT COUNT(*) FROM client_request_claims') == '5'
    balances(7, 55)
    # Even a gateway configured to retry HTTP errors may only send the keyed POST once.
    cfg['audit'] = {}
    cfg['traffic']['retry_http_errors'] = True
    _, addr = gateway(proc, cfg, 'http')
    error = dict(body, test_case='http')
    result = post(addr, 'http', error)
    assert result[0] == 500, result
    failed = result[1]['X-Request-Id']
    eventually(lambda: sql(f"SELECT state FROM request_audits WHERE request_id='{failed}'") == 'FAILED')
    check(post(p, 'http', error), 'UNKNOWN', failed)
    assert sql(f"SELECT retain_until IS NULL FROM client_request_claims WHERE request_id='{failed}'") == '1'
    assert len(Witness.receipts) == 7 and Witness.receipts[-1] == ('http', failed, '1', None)
    balances(8, 75)
    print('receipts:', Witness.receipts, 'claims:', sql('SELECT request_id,agent_id,endpoint FROM client_request_claims'),
          'attempts:', sql('SELECT request_id,meter_state,total_tokens FROM usage_attempts'), flush=True)


if __name__ == '__main__':
    with TemporaryDirectory(prefix='mg-idem-') as root, Processes(root) as proc, services(proc) as db, \
            serve(ThreadingHTTPServer(('127.0.0.1', 0), Witness)) as up:
        run(proc, db, up)
