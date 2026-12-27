"""Fixed arrival schedules. Emit every observation and the denominators, including failures."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from hashlib import sha256
from http.client import HTTPConnection, HTTPException
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from threading import Semaphore, Thread
import time

from integration_stream_async import DONE, Upstream
from integration_tenant_platform import BATCH
from support import ADMIN, KEY, Processes, call, chat, config, eventually, port


class Inference(Upstream):
    slots = Semaphore(2)

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        length = body['max_tokens']
        with self.slots:
            try:
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                time.sleep(.025)
                for _ in range(length):
                    time.sleep(.012)
                    self.wfile.write(b'data: {"choices":[{"delta":{"content":"x"}}]}\n\n')
                usage = dict(prompt_tokens=4, completion_tokens=length, total_tokens=length+4)
                self.wfile.write(b'data: '+json.dumps(dict(usage=usage)).encode()+b'\n\n'+DONE)
            except OSError:
                pass


def emit(**fields):
    print(json.dumps(fields, sort_keys=True), flush=True)


def observe(target, i, scheduled, real):
    tenant = 'a' if i % 2 == 0 else 'b'
    length = 12 if i % 4 in (0, 3) else 4
    times, usage, done, count = [], {}, False, 0
    row = dict(i=i, tenant=tenant, length=length, arrived=False, outcome='failed', slo=False)
    c = HTTPConnection('127.0.0.1', target, timeout=30 if real else 4)
    try:
        body = chat(stream=True, max_tokens=length, temperature=0, modelgate_token_budget=length+32)
        c.request('POST', '/v1/chat/completions', json.dumps(body),
                  {'Authorization': 'Bearer ' + (KEY if tenant == 'a' else BATCH)})
        row['sent_ms'] = (time.monotonic()-scheduled)*1000
        r = c.getresponse()
        row.update(arrived=True, status=r.status, rid=r.getheader('X-Request-Id'),
                   upstream=r.getheader('X-ModelGate-Upstream'))
        if r.status == 200:
            for line in r:
                if not line.startswith(b'data:'):
                    continue
                data = line[5:].strip()
                if data == b'[DONE]':
                    done = True
                    continue
                event = json.loads(data)
                if 'error' in event:
                    row['error'] = event['error']['code']
                if event.get('usage'):
                    usage = event['usage']
                for item in event.get('choices', []):
                    content = item.get('delta', {}).get('content')
                    if content:
                        times.append((time.monotonic()-scheduled)*1000)
                        count += len(content)
            if done and times and usage.get('total_tokens', 0) > 0 and 'error' not in row:
                if real or (count == length and usage['completion_tokens'] == length):
                    row['outcome'] = 'complete'
            row.update(done=done, tokens=usage.get('completion_tokens'))
        else:
            row['error'] = json.loads(r.read())['error']['code']
            if r.status in (429, 503):
                row['outcome'] = 'rejected'
        if r.status == 504 or 'TIMEOUT' in row.get('error', '') or 'DEADLINE' in row.get('error', ''):
            row['outcome'] = 'timeout'
    except (HTTPException, OSError, ValueError, KeyError) as err:
        row.update(error=type(err).__name__, outcome='timeout' if isinstance(err, TimeoutError) else 'failed')
    finally:
        c.close()
    row.update(elapsed_ms=(time.monotonic()-scheduled)*1000, content_events=len(times),
               first_ms=times[0] if times else None,
               tpot_proxy_ms=(times[-1]-times[0])/(len(times)-1) if len(times)>1 else None)
    first, gap, total = (1500, 300, 5000) if real else (180, 30, 380)
    row['slo'] = (row['outcome']=='complete' and row['first_ms'] <= first and row['elapsed_ms'] <= total
                  and row['tpot_proxy_ms'] is not None and row['tpot_proxy_ms'] <= gap)
    return row


def run(proc, endpoints, label, real, policy, traffic):
    cfg = config(endpoints[0], traffic=traffic, routing=dict(policy=policy, sample_interval_ms=500,
                 sample_stale_ms=1400), logging={'path': str(proc.directory/(label+'.runtime'))})
    cfg['listen'].update(stream_async=True, stream_admission_limit=64, work_threads=4, queue_timeout_ms=2000)
    cfg['agents'].append(dict(agent_id='b', token_weight=2, models=['m'], keys=[dict(key_id='second',
                          digest=sha256(BATCH.encode()).hexdigest())]))
    cfg['upstreams'][0]['timeout_ms'] = 20000 if real else 2000
    for p in endpoints[1:]:
        cfg['upstreams'].append(dict(cfg['upstreams'][0], name='up-b', base_url=f'http://127.0.0.1:{p}/v1'))
    gate, target = proc.gate(cfg, label)
    if real:
        time.sleep(1.6)
    rate, n = (6, 16) if real else (36, 72)
    start = time.monotonic()
    jobs = []
    with ThreadPoolExecutor(n) as pool:
        for i in range(n):
            at = start+i/rate
            time.sleep(max(0, at-time.monotonic()))
            jobs.append(pool.submit(observe, target, i, at, real))
        rows = [job.result() for job in jobs]
    elapsed = max(n/rate, time.monotonic()-start)
    for row in rows:
        emit(label=label, **row)
    counters = {s.split()[0]: s.split()[1] for s in call(target, '/metrics', 'GET', key=ADMIN)[2].decode().splitlines()
                if s.startswith(('modelgate_routing_', 'modelgate_dispatch_', 'modelgate_requests_total '))}
    for tenant in ['all', 'a', 'b']:
        group = [r for r in rows if tenant == 'all' or tenant == r['tenant']]
        arrived = [r for r in group if r['arrived']]
        good = sum(r['slo'] for r in group)
        emit(label=label, summary=tenant, planned=len(group), arrived=len(arrived),
             outcomes=Counter(r['outcome'] for r in group), arrived_outcomes=Counter(r['outcome'] for r in arrived),
             slo_hits=good, goodput_s=good/elapsed, elapsed_s=elapsed, rate=rate,
             routes=Counter(r['upstream'] for r in arrived if r['upstream']), counters=counters,
             first_present=sum(r['first_ms'] is not None for r in group),
             tpot_proxy_present=sum(r['tpot_proxy_ms'] is not None for r in group))
    proc.stop(gate)


def main():
    with ExitStack() as stack:
        tmp = stack.enter_context(TemporaryDirectory(prefix='mg-five-bench-'))
        proc = stack.enter_context(Processes(tmp))
        if '--real' in sys.argv:
            endpoints = [port(), port()]
            for idx, p in enumerate(endpoints):
                args = [os.environ['MODELGATE_LLAMA_SERVER'], '-m', os.environ['MODELGATE_GGUF'], '--alias', 'm',
                        '--host', '127.0.0.1', '--port', p, '-c', '2048', '-t', str(idx+1), '--parallel', str(idx+1),
                        '-ngl', '0', '--metrics', '--slots']
                proc.start(args, 'llama'+str(idx))
                try:
                    eventually(lambda: call(p, '/v1/models', 'GET')[0] == 200, 45)
                except AssertionError:
                    print((Path(tmp)/f'llama{idx}.log').read_text()[-1500:], file=sys.stderr)
                    raise
                metrics = call(p, '/metrics', 'GET')[2].decode()
                slots = json.loads(call(p, '/slots', 'GET')[2])
                emit(args=args, metrics=metrics.splitlines(), slot_keys=list(slots[0]), slots=len(slots))
            for policy in ['weighted_round_robin', 'llama_pressure']:
                run(proc, endpoints, policy, True, policy, dict(request_timeout_ms=20000))
        else:
            srv = stack.enter_context(ThreadingHTTPServer(('127.0.0.1', 0), Inference))
            thread = Thread(target=srv.serve_forever)
            thread.start()
            stack.callback(thread.join)
            stack.callback(srv.shutdown)
            for label, options in [('control', {}), ('slo', dict(dispatch_slots=2, dispatch_queue=10, service_ms=130)),
                                   ('fair', dict(dispatch_slots=2, dispatch_queue=10, service_ms=130, token_fair=True))]:
                run(proc, [srv.server_port], label, False, 'weighted_round_robin', dict(request_timeout_ms=480, circuit_failures=1000, **options))
                time.sleep(2)


if __name__ == '__main__':
    main()
