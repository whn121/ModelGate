"""SSE multiplexing and pause/replay contract with real loopback sockets."""
from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection, IncompleteRead
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
from tempfile import TemporaryDirectory
from threading import Event, Thread

from support import ADMIN, KEY, Processes, abort_http, call, chat, config, eventually


BURST = b''.join(b'data: {"seq":%d,"payload":"' % i + b'x' * 900 + b'"}\n\n' for i in range(4200))
DONE = b'data: [DONE]\n\n'


class Upstream(BaseHTTPRequestHandler):
    release = Event()
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_):
        pass

    def reply(self, content, media):
        self.send_response(200)
        self.send_header('Content-Type', media)
        self.send_header('Content-Length', str(len(content)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.close_connection = True
        self.wfile.write(content)

    def do_GET(self):
        self.reply(b'{}', 'application/json')

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        case = body.get('test_case')
        try:
            if not body.get('stream'):
                return self.reply(b'{"choices":[]}', 'application/json')
            if case == 'held':
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Content-Length', str(len(DONE)))
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                if self.release.wait(6):
                    self.wfile.write(DONE)
                return
            self.reply(BURST + DONE if case == 'burst' else DONE, 'text/event-stream')
        except (BrokenPipeError, ConnectionResetError):
            pass


def connect(port, case, *, tiny=False):
    c = HTTPConnection('127.0.0.1', port, timeout=8)
    c.connect()
    if tiny:
        c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
        # Retain an explicit socket owner. HTTPConnection gives its response the
        # file handle when it sees Connection: close.
        c.sock.settimeout(8)
    c.request('POST', '/v1/chat/completions', json.dumps(chat(stream=True, test_case=case)),
              {'Authorization': 'Bearer ' + KEY})
    return c, c.getresponse()


def metric(port, name):
    status, _, data = call(port, '/metrics', 'GET', key=ADMIN)
    assert status == 200
    target = ('modelgate_' + name + ' ').encode()
    return next(int(line.split()[1]) for line in data.splitlines() if line.startswith(target))


def cross_check(proc, upstream, async_mode):
    cfg = config(upstream, traffic={'request_timeout_ms': 7000, 'send_high_bytes': 32768,
                                   'slow_client_timeout_ms': 1000},
                 logging={'path': str(proc.directory / ('async-app.log' if async_mode else 'sync-app.log'))})
    cfg['listen'].update(stream_async=async_mode, stream_threads=1, stream_queue=8,
                         stream_admission_limit=8, max_concurrency=12, queue_timeout_ms=400)
    cfg['upstreams'][0]['timeout_ms'] = 7000
    gateway, port = proc.gate(cfg, 'async' if async_mode else 'sync')
    # Wait for one long transfer to send headers but withhold all data. The
    # compact SSE must finish while that transfer is still held in async mode.
    first, response = connect(port, 'held')
    assert response.status == 200
    try:
        if async_mode:
            eventually(lambda: metric(port, 'stream_async_active') == 1)
        assert call(port, body=chat())[0] == 200
        status, _, data = call(port, body=chat(stream=True, test_case='quick'))
        if async_mode:
            assert (status, data) == (200, DONE), (status, data)
        else:
            assert status == 503 and json.loads(data)['error']['code'] == 'QUEUE_TIMEOUT', (status, data)
    finally:
        abort_http(first, response)
    eventually(lambda: metric(port, 'stream_admission_inflight') == 0)
    outcome = 'data: [DONE]' if async_mode else json.loads(data)['error']['code']
    print(f'Evidence: async={async_mode}, parallel short stream status={status}, outcome={outcome}; '
          'permits return to 0 after disconnect', flush=True)
    if not async_mode:
        proc.stop(gateway)
        return

    # Three long transfers coexist on the same owner (no extra stream worker).
    with ThreadPoolExecutor(max_workers=3) as pool:
        clients = list(pool.map(lambda _: connect(port, 'held'), range(3)))
    try:
        assert all(response.status == 200 for _, response in clients)
        eventually(lambda: metric(port, 'stream_async_active') == 3)
        assert call(port, body=chat(stream=True, test_case='quick'))[2] == DONE
    finally:
        for client, response in clients:
            abort_http(client, response)
    eventually(lambda: metric(port, 'stream_async_active') == 0)
    eventually(lambda: metric(port, 'stream_admission_inflight') == 0)

    # Let real socket backpressure suspend a transfer; then drain it and compare
    # every single byte, including a single DONE. Hold the socket only until pause.
    before = metric(port, 'stream_async_pauses_total')
    c, r = connect(port, 'burst')
    try:
        assert r.status == 200
        eventually(lambda: metric(port, 'stream_async_pauses_total') > before, timeout=.75)
        assert call(port, body=chat(stream=True, test_case='quick'))[2] == DONE
        received = r.read()
        assert received == BURST + DONE, 'paused curl bytes were omitted or duplicated'
        print(f'Evidence: socket backpressure paused transfer; {len(received)} bytes including one [DONE] '
              'matched after resume', flush=True)
    finally:
        r.close()
        c.close()
    eventually(lambda: metric(port, 'stream_admission_inflight') == 0)

    # A permanently stalled reader must be closed without blocking another SSE.
    before = metric(port, 'stream_async_pauses_total')
    c, r = connect(port, 'burst', tiny=True)
    try:
        assert r.status == 200
        eventually(lambda: metric(port, 'stream_async_pauses_total') > before, timeout=.75)
        assert call(port, body=chat(stream=True, test_case='quick'))[2] == DONE
        eventually(lambda: metric(port, 'stream_async_active') == 0, timeout=3)
        eventually(lambda: metric(port, 'stream_admission_inflight') == 0, timeout=3)
    finally:
        r.close()
        c.close()

    c, r = connect(port, 'held')
    try:
        assert r.status == 200
        proc.stop(gateway)
        assert gateway.returncode == 0
        try:
            assert r.read() != DONE
        except IncompleteRead:
            pass
    finally:
        r.close()
        c.close()


def main():
    with ThreadingHTTPServer(('127.0.0.1', 0), Upstream) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            with TemporaryDirectory(prefix='mg-async-') as root, Processes(root) as proc:
                for async_mode in (False, True):
                    cross_check(proc, server.server_port, async_mode)
        finally:
            Upstream.release.set()
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
