"""Real Redis + MySQL, two actual independent gateway processes, mock inference only."""
from concurrent.futures import ThreadPoolExecutor
import copy
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from threading import Barrier
import time
from support import *


def main():
    with tempfile.TemporaryDirectory(prefix='mg-services-') as tmp, Processes(tmp) as proc:
        up = port()
        proc.start([sys.executable, ROOT / 'scripts/echo_upstream.py', '--port', up, '--delay-ms', 80,
                    '--chunks', 20], 'upstream')
        eventually(lambda: call(up, '/v1/models', 'GET')[0] == 200)
        with services(proc) as db:
            cfg = config(up, redis={'enabled': True, 'port': db['redis'], 'prefix': 'testmg', 'lease_ms': 1200},
                         mysql=db['mysql_config'])
            # This legacy quota test intentionally allows a full RPM burst. Default smoothing is tested separately.
            cfg.setdefault('traffic', {})['rpm_burst'] = 1000
            gate1, p1 = proc.gate(cfg, 'gate1')
            cfg2 = copy.deepcopy(cfg)
            cfg2['listen']['port'] = port()
            gate2, p2 = proc.gate(cfg2, 'gate2')
            version = 1

            def admin(path, method='GET', body=None, target=p1):
                nonlocal version
                h = {'If-Match': str(version)} if method != 'GET' else {}
                s, _, b = call(target, '/admin/' + path, method, body, ADMIN, h)
                j = json.loads(b)
                if method != 'GET' and s < 300 and 'version' in j:
                    version = j['version']
                return s, j

            def update(body):
                s, result = admin('config', 'PUT', body)
                assert s == 200, result
                eventually(lambda: admin('status', target=p2)[1]['version'] == version)

            # Separate replicas must serialize saves in MySQL, not just under the local admin mutex.
            ready = Barrier(2)

            def save_once(target):
                ready.wait(timeout=5)
                return call(target, '/admin/config', 'PUT', {}, ADMIN, {'If-Match': str(version)})[0]

            with ThreadPoolExecutor(max_workers=2) as pool:
                statuses = sorted(pool.map(save_once, (p1, p2)))
            assert statuses == [200, 409], statuses
            version += 1
            for target in (p1, p2):
                eventually(lambda: admin('status', target=target)[1]['version'] == version)

            assert call(p1, body=chat())[0] == 200
            for bad in ('bad', ''):
                assert call(p1, body=chat(), key=bad)[0] == 401
            assert call(p1, '/admin/status', 'GET')[0] == 401
            assert call(p1, body=chat(model='forbidden'))[0] == 403
            assert call(p1, body=chat(stream='true'))[0] == 400
            assert call(p1, body={'model': 'm', 'stream': True})[0] == 400
            assert call(p1, method='GET')[0] == 405
            # Invalid input consumes no quota.
            update({'rpm_limit': 1})
            c = http.client.HTTPConnection('127.0.0.1', p1)
            c.request('POST', '/v1/chat/completions', body='{', headers={'Authorization': 'Bearer ' + KEY})
            r = c.getresponse()
            assert r.status == 400
            r.read(); c.close()
            # Fresh namespaced quota keys are isolated per test phase using Redis DEL, never FLUSHDB.
            def reset_quota():
                keys = subprocess.check_output(['redis-cli', '-p', str(db['redis']), '--scan', '--pattern', 'testmg:*']).splitlines()
                if keys:
                    subprocess.check_call(['redis-cli', '-p', str(db['redis']), 'DEL', *[x.decode() for x in keys]], stdout=subprocess.DEVNULL)
            reset_quota()
            assert call(p1, key='bad', body=chat())[0] == 401
            assert call(p1, body=chat())[0] == 200
            assert call(p2, body=chat())[0] == 429
            print('REAL Redis two-process shared RPM; invalid JSON/auth does not charge: PASS')
            s, _ = admin('agents/agent-a', 'PATCH', {'limits': {'rpm': 2}, 'model_limits': {'m': {'rpm': 1}}})
            assert s == 200
            update({'rpm_limit': 0})
            reset_quota()
            assert call(p1, body=chat())[0] == 200
            assert call(p2, body=chat())[0] == 429
            s, _ = admin('agents/agent-a', 'PATCH', {'model_limits': {}})
            assert s == 200
            eventually(lambda: admin('status', target=p2)[1]['version'] == version)
            assert call(p2, body=chat())[0] == 200
            assert call(p1, body=chat())[0] == 429
            s, _ = admin('agents/agent-a', 'PATCH', {'limits': {}, 'model_limits': {}})
            assert s == 200
            print('REAL Redis Agent + Model RPM and Agent override RPM: PASS')
            update({'rpm_limit': 0, 'tpm_limit': 10})
            reset_quota()
            assert call(p1, body=chat())[0] == 400
            assert call(p1, body=chat(modelgate_token_budget=11))[0] == 429
            # usage from mock is 7 -> reconcile reservation 8 to real returned usage 7.
            assert call(p2, body=chat(modelgate_token_budget=8))[0] == 200
            assert call(p1, body=chat(modelgate_token_budget=4))[0] == 429
            print('REAL Redis two-process shared TPM + atomic rollback + usage settlement: PASS')
            update({'tpm_limit': 0, 'max_concurrency': 1})
            reset_quota()
            def stream(p):
                c = http.client.HTTPConnection('127.0.0.1', p, timeout=6)
                c.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True)), {'Authorization': 'Bearer ' + KEY})
                r = c.getresponse(); assert r.status == 200
                return c, r
            c, r = stream(p1)
            assert call(p2, body=chat())[0] == 429
            c.close()
            # http.client response retains the socket until explicitly closed.
            r.close()
            eventually(lambda: admin('status')[1]['active_requests'] == 0, 4)
            eventually(lambda: call(p2, body=chat())[0] == 200, 4)
            print('REAL Redis shared concurrency + disconnect release: PASS')
            c, r = stream(p1)
            proc.stop(gate1, kill=True)
            assert call(p2, body=chat())[0] == 429
            time.sleep(1.4)
            assert call(p2, body=chat())[0] == 200
            c.close(); r.close()
            gate1, p1 = proc.gate(cfg, 'gate1-restarted')
            print('REAL Redis killed gateway lease TTL reclaim: PASS')
            update({'max_concurrency': 2})
            reset_quota()
            # simultaneous streams held until all contenders have completed headers
            clients = []
            def contender(i):
                c = http.client.HTTPConnection('127.0.0.1', [p1, p2][i % 2], timeout=8)
                c.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True)), {'Authorization': 'Bearer ' + KEY})
                r = c.getresponse()
                clients.append((c, r))
                return r.status
            with ThreadPoolExecutor(max_workers=12) as pool:
                statuses = list(pool.map(contender, range(12)))
            assert statuses.count(200) == 2 and statuses.count(429) == 10, statuses
            for c, r in clients:
                c.close(); r.close()
            eventually(lambda: admin('status')[1]['active_requests'] == 0)
            eventually(lambda: admin('status', target=p2)[1]['active_requests'] == 0)
            print('REAL Redis simultaneous two-process contention: 2 admitted / 10 limited PASS')
            # Key lifecycle and immutable request permissions.
            s, key = admin('agents/agent-a/keys', 'POST', {'expires_at': int(time.time()) + 100})
            assert s == 201 and len(key['api_key']) > 32, key
            assert call(p1, body=chat(), key=key['api_key'])[0] == 200
            s, rotated = admin('agents/agent-a/keys/' + key['key_id'] + '/rotate', 'POST', {})
            assert s == 201
            assert call(p1, body=chat(), key=key['api_key'])[0] == 401
            assert call(p1, body=chat(), key=rotated['api_key'])[0] == 200
            s, _ = admin('agents/agent-a/keys/' + rotated['key_id'], 'PATCH', {'expires_at': 1})
            assert s == 200 and call(p1, body=chat(), key=rotated['api_key'])[0] == 401
            s, data = admin('agents')
            assert s == 200 and KEY not in json.dumps(data) and key['api_key'] not in json.dumps(data)
            assert '[redacted]' in json.dumps(data)
            assert call(p1, '/admin/config', 'PUT', {'rpm_limit': -1}, ADMIN, {'If-Match': str(version)})[0] == 400
            assert call(p1, '/admin/config', 'PUT', {}, ADMIN, {'If-Match': '0'})[0] == 409
            assert call(p1, '/admin/config', 'PUT', {}, ADMIN)[0] == 428
            inflight, inflight_r = stream(p1)
            before = version
            s, _ = admin('models/m', 'PATCH', {'enabled': False})
            assert s == 200 and call(p1, body=chat())[0] == 404
            assert b'[DONE]' in inflight_r.read()
            inflight.close();inflight_r.close()
            print('Immutable snapshot: existing SSE completes after model disable; new request rejected: PASS')
            s, _ = admin('config/rollback', 'POST', {'version': before})
            assert s == 200 and call(p1, body=chat())[0] == 200
            print('Agent auth/rotation/expiry/permission; management versioning + rollback + DB propagation: PASS')
            # Audit exactly once and usage are persisted by actual MySQL writer.
            request_status, h, _ = call(p1, body=chat())
            assert request_status == 200
            rid = h['X-Request-Id']
            eventually(lambda: db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='" + rid + "'") == '1')
            assert db['sql']("USE modelgate; SELECT total_tokens,usage_source FROM usage_records WHERE request_id='" + rid + "'") == '7\tupstream'
            assert db['sql']('USE modelgate; SELECT COUNT(*)=COUNT(DISTINCT request_id) FROM request_audits') == '1'
            assert db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE state='CANCELLED'") != '0'
            s, audits = admin('audits?limit=200')
            assert s == 200 and audits['data']
            assert admin('audits?from=0&to=9999999999999')[0] == 400
            assert admin('usage?limit=0')[0] == 400
            assert admin('usage?limit=1&offset=1')[0] == 200
            print('REAL MySQL audit/usage/idempotency/pagination/cancel state: PASS')
            # Redis unavailable: fail closed, reconnect after restart.
            proc.stop(db['redis_process'])
            assert call(p1, body=chat())[0] == 503
            redis = proc.start(['redis-server', '--port', db['redis'], '--bind', '127.0.0.1', '--save', '', '--appendonly', 'no'], 'redis-recovery')
            eventually(lambda: call(p1, body=chat())[0] == 200)
            print('REAL Redis outage fail-closed + reconnection: PASS')
            # MySQL unavailable: requests continue, management writes fail, audit queue retries bounded.
            proc.stop(db['mysql'])
            assert call(p1, body=chat())[0] == 200
            assert admin('models/m', 'PATCH', {'enabled': True})[0] == 503
            db['mysql'] = proc.start(db['mysql_args'], 'mysql-recovery')
            eventually(lambda: db['sql']('SELECT 1') == '1', 30)
            eventually(lambda: admin('models/m', 'PATCH', {'enabled': True})[0] == 200, 15)
            status, h, _ = call(p1, body=chat())
            rid2 = h['X-Request-Id']
            eventually(lambda: db['sql']("USE modelgate; SELECT COUNT(*) FROM request_audits WHERE request_id='" + rid2 + "'") == '1', 15)
            print('REAL MySQL outage isolation + reconnect + writes recover: PASS')
            # Restart reads persisted keys and config (not stale file).
            proc.stop(gate1)
            gate1, p1 = proc.gate(cfg, 'gate1-persisted')
            assert admin('status')[1]['version'] == version
            assert call(p1, body=chat(), key=rotated['api_key'])[0] == 401
            assert call(p1, body=chat())[0] == 200
            print('REAL MySQL restart persistence and shutdown drain: PASS')
            update({'max_concurrency': 0})
            reset_quota()
            plaincfg = config(up)
            plaincfg['listen']['stream_threads'] = 8
            plaincfg['listen']['queue_timeout_ms'] = 10000
            plain, pp = proc.gate(plaincfg, 'benchmark-plain')
            # Same mock and authenticated request, four clients. Combined Redis + MySQL cost is measured.
            def bench(target):
                def one(_):
                    start = time.perf_counter()
                    status, _, _ = call(target, body=chat())
                    return status, (time.perf_counter()-start)*1000
                start = time.perf_counter()
                with ThreadPoolExecutor(max_workers=4) as pool:
                    rows = list(pool.map(one, range(200)))
                elapsed = time.perf_counter()-start
                assert all(x[0] == 200 for x in rows), rows
                lat = sorted(x[1] for x in rows)
                return {'requests': 200, 'concurrency': 4, 'duration_sec': elapsed, 'qps': 200/elapsed,
                        'p50_ms': lat[99], 'p95_ms': lat[189], 'p99_ms': lat[197]}
            print('MEASURED_PERSISTENCE ' + json.dumps({'plain': bench(pp), 'redis_mysql_enabled': bench(p1)}))
            def sse(_):
                return call(pp, body=chat(stream=True), timeout=10)[0]
            start = time.monotonic()
            with ThreadPoolExecutor(max_workers=8) as pool:
                statuses = list(pool.map(sse, range(16)))
            assert statuses == [200]*16, statuses
            print('MEASURED_SSE ' + json.dumps({'requests': 16, 'concurrency': 8, 'chunks_per_request': 20,
                                              'chunk_interval_ms': 80, 'duration_sec': time.monotonic()-start}))
            # Direct C++ lease invariants against same real Redis, isolated prefix.
            env = os.environ.copy(); env['MODELGATE_TEST_REDIS_PORT'] = str(db['redis'])
            subprocess.run([BIN.parent / 'test_traffic'], env=env, check=True, timeout=10)
            print('REAL Redis direct atomic lease invariants: PASS')
            env['MODELGATE_TEST_MYSQL_SOCKET'] = cfg['mysql']['socket']
            subprocess.run([BIN.parent / 'test_persistence'], env=env, check=True, timeout=15)
            print('REAL MySQL duplicate delivery, transactional failure + retry exhaustion + recovery; bounded queue/drop + drain: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
