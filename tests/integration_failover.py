#!/usr/bin/env python3
"""Verify retry/failover on upstream HTTP 429/5xx before any client bytes."""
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
ECHO = ROOT / "scripts" / "echo_upstream.py"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def wait_port(port):
    end = time.monotonic() + 5
    while time.monotonic() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"port {port} not open")


def wait_health(port):
    end = time.monotonic() + 5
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
    raise RuntimeError("gate health not ready")


def start_echo(port, *args):
    p = subprocess.Popen([sys.executable, str(ECHO), "--port", str(port), *args],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_port(port)
    return p


def start_gate(port, upstreams, tmp):
    cfg = {"listen": {"host": "127.0.0.1", "port": port, "io_threads": 1,
                      "work_threads": 2, "health_interval_ms": 500},
           "traffic": {"retry_http_errors": True}, "auth": {"enabled": False}, "upstreams": upstreams}
    path = Path(tmp) / "failover.json"
    path.write_text(json.dumps(cfg), encoding="utf-8")
    p = subprocess.Popen([str(BIN), f"--config={path}", f"--port={port}"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_health(port)
    return p


def stop(*ps):
    for p in ps:
        if p and p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()


def post(port, body):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    c.request("POST", "/v1/chat/completions", body=json.dumps(body),
              headers={"Content-Type": "application/json"})
    r = c.getresponse()
    data = r.read().decode()
    upstream = r.getheader("X-ModelGate-Upstream")
    c.close()
    return r.status, upstream, data


def upstream(name, port):
    return {"name": name, "model": "local-model-a",
            "base_url": f"http://127.0.0.1:{port}/v1",
            "timeout_ms": 3000, "enabled": True}


def main():
    if not BIN.exists():
        raise SystemExit(f"missing binary: {BIN}")
    body = {"model": "local-model-a", "messages": []}
    with tempfile.TemporaryDirectory() as tmp:
        # Case 1: first upstream returns 500, second is healthy.
        bad_port, good_port, gate_port = free_port(), free_port(), free_port()
        bad = good = gate = None
        try:
            bad = start_echo(bad_port, "--status", "500")
            good = start_echo(good_port)
            gate = start_gate(gate_port, [upstream("bad-1", bad_port),
                                          upstream("good-1", good_port)], tmp)
            status, selected, _ = post(gate_port, body)
            assert status == 200 and selected == "good-1", (status, selected)
            print("http_500_failover: PASS ->", selected)

            status, _, text = post(gate_port, {**body, "stream": True})
            assert status == 200 and "chunk-0" in text, (status, text)
            print("http_500_stream_failover: PASS")
        finally:
            stop(gate, bad, good)

        # Additional retryable 5xx statuses.
        for status_code in (502, 503, 504):
            bad_port, good_port, gate_port = free_port(), free_port(), free_port()
            bad = good = gate = None
            try:
                bad = start_echo(bad_port, "--status", str(status_code))
                good = start_echo(good_port)
                gate = start_gate(gate_port, [upstream(f"bad-{status_code}", bad_port),
                                              upstream(f"good-{status_code}", good_port)], tmp)
                status, selected, _ = post(gate_port, body)
                assert status == 200 and selected == f"good-{status_code}", (status, selected)
                print(f"http_{status_code}_failover: PASS ->", selected)
            finally:
                stop(gate, bad, good)

        # Case 2: all upstreams return 429; must return the upstream 429, not fake success.
        a_port, b_port, gate_port = free_port(), free_port(), free_port()
        a = b = gate = None
        try:
            a = start_echo(a_port, "--status", "429")
            b = start_echo(b_port, "--status", "429")
            gate = start_gate(gate_port, [upstream("a-429", a_port),
                                          upstream("b-429", b_port)], tmp)
            status, selected, text = post(gate_port, body)
            assert status == 429, (status, text)
            assert "UPSTREAM_HTTP_429" in text, text
            print("all_429_preserved: PASS ->", status)
        finally:
            stop(gate, a, b)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
