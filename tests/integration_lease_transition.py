"""Two gateways, one slot, one observed asynchronous replica promotion. No Sentinel claims."""
from concurrent.futures import ThreadPoolExecutor
import json
import subprocess
from tempfile import TemporaryDirectory
from threading import Barrier
import time

from integration_stream_async import metric
from integration_stream_async_shared import close
from integration_tenant_platform import configure, gateway, hold, upstream
from support import ADMIN, KEY, Processes, call, chat, eventually, port, services


def run(proc, db, up):
    primary, replica = db['redis'], port()
    replica_dir = proc.directory / 'replica'
    replica_dir.mkdir()
    proc.start(['redis-server', '--port', replica, '--bind', '127.0.0.1', '--save', '',
                '--appendonly', 'no', '--dir', replica_dir, '--replicaof', '127.0.0.1', primary], 'replica')

    def redis(addr, *args):
        r = subprocess.run(['redis-cli', '-p', str(addr), *args], capture_output=True, text=True, timeout=3)
        return r.stdout.strip()

    def sql(query):
        return db['sql']('USE modelgate; ' + query)

    eventually(lambda: 'master_link_status:up' in redis(replica, 'INFO', 'replication'), 15)
    cfg = configure(up, primary, 'transition', isolated=False)
    cfg['listen'].update(max_concurrency=1, work_threads=2)
    cfg.update(mysql=db['mysql_config'], audit={'usage_ledger': True})
    gates = [gateway(proc, cfg, f'primary-{i}') for i in range(2)]
    barrier = Barrier(2)

    def race(gate):
        barrier.wait(5)
        return hold(gate[1], KEY)

    with ThreadPoolExecutor(2) as pool:
        pairs = list(pool.map(race, gates))
    assert sorted(r.status for _, r in pairs) == [200, 429]
    winner = next(i for i, (_, r) in enumerate(pairs) if r.status == 200)
    denied = 1 - winner
    rid = pairs[winner][1].getheader('X-Request-Id')
    loser = pairs[denied][1].getheader('X-Request-Id')
    assert json.loads(pairs[denied][1].read())['error']['code'] == 'CONCURRENCY_LIMIT'
    close(pairs[denied])
    lease = 'transition:{quota}:lease:' + rid
    assert redis(primary, 'GET', lease) == rid
    time.sleep(1.7)  # More than the initial 1500ms lease.
    assert redis(primary, 'GET', lease) == redis(replica, 'GET', lease) == rid
    assert sum(metric(p, 'upstream_requests_total') for _, p in gates) == 1
    proc.stop(gates[winner][0], kill=True)
    close(pairs[winner])
    proc.stop(db['redis_process'])
    unavailable = call(gates[denied][1], body=chat())
    assert unavailable[0] == 503 and json.loads(unavailable[2])['error']['code'].startswith('REDIS_')
    assert redis(replica, 'REPLICAOF', 'NO', 'ONE') == 'OK'
    remaining = int(redis(replica, 'PTTL', lease))
    assert remaining > 0, remaining
    proc.stop(gates[denied][0])
    # Replication was observed before shutdown. Promotion without that observation can lose writes.
    eventually(lambda: redis(replica, 'EXISTS', lease) == '0', 4)
    cfg['redis']['port'] = replica
    # A real UPDATE error after successful upstream usage must not leave a
    # partial audit/usage transaction. Crash after WAL sync and replay by ID.
    cfg['audit']['wal'] = {'enabled': True, 'directory': str(proc.directory / 'wal'), 'sync_ms': 5}
    sql("CREATE TRIGGER fail_update BEFORE UPDATE ON usage_attempts FOR EACH ROW "
        "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='fixture update failure'")
    gate, p = gateway(proc, cfg, 'promoted')
    result = call(p, body=chat())
    assert result[0] == 200
    recovered = result[1]['X-Request-Id']

    def failed_durably():
        stats = json.loads(call(p, '/admin/status', 'GET', key=ADMIN)[2])['persistence']
        return stats['audit_write_failed_total'] > 0 and stats['wal_durable_sequence'] == 1

    eventually(failed_durably)
    proc.stop(gate, kill=True)
    assert sql(f"SELECT meter_state FROM usage_attempts WHERE request_id='{recovered}'") == 'pending'
    for table in ('request_audits', 'usage_records'):
        assert sql(f"SELECT COUNT(*) FROM {table} WHERE request_id='{recovered}'") == '0'
    sql('DROP TRIGGER fail_update')
    gate, p = gateway(proc, cfg, 'replay')
    eventually(lambda: sql(f"SELECT total_tokens FROM usage_records WHERE request_id='{recovered}'") == '3')
    assert metric(p, 'upstream_requests_total') == 0
    proc.stop(gate)
    assert redis(replica, 'ZCARD', 'transition:{quota}:global:leases') == '0'
    rows = sql('SELECT request_id,meter_state FROM usage_attempts').splitlines()
    assert sorted(rows) == sorted([rid + '\tpending', recovered + '\tconfirmed']), rows
    audits = sql('SELECT request_id,http_status FROM request_audits').splitlines()
    assert sorted(audits) == sorted([loser + '\t429', unavailable[1]['X-Request-Id'] + '\t503',
                                     recovered + '\t200']), audits
    print(json.dumps({'case': 'observed_replica', 'winner': rid, 'promoted_ttl_ms': remaining,
                      'attempts': rows, 'audits': audits, 'dispatches_before_crash': 1, 'replayed_after_update_error': recovered}))


if __name__ == '__main__':
    with TemporaryDirectory(prefix='mg-transition-') as root, Processes(root) as proc, \
            services(proc) as db, upstream() as up:
        run(proc, db, up)
