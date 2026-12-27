"""Local wire, authenticated tenant, SQL intent and shared output invariants."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread
import time

from integration_stream_async import BURST, DONE, Upstream, connect, metric
from integration_tenant_platform import BATCH, STREAM, USAGE, block_batch_inserts, four_slot_config, gateway
from support import KEY, Processes, abort_http, call, chat, eventually, services


class Witness(Upstream):
    receipts = []

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        case = body.get('test_case')
        assert 'modelgate_token_budget' not in body
        assert not self.headers.get('X-ModelGate-Task-Id')
        self.receipts.append((case, self.headers.get('X-ModelGate-Request-Id'),
                              self.headers.get('X-ModelGate-Attempt-No')))
        if case == 'disconnect':
            self.close_connection = True
            return
        if case == 'held':
            self.release.wait(3)
        try:
            if case == 'burst':
                return self.reply(BURST + DONE, 'text/event-stream')
            if body.get('stream'):
                return self.reply(b'data: ' + json.dumps({'usage': USAGE}).encode() + b'\n\n' + DONE,
                                  'text/event-stream')
            self.reply(json.dumps({'usage': USAGE, 'choices': []}).encode(), 'application/json')
        except (OSError, ConnectionResetError):
            pass


def exercise(proc, db, up):
    def sql(query):
        return db['sql']('USE modelgate; ' + query)

    cfg = four_slot_config(up, db, 'five')
    cfg['traffic'].update(dispatch_slots=1, dispatch_queue=6, token_fair=True, aging_ms=2400,
                          send_high_bytes=32768, send_tenant_bytes=65536, send_global_bytes=98304)
    cfg['agents'][1]['token_weight'] = 3
    cfg['listen'].update(queue_timeout_ms=3000, work_threads=3)
    gate, p = gateway(proc, cfg, 'first')
    body = chat(max_tokens=3, modelgate_token_budget=64, test_case='claim')
    h = {'X-ModelGate-Version': '1', 'X-ModelGate-Task-Id': 'Task.1', 'X-ModelGate-Attempt-Id': 'A:1',
         'X-ModelGate-Retries': '0', 'X-ModelGate-Deadline-Ms': str(int(time.time()*1000) + 60000)}
    for key, val, status in [('Version', '2', 400), ('Task-Id', 'bad id', 400), ('Task-Id', 'x'*97, 400),
                             ('Attempt-Id', '', 400), ('Deadline-Ms', '01', 400), ('Deadline-Ms', '1', 504),
                             ('Retries', '9', 400), ('Retries', '-1', 400)]:
        assert call(p, body=body, headers={**h, 'X-ModelGate-' + key: val})[0] == status
    assert call(p, body=body, headers={'X-ModelGate-Version': '1'})[0] == 400
    assert call(p, body=body, headers={**h, 'x-modelgate-task-id': 'x'})[0] == 400
    assert call(p, body=body, headers=h, key='Task.1')[0] == 401
    assert call(p, body=dict(body, max_tokens=65), headers=h)[0] == 400
    assert not Witness.receipts
    with ThreadPoolExecutor(8) as pool:
        twins = list(pool.map(lambda _: call(p, body=body, headers=h), range(2)))
        assert sorted(r[0] for r in twins) == [200, 409]
        rid = next(r[1]['X-Request-Id'] for r in twins if r[0] == 200)
        assert Witness.receipts == [('claim', rid, '1')]
        assert call(p, body=body, headers=h, key=BATCH)[0] == 200
        proc.stop(gate)
        gate, p = gateway(proc, cfg, 'second')
        assert call(p, body=body, headers=h)[0] == 409
        assert sql('SELECT COUNT(*) FROM task_claims') == '2'
        h['X-ModelGate-Attempt-Id'] = 'A:2'
        assert call(p, body=dict(body, test_case='disconnect'), headers=h)[0] == 502
        eventually(lambda: sql("SELECT meter_state FROM usage_attempts JOIN task_claims USING(request_id) "
                               "WHERE client_attempt_id='A:2'") == 'unknown')
        print('claims', sql('SELECT c.request_id,c.agent_id,c.task_id,c.client_attempt_id,u.attempt_no,'
                            'u.meter_state,u.total_tokens FROM task_claims c JOIN usage_attempts u USING(request_id)'),
              'receipts', Witness.receipts, flush=True)
        # A failed first INSERT rolls the claim back. Once an intent commits, even
        # missing the dispatch deadline must leave a durable, non-replayable claim.
        h['X-ModelGate-Attempt-Id'] = 'rollback'
        sql("CREATE TRIGGER reject_intent BEFORE INSERT ON usage_attempts FOR EACH ROW "
            "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='controlled failure'")
        try:
            assert call(p, body=body, headers=h)[0] == 503
            assert sql("SELECT COUNT(*) FROM task_claims WHERE client_attempt_id='rollback'") == '0'
        finally:
            sql('DROP TRIGGER reject_intent')
        assert call(p, body=body, headers=h)[0] == 200
        with block_batch_inserts(proc, db) as (_, holder):
            late = {**h, 'X-ModelGate-Attempt-Id': 'late',
                    'X-ModelGate-Deadline-Ms': str(int(time.time()*1000) + 350)}
            before = len(Witness.receipts)
            waiting = pool.submit(call, p, body=body, headers=late, key=BATCH)
            try:
                eventually(lambda: sql("SELECT COUNT(*) FROM information_schema.processlist "
                                       "WHERE STATE LIKE '%user lock%'") == '1')
                time.sleep(.47)
            finally:
                sql(f'KILL CONNECTION {holder}')
            try:
                assert waiting.result()[0] == 504
            except OSError:
                # Past flush grace: the peer may observe a closed socket instead of HTTP 504.
                pass
            eventually(lambda: sql("SELECT meter_state FROM usage_attempts JOIN task_claims USING(request_id) "
                                   "WHERE client_attempt_id='late'") == 'not_sent')
            assert len(Witness.receipts) == before
            assert call(p, body=body, headers={**h, 'X-ModelGate-Attempt-Id': 'late'}, key=BATCH)[0] == 409
            print('late claim not_sent; no receipt, replay blocked', flush=True)
        held = pool.submit(call, p, body=chat(stream=True, test_case='held'))
        eventually(lambda: Witness.receipts[-1][0] == 'held')
        waiting = []
        for i, (case, key, estimate) in enumerate([('long', KEY, 99), ('short', KEY, 4), ('heavy', BATCH, 6)]):
            waiting.append(pool.submit(call, p, body=chat(test_case=case, modelgate_token_budget=estimate), key=key))
            eventually(lambda: metric(p, 'dispatch_queued') == i + 1)
        c = HTTPConnection('127.0.0.1', p)
        c.request('POST', '/v1/chat/completions', json.dumps(chat(test_case='cancel')),
                  {'Authorization': 'Bearer ' + KEY})
        eventually(lambda: metric(p, 'dispatch_queued') == 4)
        abort_http(c)
        eventually(lambda: metric(p, 'dispatch_queued') == 3)
        deadline = {**h, 'X-ModelGate-Attempt-Id': 'queued',
                    'X-ModelGate-Deadline-Ms': str(int(time.time()*1000) + 150)}
        assert call(p, body=body, headers=deadline)[0] == 504
        assert sql("SELECT COUNT(*) FROM task_claims WHERE client_attempt_id='queued'") == '0'
        Witness.release.set()
        assert held.result()[0] == 200 and all(f.result()[0] == 200 for f in waiting)
        assert [r[0] for r in Witness.receipts[-3:]] == ['heavy', 'short', 'long'], Witness.receipts
        eventually(lambda: metric(p, 'dispatch_running') == 0)
        assert metric(p, 'dispatch_corrected_total') >= 3
        print('schedule', Witness.receipts[-4:], 'expired', metric(p, 'dispatch_expired_total'), flush=True)
        eventually(lambda: sql("SELECT COUNT(*) FROM request_audits WHERE JSON_EXTRACT(record,'$.dispatch.order') IS NOT NULL") != '0')
        print('orders', sql("SELECT request_id,JSON_EXTRACT(record,'$.dispatch') FROM request_audits "
                            "WHERE JSON_EXTRACT(record,'$.dispatch.order') IS NOT NULL ORDER BY request_time"), flush=True)
        proc.stop(gate)
        cfg['traffic'].update(dispatch_slots=4)
        gate, p = gateway(proc, cfg, 'shared')
        clients = list(pool.map(lambda _: connect(p, 'burst'), range(3)))
        eventually(lambda: metric(p, 'stream_async_pauses_total') > 0)
        abort_http(*clients.pop())
        assert all(data == BURST + DONE for data in pool.map(lambda pair: pair[1].read(), clients))
        for client, _ in clients:
            client.close()
        eventually(lambda: metric(p, 'dispatch_running') == 0 and metric(p, 'send_global_bytes') == 0)
        assert metric(p, 'send_active_tenants') == 0
        peaks = [metric(p, 'send_' + k + '_peak_bytes') for k in ['pending', 'tenant', 'global']]
        assert all(0 < n <= cap for n, cap in zip(peaks, [32768, 65536, 98304]))
        print('parallel SSE peaks', peaks, 'pauses', metric(p, 'stream_async_pauses_total'), flush=True)
        # A stalled online reader must not consume the remaining tenant's headroom.
        stalled = connect(p, 'burst', tiny=True)
        try:
            eventually(lambda: metric(p, 'send_global_bytes') > 0)
            queued = metric(p, 'send_global_bytes')
            for _ in range(4):
                result = call(p, body=chat(stream=True, test_case='isolated'), key=BATCH)
                assert result[0] == 200 and result[2] == STREAM
            assert metric(p, 'stream_admission_inflight') == 1
            print('stalled reader reserved', queued, 'other tenant complete 4/4', flush=True)
        finally:
            abort_http(*stalled)
        eventually(lambda: metric(p, 'send_global_bytes') == metric(p, 'send_active_tenants') == 0)
        eventually(lambda: metric(p, 'stream_admission_inflight') == metric(p, 'dispatch_running') == 0)
        assert call(p, body=chat(stream=True, test_case='burst'))[2] == BURST + DONE
        client, response = connect(p, 'burst')
        proc.stop(gate)
        response.close()
        client.close()
        assert gate.returncode == 0


if __name__ == '__main__':
    with (TemporaryDirectory(prefix='mg-five-') as root, Processes(Path(root)) as proc,
          ThreadingHTTPServer(('127.0.0.1', 0), Witness) as server, services(proc) as db):
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            exercise(proc, db, server.server_port)
        finally:
            server.shutdown()
            thread.join()
