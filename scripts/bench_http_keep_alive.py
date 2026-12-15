#!/usr/bin/env python3
"""Compare old/new HTTP listeners and a single isolated HTTP/1.1 mock with wrk."""
import argparse
import asyncio
import hashlib
import importlib.util
import itertools
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('modelgate_support', ROOT / 'tests/support.py')
support = importlib.util.module_from_spec(spec)
spec.loader.exec_module(support)


async def mock(port):
    async def serve(reader, writer):
        try:
            while line := await reader.readline():
                headers = {}
                while (header := await reader.readline()) not in (b'\r\n', b''):
                    key, value = header.split(b':', 1)
                    headers[key.lower()] = value.strip()
                await reader.readexactly(int(headers.get(b'content-length', 0)))
                body = (b'{"choices":[{"message":{"role":"assistant","content":"ok"}}],'
                        b'"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}}'
                        if line.startswith(b'POST ') else b'{"data":[{"id":"m"}]}')
                close = headers.get(b'connection', b'').lower() == b'close'
                writer.write(b'HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: '
                             + str(len(body)).encode() + (b'\r\nConnection: close' if close else b'')
                             + b'\r\n\r\n' + body)
                await writer.drain()
                if close:
                    break
        except (ConnectionError, asyncio.IncompleteReadError):
            pass
        finally:
            writer.close()

    async with await asyncio.start_server(serve, '127.0.0.1', port) as server:
        await server.serve_forever()


def benchmark(args):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        procs = support.Processes(directory)
        try:
            upstream = support.port()
            procs.start(['taskset', '-c', args.mock_cpu, sys.executable, __file__, '--mock', upstream], 'mock')
            support.eventually(lambda: support.call(upstream, '/v1/models', 'GET')[0] == 200)
            ports = {'direct': upstream}
            for name, binary in (('old', args.old), ('new', args.new)):
                cfg = support.config(upstream, logging={'path': '/dev/null'})
                cfg['listen'].update(io_threads=1, work_threads=4, health_interval_ms=60000,
                                     rpm_limit=0, tpm_limit=0, max_concurrency=0)
                cfg_path = root / (name + '.json')
                cfg_path.write_text(json.dumps(cfg))
                ports[name] = cfg['listen']['port']
                env = dict(os.environ, MODELGATE_ADMIN_KEY=support.ADMIN)
                proc = procs.start(['taskset', '-c', args.gateway_cpus, binary, '--config=' + str(cfg_path)], name, env)
                support.eventually(lambda: support.call(ports[name], '/healthz', 'GET')[0] == 200)
                assert proc.poll() is None

            lua = root / 'request.lua'
            lua.write_text('wrk.method = "POST"\n'
                           'wrk.headers["Content-Type"] = "application/json"\n'
                           f'wrk.headers["Authorization"] = "Bearer {support.KEY}"\n'
                           + ('wrk.headers["Connection"] = "close"\n' if args.close else '')
                           + 'wrk.body = [[' + json.dumps(support.chat()) + ']]\n'
                           + r'''done = function(summary, latency, requests)
  io.write(string.format("PERCENTILES_US %.0f %.0f %.0f %.0f %.0f\n",
    latency:percentile(50), latency:percentile(90), latency:percentile(95),
    latency:percentile(99), latency:percentile(99.9)))
end
''')

            def run(name, seconds):
                return subprocess.check_output([
                    'taskset', '-c', args.client_cpu, 'wrk', '-t', str(args.threads), '-c', str(args.connections),
                    '-d', f'{seconds}s', '--timeout', '2s', '--latency', '-s', str(lua),
                    f'http://127.0.0.1:{ports[name]}/v1/chat/completions'], text=True)

            print(json.dumps({'kernel': platform.release(), 'args': vars(args),
                              'wrk_version': subprocess.run(['wrk', '--version'], text=True, stdout=subprocess.PIPE,
                                                            stderr=subprocess.STDOUT).stdout.splitlines()[0],
                              'sha256': {name: hashlib.sha256(Path(binary).read_bytes()).hexdigest()
                                         for name, binary in (('old', args.old), ('new', args.new))}}), flush=True)
            for index, order in enumerate(itertools.islice(itertools.cycle((
                    ('old', 'new', 'direct'), ('new', 'direct', 'old'), ('direct', 'old', 'new'))), args.rounds), 1):
                for name in order:
                    for _ in range(args.warmups):
                        run(name, args.warmup_seconds)
                    output = run(name, args.seconds)
                    print(f'ROUND {index} {name}\n{output}', flush=True)
        finally:
            procs.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mock', type=int, help=argparse.SUPPRESS)
    parser.add_argument('--old')
    parser.add_argument('--new')
    parser.add_argument('--client-cpu', default='0')
    parser.add_argument('--gateway-cpus', default='1,2')
    parser.add_argument('--mock-cpu', default='3')
    parser.add_argument('--connections', type=int, default=32)
    parser.add_argument('--threads', type=int, default=1)
    parser.add_argument('--seconds', type=int, default=6)
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--warmups', type=int, default=2)
    parser.add_argument('--warmup-seconds', type=int, default=2)
    parser.add_argument('--close', action='store_true')
    args = parser.parse_args()
    if args.mock:
        asyncio.run(mock(args.mock))
    elif args.old and args.new:
        benchmark(args)
    else:
        parser.error('--old and --new are required')
