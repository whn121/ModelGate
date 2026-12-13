#!/usr/bin/env python3
"""Two real gateways: audit conservation under load, SQL blockage and DB outage.

Mock inference only. All SQL/Redis state belongs to temporary local services.
"""
from concurrent.futures import ThreadPoolExecutor
import copy
import json
from pathlib import Path
import sys
import tempfile
import time

from support import *
sys.path.insert(0, str(ROOT/'scripts'))
from bench_modelgate import measure


def main():
    with tempfile.TemporaryDirectory(prefix='mg-audit-pressure-') as tmp, Processes(tmp) as proc:
        up = port()
        proc.start([sys.executable, ROOT/'scripts/mock_upstream.py', '--port', up], 'mock')
        eventually(lambda: call(up, '/v1/models', 'GET')[0] == 200)
        with services(proc) as db:
            def sql(statement):
                return db['sql']('USE modelgate; ' + statement)

            def stats(target):
                return json.loads(call(target, '/admin/status', 'GET', key=ADMIN)[2])

            def await_generated(ports, count):
                eventually(lambda: sum(stats(p)['persistence']['audit_generated_total'] for p in ports) == count, 10)

            def start(name, wal=False, queue=4096, retries=3, shutdown=5000):
                cfg = config(up, redis={'enabled': True, 'port': db['redis'], 'prefix': name}, mysql=db['mysql_config'])
                cfg['audit'] = {'queue': queue, 'batch': 64, 'retries': retries, 'shutdown_ms': shutdown,
                                'wal': {'enabled': wal, 'directory': str(Path(tmp)/(name+'-wal')), 'sync_ms': 5}}
                cfg['logging'] = {'path': str(Path(tmp)/(name+'-request.log')), 'level': 'WARN'}
                gate, target = proc.gate(cfg, name)
                return gate, target, cfg

            for wal in (False, True):
                # Exact request ID set includes successful and application-rejected requests.
                sql('DELETE FROM usage_records; DELETE FROM request_audits')
                group = [start(f'normal-{wal}-{i}', wal) for i in range(2)]
                ports = [g[1] for g in group]
                summary, samples = measure(ports, 'm', False, KEY, 12000, 64, expected_content_bytes=1024)
                assert summary['errors'] == 0, summary
                def reject(i):
                    code, headers, _ = call(ports[i % 2], body=chat(model='forbidden-model'))
                    assert code == 403
                    return headers['X-Request-Id']
                with ThreadPoolExecutor(max_workers=16) as pool:
                    rejected = list(pool.map(reject, range(200)))
                expected = {r['request_id'] for r in samples} | set(rejected)
                assert len(expected) == 12200
                await_generated(ports, len(expected))
                for gate, target, _ in group:
                    assert stats(target)['traffic']['active_leases'] == 0
                    proc.stop(gate)
                actual = set(sql('SELECT request_id FROM request_audits').splitlines())
                usage = set(sql('SELECT request_id FROM usage_records').splitlines())
                assert actual == usage == expected, (len(expected-actual), len(actual-expected))
                print('AUDIT_PRESSURE ' + json.dumps({'wal': wal, 'generated': len(expected),
                      'committed': len(actual), 'missing': 0, 'summary': summary}), flush=True)

            # A real table lock holds the writer while the bounded memory queue fills.
            # Existing policy rejects audit admission with visible counters; API success
            # is intentionally independent of asynchronous persistence.
            sql('DELETE FROM usage_records; DELETE FROM request_audits')
            gate, target, cfg = start('blocked', queue=16, retries=0, shutdown=300)
            lock = proc.start(['mysql', '--no-defaults', '--unbuffered', '-uroot', '-S', db['mysql_config']['socket'],
                              'modelgate', '-e', "LOCK TABLES request_audits WRITE; SELECT 'LOCKED'; DO SLEEP(20);"], 'lock')
            eventually(lambda: 'LOCKED' in (Path(tmp)/'lock.log').read_text())
            summary, samples = measure([target], 'm', False, KEY, 300, 16, expected_content_bytes=1024)
            assert summary['errors'] == 0
            await_generated([target], 300)
            before = stats(target)['persistence']
            assert before['audit_queue_full_total'] > 0, before
            assert before['audit_queue_size'] <= 16
            proc.stop(gate)
            proc.stop(lock)
            text = Path(cfg['logging']['path']).read_text()
            final = json.loads(text.split('audit_shutdown ')[-1].splitlines()[0])
            actual = set(sql('SELECT request_id FROM request_audits').splitlines())
            assert final['audit_generated_total'] == 300
            assert final['audit_generated_total'] == final['audit_enqueued_total'] + final['audit_queue_full_total'] + final['audit_after_stop_total']
            assert final['audit_enqueued_total'] == final['audit_write_success_total'] + final['audit_retry_dropped_total'] + final['audit_shutdown_dropped_total']
            assert len(actual) == final['audit_write_success_total']
            assert 300-len(actual) == final['audit_dropped_total']
            print('AUDIT_ACCOUNTED_FAILURE ' + json.dumps(final), flush=True)

            # Durable WAL records survive DB unavailability; reconnect discards the old
            # statement cache. The normal CTest suite separately injects SIGKILL and
            # COMMIT-before-checkpoint crashes.
            sql('DELETE FROM usage_records; DELETE FROM request_audits')
            gate, target, cfg = start('outage-wal', wal=True)
            first, samples1 = measure([target], 'm', False, KEY, 200, 16, expected_content_bytes=1024)
            assert first['errors'] == 0
            eventually(lambda: stats(target)['persistence']['audit_write_success_total'] == 200)
            proc.stop(db['mysql'])
            second, samples2 = measure([target], 'm', False, KEY, 1000, 32, expected_content_bytes=1024)
            assert second['errors'] == 0
            await_generated([target], 1200)
            eventually(lambda: stats(target)['persistence']['wal_durable_sequence'] == 1200, 10)
            assert stats(target)['persistence']['audit_dropped_total'] == 0
            db['mysql'] = proc.start(db['mysql_args'], 'mysql-restarted')
            eventually(lambda: db['sql']('SELECT 1') == '1', 30)
            eventually(lambda: stats(target)['persistence']['wal_pending_records'] == 0, 15)
            proc.stop(gate)
            expected = {r['request_id'] for r in samples1+samples2}
            actual = set(sql('SELECT request_id FROM request_audits').splitlines())
            assert expected == actual
            assert int(sql('SELECT COUNT(*) FROM usage_records')) == 1200
            print('AUDIT_WAL_OUTAGE generated=1200 durable=1200 committed=1200 missing=0 PASS', flush=True)


if __name__ == '__main__':
    main()
