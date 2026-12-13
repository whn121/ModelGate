#!/usr/bin/env python3
"""Integration checks for ModelGate SSE and failure paths.

This is a test harness, not a unit test. It starts the local echo test double
and the compiled ModelGate binary.
"""
from __future__ import annotations

import http.client
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(os.environ.get("MODELGATE_BIN", ROOT / "build" / "modelgate"))
ECHO = Path(__file__).resolve().parents[1] / "scripts" / "echo_upstream.py"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_port(port, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"port {port} did not open")


def wait_health(port, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
            c.request("GET", "/healthz")
            r = c.getresponse()
            r.read()
            c.close()
            if r.status == 200:
                return
        except OSError:
            pass
        time.sleep(0.05)
    raise RuntimeError("modelgate health did not become ready")


def start_echo(port, *args):
    p = subprocess.Popen(
        [sys.executable, str(ECHO), "--port", str(port), *args],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_port(port)
    return p


def start_gate(port, echo_port, tmp):
    cfg = {
        "listen": {"host": "127.0.0.1", "port": port, "io_threads": 1,
                    "work_threads": 2, "health_interval_ms": 500},
        "auth": {"enabled": False}, "upstreams": [{
            "name": "echo-a", "model": "local-model-a",
            "base_url": f"http://127.0.0.1:{echo_port}/v1",
            "timeout_ms": 5000, "enabled": True,
        }],
    }
    if os.environ.get('MODELGATE_TEST_ASYNC') == '1':
        cfg['listen'].update(stream_async=True, stream_admission_limit=16)
    path = Path(tmp) / "modelgate.json"
    path.write_text(json.dumps(cfg), encoding="utf-8")
    p = subprocess.Popen([str(BIN), f"--config={path}", f"--port={port}"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_health(port)
    return p


def stop(*procs):
    for p in procs:
        if p and p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()


def stream_roundtrip(port, timeout=10):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    body = json.dumps({"model": "local-model-a", "messages": [],
                       "stream": True})
    start = time.monotonic()
    c.request("POST", "/v1/chat/completions", body=body,
              headers={"Content-Type": "application/json"})
    r = c.getresponse()
    first = None
    parts = []
    while True:
        block = r.read(128)
        if not block:
            break
        if first is None:
            first = time.monotonic() - start
        parts.append(block)
    c.close()
    return r.status, r.getheader("Content-Type"), first, b"".join(parts).decode(errors="replace")


def protocol_edges():
    """Validate bytes, settlement and no retry, not just downstream HTTP 200."""
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    import threading
    import support as fixture

    usage = b'{"choices":[],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}}'
    cases = {
        'lf': b'data: ' + usage + b'\n\ndata: [DONE]\n\n',
        'crlf': b'data: ' + usage + b'\r\n\r\ndata: [DONE]\r\n\r\n',
        'multiline': b': comment\nevent: message\ndata: {"choices":[],\ndata: "usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}}\n\ndata: [DONE]\n\n',
        'eof': b'data: ' + usage + b'\n\ndata: [DONE]',
        'empty': b'\n\n: keepalive\n\ndata: ' + usage + b'\n\ndata: [DONE]\n\n',
        'line_limit': b':' + b'x' * 65535 + b'\n\n' + b'data: ' + usage + b'\n\ndata: [DONE]\n\n',
        'oversize': b'data: ' + b'x' * 65537 + b'\n\n',
        'event_oversize': (b'data: ' + b'x' * 40000 + b'\n') * 2 + b'\n',
        'false_done': b'data: [DONE]\ndata: extra\n\n',
        'truncated': b'data: {"choices":[]}\n\n',
        'bad_type': b'data: [DONE]\n\n',
        'duplicate_type': b'data: [DONE]\n\n',
    }

    class Upstream(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'
        attempts = 0

        def log_message(self, *_):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header('Content-Length', '2')
            self.end_headers()
            self.wfile.write(b'{}')

        def do_POST(self):
            req = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            case = req['test_case']
            Upstream.attempts += 1
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream-invalid' if case == 'bad_type' else 'text/event-stream; charset=utf-8')
            if case == 'duplicate_type':
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Content-Length', str(len(cases[case])))
            self.send_header('Connection', 'close')
            self.end_headers()
            self.close_connection = True
            try:
                payload = cases[case]
                # Byte fragments cut inside field names, CRLF and JSON. TCP may coalesce;
                # the delayed split ensures at least the first JSON prefix is incomplete.
                for part in (payload[:17], payload[17:31], payload[31:]):
                    self.wfile.write(part)
                    self.wfile.flush()
                    time.sleep(.003)
            except (BrokenPipeError, ConnectionResetError):
                pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Upstream)
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    failures = []
    try:
        with tempfile.TemporaryDirectory(prefix='mg-sse-edges-') as tmp, fixture.Processes(tmp) as proc:
            cfg = fixture.config(server.server_port, traffic={'retry_http_errors': True, 'circuit_failures': 100})
            cfg['upstreams'].append({**cfg['upstreams'][0], 'name': 'up-b'})
            gate, port = proc.gate(cfg)
            def metric(name):
                text = fixture.call(port, '/metrics', 'GET', key=fixture.ADMIN)[2].decode()
                return float(next(line.split()[1] for line in text.splitlines() if line.startswith(name + ' ')))
            for case, payload in cases.items():
                try:
                    attempts = Upstream.attempts
                    used = metric('modelgate_usage_tokens_total')
                    status, _, data = fixture.call(port, body=fixture.chat(stream=True, test_case=case))
                    fixture.eventually(lambda: json.loads(fixture.call(port, '/admin/status', 'GET', key=fixture.ADMIN)[2])['traffic']['active_leases'] == 0)
                    assert Upstream.attempts == attempts + 1, 'SSE request retried after commitment'
                    if case in ('bad_type', 'duplicate_type'):
                        assert status == 502 and b'UPSTREAM_PROTOCOL_ERROR' in data, (status, data)
                    elif case in ('oversize', 'event_oversize', 'false_done', 'truncated'):
                        assert status == 200 and b'event: error' in data, (status, data[-200:])
                        assert metric('modelgate_usage_tokens_total') == used
                    else:
                        assert status == 200 and data == payload, (status, data)
                        fixture.eventually(lambda: metric('modelgate_usage_tokens_total') == used + 7)
                    print('sse_protocol_' + case + ': PASS bytes/usage/single-attempt/lease-release')
                except AssertionError as exc:
                    failures.append(case)
                    print('sse_protocol_' + case + ': FAIL ' + str(exc))
            assert not failures, failures
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


def main():
    if not BIN.exists():
        raise SystemExit(f"missing binary: {BIN}")
    with tempfile.TemporaryDirectory() as tmp:
        gate = echo = None
        try:
            echo_port = free_port()
            gate_port = free_port()
            echo = start_echo(echo_port, "--chunks", "3", "--delay-ms", "100")
            gate = start_gate(gate_port, echo_port, tmp)
            status, ctype, first, body = stream_roundtrip(gate_port)
            assert status == 200, status
            assert ctype.startswith("text/event-stream"), ctype
            assert first is not None and first < 2.0, first
            assert "chunk-0" in body and "[DONE]" in body, body
            print(f"normal_stream: PASS first_chunk={first:.3f}s")

            # client disconnect must not crash the gateway
            raw = socket.create_connection(("127.0.0.1", gate_port), timeout=3)
            payload = b'{"model":"local-model-a","messages":[],"stream":true}'
            request = (b"POST /v1/chat/completions HTTP/1.1\r\n"
                       b"Host: x\r\nContent-Type: application/json\r\n"
                       b"Content-Length: " + str(len(payload)).encode() + b"\r\n\r\n" + payload)
            raw.sendall(request)
            raw.recv(256)
            raw.close()
            time.sleep(0.3)
            c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=2)
            c.request("GET", "/healthz")
            r = c.getresponse()
            assert r.status == 200, r.status
            r.read()
            c.close()
            print("client_disconnect: PASS gateway healthy")
        finally:
            stop(gate, echo)

        # non-2xx stream request must return a normal error, not SSE
        try:
            echo_port = free_port()
            gate_port = free_port()
            echo = start_echo(echo_port, "--status", "500")
            gate = start_gate(gate_port, echo_port, tmp)
            c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=3)
            c.request("POST", "/v1/chat/completions",
                      body=json.dumps({"model": "local-model-a", "messages": [], "stream": True}),
                      headers={"Content-Type": "application/json"})
            r = c.getresponse()
            body = r.read().decode()
            c.close()
            assert r.status == 500, (r.status, body)
            assert "UPSTREAM_HTTP_500" in body, body
            print("non_2xx_stream: PASS", r.status)
        finally:
            stop(gate, echo)

        # upstream closes after one chunk: client must not receive fake success
        try:
            echo_port = free_port()
            gate_port = free_port()
            echo = start_echo(echo_port, "--chunks", "5", "--delay-ms", "100",
                              "--fail-after", "1")
            gate = start_gate(gate_port, echo_port, tmp)
            status, ctype, first, body = stream_roundtrip(gate_port)
            assert status == 200, status
            assert ctype.startswith("text/event-stream"), ctype
            assert "chunk-0" in body, body
            assert "event: error" in body, body
            assert "[DONE]" not in body, body
            print("midstream_failure: PASS partial+error, no fake DONE")
        finally:
            stop(gate, echo)

        # longer stream: ensure no truncation after many chunks
        try:
            echo_port = free_port()
            gate_port = free_port()
            echo = start_echo(echo_port, "--chunks", "20", "--delay-ms", "10")
            gate = start_gate(gate_port, echo_port, tmp)
            status, ctype, first, body = stream_roundtrip(gate_port)
            assert status == 200, status
            assert "chunk-19" in body, body
            assert "[DONE]" in body, body
            print(f"long_stream: PASS first_chunk={first:.3f}s chunks=20")
        finally:
            stop(gate, echo)

    protocol_edges()
    return 0


if __name__ == "__main__":
    if "--protocol-only" in sys.argv:
        protocol_edges()
    else:
        raise SystemExit(main())

