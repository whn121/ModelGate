"""Pin the two original writes in a private MySQL; no upstream before commit."""
from collections import Counter
from contextlib import contextmanager
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import json
from tempfile import TemporaryDirectory

from integration_idempotency import Witness, serve
from integration_tenant_platform import BATCH, four_slot_config, gateway
from support import ADMIN, KEY, Processes, call, chat, eventually, services


@contextmanager
def barrier(proc, db):
    lock = 'hold-online-intent'
    sock = db['mysql_config']['socket']
    client = proc.start(['mysql', '--no-defaults', '--protocol=SOCKET', '-uroot', '-S', sock,
                         '-e', f"SELECT GET_LOCK('{lock}',0); DO SLEEP(15)"], 'holder')
    try:
        owner = f"SELECT IS_USED_LOCK('{lock}')"
        eventually(lambda: db['sql'](owner).isdigit())
        cid = int(db['sql'](owner))
        db['sql']("USE modelgate;\nDELIMITER //\nCREATE TRIGGER paused BEFORE INSERT ON usage_attempts "
                  f"FOR EACH ROW BEGIN DO GET_LOCK('{lock}',10); DO RELEASE_LOCK('{lock}'); END//\nDELIMITER ;\n")
        yield cid
    finally:
        proc.stop(client)
        db['sql']('USE modelgate; DROP TRIGGER IF EXISTS paused')


def exercise(proc, db, up, count, timeout):
    cfg = four_slot_config(up, db, 'bounded' + str(count))
    cfg['agents'][1]['traffic_class'] = 'online'
    cfg['listen'].update(work_threads=4, stream_threads=4, stream_admission_limit=64,
                         max_concurrency=128, queue_timeout_ms=timeout)
    cfg['audit'].update(async_intents=True, wal={'enabled': True, 'sync_ms': 50,
                        'directory': str(proc.directory / ('wal' + str(count)))})
    gate, port = gateway(proc, cfg, 'bounded' + str(count))
    clients = {}
    initial = len(Witness.receipts)

    def metric(key):
        return int(next(line.split()[1] for line in call(port, '/metrics', 'GET', key=ADMIN)[2].decode().splitlines()
                        if line.startswith('modelgate_' + key + ' ')))

    def enqueue(label, key):
        c = HTTPConnection('127.0.0.1', port, timeout=8)
        c.request('POST', '/v1/chat/completions', json.dumps(chat(test_case=label, modelgate_token_budget=8)),
                  {'Authorization': 'Bearer ' + key, 'Content-Type': 'application/json'})
        clients[label] = c

    def refused(key):
        status, _, body = call(port, key=key, body=chat(test_case='rejected', modelgate_token_budget=8))
        assert status == 503 and json.loads(body)['error']['code'] == 'INTENT_QUEUE_FULL', (status, body)

    def sql(q):
        return db['sql']('USE modelgate; ' + q)

    with barrier(proc, db) as holder:
        for i in range(count):
            enqueue(f'hot-{i}', KEY)
            if i % 8 == 7:
                eventually(lambda: metric('async_intent_active') == i + 1)
        eventually(lambda: metric('async_intent_active') == count)
        refused(KEY)
        # A second authenticated tenant retains four slots, independent of the hot tenant.
        for i in range(4):
            enqueue(f'peer-{i}', BATCH)
        eventually(lambda: metric('async_intent_active') == count + 4)
        refused(BATCH)
        assert metric('async_intent_borrowed') == max(0, count + 4 - 48)
        assert metric('usage_intent_pool_in_use') == 2
        assert metric('pool_active{pool="work"}') == 0
        assert call(port, '/v1/models', 'GET')[0] == 200
        assert initial == len(Witness.receipts)
        print('held', count, 'peer', 4, 'borrowed', metric('async_intent_borrowed'), flush=True)
        db['sql'](f'KILL CONNECTION {holder}')
        seen = set()
        for label, client in clients.items():
            response = client.getresponse()
            payload = response.read()
            rid = response.getheader('X-Request-Id')
            assert response.status == 200 and rid and rid not in seen, (label, response.status, payload)
            seen.add(rid)
            print(label, rid, response.status)
            client.close()
    eventually(lambda: all(metric(k) == 0 for k in ('async_intent_active', 'async_intent_borrowed',
                           'active_leases', 'active_requests', 'usage_intent_pool_in_use', 'wal_pending_records',
                           'audit_queue_size', 'audit_inflight')))
    assert metric('async_intent_shared_peak') <= 80
    assert Counter(z[0] for z in Witness.receipts[initial:]) == Counter(clients.keys())
    confirmed = set(sql("SELECT request_id FROM usage_attempts WHERE meter_state='confirmed' AND total_tokens=3").split())
    assert seen <= confirmed and len(confirmed) == initial + len(clients)
    assert metric('async_intent_submitted_total') == len(clients)
    print('drained', len(seen), 'peak', metric('async_intent_shared_peak'))
    proc.stop(gate)
    assert gate.returncode == 0


with TemporaryDirectory() as t, Processes(t) as proc, services(proc) as db, \
        serve(ThreadingHTTPServer(('127.0.0.1', 0), Witness)) as upstream:
    exercise(proc, db, upstream, 112, 2000)
