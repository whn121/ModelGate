"""Exercise the normal listener with sequential HTTP, pipelining, and SSE."""
import http.client
import json
from pathlib import Path
import socket
import sys
import tempfile
import time

from support import KEY, Processes, call, chat, config, eventually, port


HEALTH = b'GET /healthz HTTP/1.1\r\nHost: localhost\r\n\r\n'


def receive(sock, status, *, method='GET'):
    response = http.client.HTTPResponse(sock, method=method)
    response.begin()
    data = response.read()
    assert response.status == status, (response.status, status, data)
    return response, data


def request(body, key=KEY):
    body = json.dumps(body).encode()
    return (b'POST /v1/chat/completions HTTP/1.1\r\nHost: localhost\r\n'
            + f'Authorization: Bearer {key}\r\nContent-Type: application/json\r\n'.encode()
            + f'Content-Length: {len(body)}\r\n\r\n'.encode() + body)


def pipeline(sock, statuses):
    # Use one buffered reader across the response boundaries so read-ahead
    # cannot swallow bytes belonging to the next HTTP exchange.
    replies = []
    with sock.makefile('rb') as wire:
        for status in statuses:
            line = wire.readline()
            assert line.startswith(f'HTTP/1.1 {status} '.encode()), line
            headers = http.client.parse_headers(wire)
            replies.append((headers, wire.read(int(headers['Content-Length']))))
        assert wire.read() == b''
    return replies


def verify(processes, upstream, async_mode, fail=False):
    cfg = config(upstream, traffic={'receive_timeout_ms': 500, 'request_timeout_ms': 900},
                 logging={'path': str(processes.directory / f'app-{async_mode}-{fail}.log')})
    cfg['listen'].update(stream_async=async_mode, stream_admission_limit=8)
    cfg['upstreams'][0]['timeout_ms'] = 850
    _, gateway = processes.gate(cfg, f'gateway-{async_mode}-{fail}')

    with socket.create_connection(('127.0.0.1', gateway), timeout=3) as sock:
        sock.sendall(request(chat(stream=True)))
        response, data = receive(sock, 200)
        assert response.chunked and not response.will_close
        assert (b'event: error' in data) if fail else (b'data: [DONE]' in data), data
        # Wait beyond the original receive window, with a second valid exchange
        # spanning the first request's response deadline.
        for _ in range(4):
            time.sleep(.27)
            sock.sendall(HEALTH)
            assert not receive(sock, 200)[0].will_close
        sock.sendall(request(chat(), key='wrong') + request(chat()) +
                     HEALTH.replace(b'\r\n\r\n', b'\r\nConnection: keep-alive, CLOSE\r\nConnection: keep-alive\r\n\r\n'))
        replies = pipeline(sock, [401, 200, 200])
        assert replies[2][0]['Connection'] == 'close'
        assert replies[0][0]['X-Request-Id'] != replies[1][0]['X-Request-Id']

    with socket.create_connection(('127.0.0.1', gateway), timeout=3) as sock:
        sock.sendall(HEALTH + b'GET /healthz HTTP/1.1\r\n\r\n' + HEALTH)
        assert pipeline(sock, [200, 400])[1][0]['Connection'] == 'close'
    with socket.create_connection(('127.0.0.1', gateway), timeout=3) as sock:
        sock.sendall(HEALTH.replace(b'HTTP/1.1', b'HTTP/1.0'))
        assert receive(sock, 200)[0].will_close
        assert sock.recv(1) == b''
    with socket.create_connection(('127.0.0.1', gateway), timeout=3) as sock:
        sock.sendall(HEALTH)
        receive(sock, 200)
        sock.sendall(HEALTH[:12])
        time.sleep(.3)
        sock.sendall(HEALTH[12:20])
        assert sock.recv(1) == b''


with tempfile.TemporaryDirectory() as directory:
    processes = Processes(directory)
    try:
        upstream_path = Path(__file__).resolve().parents[1] / 'scripts/echo_upstream.py'
        for fail in (False, True):
            upstream = port()
            proc = processes.start([sys.executable, upstream_path, '--port', upstream, '--chunks', 2,
                                    '--delay-ms', 10, '--fail-after', 1 if fail else -1],
                                   f'upstream-{fail}')
            try:
                eventually(lambda: call(upstream, '/v1/models', 'GET')[0] == 200)
                for async_mode in (True, False):
                    verify(processes, upstream, async_mode, fail)
            finally:
                processes.stop(proc)
    finally:
        processes.close()
