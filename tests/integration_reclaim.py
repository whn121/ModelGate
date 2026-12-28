"""Refusal proof, lost commits, generation fencing and expiry on disposable services."""
from concurrent.futures import ThreadPoolExecutor
from copy import deepcopy
from http.server import ThreadingHTTPServer
import os
import subprocess
from tempfile import TemporaryDirectory
from threading import Barrier
import time
from unittest.mock import patch

from integration_idempotency import Witness, serve
from integration_stage_trace import stages
from integration_tenant_platform import configure, gateway
from support import BIN, ROOT, Processes, call, chat, eventually, services


def check_migration(db):
    table = 'client_request_claims'
    base = (ROOT/'migrations/005_client_request_claims.sql').read_text()
    migration = (ROOT/'migrations/006_client_claim_lifecycle.sql').read_text()
    marker = 'SELECT * FROM schema_migrations ORDER BY version'
    snapshot = f'SHOW CREATE TABLE {table}; SELECT * FROM {table} ORDER BY request_id; ' + marker
    bad_expiry = 'DROP INDEX claim_expiry, ADD UNIQUE INDEX claim_expiry(claim_state,retain_until)'
    # Each fixture owns a disposable database. A rejection must preserve the
    # original DDL, data and version timestamps, including a false 006 marker.
    cases = [
        (5, 'DROP PRIMARY KEY'),
        (5, 'DROP PRIMARY KEY, ADD PRIMARY KEY(endpoint,agent_id,key_hash)'),
        (5, 'DROP PRIMARY KEY, ADD PRIMARY KEY(agent_id(8),endpoint,key_hash)'),
        (5, 'DROP INDEX request_id, ADD INDEX request_id(request_id)'),
        (5, 'DROP INDEX request_id, ADD UNIQUE INDEX request_id(request_id(8))'),
        (5, 'DROP INDEX request_id, ADD UNIQUE INDEX request_id(request_id,agent_id)'),
        (5, 'ADD UNIQUE INDEX wrong(fingerprint)'),
        (5, 'MODIFY processing_until DATETIME NOT NULL'),
        (5, 'MODIFY retain_until DATETIME(3) NOT NULL'),
        (5, 'MODIFY fingerprint VARBINARY(64) NOT NULL'),
        (5, 'ENGINE=MyISAM'),
        (5, 'ADD COLUMN claim_state INT'),
        (5, ''),  # Stamped 006 with an untouched 005 table.
        (6, bad_expiry),
        (6, 'DROP INDEX claim_expiry, ADD INDEX claim_expiry(retain_until,claim_state)'),
        (6, 'ALTER INDEX claim_expiry INVISIBLE'),
        (6, 'MODIFY retention_hours SMALLINT NOT NULL DEFAULT 0'),
        (6, "MODIFY claim_state ENUM('LEGACY','OWNED','RETRYABLE','COMPLETED') NOT NULL DEFAULT 'LEGACY'"),
        (6, 'DROP PRIMARY KEY'),
    ]
    for i, (version, ddl) in enumerate(cases):
        def sql(query):
            return db['sql'](f'USE drift_{i}; ' + query)

        db['sql'](f'CREATE DATABASE drift_{i}')
        for name in ('schema_migrations', 'request_audits', 'usage_records', 'usage_attempts'):
            sql(f'CREATE TABLE {name} LIKE modelgate.{name}')
        sql(base)
        sql(f"INSERT INTO {table} VALUES('a','/v1/chat/completions',SHA2('k',256),REPEAT('a',64),"
            "REPEAT('b',48),'2026-01-01 00:00:00.123','2026-01-02 00:00:00.123')")
        if version == 6:
            sql(migration)
            sql('DELETE FROM schema_migrations WHERE version=6')
        if ddl:
            sql(f'ALTER TABLE {table} ' + ddl)
        for stamped in ([True] if not ddl else [False, True]):
            if stamped:
                sql('INSERT INTO schema_migrations(version) VALUES(6)')
            before = sql(snapshot)
            try:
                sql(migration)
                raise AssertionError(('accepted inconsistent schema', ddl, stamped))
            except OSError as error:
                assert 'MODEL_GATE_006_INVALID_CLIENT_REQUEST_CLAIMS_SCHEMA' in str(error), error
            assert sql(snapshot) == before, (ddl, stamped)
            print('006 unchanged:', version, ddl, 'stamped:', stamped, flush=True)
        if ddl == bad_expiry:
            # Simulate a reviewed manual correction on the isolated copy only.
            original = sql(f'SELECT * FROM {table}; ' + marker)
            sql(f'ALTER TABLE {table} DROP INDEX claim_expiry, ADD INDEX claim_expiry(claim_state,retain_until)')
            sql(migration)
            assert sql(f'SELECT * FROM {table}; ' + marker) == original


def check_joins(proc, db, up):
    def sql(query):
        return db['sql']('USE join_test; ' + query)

    def balance():
        units = subprocess.check_output(['redis-cli', '--raw', '-p', str(db['redis']), 'HMGET', bucket, 'r', 't'],
                                        text=True, timeout=3).splitlines()
        return [int(n)//60000 for n in units]

    def reject_migration():
        snapshot = ('SHOW CREATE TABLE client_request_claims; SELECT * FROM client_request_claims; '
                    'SELECT * FROM schema_migrations ORDER BY version')
        before = sql(snapshot)
        try:
            sql(migration)
            raise AssertionError('accepted mismatched request_id columns')
        except OSError as error:
            assert 'MODEL_GATE_006_INVALID_CLIENT_REQUEST_CLAIMS_SCHEMA' in str(error), error
        assert sql(snapshot) == before

    scripts = sorted((ROOT/'migrations').glob('*.sql'))
    migration = (ROOT/'migrations/006_client_claim_lifecycle.sql').read_text()
    db['sql']('CREATE DATABASE join_test CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci')
    for script in scripts[:4]:
        sql(script.read_text())
    sql('ALTER DATABASE join_test COLLATE utf8mb4_unicode_ci')
    sql((ROOT/'migrations/005_client_request_claims.sql').read_text())
    sql("INSERT INTO client_request_claims VALUES('a','chat',SHA2('old',256),REPEAT('a',64),"
        "REPEAT('b',48),UTC_TIMESTAMP(3),NULL)")
    reject_migration()
    assert sql('SELECT MAX(version) FROM schema_migrations') == '5'
    # Operator correction on disposable data only. Neither database nor table
    # default matches the actual join columns now; this must still upgrade.
    def change(table, collation):
        sql(f'ALTER TABLE {table} MODIFY request_id CHAR(48) CHARACTER SET utf8mb4 COLLATE {collation} NOT NULL')

    change('client_request_claims', 'utf8mb4_0900_ai_ci')
    sql(migration)
    assert sql('SELECT claim_state FROM client_request_claims') == 'legacy'
    bucket = 'joins:{quota}:global:bucket'
    subprocess.check_call(['redis-cli', '-p', str(db['redis']), 'HSET', bucket, 'at', str(int(time.time()*1000)+120000),
                           'rl', '60', 'tl', '600', 'r', '3600000', 't', '36000000'], stdout=subprocess.DEVNULL)
    cfg = configure(up, db['redis'], 'joins', isolated=False)
    cfg['listen'].update(rpm_limit=60, tpm_limit=600)
    cfg['traffic']['rpm_burst'] = 60
    cfg.update(mysql=dict(db['mysql_config'], database='join_test'),
               audit={'usage_ledger': True, 'idempotency_retention_hours': 24})
    body = chat(test_case='join', modelgate_token_budget=20, max_tokens=5)
    headers = {'Idempotency-Key': 'synthetic-key'}
    for i, table in enumerate(('client_request_claims', 'request_audits', 'usage_records', 'usage_attempts')):
        change(table, 'utf8mb4_unicode_ci')
        reject_migration()
        assert sql('SELECT MAX(version) FROM schema_migrations') == '6'
        name = f'incompatible-{i}'
        gate, p = gateway(proc, cfg, name)
        result = call(p, body=body, headers=headers)
        proc.stop(gate)
        assert result[0] == 503 and b'IDEMPOTENCY_UNAVAILABLE' in result[2], result
        log = (proc.directory/(name+'-runtime.log')).read_text()
        assert 'client_claim_request_id_schema_incompatible' in log and 'synthetic-key' not in log
        assert sql('SELECT claim_state FROM client_request_claims') == 'legacy'
        assert sql('SELECT COUNT(*) FROM usage_attempts') == '0'
        assert not Witness.receipts and balance() == [60, 600]
        print('blocked before claim:', table, result[0], balance(), flush=True)
        change(table, 'utf8mb4_0900_ai_ci')
    sql(migration)
    gate, p = gateway(proc, cfg, 'compatible')
    status, response, _ = call(p, body=body, headers=headers)
    assert status == 200
    rid = response['X-Request-Id']
    eventually(lambda: sql(f"SELECT claim_state,retain_until IS NOT NULL FROM client_request_claims "
                           f"WHERE request_id='{rid}'") == 'completed\t1')
    proc.stop(gate)
    gate, p = gateway(proc, cfg, 'restarted')
    repeated = call(p, body=body, headers=headers)
    proc.stop(gate)
    assert repeated[0] == 409 and b'IDEMPOTENCY_COMPLETED' in repeated[2]
    assert Witness.receipts == [('join', rid, '1', None)] and balance() == [59, 597]
    assert sql('SELECT request_id,meter_state,total_tokens FROM usage_attempts') == f'{rid}\tconfirmed\t3'
    print('compatible restart:', status, repeated[0], Witness.receipts, balance(), flush=True)
    Witness.receipts.clear()


def run(proc, db, up):
    check_migration(db)
    check_joins(proc, db, up)

    def sql(query):
        return db['sql']('USE modelgate; ' + query)

    def redis(*args):
        return subprocess.check_output(['redis-cli', '--raw', '-p', str(db['redis']), *args],
                                       text=True, timeout=3).strip()

    table = 'client_request_claims'
    bucket = 'retry:{quota}:global:bucket'
    binary = BIN.with_name('test_claim_commit')
    body = chat(test_case='race', modelgate_token_budget=20, max_tokens=5)
    cfg = configure(up, db['redis'], 'retry', isolated=False)
    cfg['listen'].update(work_threads=4, rpm_limit=60, tpm_limit=600)
    cfg['traffic'].update(rpm_burst=60, request_timeout_ms=5000, dispatch_slots=2, dispatch_queue=4)
    cfg.update(mysql=db['mysql_config'], audit={'usage_ledger': True, 'idempotency_retention_hours': 24})

    def post(addr, key='same', payload=body):
        return call(addr, body=payload, headers={'Idempotency-Key': key})

    def claim(key, columns='claim_state'):
        return sql(f"SELECT {columns} FROM {table} WHERE key_hash=SHA2('{key}',256)")

    def replay(refused, completed=None):
        record = sql(f"SELECT record FROM request_audits WHERE request_id='{completed}'") if completed else 'null'
        subprocess.run([binary, 'replay', cfg['mysql']['socket'], refused], input=record, text=True,
                       check=True, timeout=5)

    def balances(r, t):
        values = redis('HMGET', bucket, 'r', 't').splitlines()
        assert values == [str(r*60000), str(t*60000)], values
        print('redis rpm/tpm units:', values, 'receipts:', Witness.receipts, flush=True)

    # Exercise 005 without 006, upgrade in place, rerun with a pre-existing expired row.
    sql(f'RENAME TABLE {table} TO original_empty; DELETE FROM schema_migrations WHERE version=6; ' +
        (ROOT/'migrations/005_client_request_claims.sql').read_text())
    sql(f"INSERT INTO {table} VALUES('agent-a','/v1/chat/completions',SHA2('old',256),"
        "REPEAT('a',64),REPEAT('b',48),UTC_TIMESTAMP(),UTC_TIMESTAMP()-INTERVAL 1 DAY)")
    with patch.dict(os.environ, MODELGATE_STAGE_TRACE='1'):
        first, p = gateway(proc, cfg, 'first')
    assert post(p)[0] == 503 and not Witness.receipts
    migration = (ROOT/'migrations/006_client_claim_lifecycle.sql').read_text()
    # Disconnect after the atomic ALTER but before verification and stamping.
    before_stamp, boundary, _ = migration.partition('-- The ALTER is atomic')
    assert boundary
    sql(before_stamp)
    assert claim('old') == 'legacy' and sql('SELECT COUNT(*) FROM schema_migrations WHERE version=6') == '0'
    original = sql(f'SHOW CREATE TABLE {table}; SELECT * FROM {table}')
    sql(migration)
    sql(migration)
    assert sql(f'SHOW CREATE TABLE {table}; SELECT * FROM {table}') == original
    assert claim('old') == 'legacy' and sql('SELECT COUNT(*) FROM schema_migrations WHERE version=6') == '1'
    _, q = gateway(proc, cfg, 'second')
    redis('HSET', bucket, 'at', str(int(time.time()*1000)+120000), 'rl', '60', 'tl', '600', 'r', '0', 't', '36000000')

    def lose(key, number, expected):
        name = f'loss-{key}-{number}'
        with patch.object(proc, 'binary', binary), patch.dict(
                os.environ, TEST_LOSE_COMMIT=str(number), MODELGATE_STAGE_TRACE='1'):
            victim, addr = gateway(proc, cfg, name)
        result = post(addr, key)
        proc.stop(victim)
        assert result[0] == expected and 'dropped commit acknowledgement' in (proc.directory/(name+'.log')).read_text(), result
        trace = stages(proc.directory / (name + '-runtime.log'))
        stages_seen = [r['stage'] for rows in trace.values() for r in rows]
        assert stages_seen.count('claim_unavailable' if number == 1 else 'refusal_unconfirmed') == 1
        assert 'upstream' not in stages_seen
        print('commit ack lost', key, number, result[0], claim(key, 'request_id,claim_state'), flush=True)

    # COMMIT returned failure at the client even though MySQL durably changed ownership.
    lose('insert', 1, 503)
    lose('rotate', 2, 429)
    assert claim('rotate') == 'retryable'
    lose('rotate', 1, 503)
    sql(f"UPDATE {table} SET processing_until=UTC_TIMESTAMP()-INTERVAL 1 DAY WHERE claim_state='owned'")
    for key in ('insert', 'rotate'):
        result = post(p, key)
        assert claim(key) == 'owned' and result[0] == 409 and b'IDEMPOTENCY_UNKNOWN' in result[2]
    refused = post(p)
    old = refused[1]['X-Request-Id']
    assert refused[0] == 429 and b'RPM_LIMIT' in refused[2] and claim('same') == 'retryable'
    assert claim('same', 'request_id') == old and not Witness.receipts
    conflict = post(q, payload=dict(body, max_tokens=4))
    assert conflict[0] == 409 and b'IDEMPOTENCY_CONFLICT' in conflict[2]
    assert sql('SELECT COUNT(*) FROM usage_attempts') == '0'
    balances(0, 600)
    redis('HSET', bucket, 'r', '3600000')

    def race(previous, expired=False):
        Witness.release_json.clear()
        barrier = Barrier(8)
        start = len(Witness.receipts)

        def contender(addr):
            barrier.wait(timeout=4)
            for _ in range(100):
                result = post(addr)
                if not expired or b'IDEMPOTENCY_COMPLETED' not in result[2]:
                    return result
                time.sleep(.03)  # Race cleanup with repeated lookups of the old owner.
            raise AssertionError('expired binding was not collected')

        with ThreadPoolExecutor(8) as pool:
            jobs = [pool.submit(contender, addr) for addr in [p, q]*4]
            try:
                eventually(lambda: len(Witness.receipts) > start)
                current = Witness.receipts[-1][1]
                assert current != previous and claim('same', 'request_id') == current
                replay(old, previous if expired else None)
                assert claim('same', 'request_id,claim_state') == current + '\towned'
                assert b'IDEMPOTENCY_PROCESSING' in post(p)[2]
                assert b'IDEMPOTENCY_CONFLICT' in post(q, payload=dict(body, max_tokens=4))[2]
                eventually(lambda: sum(j.done() for j in jobs) == 7, timeout=3)
                balances(59-start, 580-3*start)
            finally:
                Witness.release_json.set()
            codes = [j.result()[0] for j in jobs]
        assert codes.count(200) == 1 and set(codes) <= {200, 409, 503}, codes
        assert Witness.receipts[start:] == [('race', current, '1', None)]
        eventually(lambda: claim('same') == 'completed')
        assert claim('same', 'retain_until > UTC_TIMESTAMP() + INTERVAL 23 HOUR') == '1'
        assert sql(f"SELECT meter_state,total_tokens FROM usage_attempts WHERE request_id='{current}'") == 'confirmed\t3'
        assert sql(f"SELECT total_tokens FROM usage_records WHERE request_id='{current}'") == '3'
        print('generation', previous, '->', current, codes, flush=True)
        balances(59-start, 597-3*start)
        return current

    winner = race(old)
    deadline = claim('same', 'retain_until')
    replay(old, winner)
    assert claim('same', 'retain_until') == deadline
    sql(f"UPDATE {table} SET retain_until=UTC_TIMESTAMP()-INTERVAL 1 DAY WHERE request_id='{winner}'")
    time.sleep(1.2)
    assert b'IDEMPOTENCY_COMPLETED' in post(p)[2]  # Default is OFF even past the deadline.
    cleaning = deepcopy(cfg)
    cleaning['audit']['idempotency_cleanup_batch'] = 1
    ca, _ = gateway(proc, cleaning, 'cleaner-a')
    cb, _ = gateway(proc, cleaning, 'cleaner-b')
    current = race(winner, expired=True)
    assert sql(f"SELECT COUNT(*) FROM usage_attempts WHERE request_id IN ('{winner}','{current}')") == '2'
    assert sql(f"SELECT COUNT(*) FROM request_audits WHERE request_id IN ('{old}','{winner}','{current}')") == '3'

    # Same HTTP status as RPM denial, but upstream received this one. Never reopen it.
    throttle = dict(body, test_case='throttled')
    result = post(p, 'charged', throttle)
    assert result[0] == 429 and Witness.receipts[-1][1] == result[1]['X-Request-Id']
    eventually(lambda: b'IDEMPOTENCY_UNKNOWN' in post(q, 'charged', throttle)[2])
    assert len(Witness.receipts) == 3 and claim('charged') == 'owned'
    balances(57, 574)
    sql(f"UPDATE {table} SET retain_until=UTC_TIMESTAMP()-INTERVAL 1 DAY WHERE claim_state='owned'")
    time.sleep(1.3)
    assert claim('same', 'request_id') == current and claim('old') == 'legacy'
    assert all(claim(key) == 'owned' for key in ('insert', 'rotate', 'charged'))
    assert sql('SELECT SUM(total_tokens) FROM usage_records') == '6'
    proc.stop(ca)
    proc.stop(cb)
    # A local stream permit is refused before any quota. The held SSE has no
    # deadline for GC (old config); the retried request uses the new owner's policy.
    single = deepcopy(cfg)
    single['listen']['stream_admission_limit'] = 1
    del single['audit']['idempotency_retention_hours']
    _, addr = gateway(proc, single, 'single')
    stream = dict(body, stream=True, test_case='sse')
    with ThreadPoolExecutor(1) as pool:
        held = pool.submit(post, addr, 'permanent', stream)
        try:
            eventually(lambda: Witness.receipts[-1][0] == 'sse')
            limited = post(addr, 'permit', stream)
            assert limited[0] == 503 and b'STREAM_ADMISSION_LIMIT' in limited[2], limited
            assert claim('permit') == 'retryable' and len(Witness.receipts) == 4
            balances(56, 554)
        finally:
            Witness.release_sse.set()
        assert held.result()[0] == 200
    assert post(q, 'permit', stream)[0] == 200
    eventually(lambda: claim('permanent') == claim('permit') == 'completed')
    assert claim('permanent', 'retain_until IS NULL') == '1'
    assert claim('permit', 'retention_hours') == '24'
    balances(55, 568)
    # Put two proven completions past their horizons; one cleaner, one per tick.
    sql(f"UPDATE {table} SET retain_until=UTC_TIMESTAMP()-INTERVAL 1 DAY WHERE retain_until IS NOT NULL")
    gateway(proc, cleaning, 'bounded')
    count = f"SELECT COUNT(*) FROM {table} WHERE claim_state='completed' AND retain_until IS NOT NULL"
    eventually(lambda: sql(count) == '1')
    eventually(lambda: sql(count) == '0')
    assert claim('permanent') == 'completed' and claim('old') == 'legacy'
    assert sql('SELECT SUM(total_tokens) FROM usage_records') == '12'
    assert sql('SELECT COUNT(*) FROM usage_attempts') == '5'
    sql(migration)
    print('retained:', sql(f'SELECT request_id,claim_state,retain_until FROM {table}'), flush=True)
    print('meter:', sql('SELECT request_id,meter_state,total_tokens FROM usage_attempts'), flush=True)
    proc.stop(first)
    events = stages(proc.directory / 'first-runtime.log')
    assert [r['stage'] for r in events[old] if r['stage'].startswith(('claim_', 'refusal_'))] == [
        'claim_owner', 'refusal_recorded']
    assert any(r['stage'] == 'claim_unavailable' for rows in events.values() for r in rows)
    print('refused before quota:', old, events[old], flush=True)


if __name__ == '__main__':
    with TemporaryDirectory(prefix='mg-reclaim-') as root, Processes(root) as proc, services(proc) as db, \
            serve(ThreadingHTTPServer(('127.0.0.1', 0), Witness)) as up:
        run(proc, db, up)
