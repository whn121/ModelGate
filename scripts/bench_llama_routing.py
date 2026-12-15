#!/usr/bin/env python3
"""Compare streaming TTFT under weighted routing and llama.cpp least-load."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
import json
import math
from pathlib import Path
import platform
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from support import ADMIN, KEY, Processes, call, config, eventually, port

WEIGHTED = 'weighted_round_robin'
LEAST = 'llama_least_load'


def mock(listen):
    lock = threading.Lock()
    slot = threading.Semaphore(1)
    waiting = tokens = 0

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def send(self, data, content_type):
            self.send_response(200)
            self.send_header('Content-Type', content_type)
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            with lock:
                if self.path == '/metrics':
                    data = (f'llamacpp:requests_processing {int(tokens > 0)}\n'
                            f'llamacpp:requests_deferred {waiting}\n').encode()
                    return self.send(data, 'text/plain')
                if self.path == '/slots':
                    data = [{'n_ctx': 2048, 'is_processing': tokens > 0, 'n_prompt_tokens': tokens}]
                else:
                    data = {'data': [{'id': 'm'}]}
            self.send(json.dumps(data).encode(), 'application/json')

        def do_POST(self):
            nonlocal tokens, waiting
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            background = body['max_tokens'] > 32
            with lock:
                waiting += 1
            with slot:
                with lock:
                    waiting -= 1
                    tokens = 900 if background else 80
                try:
                    time.sleep(.08)
                    self.send_response(200)
                    self.send_header('Content-Type', 'text/event-stream')
                    self.end_headers()
                    self.wfile.write(b'data: {"choices":[{"delta":{"content":"token"}}]}\n\n')
                    self.wfile.flush()
                    time.sleep(.60 if background else .08)
                    self.wfile.write(b'data: [DONE]\n\n')
                finally:
                    with lock:
                        tokens = 0

    with ThreadingHTTPServer(('127.0.0.1', listen), Handler) as server:
        server.serve_forever()


def request(target, label, output_tokens):
    connection = http.client.HTTPConnection('127.0.0.1', target, timeout=45)
    body = {'model': 'm', 'stream': True, 'temperature': 0, 'seed': 42,
            'cache_prompt': False, 'max_tokens': output_tokens,
            'messages': [{'role': 'user', 'content':
                          f'{label}. Print a long list of numbered distinct English words.'}]}
    start = time.perf_counter()
    try:
        connection.request('POST', '/v1/chat/completions', json.dumps(body),
                           {'Authorization': 'Bearer ' + KEY, 'Content-Type': 'application/json'})
        response = connection.getresponse()
        upstream = response.getheader('X-ModelGate-Upstream')
        if response.status != 200:
            raise RuntimeError(f'HTTP {response.status} {response.read()[:250]!r}')
        ttft = None
        for line in response:
            if line.startswith(b'event: error'):
                raise RuntimeError('SSE error')
            if not line.startswith(b'data: '):
                continue
            data = line[6:].strip()
            if data == b'[DONE]':
                if ttft is None:
                    raise RuntimeError('SSE ended before first content token')
                return {'ttft_ms': ttft, 'upstream': upstream}
            if ttft is None and any(choice.get('delta', {}).get('content')
                                    for choice in json.loads(data).get('choices', [])):
                ttft = (time.perf_counter() - start) * 1000
        raise RuntimeError('SSE ended before [DONE]')
    except Exception as exc:
        return {'error': str(exc)}
    finally:
        connection.close()


def summarize(samples):
    latencies = sorted(result['ttft_ms'] for result in samples if 'ttft_ms' in result)
    return {'requests': len(samples), 'failures': len(samples) - len(latencies),
            'errors': dict(Counter(result['error'] for result in samples if 'error' in result)),
            'upstreams': dict(Counter(result['upstream'] for result in samples if result.get('upstream'))),
            **{f'p{pct}_ms': round(latencies[math.ceil(len(latencies) * pct / 100) - 1], 2)
               for pct in (50, 95, 99) if latencies}}


def routing_metrics(gateway):
    status, _, body = call(gateway, '/metrics', 'GET', key=ADMIN)
    assert status == 200
    return {line.split()[0]: int(line.split()[1]) for line in body.decode().splitlines()
            if line.startswith('modelgate_routing_')}


def run(args):
    with tempfile.TemporaryDirectory(prefix='mg-routing-') as tmp, Processes(tmp, args.gateway) as processes:
        upstreams = [port(), port()]
        for i, target in enumerate(upstreams):
            if args.llama:
                command = ['taskset', '-c', str(args.upstream_cpus[i]), args.llama, '-m', args.model,
                           '--alias', 'm', '--port', target, '--host', '127.0.0.1', '--parallel', 1,
                           '-c', 2048, '-t', 1, '-tb', 1, '-ngl', 0, '--metrics', '--slots']
            else:
                command = ['taskset', '-c', str(args.upstream_cpus[i]), sys.executable, __file__, '--mock', target]
            processes.start(command, f'upstream-{i}')
        for target in upstreams:
            eventually(lambda: call(target, '/v1/models', 'GET')[0] == 200, 45)
            result = request(target, 'Warm up the worker', 8)
            assert 'ttft_ms' in result, result
        print(json.dumps({'mode': 'real' if args.llama else 'mock', 'kernel': platform.release(),
                          'parameters': vars(args)}), flush=True)
        all_samples = {policy: [] for policy in (WEIGHTED, LEAST)}
        for round_no in range(args.rounds):
            for policy in ((WEIGHTED, LEAST) if round_no % 2 == 0 else (LEAST, WEIGHTED)):
                cfg = config(upstreams[0], logging={'path': '/dev/null'})
                cfg['listen'].update(io_threads=1, work_threads=4, stream_async=True,
                                     stream_admission_limit=96, health_interval_ms=3000)
                cfg['traffic'] = {'request_timeout_ms': 40000}
                cfg['routing'] = {'policy': policy, 'sample_interval_ms': args.sample_ms,
                                  'sample_stale_ms': 4 * args.sample_ms}
                cfg['upstreams'].append({**cfg['upstreams'][0], 'name': 'up-b',
                                         'base_url': f'http://127.0.0.1:{upstreams[1]}/v1'})
                for upstream in cfg['upstreams']:
                    upstream['timeout_ms'] = 40000
                gateway = cfg['listen']['port']
                path = Path(tmp) / f'{policy}.json'
                path.write_text(json.dumps(cfg))
                env = dict(os.environ, MODELGATE_ADMIN_KEY=ADMIN)
                gate = processes.start(['taskset', '-c', args.gateway_cpus, args.gateway, '--config=' + str(path)],
                                       f'{policy}-{round_no}', env)
                eventually(lambda: call(gateway, '/healthz', 'GET')[0] == 200)
                try:
                    time.sleep(2 * args.sample_ms / 1000)
                    with ThreadPoolExecutor(max_workers=args.requests + args.background) as workers:
                        background = [workers.submit(request, upstreams[0], f'Background {i}', args.background_tokens)
                                      for i in range(args.background)]
                        def has_queue():
                            status, _, data = call(upstreams[0], '/metrics', 'GET')
                            return status == 200 and any(
                                line.startswith(b'llamacpp:requests_deferred ') and float(line.split()[1]) > 0
                                for line in data.splitlines())
                        eventually(has_queue)
                        # Let the sampler observe the same seeded queue before submitting interactive work.
                        time.sleep(args.sample_ms / 1000 + .20)
                        start = time.monotonic()
                        pending = []
                        for i in range(args.requests):
                            time.sleep(max(0, start + i * args.arrival_ms / 1000 - time.monotonic()))
                            pending.append(workers.submit(request, gateway, f'Interactive request {i}', args.tokens))
                        samples = [f.result() for f in pending]
                        background_results = [f.result() for f in background]
                    row = {'round': round_no + 1, 'policy': policy, **summarize(samples),
                           'background_failures': sum('error' in result for result in background_results),
                           'routing': routing_metrics(gateway)}
                    print(json.dumps(row), flush=True)
                    all_samples[policy].extend(samples)
                finally:
                    processes.stop(gate)
        for policy, samples in all_samples.items():
            print(json.dumps({'total': policy, **summarize(samples)}), flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gateway')
    parser.add_argument('--llama')
    parser.add_argument('--model')
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--requests', type=int, default=18)
    parser.add_argument('--arrival-ms', type=int, default=75)
    parser.add_argument('--tokens', type=int, default=12)
    parser.add_argument('--background', type=int, default=5)
    parser.add_argument('--background-tokens', type=int, default=100)
    parser.add_argument('--sample-ms', type=int, default=500)
    parser.add_argument('--upstream-cpus', nargs=2, type=int, default=[2, 3])
    parser.add_argument('--gateway-cpus', default='1')
    parser.add_argument('--mock', type=int, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.mock:
        mock(args.mock)
    elif args.gateway and bool(args.llama) == bool(args.model):
        run(args)
    else:
        parser.error('provide --gateway, and both --llama and --model for a real run')
