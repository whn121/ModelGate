#!/usr/bin/env python3
"""Open-loop fast JSON vs slow SSE in a disposable, loopback-only gateway."""
import argparse
import asyncio
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import socket
import subprocess
import tempfile
import time

FAST = b'{"choices":[{"message":{"content":"ok"}}],"usage":{"prompt_tokens":1,"completion_tokens":1,"total_tokens":2}}'
DONE = b'data: [DONE]\n\n'
EVENT = b'data: {"choices":[],"padding":"' + b'x' * 12000 + b'"}\n\n'
AUTH = 'mixed-load-test-key-not-a-secret'
ADMIN = 'mixed-load-test-admin-not-a-secret'
MODES = ('fast-only', 'upstream-stall', 'slow-reader')


def digest(path):
    with path.open('rb') as handle:
        return hashlib.file_digest(handle, 'sha256').hexdigest()


def http_request(method, path, body=b'', key=AUTH):
    return (f'{method} {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n'
            f'Authorization: Bearer {key}\r\nContent-Type: application/json\r\n'
            f'Content-Length: {len(body)}\r\n\r\n').encode() + body


def response(body):
    return (f'HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n'
            f'Content-Length: {len(body)}\r\n\r\n').encode() + body


async def headers(reader):
    data = await reader.readuntil(b'\r\n\r\n')
    first, *fields = data[:-4].split(b'\r\n')
    return first.split(), dict((key.lower(), val.strip()) for key, val in
                               (line.split(b':', 1) for line in fields))


async def chunk(reader):
    size = int(await reader.readline(), 16)
    if size > 65536:
        raise ValueError('oversized response chunk')
    data = await reader.readexactly(size)
    if await reader.readexactly(2) != b'\r\n':
        raise ValueError('missing chunk terminator')
    return data


async def wire(port, request, on_response, tiny_window=False):
    if tiny_window:
        sock = socket.socket()
        sock.setblocking(False)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
        try:
            await asyncio.get_running_loop().sock_connect(sock, ('127.0.0.1', port))
            reader, writer = await asyncio.open_connection(sock=sock, limit=4096)
        except BaseException:
            sock.close()
            raise
    else:
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
    try:
        writer.write(request)
        await writer.drain()
        start, fields = await headers(reader)
        return await on_response(int(start[1]), fields, reader)
    finally:
        writer.close()


async def ordinary(status, fields, reader):
    size = int(fields.get(b'content-length', b'-1'))
    if not 0 <= size <= 1024 * 1024:
        raise ValueError('missing or oversized content length')
    return status, await reader.readexactly(size)


async def mock(reader, writer, hold):
    try:
        first, fields = await headers(reader)
        if first[0] == b'GET':
            writer.write(response(b'{"data":[{"id":"m"}]}'))
        else:
            data = json.loads(await reader.readexactly(int(fields[b'content-length'])))
            profile = data['mixed_profile']
            if profile == 'fast':
                writer.write(response(FAST))
            else:
                writer.write(b'HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n'
                             b'Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n')
                await writer.drain()
                if profile == 'upstream-stall':
                    # Wait until this client disconnects, or produce a delayed valid SSE completion.
                    try:
                        await asyncio.wait_for(reader.read(1), hold)
                        return
                    except TimeoutError:
                        pass
                else:
                    for _ in range(512):
                        writer.write(f'{len(EVENT):x}\r\n'.encode() + EVENT + b'\r\n')
                        await writer.drain()
                        await asyncio.sleep(.004)
                writer.write(f'{len(DONE):x}\r\n'.encode() + DONE + b'\r\n0\r\n\r\n')
        await writer.drain()
    except (OSError, EOFError, ValueError):
        pass
    finally:
        writer.close()


def request(profile):
    body = json.dumps(dict(model='m', messages=[dict(role='user', content='fixture')],
                           stream=profile != 'fast', mixed_profile=profile)).encode()
    return http_request('POST', '/v1/chat/completions', body)


async def read_sse(status, fields, reader, slow):
    if status != 200:
        _, data = await ordinary(status, fields, reader)
        return False, error_code(data)
    if not fields.get(b'content-type', b'').startswith(b'text/event-stream'):
        return False, 'unexpected_content_type'
    done = failed = False
    tail = b''
    while part := await chunk(reader):
        content = tail + part
        done |= b'data: [DONE]\n\n' in content
        failed |= b'event: error\n' in content
        tail = content[-32:]
        if slow:
            await asyncio.sleep(.035)
    return done and not failed, 'stream_error' if failed else None if done else 'missing_done'


def error_code(data):
    try:
        return json.loads(data)['error']['code']
    except (ValueError, KeyError, TypeError):
        return 'unexpected_response'


def percentile(values, p):
    return round(sorted(values)[math.ceil(len(values)*p)-1], 3) if values else None


async def load(port, mode, slow_count, args):
    loop = asyncio.get_running_loop()
    slow = mode == 'slow-reader'
    rows = []
    states = []
    active = set()
    counters = []
    sampling = True

    async def sample():
        while sampling:
            try:
                async with asyncio.timeout(.5):
                    status, payload = await wire(port, http_request('GET', '/metrics', key=ADMIN), ordinary)
                if status != 200:
                    raise ValueError('metric status')
                counters.append({k: float(v) for k, v in (line.rsplit(' ', 1) for line in payload.decode().splitlines()
                    if line.startswith(('modelgate_pool_active{', 'modelgate_pool_queued{', 'modelgate_active_requests ',
                                        'modelgate_send_pending_peak_bytes ', 'modelgate_pool_rejected_total{',
                                        'modelgate_pool_expired_total{')))})
            except (OSError, EOFError, TimeoutError, ValueError):
                counters.append(None)
            await asyncio.sleep(.1)

    async def stream_call():
        http_status = None
        async def handler(status, fields, reader):
            nonlocal http_status
            http_status = status
            return await read_sse(status, fields, reader, slow)
        try:
            async with asyncio.timeout(args.seconds + 8):
                complete, reason = await wire(port, request(mode), handler, tiny_window=slow)
        except (OSError, EOFError, TimeoutError, ValueError) as exc:
            complete, reason = False, type(exc).__name__
        states.append(dict(status=http_status, complete=complete, result=reason))

    async def fast_call(seq, scheduled):
        began = loop.time()
        status = None
        reason = None
        ok = False
        try:
            async with asyncio.timeout_at(scheduled + args.fast_timeout):
                status, data = await wire(port, request('fast'), ordinary)
                ok = status == 200 and json.loads(data) == json.loads(FAST)
                if not ok:
                    reason = error_code(data)
        except (OSError, EOFError, TimeoutError, ValueError) as exc:
            reason = type(exc).__name__
        rows.append(dict(seq=seq, status=status, ok=ok, reason=reason,
                         delay_ms=(began-scheduled)*1000, elapsed_ms=(loop.time()-scheduled)*1000))

    poller = asyncio.create_task(sample())
    streams = [asyncio.create_task(stream_call()) for _ in range(slow_count)]
    await asyncio.sleep(.15)
    start = loop.time()
    for i in range(math.ceil(args.seconds*args.rate)):
        scheduled = start + i/args.rate
        await asyncio.sleep(max(0, scheduled-loop.time()))
        if len(active) >= args.max_inflight:
            rows.append(dict(seq=i, status=None, ok=False, reason='load_generator_inflight_cap',
                             delay_ms=(loop.time()-scheduled)*1000, elapsed_ms=None))
            continue
        task = asyncio.create_task(fast_call(i, scheduled))
        active.add(task)
        task.add_done_callback(active.discard)
    await asyncio.gather(*active)
    await asyncio.gather(*streams)
    sampling = False
    await poller
    # Poll after the clients/streams finish; no extra login or model traffic during sampling.
    async with asyncio.timeout(2):
        _, health = await wire(port, http_request('GET', '/healthz'), ordinary)
    errors = {}
    for row in rows:
        if not row['ok']:
            name = row['reason']
            errors[name] = errors.get(name, 0) + 1
    lat = [r['elapsed_ms'] for r in rows if r['ok']]
    timely = sum(v <= args.slo_ms for v in lat)
    valid_counters = [c for c in counters if c is not None]
    return dict(mode=mode, offered_streams=slow_count, offered_fast=len(rows), fast_success=len(lat),
                fast_p99_ms=percentile(lat, .99), fast_within_slo=timely,
                fast_slo_fraction=timely/len(rows), fast_errors=errors,
                load_scheduler_p99_ms=percentile([r['delay_ms'] for r in rows], .99),
                sse_complete=sum(r['complete'] for r in states), active_after=json.loads(health)['active'],
                metric_samples_failed=len(counters)-len(valid_counters),
                sampled_peaks={key: max(c.get(key, 0) for c in valid_counters)
                               for key in sorted({k for c in valid_counters for k in c})},
                stream_samples=states, fast_samples=sorted(rows, key=lambda x: x['seq']))


def local_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


async def cell(mode, load_count, args):
    # Hold upstream-stall transfers beyond the measured fast window. They may
    # eventually complete, expire in the stream queue or be rejected by quota.
    hold = args.seconds + .5
    server = await asyncio.start_server(lambda r, w: mock(r, w, hold), '127.0.0.1', 0)
    up = server.sockets[0].getsockname()[1]
    port = local_port()
    async with server:
        with tempfile.TemporaryDirectory(prefix='mg-mixed-') as name:
            root = Path(name)
            cfg = {'listen': {'host': '127.0.0.1', 'port': port, 'work_threads': 4, 'io_threads': 2,
                              'work_queue': 32, 'stream_threads': args.stream_threads, 'stream_queue': args.stream_queue,
                              'queue_timeout_ms': int((args.seconds + 1)*1000), 'max_concurrency': args.quota},
                   'traffic': {'request_timeout_ms': int((args.seconds + 3)*1000), 'send_high_bytes': 32768,
                               'slow_client_timeout_ms': 400},
                   'logging': {'path': str(root/'runtime.log'), 'level': 'WARN'},
                   'auth': {'enabled': True},
                   'agents': [{'agent_id': 'mixed', 'name': 'mixed fixture', 'models': ['m'],
                               'keys': [{'key_id': 'fixture', 'digest': hashlib.sha256(AUTH.encode()).hexdigest()}]}],
                   'models': [{'name': 'm'}],
                   'upstreams': [{'name': 'loopback', 'model': 'm', 'base_url': f'http://127.0.0.1:{up}/v1',
                                  'timeout_ms': int((args.seconds + 2)*1000)}]}
            if args.stream_admission_limit is not None:
                cfg['listen']['stream_admission_limit'] = args.stream_admission_limit
            if args.stream_async:
                cfg['listen']['stream_async'] = True
            (root/'config.json').write_text(json.dumps(cfg))
            proc = None
            with (root/'gateway.log').open('wb') as log:
                try:
                    proc = await asyncio.create_subprocess_exec(str(args.bin), f'--config={root}/config.json', cwd=root,
                        env={**os.environ, 'MODELGATE_ADMIN_KEY': ADMIN}, stdout=log, stderr=subprocess.STDOUT)
                    async with asyncio.timeout(5):
                        while True:
                            if proc.returncode is not None:
                                raise RuntimeError(f'gateway exited ({proc.returncode}): {(root/"gateway.log").read_text()}')
                            try:
                                status, data = await wire(port, http_request('GET', '/healthz'), ordinary)
                                if status == 200 and json.loads(data)['healthy'] == 1:
                                    break
                            except (OSError, EOFError):
                                pass
                            await asyncio.sleep(.025)
                    result = await load(port, mode, load_count, args)
                finally:
                    if proc is not None and proc.returncode is None:
                        proc.terminate()
                        try:
                            await asyncio.wait_for(proc.wait(), 5)
                        except TimeoutError:
                            proc.kill()
                            await proc.wait()
            return result


async def run(args):
    cells = []
    for iteration in range(1, args.repeat+1):
        order = args.modes if iteration % 2 else tuple(reversed(args.modes))
        for mode in order:
            for count in (0,) if mode == 'fast-only' else args.streams:
                row = await cell(mode, count, args)
                row['round'] = iteration
                cells.append(row)
                print(f'{iteration} {mode} streams={count} fast={row["fast_success"]}/{row["offered_fast"]}'
                      f' within_slo={row["fast_within_slo"]} p99_ms={row["fast_p99_ms"]}'
                      f' sse_complete={row["sse_complete"]} errors={row["fast_errors"]}', flush=True)
    return cells


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin', type=lambda p: Path(p).resolve(), required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--seconds', type=float, default=3)
    parser.add_argument('--rate', type=int, default=50)
    parser.add_argument('--slo-ms', type=float, default=100)
    parser.add_argument('--fast-timeout', type=float, default=2)
    parser.add_argument('--streams', type=int, nargs='+', default=[2, 6, 10])
    parser.add_argument('--modes', choices=MODES, nargs='+', default=MODES)
    parser.add_argument('--quota', type=int, default=6)
    parser.add_argument('--stream-threads', type=int, default=2)
    parser.add_argument('--stream-queue', type=int, default=8)
    parser.add_argument('--stream-admission-limit', type=int)
    parser.add_argument('--stream-async', action='store_true', help='use the multiplexed SSE transport')
    parser.add_argument('--max-inflight', type=int, default=128)
    parser.add_argument('--repeat', type=int, default=2)
    args = parser.parse_args()
    if (not args.bin.is_file() or args.output.exists() or not (0.25 <= args.seconds <= 30)
        or not (1 <= args.rate <= 1000 and 1 <= args.repeat <= 10)
        or not (1 <= args.max_inflight <= 512 and 1 <= args.stream_threads <= 32 and 1 <= args.stream_queue <= 128)
        or not (0 < args.slo_ms <= 1000 * args.fast_timeout <= 10000)
        or (args.stream_async and not args.stream_admission_limit)
        or not (0 <= args.quota <= 1024) or any(not 1 <= n <= 64 for n in args.streams)
        or (args.stream_admission_limit is not None and not 0 <= args.stream_admission_limit <= 4096)):
        parser.error('invalid bounds, input binary missing, or output already exists')
    results = asyncio.run(run(args))
    report = dict(platform=platform.platform(), cpus=len(os.sched_getaffinity(0)),
        binary_sha256=digest(args.bin), benchmark_sha256=digest(Path(__file__)),
        parameters={key: val for key, val in vars(args).items() if key not in ('bin', 'output')},
        scope='single loopback WSL/Linux host; mock upstream; local quota; no external DB; no production capacity claim',
        rows=results)
    with args.output.open('x') as out:
        json.dump(report, out, indent=2, allow_nan=False)
        out.write('\n')


if __name__ == '__main__':
    main()
