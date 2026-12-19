"""Two gateway processes: sustained upstream slots, Redis isolation, and ledger crash semantics."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from copy import deepcopy
import hashlib
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import json
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Event, Thread
import time

from integration_stream_async import DONE, Upstream, metric
from integration_stream_async_shared import close, error
from support import ADMIN, BIN, KEY, ROOT, Processes, abort_http, call, chat, config, eventually, port, services

BATCH = 'test-only-batch-' + 'c' * 32
METER = 'test-only-meter-' + 'd' * 32
USAGE = {'prompt_tokens': 2, 'completion_tokens': 1, 'total_tokens': 3}
STREAM = b'data: ' + json.dumps({'usage': USAGE}).encode() + b'\n\n' + DONE


class Fixture(Upstream):
    json_started = Event()
    json_continue = Event()
    intent_probe_received = Event()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        case = body.get('test_case')
        if case in ('intent-probe', 'intent-recovered'):
            self.intent_probe_received.set()
        try:
            if case == 'limited':
                self.send_response(429)
                self.send_header('Retry-After', '7')
                self.send_header('Content-Length', '0')
                self.end_headers()
            elif case == 'held' and body.get('stream'):
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Content-Length', str(len(STREAM)))
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                if self.release.wait(15):
                    self.wfile.write(STREAM)
            elif body.get('stream'):
                data = DONE if case == 'missing' else STREAM[:-len(DONE)] if case == 'partial' else STREAM
                self.reply(data, 'text/event-stream')
            else:
                if case == 'blocked_json':
                    self.json_started.set()
                    self.json_continue.wait(12)
                self.reply(json.dumps({'choices': [], 'usage': USAGE}).encode(), 'application/json')
        except (BrokenPipeError, ConnectionResetError):
            pass


@contextmanager
def upstream():
    with ThreadingHTTPServer(('127.0.0.1', 0), Fixture) as server:
        Fixture.release.clear()
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server.server_port
        finally:
            Fixture.release.set()
            server.shutdown()
            thread.join()


def configure(up, redis, name, *, isolated):
    cfg = config(up, redis={'enabled': True, 'port': redis, 'prefix': name, 'lease_ms': 1500},
                 traffic={'request_timeout_ms': 15000})
    cfg['listen'].update(stream_async=True, stream_admission_limit=3, max_concurrency=4, work_threads=1)
    cfg['upstreams'][0]['timeout_ms'] = 14000
    cfg['agents'].append({'agent_id': 'offline', 'models': ['m'], 'traffic_class': 'batch' if isolated else 'online',
                          'keys': [{'key_id': 'offline', 'digest': hashlib.sha256(BATCH.encode()).hexdigest()}]})
    if isolated:
        cfg['listen'].update(batch_admission_limit=2, batch_threads=1)
        cfg['traffic']['batch_concurrency'] = 2
    return cfg


def gateway(proc, cfg, name):
    cfg = deepcopy(cfg)
    cfg['listen']['port'] = port()
    cfg.setdefault('logging', {})['path'] = str(proc.directory / (name + '-runtime.log'))
    return proc.gate(cfg, name)


def hold(target, key):
    client = HTTPConnection('127.0.0.1', target, timeout=6)
    client.request('POST', '/v1/chat/completions',
                   json.dumps(chat(stream=True, test_case='held', modelgate_token_budget=12)),
                   {'Authorization': 'Bearer ' + key, 'X-ModelGate-Traffic-Class': 'online'})
    return client, client.getresponse()


def isolation(proc, up, redis, isolated, *, emit=True):
    name = 'isolated' if isolated else 'baseline'
    cfg = configure(up, redis, name, isolated=isolated)
    ga, a = gateway(proc, cfg, name + '-a')
    gb, b = gateway(proc, cfg, name + '-b')
    held, rejected = [], []
    try:
        for target in (a, a, b, b):
            pair = hold(target, BATCH)
            if pair[1].status == 200:
                held.append(pair)
            else:
                try:
                    rejected.append(json.loads(pair[1].read())['error']['code'])
                finally:
                    close(pair)
        if isolated:
            assert rejected == ['BATCH_SHARED_LIMIT'] * 2, rejected
            assert error(call(a, body=chat(), key=BATCH)) == (503, 'BATCH_ADMISSION_LIMIT')
            # The fourth Redis lease scope must renew on both instances after the original TTL.
            time.sleep(1.7)
            assert error(call(b, body=chat(), key=BATCH)) == (429, 'BATCH_SHARED_LIMIT')
        else:
            assert not rejected and len(held) == 4
        samples = {name: [] for name in ('json', 'sse')}
        for i in range(40):
            stream = i % 2 == 1
            start = time.monotonic()
            status, _, content = call(a if i % 4 < 2 else b, body=chat(stream=stream))
            elapsed = (time.monotonic() - start) * 1000
            complete = status == 200 and (content == STREAM if stream else json.loads(content)['usage'] == USAGE)
            samples['sse' if stream else 'json'].append((status, complete, round(elapsed, 3)))
        assert all(row[0] == (200 if isolated else 429) and row[1] == isolated
                   for rows in samples.values() for row in rows), samples
        result = {'case': name, 'held_batch': len(held), 'batch_shared_rejected': len(rejected),
                  'online_samples_ms': samples}
        if emit:
            print(json.dumps(result, sort_keys=True), flush=True)
    finally:
        for pair in held:
            close(pair)
    eventually(lambda: metric(a, 'stream_admission_inflight') == metric(b, 'stream_admission_inflight') == 0)
    if isolated:
        eventually(lambda: metric(a, 'batch_admission_inflight') == 0)
        assert call(b, body=chat(), key=BATCH)[0] == 200
        # One blocked offline JSON occupies the batch worker, not the sole online work thread.
        Fixture.json_started.clear()
        Fixture.json_continue.clear()
        with ThreadPoolExecutor(max_workers=1) as executor:
            slow = executor.submit(call, a, body=chat(test_case='blocked_json'), key=BATCH)
            try:
                assert Fixture.json_started.wait(5), 'batch JSON did not reach upstream'
                assert call(a, body=chat(), timeout=2)[0] == 200 and not slow.done()
            finally:
                Fixture.json_continue.set()
            assert slow.result(timeout=5)[0] == 200
        if emit:
            print(json.dumps({'case': 'batch-json-worker', 'online_work_threads': 1, 'online_completed': True}),
                  flush=True)
    proc.stop(gb)
    proc.stop(ga)
    return result


def summary(target, upstream_id='up-a'):
    now = int(time.time() * 1000)
    path = f'/admin/usage/reconciliation?upstream={upstream_id}&from={now - 60000}&to={now + 1000}'
    status, _, data = call(target, path, 'GET', key=ADMIN)
    assert status == 200, (status, data)
    return json.loads(data)


def ledger(proc, up, svc):
    cfg = configure(up, svc['redis'], 'ledger', isolated=True)
    # MySQL persists this dynamic limit for the later four-slot exhaustion test.
    cfg['listen']['max_concurrency'] = 6
    cfg['mysql'] = svc['mysql_config']
    cfg['agents'].append({'agent_id': 'meter', 'models': ['m'], 'limits': {'tpm': 20},
                          'keys': [{'key_id': 'meter', 'digest': hashlib.sha256(METER.encode()).hexdigest()}]})
    cfg['audit'] = {'usage_ledger': True, 'wal': {'enabled': True,
                   'directory': str(proc.directory / 'ledger-wal')}}
    sql = lambda query: svc['sql']('USE modelgate; ' + query)
    gate, a = gateway(proc, cfg, 'ledger-a')
    wanted = []
    for key, stream, case, status, state, tokens in (
        (BATCH, False, '', 200, 'confirmed', '3'),
        (KEY, True, '', 200, 'confirmed', '3'),
        (KEY, True, 'missing', 200, 'unknown', 'NULL'),
        (KEY, True, 'partial', 200, 'unknown', 'NULL'),
        (KEY, True, 'limited', 429, 'unknown', 'NULL'),
    ):
        code, headers, content = call(a, body=chat(stream=stream, test_case=case, modelgate_token_budget=12), key=key)
        assert code == status, (code, content)
        if case == 'limited':
            assert headers['Retry-After'] == '7', headers
        rid = headers['X-Request-Id']
        cls = 'batch' if key == BATCH else 'online'
        wanted.append((rid, f'1\t{cls}\t12\t{state}\t{tokens}'))
    for rid, expect in wanted:
        eventually(lambda: sql(f"SELECT attempt_no,traffic_class,reserved_tokens,meter_state,total_tokens "
                               f"FROM usage_attempts WHERE request_id='{rid}'") == expect)
    pair = hold(a, BATCH)
    try:
        assert pair[1].status == 200
        pending_id = pair[1].getheader('X-Request-Id')
        assert sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{pending_id}'") == 'pending'
        proc.stop(gate, kill=True)
    finally:
        close(pair)
    gate, a = gateway(proc, cfg, 'ledger-restart')
    snap = summary(a)
    assert snap['confirmed_total_tokens'] == '6', snap
    assert [snap['by_state'][k]['attempts'] for k in ('confirmed', 'unknown', 'pending')] == [2, 3, 1], snap
    assert sql(f"SELECT meter_state,total_tokens FROM usage_attempts WHERE request_id='{pending_id}'") == 'pending\tNULL'
    assert sql(f"SELECT COUNT(*) FROM request_audits WHERE request_id='{pending_id}'") == '0'
    print(json.dumps({'case': 'ledger-process-kill', 'summary': snap}, sort_keys=True), flush=True)
    report = proc.directory / 'reconciliation.json'
    report.write_text(json.dumps(snap))
    cmd = [sys.executable, ROOT / 'scripts/reconcile_usage.py', report, '--upstream', snap['upstream'],
           '--from-ms', str(snap['from']), '--to-ms', str(snap['to'])]
    incomplete = subprocess.run([*cmd, '--provider-tokens', '6'], capture_output=True, text=True, timeout=5)
    assert incomplete.returncode == 2 and json.loads(incomplete.stdout)['result'] == 'incomplete'
    # Real Redis: 20 TPM, reserve 18 and settle to 3; a second reservation of 17 then fits.
    for request, meter_state in ((chat(modelgate_token_budget=18), 'confirmed'),
                                 (chat(stream=True, test_case='missing', modelgate_token_budget=17), 'unknown')):
        status, headers, _ = call(a, key=METER, body=request)
        assert status == 200, status
        rid = headers['X-Request-Id']
        # Response bytes may reach the client before Finalize releases the quota.
        eventually(lambda: sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{rid}'") == meter_state)
    assert error(call(a, key=METER, body=chat(modelgate_token_budget=16))) == (429, 'TPM_LIMIT')
    print(json.dumps({'case': 'redis-reservation', 'tpm': 20, 'confirmed_tokens': 3,
                      'second_reservation': 17, 'following_reservation': 'TPM_LIMIT'}), flush=True)
    # Remove the protected write path only in the private test DB. No request may reach upstream.
    sql('RENAME TABLE usage_attempts TO fixture_unavailable')
    try:
        requests = metric(a, 'upstream_requests_total')
        assert error(call(a, body=chat())) == (503, 'USAGE_INTENT_UNAVAILABLE')
        assert metric(a, 'upstream_requests_total') == requests
    finally:
        sql('RENAME TABLE fixture_unavailable TO usage_attempts')
    # Trigger delays the real INSERT past the private client's read timeout. The
    # server can still commit the intent; use both the Mock and SQL as witnesses.
    Fixture.intent_probe_received.clear()
    sql('CREATE TRIGGER delay_intent BEFORE INSERT ON usage_attempts FOR EACH ROW DO SLEEP(2.5)')
    try:
        start = time.monotonic()
        failed = call(a, body=chat(test_case='intent-probe'), timeout=5)
        elapsed_ms = round((time.monotonic() - start) * 1000)
        assert error(failed) == (503, 'USAGE_INTENT_UNAVAILABLE'), failed
        assert not Fixture.intent_probe_received.is_set()
        rid = failed[1]['X-Request-Id']
        eventually(lambda: sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{rid}'") == 'pending', 6)
        assert not Fixture.intent_probe_received.is_set()
    finally:
        sql('DROP TRIGGER delay_intent')
    assert call(a, body=chat(test_case='intent-recovered'))[0] == 200
    assert Fixture.intent_probe_received.is_set()
    print(json.dumps({'case': 'intent-timeout', 'upstream_dispatched': False, 'elapsed_ms': elapsed_ms,
                      'local_state': 'pending', 'next_request_dispatched': True}), flush=True)
    proc.stop(gate)


@contextmanager
def block_batch_inserts(proc, svc):
    cfg = svc['mysql_config']
    sql = lambda query: svc['sql']('USE modelgate; ' + query)
    lock = 'modelgate-test-hold-batch-intent'
    holder = proc.start(['mysql', '--no-defaults', '--protocol=SOCKET', '-uroot',
                         '-S', cfg['socket'], '-e', f"SELECT GET_LOCK('{lock}',0); DO SLEEP(15)"],
                        'intent-lock-holder')
    try:
        eventually(lambda: sql(f"SELECT IS_USED_LOCK('{lock}')").isdigit())
        holder_id = int(sql(f"SELECT IS_USED_LOCK('{lock}')"))
        sql("\nDELIMITER //\nCREATE TRIGGER hold_batch_intent BEFORE INSERT ON usage_attempts FOR EACH ROW "
            f"BEGIN IF NEW.traffic_class='batch' THEN DO GET_LOCK('{lock}', 10); "
            f"DO RELEASE_LOCK('{lock}'); END IF; END//\nDELIMITER ;\n")
        yield lock, holder_id
    finally:
        proc.stop(holder)
        sql('DROP TRIGGER IF EXISTS hold_batch_intent')


def intent_isolation(proc, up, svc):
    cfg = configure(up, svc['redis'], 'intent-isolation', isolated=True)
    cfg['mysql'] = {**svc['mysql_config'], 'timeout_seconds': 5}
    cfg['audit'] = {'usage_ledger': True}
    sql = lambda query: svc['sql']('USE modelgate; ' + query)
    gate, target = gateway(proc, cfg, 'intent-isolation')
    try:
        with block_batch_inserts(proc, svc) as (lock, holder_id):
            with ThreadPoolExecutor(max_workers=1) as executor:
                before = metric(target, 'upstream_requests_total')
                slow = executor.submit(call, target, body=chat(), key=BATCH, timeout=8)
                try:
                    # Confirm the first INSERT is blocked in MySQL, not just waiting at the gateway.
                    blocked = "SELECT COUNT(*) FROM information_schema.processlist WHERE STATE LIKE '%user lock%'"
                    eventually(lambda: sql(blocked) == '1')
                    assert metric(target, 'usage_intent_pool_in_use') == 1
                    fast = call(target, body=chat(stream=True), timeout=3)
                    assert fast[0] == 200 and fast[2].endswith(DONE), fast
                    assert not slow.done() and sql(f"SELECT IS_USED_LOCK('{lock}')") == str(holder_id)
                    assert metric(target, 'upstream_requests_total') == before + 1
                finally:
                    sql(f'KILL CONNECTION {holder_id}')
                done = slow.result(timeout=5)
                assert done[0] == 200, done
            assert metric(target, 'usage_intent_pool_in_use') == 0
            assert metric(target, 'usage_intent_pool_wait_seconds_count') == 2
            assert metric(target, 'usage_intent_db_seconds_count') == 2
            assert metric(target, 'usage_intent_pool_timeouts_total') == 0
            ids = [result[1]['X-Request-Id'] for result in (fast, done)]
            assert ids[0] != ids[1]
            for rid in ids:
                eventually(lambda: sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{rid}'") == 'confirmed')
            print(json.dumps({'case': 'independent-usage-intent', 'stream_completed_before_batch_unblocked': True,
                              'confirmed_attempts': 2}), flush=True)
    finally:
        proc.stop(gate)


def four_slot_config(up, svc, name):
    cfg = configure(up, svc['redis'], name, isolated=True)
    cfg['listen'].update(batch_threads=4, batch_admission_limit=4, stream_admission_limit=6,
                         max_concurrency=6, queue_timeout_ms=350)
    cfg['traffic']['batch_concurrency'] = 4
    cfg['mysql'] = {**svc['mysql_config'], 'timeout_seconds': 5}
    cfg['audit'] = {'usage_ledger': True}
    return cfg


def intent_pool_exhaustion(proc, up, svc):
    # Leave online worker and admission capacity free; only the ledger pool is saturated.
    cfg = four_slot_config(up, svc, 'intent-full')
    sql = lambda query: svc['sql']('USE modelgate; ' + query)
    gate, target = gateway(proc, cfg, 'intent-full')
    try:
        Fixture.intent_probe_received.clear()
        with block_batch_inserts(proc, svc) as (_, holder_id), ThreadPoolExecutor(max_workers=4) as workers:
            requests = [workers.submit(call, target, key=BATCH, body=chat(), timeout=8) for _ in range(4)]
            try:
                blocked = "SELECT COUNT(*) FROM information_schema.processlist WHERE STATE LIKE '%user lock%'"
                eventually(lambda: sql(blocked) == '4', 3)
                assert metric(target, 'usage_intent_pool_in_use') == 4
                failed = call(target, body=chat(test_case='intent-probe'), timeout=3)
                assert error(failed) == (503, 'USAGE_INTENT_UNAVAILABLE'), failed
                assert metric(target, 'usage_intent_pool_timeouts_total') == 1
                assert metric(target, 'upstream_requests_total') == 0
                assert not Fixture.intent_probe_received.is_set()
            finally:
                sql(f'KILL CONNECTION {holder_id}')
            done = [future.result(timeout=5) for future in requests]
        assert metric(target, 'usage_intent_pool_in_use') == 0
        assert not Fixture.intent_probe_received.is_set()
        done.append(call(target, body=chat(test_case='intent-recovered')))
        assert Fixture.intent_probe_received.is_set()
        assert all(result[0] == 200 for result in done), done
        ids = {result[1]['X-Request-Id'] for result in done}
        assert len(ids) == 5 and metric(target, 'upstream_requests_total') == 5
        for rid in ids:
            eventually(lambda: sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{rid}'") == 'confirmed')
        rejected = failed[1]['X-Request-Id']
        assert sql(f"SELECT COUNT(*) FROM usage_attempts WHERE request_id='{rejected}'") == '0'
        print(json.dumps({'case': 'intent-pool-exhaustion', 'rejected_before_dispatch': 1,
                          'confirmed_attempts': 5, 'recovered': True}), flush=True)
    finally:
        proc.stop(gate)


def check_intent_response(client, status, stream):
    with client.getresponse() as response:
        data = response.read()
        assert response.status == status, (response.status, data)
        if status == 504:
            assert json.loads(data)['error']['code'] == 'UPSTREAM_TIMEOUT', data
        elif stream:
            assert data == STREAM, data
        else:
            assert json.loads(data)['usage'] == USAGE, data
        return response.getheader('X-Request-Id')


def check_intent_settlement(sql, expected):
    # RST has no response ID. Match by unique reservation, then join all three tables by ID.
    rows = sql("SELECT a.request_id,a.reserved_tokens,a.attempt_no,a.meter_state,a.http_status,a.total_tokens,"
               "r.http_status,r.state,r.record->>'$.stream',u.usage_source,u.total_tokens "
               "FROM usage_attempts a LEFT JOIN request_audits r USING(request_id) "
               "LEFT JOIN usage_records u USING(request_id) "
               "WHERE a.reserved_tokens BETWEEN 101 AND 108 ORDER BY a.reserved_tokens").splitlines()
    assert len(rows) == len({row.split('\t')[0] for row in rows}) == len(expected) == 8, rows
    for row, (budget, stream, status, response_id) in zip(rows, expected):
        rid, fields = row.split('\t', 1)
        if status != 499:
            assert rid == response_id, row
        attempt = 'confirmed\t200\t3' if status == 200 else 'not_sent\t0\tNULL'
        usage = 'upstream\t3' if status == 200 else 'unavailable\tNULL'
        state = {504: 'TIMEOUT', 499: 'CANCELLED', 200: 'COMPLETED'}[status]
        wanted = f'{budget}\t1\t{attempt}\t{status}\t{state}\t{json.dumps(stream)}\t{usage}'
        assert fields == wanted, (row, wanted)


def intent_after_insert(proc, up, svc):
    # Unlike a pool or DB timeout, the INSERT succeeds but dispatch is no longer safe.
    cfg = four_slot_config(up, svc, 'intent-late')
    cfg['listen'].update(io_threads=1, work_threads=4, queue_timeout_ms=2000)
    cfg['traffic']['request_timeout_ms'] = 1000
    cfg['redis']['lease_ms'] = 6000
    sql = lambda query: svc['sql']('USE modelgate; ' + query)
    gate, target = gateway(proc, cfg, 'intent-late')
    stats = lambda: json.loads(call(target, '/admin/status', 'GET', key=ADMIN)[2])
    Fixture.intent_probe_received.clear()
    expected = []
    try:
        # Each pair is JSON + async SSE. Refill all four slots in the same process.
        for base, statuses in ((101, (504, 504, 504, 504)), (105, (499, 499, 200, 200))):
            with ExitStack() as stack, block_batch_inserts(proc, svc) as (_, holder_id):
                clients = []
                try:
                    for i, status in enumerate(statuses):
                        client = HTTPConnection('127.0.0.1', target, timeout=6)
                        stack.callback(client.close)
                        budget, stream = base + i, bool(i % 2)
                        clients.append((client, budget, stream, status))
                        body = chat(stream=stream, modelgate_token_budget=budget,
                                    test_case='live' if status == 200 else 'intent-probe')
                        client.request('POST', '/v1/chat/completions', json.dumps(body),
                                       {'Authorization': 'Bearer ' + BATCH})
                    blocked = "SELECT COUNT(*) FROM information_schema.processlist WHERE STATE LIKE '%user lock%'"
                    eventually(lambda: sql(blocked) == '4', 3)
                    assert metric(target, 'usage_intent_pool_in_use') == 4
                    if 504 in statuses:
                        # Start the deadline interval only after all INSERTs are known to be in progress.
                        time.sleep(cfg['traffic']['request_timeout_ms'] / 1000)
                    else:
                        for client, _, _, status in clients:
                            if status == 499:
                                abort_http(client)
                    # Round-trip through the single IO loop after the resets, still under lock.
                    assert metric(target, 'upstream_requests_total') == 0
                    assert sql(blocked) == '4'
                finally:
                    sql(f'KILL CONNECTION {holder_id}')
                for client, budget, stream, status in clients:
                    rid = None if status == 499 else check_intent_response(client, status, stream)
                    expected.append((budget, stream, status, rid))
            eventually(lambda: metric(target, 'batch_admission_inflight') == 0)
            assert metric(target, 'stream_admission_inflight') == metric(target, 'usage_intent_pool_in_use') == 0
            assert metric(target, 'upstream_requests_total') == statuses.count(200)
            assert not Fixture.intent_probe_received.is_set()
            traffic = stats()['traffic']
            assert traffic['active_leases'] == 0, traffic
            assert traffic['lease_release_failed_total'] == traffic['lease_release_missing_total'] == 0, traffic
        assert metric(target, 'usage_intent_pool_timeouts_total') == metric(target, 'usage_intent_failed_total') == 0
        assert metric(target, 'usage_intent_db_seconds_count') == 8
        eventually(lambda: stats()['persistence']['audit_write_success_total'] == 8)
        check_intent_settlement(sql, expected)
        print(json.dumps({'case': 'intent-after-insert', 'timed_out': 4, 'cancelled': 2,
                          'not_sent': 6, 'confirmed': 2}), flush=True)
    finally:
        proc.stop(gate)


def replay(proc, svc):
    sql = lambda query: svc['sql']('USE modelgate; ' + query)
    request = 'c' * 48
    cmd = [BIN.with_name('test_wal_commit_crash'), svc['mysql_config']['socket'],
           proc.directory / 'replay-wal', request]
    # The fixture kills the process at rename(checkpoint) after a real successful MySQL COMMIT.
    assert subprocess.run([*cmd, 'ledger-crash'], timeout=12).returncode == 88
    query = f"SELECT meter_state,total_tokens FROM usage_attempts WHERE request_id='{request}'"
    assert sql(query) == 'confirmed\t7'
    # Fail any accidental second update, not just a changed value. The SQL WHERE guard must skip it.
    sql("CREATE TRIGGER reject_second_settlement BEFORE UPDATE ON usage_attempts "
        "FOR EACH ROW SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'unexpected second settlement'")
    try:
        assert subprocess.run([*cmd, 'ledger-replay-crash'], timeout=12).returncode == 88
        for _ in range(2):
            subprocess.run([*cmd, 'ledger-replay'], check=True, timeout=12)
        assert sql(query) == 'confirmed\t7'
        assert sql(f"SELECT COUNT(*) FROM usage_attempts WHERE request_id='{request}'") == '1'
    finally:
        sql('DROP TRIGGER reject_second_settlement')
    print(json.dumps({'case': 'commit-before-wal-checkpoint', 'confirmed_rows': 1, 'tokens': 7,
                      'replay_interruptions': 1, 'successful_restarts': 2}), flush=True)
    request = 'd' * 48
    subprocess.run([BIN.with_name('test_wal_commit_crash'), svc['mysql_config']['socket'],
                    proc.directory / 'ack-lost-wal', request, 'ledger-ack-lost'], check=True, timeout=12)
    assert sql(f"SELECT COUNT(*), SUM(total_tokens) FROM usage_attempts WHERE request_id='{request}' "
               "AND meter_state='confirmed'") == '1\t7'
    assert sql(f"SELECT COUNT(*) FROM usage_records WHERE request_id='{request}'") == '1'
    print(json.dumps({'case': 'commit-client-error-after-commit', 'confirmed_rows': 1, 'tokens': 7,
                      'injection': 'mysql_query wrapper, not packet loss'}), flush=True)

    request = 'e' * 48
    subprocess.run([BIN.with_name('test_wal_commit_crash'), svc['mysql_config']['socket'],
                    proc.directory / 'shutdown-drain-wal', request, 'shutdown-drain'], check=True, timeout=12)
    assert sql(f"SELECT COUNT(*) FROM request_audits WHERE request_id='{request}'") == '1'
    assert sql(f"SELECT COUNT(*) FROM usage_records WHERE request_id='{request}'") == '1'
    print(json.dumps({'case': 'shutdown-drains-last-wal-batch', 'exact_audit_rows': 1}), flush=True)


def main():
    with upstream() as up, TemporaryDirectory(prefix='mg-tenant-') as tmp, Processes(tmp) as proc:
        with services(proc) as svc:
            for isolated in (False, True):
                isolation(proc, up, svc['redis'], isolated)
            ledger(proc, up, svc)
            replay(proc, svc)
            intent_isolation(proc, up, svc)
            intent_pool_exhaustion(proc, up, svc)
            intent_after_insert(proc, up, svc)


if __name__ == '__main__':
    main()
