"""HTTP, cancellation, queue isolation, bounded backpressure and local measured load."""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import socket
import struct
import threading
import time
import tempfile
from support import *


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    count = 0
    cancelled = threading.Event()

    def handle(self):
        try:
            super().handle()
        except ConnectionResetError:
            # The gateway may reset a pooled connection while the mock waits for
            # its next request. Active-transfer cancellation is checked in do_POST.
            self.close_connection = True

    def log_message(self, *_):
        pass

    def send_json(self, code, j, retry=False):
        b = json.dumps(j).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(b)))
        if retry:
            self.send_header('Retry-After', '5')
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        self.send_json(200, {'data': [{'id': 'm'}]})

    def do_POST(self):
        j = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        Handler.count += 1
        Handler.last_request=j
        case = j.get('test_case', 'normal')
        try:
            if case == 'http500':
                self.send_json(500, {'error': 'provider-secret-must-not-be-reflected'})
                return
            if case == 'http429':
                self.send_json(429, {'error': 'rate'}, retry=True)
                return
            if case == 'big':
                self.send_json(200, {'result': 'z' * 65536})
                return
            if case == 'stall':
                time.sleep(2)
            if j.get('stream'):
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Transfer-Encoding', 'chunked')
                self.end_headers()
                block = ('data: ' + json.dumps({'choices': [], 'payload': 'z' * 16000}) + '\n\n').encode()
                count = 4000 if case == 'flood' else 10
                if case == 'silent':
                    time.sleep(3)
                for _ in range(count):
                    self.wfile.write(('%x\r\n' % len(block)).encode() + block + b'\r\n')
                    self.wfile.flush()
                    if case != 'flood':
                        time.sleep(.05)
                if case == 'no_done':
                    self.wfile.write(b'0\r\n\r\n')
                else:
                    self.wfile.write(b'e\r\ndata: [DONE]\n\n\r\n0\r\n\r\n')
                self.wfile.flush()
                return
            self.send_json(200, {'choices': [], 'usage': {'prompt_tokens': 4, 'completion_tokens': 3, 'total_tokens': 7}})
        except (BrokenPipeError, ConnectionResetError):
            Handler.cancelled.set()


def main():
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix='mg-faults-') as tmp, Processes(tmp) as proc:
            cfg = config(server.server_port, traffic={'response_max_bytes': 32768, 'slow_client_timeout_ms': 300,
                                                      'send_high_bytes': 32768, 'request_timeout_ms': 2000, 'circuit_failures': 20})
            cfg['upstreams'].append({**cfg['upstreams'][0], 'name': 'up-b'})
            cfg['listen'].update(stream_threads=1, stream_queue=1, work_queue=4, queue_timeout_ms=500)
            gate, p = proc.gate(cfg)
            def status():
                return json.loads(call(p, '/admin/status', 'GET', key=ADMIN)[2])
            def metrics():
                return call(p, '/metrics', 'GET', key=ADMIN)[2].decode()
            for kwargs, code in [({'test_case': 'big'}, 502), ({'test_case': 'stall'}, 504),
                                  ({'test_case': 'http500'}, 500), ({'test_case': 'http429'}, 429)]:
                before = Handler.count
                s, h, b = call(p, body=chat(**kwargs))
                assert s == code, (s, b)
                assert Handler.count == before + 1
                assert b'provider-secret' not in b
                if s == 429:
                    assert h['Retry-After'] == '5'
            print('response cap, timeout, 429 Retry-After, 500 sanitization; no unsafe POST retry: PASS')
            with socket.create_connection(('127.0.0.1', p), timeout=2) as raw:
                raw.sendall(b'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nContent-Length: 1048577\r\n\r\n')
                assert raw.recv(512).startswith(b'HTTP/1.1 413')
            # Raw HTTP close semantics and reject ambiguous headers.
            for headers in ('Host : x', 'Host: x\r\nAuthorization: Bearer a\r\nAuthorization: Bearer b',
                            'Host: x\r\nTransfer-Encoding: chunked', 'Host: x\r\nContent-Length: -1'):
                with socket.create_connection(('127.0.0.1', p), timeout=2) as raw:
                    raw.sendall(('GET /healthz HTTP/1.1\r\n' + headers + '\r\n\r\n').encode())
                    assert raw.recv(512).startswith(b'HTTP/1.1 400')
            with socket.create_connection(('127.0.0.1', p), timeout=2) as raw:
                raw.sendall(b'GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n'
                            b'GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n')
                payload = b''
                while part := raw.recv(4096):
                    payload += part
                assert payload.count(b'HTTP/1.1') == 1
            print('actual Connection: close, pipelining isolation, malformed/duplicate header rejection: PASS')
            # Silent upstream must cancel on FIN without waiting for next generated data.
            raw = socket.create_connection(('127.0.0.1', p), timeout=3)
            body = json.dumps(chat(stream=True, test_case='silent')).encode()
            raw.sendall(b'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer ' + KEY.encode() + b'\r\nContent-Length: ' + str(len(body)).encode() + b'\r\n\r\n' + body)
            raw.recv(512)
            start = time.monotonic()
            reset_on_close(raw)
            raw.close()
            eventually(lambda: status()['active_requests'] == 0, 1.8)
            print('silent-upstream client RST cancellation latency_sec=%.3f PASS' % (time.monotonic() - start))
            # No DONE is an interrupted stream, including a clean HTTP EOF.
            s, _, b = call(p, body=chat(stream=True, test_case='no_done'))
            assert s == 200 and b'event: error' in b and b'[DONE]' not in b
            # Bounded buffering: 64MB generated, client reads only headers. Measure RSS and pending peak.
            Handler.cancelled.clear()
            def rss():
                for line in Path('/proc/%d/status' % gate.pid).read_text().splitlines():
                    if line.startswith('VmRSS:'):
                        return int(line.split()[1])
            rss_before = rss()
            raw = socket.create_connection(('127.0.0.1', p), timeout=3)
            raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            body = json.dumps(chat(stream=True, test_case='flood')).encode()
            raw.sendall(b'POST /v1/chat/completions HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer ' + KEY.encode() + b'\r\nContent-Length: ' + str(len(body)).encode() + b'\r\n\r\n' + body)
            raw.recv(512)
            peaks = [rss_before]
            end = time.monotonic() + 1
            while time.monotonic() < end:
                peaks.append(rss());time.sleep(.03)
            eventually(lambda: status()['active_requests'] == 0, 2)
            assert Handler.cancelled.wait(2), 'upstream kept generating after slow reader was closed'
            raw.close()
            peak_delta = max(peaks) - rss_before
            sanitized = 'libasan' in Path('/proc/%d/maps' % gate.pid).read_text()
            if not sanitized:
                assert peak_delta < 16000, peak_delta
            else:
                print('ASan allocator/quarantine RSS is not comparable to normal-build memory measurements')
            m = metrics()
            pending = int(next(x.split()[1] for x in m.splitlines() if x.startswith('modelgate_send_pending_peak_bytes ')))
            assert 0 < pending <= 32768, pending
            print('slow-client 64MB flood: RSS_delta_KiB=%d pending_peak_bytes=%d configured_cap=32768 PASS' % (peak_delta, pending))
            # One streaming worker + one queue slot: third stream rejects quickly, normal request still works.
            clients = []
            def open_stream():
                c = http.client.HTTPConnection('127.0.0.1', p, timeout=5)
                c.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True, test_case='silent')), {'Authorization': 'Bearer ' + KEY})
                r = c.getresponse();clients.append((c,r));return r.status
            pool = ThreadPoolExecutor(max_workers=3)
            finished_before = float(next(line.split()[1] for line in metrics().splitlines()
                                         if line.startswith('modelgate_upstream_latency_seconds_count ')))
            f1 = pool.submit(open_stream)
            assert f1.result() == 200
            # A response with committed headers but no completed transfer must not
            # increment the count paired with completed-attempt cumulative latency.
            assert float(next(line.split()[1] for line in metrics().splitlines()
                              if line.startswith('modelgate_upstream_latency_seconds_count '))) == finished_before
            f2 = pool.submit(open_stream)
            eventually(lambda: status()['active_requests'] == 2)
            m = metrics()
            assert 'modelgate_pool_active{pool="stream"} 1\n' in m, m
            assert 'modelgate_pool_queued{pool="stream"} 1\n' in m, m
            assert 'modelgate_pool_active{pool="work"} 0\n' in m, m
            start = time.monotonic()
            assert call(p, body=chat(stream=True))[0] == 503
            assert call(p, body=chat())[0] == 200
            assert time.monotonic() - start < 1
            for c, r in clients:
                c.close();r.close()
            assert f2.result() == 503  # queued stream exceeds queue deadline
            for c, r in clients:
                c.close();r.close()
            pool.shutdown()
            eventually(lambda: status()['active_requests'] == 0)
            print('SSE worker isolation, bounded queue, fast rejection + queue deadline: PASS')
            # Measured short non-stream throughput, explicitly mock inference.
            def request(_):
                start = time.perf_counter();s, _, _ = call(p, body=chat());return s, (time.perf_counter()-start)*1000
            start = time.perf_counter()
            with ThreadPoolExecutor(max_workers=4) as pool:
                results = list(pool.map(request, range(200)))
            elapsed = time.perf_counter() - start
            l = sorted(x[1] for x in results)
            assert all(x[0] == 200 for x in results)
            report = {'requests': 200, 'concurrency': 4, 'duration_sec': round(elapsed, 4),
                      'qps': round(200/elapsed, 2), 'p50_ms': l[99], 'p95_ms': l[189], 'p99_ms': l[197],
                      'slow_client_peak_rss_delta_KiB': peak_delta, 'send_pending_peak_bytes': pending,
                      'inference': 'local Python mock, not real model'}
            print('MEASURED ' + json.dumps(report, sort_keys=True))
            # Shutdown cancels silent curl and drains callbacks rather than waiting full upstream timeout.
            fpool = ThreadPoolExecutor(max_workers=1)
            f = fpool.submit(open_stream); assert f.result() == 200
            start = time.monotonic();proc.stop(gate);shutdown_time = time.monotonic()-start
            assert shutdown_time < 2.5, shutdown_time
            for c, r in clients:
                c.close();r.close()
            fpool.shutdown()
            print('shutdown cancellation latency_sec=%.3f PASS' % shutdown_time)
    finally:
        server.shutdown();server.server_close()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
