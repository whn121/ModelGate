#!/usr/bin/env python3
"""Closed-loop HTTP benchmark, with warmup, raw samples and explicit error accounting."""
from __future__ import annotations
import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import math
import os
from pathlib import Path
import time


def percentile(values, p):
    """Nearest rank on successful completed requests only (no interpolation)."""
    return sorted(values)[max(0, math.ceil(len(values) * p) - 1)] if values else None


def one(port, model, stream=False, key='', timeout=30, request_bytes=4, expected_content_bytes=None, token_budget=None):
    start = time.perf_counter()
    row = {'ok': False, 'status': None, 'header_ms': None, 'first_body_ms': None, 'bytes': 0}
    conn = http.client.HTTPConnection('127.0.0.1', port, timeout=timeout)
    try:
        headers = {'Content-Type': 'application/json'}
        if key:
            headers['Authorization'] = 'Bearer ' + key
        payload = {'model': model, 'messages': [{'role': 'user', 'content': 'p' * request_bytes}],
                   'max_tokens': 8, 'temperature': 0, 'stream': stream}
        if token_budget is not None:
            payload['modelgate_token_budget'] = token_budget
        conn.request('POST', '/v1/chat/completions', body=json.dumps(payload), headers=headers)
        response = conn.getresponse()
        row['status'] = response.status
        row['request_id'] = response.getheader('X-Request-Id')
        row['header_ms'] = (time.perf_counter() - start) * 1000
        # read1 does not wait to fill a requested buffer; read(n) biases SSE TTFC.
        parts = []
        while True:
            block = response.read1(65536)
            if not block:
                break
            if row['first_body_ms'] is None:
                row['first_body_ms'] = (time.perf_counter() - start) * 1000
            parts.append(block)
            row['bytes'] += len(block)
        data = b''.join(parts)
        row['ok'] = response.status == 200 and (b'[DONE]' in data and b'event: error' not in data
                    if stream else (lambda value: isinstance(value, dict) and isinstance(value.get('usage'), dict))(json.loads(data)))
        if row['ok'] and expected_content_bytes is not None:
            if stream:
                events = []
                fields = []
                for line in data.decode().splitlines() + ['']:
                    if not line:
                        if fields:
                            events.append('\n'.join(fields)); fields = []
                    elif line.startswith('data:'):
                        fields.append(line[5:].removeprefix(' '))
                assert events and events[-1] == '[DONE]'
                values = [json.loads(event) for event in events[:-1]]
                content = ''.join(choice.get('delta', {}).get('content', '') for value in values
                                  for choice in value.get('choices', []))
                usage = next(value['usage'] for value in reversed(values) if 'usage' in value)
            else:
                value = json.loads(data)
                content = value['choices'][0]['message']['content']
                usage = value['usage']
            row['ok'] = (content == 'x' * expected_content_bytes and
                         usage == {'prompt_tokens': 4, 'completion_tokens': 3, 'total_tokens': 7})
        if not row['ok']:
            row['error'] = 'HTTP_OR_BODY_VALIDATION'
    except (OSError, http.client.HTTPException, ValueError, KeyError, IndexError, AssertionError, StopIteration) as exc:
        row['error'] = type(exc).__name__
        row['timeout'] = isinstance(exc, TimeoutError)
    finally:
        row['e2e_ms'] = (time.perf_counter() - start) * 1000
        conn.close()
    return row


def measure(ports, model, stream, key, tasks, concurrency, **request_options):
    # Only concurrency tasks in the executor; avoid pre-queuing thousands of Futures.
    def worker(worker_index):
        return [one(ports[i % len(ports)], model, stream, key, **request_options) for i in range(worker_index, tasks, concurrency)]
    with ThreadPoolExecutor(max_workers=concurrency) as pool:
        start = time.perf_counter()
        rows = [row for group in pool.map(worker, range(concurrency)) for row in group]
        elapsed = time.perf_counter() - start
    return summarize(rows, elapsed, concurrency), rows


def summarize(rows, elapsed, concurrency):
    ok = [r for r in rows if r['ok']]
    result = {'requests': len(rows), 'success': len(ok), 'errors': len(rows) - len(ok),
              'timeouts': sum(r.get('timeout', False) or r['status'] == 504 for r in rows),
              'error_rate': (len(rows) - len(ok)) / len(rows), 'concurrency': concurrency,
              'elapsed_sec': elapsed, 'qps': len(rows) / elapsed, 'success_qps': len(ok) / elapsed}
    for field in ('e2e_ms', 'header_ms', 'first_body_ms'):
        values = [r[field] for r in ok if r[field] is not None]
        result[field] = {'count': len(values), **{f'p{int(p*100)}': percentile(values, p) for p in (.5, .95, .99)}}
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--port', type=int, default=18090)
    p.add_argument('--model', default='local-model-a')
    p.add_argument('--tasks', type=int, default=2000)
    p.add_argument('--concurrency', type=int, default=16)
    p.add_argument('--warmup', type=int, default=200)
    p.add_argument('--repeat', type=int, default=2)
    p.add_argument('--stream', action='store_true')
    p.add_argument('--request-bytes', type=int, default=4)
    p.add_argument('--expected-content-bytes', type=int, help='Validate the fixed Mock content and usage')
    p.add_argument('--token-budget', type=int)
    p.add_argument('--key-env', default='MODELGATE_BENCH_KEY')
    p.add_argument('--output', type=Path)
    args = p.parse_args()
    if min(args.tasks, args.concurrency, args.repeat) < 1 or args.warmup < 0 or args.request_bytes < 0:
        p.error('Positive tasks/concurrency/repeat and nonnegative warmup required')
    options = {'request_bytes': args.request_bytes, 'expected_content_bytes': args.expected_content_bytes, 'token_budget': args.token_budget}
    rounds = []
    for i in range(args.repeat):
        if args.warmup:
            warm, _ = measure([args.port], args.model, args.stream, os.getenv(args.key_env, ''), args.warmup, args.concurrency, **options)
            if warm['errors']:
                raise SystemExit('Warmup failed: ' + json.dumps(warm))
        summary, samples = measure([args.port], args.model, args.stream, os.getenv(args.key_env, ''), args.tasks, args.concurrency, **options)
        rounds.append({'round': i, 'summary': summary, 'samples': samples})
        print(json.dumps(summary), flush=True)
    if args.output:
        args.output.write_text(json.dumps({'method': 'closed loop; nearest-rank successful latency; warmup excluded', 'rounds': rounds}, indent=2) + '\n')
    return 2 if any(r['summary']['errors'] for r in rounds) else 0


if __name__ == '__main__':
    raise SystemExit(main())
