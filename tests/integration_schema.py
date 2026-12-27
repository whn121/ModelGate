"""Real socket MySQL: snapshots without projections and independent historical reads."""
from concurrent.futures import ThreadPoolExecutor
import copy
import json
import tempfile

from support import ADMIN, Processes, call, config, port, services


def run(proc, db):
    def sql(text):
        return db['sql']('USE modelgate; ' + text)

    projections = ('agents', 'agent_api_keys', 'models', 'upstreams')
    sql("""
        INSERT INTO agents(agent_id,configuration) VALUES('old', '{}');
        INSERT INTO agent_api_keys(key_id,agent_id,key_digest,enabled) VALUES('old','old',REPEAT('a',64),0);
        INSERT INTO models(model_name,configuration) VALUES('old','{}');
        INSERT INTO upstreams(upstream_id,model_name,configuration) VALUES('old','old','{}');
        INSERT INTO request_audits VALUES
          ('a',10,'x','m',200,'COMPLETED','{"request_id":"a","usage":null}'),
          ('b',10,'x','m',500,'FAILED','{"request_id":"b"}'),
          ('c',11,'x','m',200,'COMPLETED','{"request_id":"c"}');
        INSERT INTO usage_records VALUES
          ('a','y','n',0,NULL,0,'upstream',11),
          ('c','x','m',1,2,3,'upstream',10),
          ('d','x','m',NULL,NULL,NULL,'unavailable',10);
    """)
    legacy = ';'.join('SELECT * FROM ' + name for name in projections)
    original = sql(legacy)
    cfg = config(port(), mysql=db['mysql_config'])
    gate, address = proc.gate(cfg)

    def admin(path, method='GET', body=None, version=1, target=None):
        status, _, data = call(target or address, '/admin/' + path, method, body, ADMIN, {'If-Match': str(version)})
        return status, json.loads(data)

    def page(path, query, ids):
        status, payload = admin(path + '?' + query)
        assert status == 200 and [r['request_id'] for r in payload['data']] == ids, payload
        return payload['data']

    # Ties, inclusive endpoints, independent timestamps, one orphan on each side, NULL != 0.
    page('audits', 'from=10&to=11', ['a', 'b', 'c'])
    page('audits', 'from=10&to=10&limit=1&offset=1', ['b'])
    rows = page('usage', 'from=10&to=11', ['c', 'd', 'a'])
    assert rows[2] == dict(request_id='a', agent_id='y', model='n', input_tokens=0,
                           output_tokens=None, total_tokens=0, usage_source='upstream', created_at=11)
    assert page('usage', 'from=10&to=10&limit=1&offset=1', ['d'])[0]['total_tokens'] is None
    for path in ('audits', 'usage'):
        assert admin(path + '?from=11&to=10')[0] == 400
        assert admin(path + '?limit=201')[0] == 400
    assert admin('audit')[0] == 404  # The actual API is plural.

    state = 'SELECT * FROM control_state; SELECT * FROM config_history ORDER BY version'
    before = sql(state)
    other = copy.deepcopy(cfg['agents'][0])
    other['agent_id'] = 'other'
    other['keys'][0].update(key_id='other-key', enabled=False)
    assert admin('config', 'PUT', {'agents': cfg['agents'] + [other]})[0] == 400
    assert admin('config', 'PUT', {'upstreams': []})[0] == 400
    assert sql(state) == before
    # Force a late statement failure after UPDATE control_state; no partial publish or version bump.
    sql("INSERT INTO config_history(version,configuration) VALUES(2,'{}')")
    assert admin('config', 'PUT', {'rpm_limit': 8})[0] == 503
    assert admin('status')[1]['version'] == 1
    sql('DELETE FROM config_history WHERE version=2')
    assert sql(state) == before
    assert admin('config', 'PUT', {'rpm_limit': 8})[1]['version'] == 2
    assert sql(legacy) == original
    proc.stop(gate)

    # Simulate archived tables, never drop them. Restart and roll back from DB history.
    sql('RENAME TABLE ' + ','.join(f'{t} TO archived_{t}' for t in projections))
    _, address = proc.gate(cfg, 'restarted')
    assert admin('config/rollback', 'POST', {'version': 1}, 2)[1]['version'] == 3
    assert admin('config')[1]['configuration']['rpm_limit'] == 0
    assert sql('SELECT c.configuration=h.configuration FROM control_state c '
               'JOIN config_history h ON h.version=1 WHERE c.id=1 AND c.version=3') == '1'

    # Same expected version on two replicas: exactly one commit, one optimistic conflict.
    cfg['listen']['port'] = port()
    _, replica = proc.gate(cfg, 'replica')
    with ThreadPoolExecutor(2) as pool:
        writes = [pool.submit(admin, 'config', 'PUT', {'rpm_limit': value}, 3, addr)
                  for value, addr in enumerate((address, replica), start=1)]
        assert sorted(write.result()[0] for write in writes) == [200, 409]
    assert sql('SELECT COUNT(*),MAX(version) FROM config_history') == '4\t4'


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp, Processes(tmp) as proc, services(proc) as db:
        run(proc, db)
