"""Exercise the llama.cpp metric parser and weighted fallback over loopback."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from tempfile import TemporaryDirectory
from threading import Thread
import time

from support import ADMIN, Processes, call, chat, config, port


class Upstream(BaseHTTPRequestHandler):
    def reply(self, body, status=200):
        self.send_response(status)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == '/metrics':
            value = self.server.metric_value
            if value is None:
                self.reply(b'', 404)
                return
            self.reply(f'llamacpp:requests_deferred {value}\nllamacpp:requests_processing 0\n'.encode())
        elif self.path == '/slots':
            self.reply(b'[{"n_ctx":2048,"is_processing":false}]')
        else:
            self.reply(b'{"data":[{"id":"m"}]}')

    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        self.reply(b'{"choices":[{"message":{"content":"test completion"}}]}')

    def log_message(self, *_):
        pass


def counts(gateway):
    status, _, body = call(gateway, '/metrics', 'GET', key=ADMIN)
    assert status == 200
    pairs = dict(line.split() for line in body.decode().splitlines()
                 if line.startswith('modelgate_routing_'))
    return tuple(int(pairs[f'modelgate_routing_{name}_picks_total'])
                 for name in ('least_load', 'weighted_fallback'))


def pick(gateway):
    before = counts(gateway)
    status, _, body = call(gateway, body=chat())
    assert status == 200, body
    return tuple(after - previous for after, previous in zip(counts(gateway), before))


with (ThreadingHTTPServer(('127.0.0.1', 0), Upstream) as a,
      ThreadingHTTPServer(('127.0.0.1', 0), Upstream) as b,
      TemporaryDirectory() as tmp, Processes(tmp) as processes):
    a.metric_value = '2'
    b.metric_value = '+0e0 +1700000000000'
    threads = [Thread(target=server.serve_forever) for server in (a, b)]
    for thread in threads:
        thread.start()
    try:
        cfg = config(a.server_port, routing={'policy': 'llama_least_load', 'sample_interval_ms': 500,
                                            'sample_stale_ms': 1000}, logging={'path': '/dev/null'})
        cfg['upstreams'].append({**cfg['upstreams'][0], 'name': 'up-b',
                                 'base_url': f'http://127.0.0.1:{b.server_port}/v1'})
        _, gateway = processes.gate(cfg)
        failures = []
        for label, value, expected in [
            ('valid exponent and timestamp', b.metric_value, (1, 0)),
            ('invalid numeric suffix', '0tail', (0, 1)),
            ('invalid trailing field', '0 1700000000000 extra', (0, 1)),
            ('missing metric endpoint', None, (0, 1)),
            ('new valid sample', '0', (1, 0)),
        ]:
            b.metric_value = value
            # A previous valid sample can still be used until its expiry.
            time.sleep(1.6)
            actual = pick(gateway)
            print(f'{label}: least/fallback delta={actual}, expected={expected}', flush=True)
            if actual != expected:
                failures.append((label, actual, expected))
        assert not failures, failures
        # A valid partial sample is not a KV measurement. With require_kv, never
        # silently substitute the context proxy, even when both endpoints reply.
        cfg['listen']['port'] = port()
        cfg['routing'].update(policy='llama_pressure', require_kv=True)
        _, strict = processes.gate(cfg, 'strict')
        time.sleep(1.6)
        assert pick(strict) == (0, 1)
        a.metric_value = '0\nllamacpp:kv_cache_usage_ratio 0.9'
        b.metric_value = '0\nllamacpp:kv_cache_usage_ratio 0.1'
        time.sleep(1.6)
        before = counts(strict)
        status, headers, _ = call(strict, body=chat())
        assert status == 200 and headers['X-ModelGate-Upstream'] == 'up-b'
        assert counts(strict) == (before[0]+1, before[1])
        b.metric_value = None
        time.sleep(1.6)
        assert pick(strict) == (0, 1)
        print('pressure: missing KV fallback, biased KV selects B, stale endpoint fallback', flush=True)
    finally:
        for server in (a, b):
            server.shutdown()
        for thread in threads:
            thread.join()
