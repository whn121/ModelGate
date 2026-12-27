"""Verify opt-in stage logs against the wire, temporary Redis, MySQL and an upstream witness."""
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
from threading import Thread
import time
from unittest.mock import patch

from integration_stream_async import DONE, Upstream, metric
from integration_tenant_platform import BATCH, USAGE, block_batch_inserts, four_slot_config, gateway
from support import Processes, call, chat, eventually, services


class Witness(Upstream):
    counts = Counter()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        tag = body['test_case']
        self.counts[tag] += 1
        if tag == 'upstream_timeout':
            time.sleep(1)
            self.close_connection = True
            return
        payload = {'choices': [{'message': {'content': 'fixture-output'}}], 'usage': USAGE}
        if body.get('stream'):
            events = [{'choices': [{'delta': {'role': 'assistant', 'content': ''}}]},
                      {'choices': [{'delta': {'content': 'fixture-output'}}]},
                      {'choices': [{'delta': {'content': 'more'}}]}, {'usage': USAGE}]
            self.reply(b''.join(b'data: ' + json.dumps(e).encode() + b'\n\n' for e in events) + DONE,
                       'text/event-stream')
        else:
            self.reply(json.dumps(payload).encode(), 'application/json')


def stages(path):
    result = defaultdict(list)
    for line in path.read_text().splitlines():
        if '"event":"request_stage"' not in line:
            continue
        row = json.loads(line[line.index('{'):])
        assert set(row) == {'event', 'request_id', 'stage', 'attempt', 'offset_us', 'duration_us'}
        assert min(row['offset_us'], row['duration_us']) >= 0
        assert 'fixture-output' not in line and 'hello' not in line
        result[row['request_id']].append(row)
    return result


def exercise(proc, db, up):
    def sql(query):
        return db['sql']('USE modelgate; ' + query)

    def redis(*args):
        return subprocess.check_output(['redis-cli', '-p', str(db['redis']), *args], text=True).strip()

    cfg = four_slot_config(up, db, 'trace')
    cfg['upstreams'][0]['timeout_ms'] = 300
    cfg['listen']['queue_timeout_ms'] = 1500
    cfg['logging'] = {'level': 'INFO'}
    with patch.dict(os.environ, MODELGATE_STAGE_TRACE='0'):
        gate, p = gateway(proc, cfg, 'disabled')
        assert call(p, body=chat(test_case='off'))[0] == 200
        proc.stop(gate)
        assert not stages(proc.directory / 'disabled-runtime.log')
    with patch.dict(os.environ, MODELGATE_STAGE_TRACE='1'):
        gate, p = gateway(proc, cfg, 'enabled')
    with block_batch_inserts(proc, db) as (_, holder), ThreadPoolExecutor(5) as workers:
        held = [workers.submit(call, p, body=chat(test_case='held'), key=BATCH) for _ in range(4)]
        try:
            eventually(lambda: sql("SELECT COUNT(*) FROM information_schema.processlist "
                                   "WHERE STATE LIKE '%user lock%'") == '4')
            assert metric(p, 'usage_intent_pool_in_use') == 4
            fifth = workers.submit(call, p, body=chat(test_case='intent_pool_wait'))
            eventually(lambda: redis('ZCARD', 'trace:{quota}:global:leases') == '5')
            time.sleep(.12)
            assert not fifth.done() and Witness.counts['intent_pool_wait'] == 0
        finally:
            sql(f'KILL CONNECTION {holder}')
        assert all(f.result()[0] == 200 for f in held)
        pool = fifth.result()
    stream = call(p, body=chat(stream=True, test_case='stream'))
    assert stream[0] == 200 and stream[2].endswith(DONE)
    timeout = call(p, body=chat(test_case='upstream_timeout'))
    assert json.loads(timeout[2])['error']['code'] == 'UPSTREAM_TIMEOUT'
    eventually(lambda: redis('ZCARD', 'trace:{quota}:global:leases') == '0')
    proc.stop(db['redis_process'])
    failed = call(p, body=chat(test_case='redis_admission_error'))
    assert json.loads(failed[2])['error']['code'].startswith('REDIS_')
    proc.stop(gate)
    events = stages(proc.directory / 'enabled-runtime.log')
    assert len(events) == 8
    for result in (stream, pool):
        content = [r for r in events[result[1]['X-Request-Id']] if r['stage'] == 'first_content']
        assert len(content) == 1 and content[0]['attempt'] == 1
    cases = [('intent_pool_wait', pool, 200, 'confirmed', 1),
             ('redis_admission_error', failed, 503, 'not_sent', 0),
             ('upstream_timeout', timeout, 504, 'unknown', 1)]
    for scenario, response, status, state, attempts in cases:
        rid = response[1]['X-Request-Id']
        assert response[0] == status and Witness.counts[scenario] == attempts, response
        ledger = sql(f"SELECT attempt_no,meter_state FROM usage_attempts WHERE request_id='{rid}'")
        assert ledger == (f'1\t{state}' if attempts else ''), ledger
        assert sql(f"SELECT http_status FROM request_audits WHERE request_id='{rid}'") == str(status)
        rows = events[rid]
        durations = {r['stage']: r['duration_us'] for r in rows}
        assert {'queue', 'redis_admission', 'send_enqueue'} <= durations.keys()
        if attempts:
            assert {'intent_pool', 'intent_mutex', 'intent_sql', 'upstream', 'settlement'} <= durations.keys()
        else:
            assert 'upstream' not in durations
        if scenario == 'intent_pool_wait':
            assert durations['intent_pool'] >= 50000, rows
        if state != 'confirmed':
            assert 'first_content' not in durations
        print(json.dumps(dict(scenario=scenario, request_id=rid, attempt=attempts, state=state,
                              http_status=status, dispatches=Witness.counts[scenario], stages=rows)))


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='mg-trace-') as root, Processes(Path(root)) as proc, \
            ThreadingHTTPServer(('127.0.0.1', 0), Witness) as server, services(proc) as db:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            exercise(proc, db, server.server_port)
        finally:
            server.shutdown()
            thread.join()
