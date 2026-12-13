#!/usr/bin/env python3
"""Build one Release ELF and collect two local gateway traffic contrasts."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
from http.client import HTTPConnection, HTTPException
from http.server import ThreadingHTTPServer
import json
import math
from pathlib import Path
import platform
import socket
import subprocess
from tempfile import TemporaryDirectory
from threading import Thread
import time

from integration_stream_async import BURST, DONE, Upstream
from integration_tenant_platform import BATCH, configure, gateway, isolation, upstream
from support import ADMIN, KEY, ROOT, Processes, call, chat, eventually, port

BUILD = ROOT / 'build/gateway-traffic'
FIRST = b'data: {"choices":[{"delta":{"content":"ok"}}]}\n'
STREAM = FIRST + b'\n' + DONE
JSON = b'{"choices":[{"message":{"content":"ok"}}]}'
PAIRS = 40
INTERVAL = .020
SEND_HIGH = 32768
QUEUE_MS = 250
SLOW_MS = 1800
SAMPLE_FIELDS = ['kind', 'offset_ms', 'start_slip_ms', 'status', 'complete', 'elapsed_ms', 'first_event_ms', 'error']
METRICS = ('stream_admission_inflight', 'stream_async_active', 'stream_async_pauses_total',
           'send_pending_peak_bytes', 'send_budget_waits_total', 'pool_active{pool="stream"}',
           'pool_queue_peak{pool="stream"}',
           'pool_expired_total{pool="stream"}')


class MixedUpstream(Upstream):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        try:
            if not body.get('stream'):
                self.reply(JSON, 'application/json')
            elif body.get('test_case') == 'burst':
                self.reply(BURST + DONE, 'text/event-stream')
            else:
                self.reply(STREAM, 'text/event-stream')
        except (BrokenPipeError, ConnectionResetError):
            pass


@contextmanager
def mixed_upstream(handler=MixedUpstream):
    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server.server_port
        finally:
            server.shutdown()
            thread.join()


def metrics(target, fields=METRICS):
    status, _, data = call(target, '/metrics', 'GET', key=ADMIN, timeout=2)
    if status != 200:
        raise RuntimeError(f'metrics returned {status}')
    values = dict(line.split() for line in data.decode().splitlines() if line and not line.startswith('#'))
    return {key: int(values['modelgate_' + key]) for key in fields}


def post(client, key, **extra):
    client.request('POST', '/v1/chat/completions', json.dumps(chat(**extra)),
                   {'Authorization': 'Bearer ' + key, 'Content-Type': 'application/json'})
    return client.getresponse()


def ms(seconds):
    return round(seconds * 1000, 3)


def probe(target, kind, start, offset):
    client = HTTPConnection('127.0.0.1', target, timeout=3)
    began = time.monotonic()
    status, complete, first, error = None, False, None, None
    try:
        with post(client, KEY, stream=(kind == 'sse')) as response:
            status = response.status
            if status != 200:
                error = json.loads(response.read())['error']['code']
            elif kind == 'sse':
                line = response.readline()
                boundary = response.readline() if line == FIRST else b''
                if line + boundary == FIRST + b'\n':
                    first = ms(time.monotonic() - began)
                complete = line + boundary + response.read() == STREAM
            else:
                complete = response.read() == JSON
        if status == 200 and not complete:
            error = 'FIXTURE_RESPONSE_INCOMPLETE'
    except (HTTPException, OSError, ValueError, KeyError) as exc:
        error = type(exc).__name__
    finally:
        client.close()
    return [kind, ms(offset), ms(began - start - offset), status, complete,
            ms(time.monotonic() - began), first, error]


def probes(target):
    # Fixed arrivals regardless of earlier completions; retain scheduling slip in each sample.
    with ThreadPoolExecutor(max_workers=32) as workers:
        start = time.monotonic() + .030
        futures = []
        for i in range(PAIRS):
            offset = i * INTERVAL
            time.sleep(max(0, start + offset - time.monotonic()))
            futures.extend(workers.submit(probe, target, kind, start, offset) for kind in ('json', 'sse'))
        return [future.result() for future in futures]


def transport(proc, up, redis, name, *, async_mode, slow):
    # The real batch traffic class requires async transport. Keep both tenant
    # classes online here, so traffic classification and caps are held fixed.
    cfg = configure(up, redis, name, isolated=False)
    cfg['listen'].update(stream_async=async_mode, stream_threads=1, stream_queue=32,
                         stream_admission_limit=32, max_concurrency=32, queue_timeout_ms=QUEUE_MS)
    cfg['traffic'].update(send_high_bytes=SEND_HIGH, slow_client_timeout_ms=SLOW_MS)
    gate, target = gateway(proc, cfg, name)
    client = HTTPConnection('127.0.0.1', target, timeout=3)
    response = None
    try:
        if not all(row[4] for row in (probe(target, kind, time.monotonic(), 0) for kind in ('json', 'sse'))):
            raise RuntimeError('online warm-up did not reach the fixture')
        eventually(lambda: metrics(target)['stream_admission_inflight'] == 0)
        before = metrics(target)
        if slow:
            client.connect()
            client.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
            response = post(client, BATCH, stream=True, test_case='burst')
            if response.status != 200:
                raise RuntimeError(f'slow reader could not establish stream: {response.status}')

            def pressure():
                point = metrics(target)
                if async_mode:
                    return point if point['stream_async_pauses_total'] > before['stream_async_pauses_total'] else None
                return point if (point['pool_active{pool="stream"}'] == 1 and
                                 point['send_budget_waits_total'] > before['send_budget_waits_total']) else None

            before = eventually(pressure, timeout=1)
        samples = probes(target)
        if slow:
            # The last response can reach the client before its permit is released.
            owner = 'stream_async_active' if async_mode else 'pool_active{pool="stream"}'

            def slow_only():
                point = metrics(target)
                return point if point['stream_admission_inflight'] == point[owner] == 1 else None

            after = eventually(slow_only, timeout=.35)
        else:
            after = metrics(target)
    finally:
        if response is not None:
            response.close()
        client.close()
    eventually(lambda: metrics(target)['stream_admission_inflight'] == 0)
    proc.stop(gate)
    return {'case': 'transport', 'async': async_mode, 'slow': slow, 'samples': samples,
            'metrics_before_probes': before, 'metrics_after_probes': after}


def sources_digest():
    digest = hashlib.sha256()
    sources = [ROOT / 'CMakeLists.txt']
    for directory, pattern in (('src', '*.cpp'), ('include', '*'), ('tests', '*.py')):
        sources.extend(path for path in (ROOT / directory).rglob(pattern) if path.is_file())
    for path in sorted(sources):
        digest.update(path.relative_to(ROOT).as_posix().encode() + b'\0')
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def p99(values):
    return sorted(values)[math.ceil(len(values) * .99) - 1] if values else None


def summarize(results):
    summary = {}
    for name in ('baseline', 'isolated'):
        cases = [row for row in results if row['case'] == name]
        group = {'batch_held': sum(row['held_batch'] for row in cases),
                 'batch_shared_rejected': sum(row['batch_shared_rejected'] for row in cases)}
        for kind in ('json', 'sse'):
            samples = [sample for row in cases for sample in row['online_samples_ms'][kind]]
            group[kind] = {'complete': sum(sample[1] for sample in samples), 'attempts': len(samples)}
        summary[name] = group
    for async_mode in (False, True):
        for slow in (False, True):
            name = ('async' if async_mode else 'sync') + ('-slow' if slow else '-idle')
            cases = [row for row in results if row['case'] == 'transport' and
                     (row['async'], row['slow']) == (async_mode, slow)]
            group = {}
            for kind in ('json', 'sse'):
                rows = [sample for case in cases for sample in case['samples'] if sample[0] == kind]
                complete = [row for row in rows if row[4]]
                group[kind] = {'complete': len(complete), 'attempts': len(rows),
                               'errors': dict(Counter(row[7] for row in rows if not row[4])),
                               'complete_p99_ms': p99([row[5] for row in complete]),
                               'first_event_count': sum(row[6] is not None for row in rows),
                               'first_event_p99_ms': p99([row[6] for row in rows if row[6] is not None])}
            summary[name] = group
    return summary


def run(binary, rounds):
    results = []
    with TemporaryDirectory(prefix='mg-traffic-') as directory, Processes(directory, binary) as proc:
        redis = port()
        proc.start(['redis-server', '--bind', '127.0.0.1', '--port', redis, '--save', '',
                    '--appendonly', 'no', '--dir', directory], 'redis')
        eventually(lambda: subprocess.run(['redis-cli', '-p', str(redis), 'PING'],
                   capture_output=True, timeout=1).stdout.strip() == b'PONG')
        with upstream() as up:
            for i in range(rounds):
                for isolated in (False, True):
                    results.append({'round': i + 1, **isolation(proc, up, redis, isolated, emit=False)})
        with mixed_upstream() as up:
            for i in range(rounds):
                # Alternate mode order on successive repetitions.
                for async_mode in (bool(i % 2), not bool(i % 2)):
                    for slow in (False, True):
                        name = f'mixed-{i + 1}-{int(async_mode)}-{int(slow)}'
                        row = transport(proc, up, redis, name, async_mode=async_mode, slow=slow)
                        results.append({'round': i + 1, **row})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rounds', type=int, choices=range(1, 11), default=3, metavar='1..10')
    parser.add_argument('--output', type=Path, default=BUILD / 'evidence.jsonl')
    args = parser.parse_args()
    source = sources_digest()
    subprocess.run(['cmake', '-S', str(ROOT), '-B', str(BUILD), '-DCMAKE_BUILD_TYPE=Release'], check=True)
    subprocess.run(['cmake', '--build', str(BUILD), '--target', 'modelgate', '-j2'], check=True)
    binary = BUILD / 'modelgate'
    binary_sha = hashlib.sha256(binary.read_bytes()).hexdigest()
    results = run(binary, args.rounds)
    if source != sources_digest() or binary_sha != hashlib.sha256(binary.read_bytes()).hexdigest():
        raise RuntimeError('experiment inputs changed during the build or run')
    head = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    summary = summarize(results)
    metadata = {'schema': 1, 'head': head, 'sources_sha256': source, 'elf_sha256': binary_sha,
                'kernel': platform.release(), 'machine': platform.machine(), 'python': platform.python_version(),
                'redis': subprocess.check_output(['redis-server', '--version'], text=True).strip(),
                'rounds': args.rounds, 'sample_fields': SAMPLE_FIELDS,
                'isolation_sample_fields': ['status', 'complete', 'elapsed_ms'],
                'transport_config': {'probe_pairs': PAIRS, 'interval_ms': ms(INTERVAL), 'max_concurrency': 32,
                                     'stream_admission_limit': 32, 'stream_threads': 1,
                                     'queue_timeout_ms': QUEUE_MS, 'slow_client_timeout_ms': SLOW_MS,
                                     'send_high_bytes': SEND_HIGH, 'burst_bytes': len(BURST + DONE),
                                     'slow_client_requested_receive_buffer_bytes': 2048}}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    # The first line is the index and aggregate; each following line is one trial.
    args.output.write_text(''.join(json.dumps(row, separators=(',', ':')) + '\n'
                                  for row in [{'metadata': metadata, 'summary': summary}, *results]),
                           encoding='utf-8')
    print(json.dumps(summary, indent=2))
    print(f'Evidence: {args.output}')


if __name__ == '__main__':
    main()
