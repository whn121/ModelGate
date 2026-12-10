#!/usr/bin/env python3
"""Integration checks for ModelGate quota behavior (TPM and concurrency)."""
from __future__ import annotations

import http.client
import json
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(__import__("os").environ.get("MODELGATE_BIN", ROOT / "build" / "modelgate"))
ECHO = Path(__file__).resolve().parents[1] / "scripts" / "echo_upstream.py"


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
    raise RuntimeError("health not ready")


def start_echo(port, *args):
    p = subprocess.Popen([sys.executable, str(ECHO), "--port", str(port), *args],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_port(port)
    return p


def start_gate(port, echo_port, tmp, **limits):
    cfg = {
        "listen": {"host": "127.0.0.1", "port": port, "io_threads": 1,
                    "work_threads": 2, "health_interval_ms": 500,
                    "rpm_limit": limits.get("rpm", 0),
                    "tpm_limit": limits.get("tpm", 0),
                    "max_concurrency": limits.get("max", 0)},
        "auth": {"enabled": False}, "upstreams": [{"name": "echo-a", "model": "local-model-a",
                       "base_url": f"http://127.0.0.1:{echo_port}/v1",
                       "timeout_ms": 5000, "enabled": True}],
    }
    path = Path(tmp) / "quota.json"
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
    c.close()
    return r.status, data


def main():
    if not BIN.exists():
        raise SystemExit(f"missing binary: {BIN}")
    with tempfile.TemporaryDirectory() as tmp:
        gate = echo = None
        try:
            echo_port, gate_port = free_port(), free_port()
            echo = start_echo(echo_port)
            gate = start_gate(gate_port, echo_port, tmp, tpm=1)
            status, body = post(gate_port, {"model": "local-model-a",
                                            "modelgate_token_budget": 10, "messages": [{"role": "user", "content": "this is long enough"}]})
            assert status == 429 and "TPM_LIMIT" in body, (status, body)
            c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=2)
            c.request("GET", "/metrics")
            r = c.getresponse()
            metrics = r.read().decode()
            c.close()
            assert "modelgate_requests_limited_total 1" in metrics, metrics
            print("tpm_limit: PASS 429 + metric")
        finally:
            stop(gate, echo)

        gate = echo = None
        try:
            echo_port, gate_port = free_port(), free_port()
            echo = start_echo(echo_port, "--chunks", "10", "--delay-ms", "150")
            gate = start_gate(gate_port, echo_port, tmp, max=1)
            first_started = threading.Event()
            result = {}

            def first():
                c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=10)
                c.request("POST", "/v1/chat/completions",
                          body=json.dumps({"model": "local-model-a", "messages": [], "stream": True}),
                          headers={"Content-Type": "application/json"})
                r = c.getresponse()
                assert r.status == 200
                first_started.set()
                while r.read(64):
                    pass
                c.close()
                result["done"] = True

            t = threading.Thread(target=first)
            t.start()
            assert first_started.wait(3), "first stream did not start"
            status, body = post(gate_port, {"model": "local-model-a", "messages": []})
            assert status == 429 and "CONCURRENCY_LIMIT" in body, (status, body)
            print("concurrency_limit: PASS 429")
            t.join(timeout=10)
            assert result.get("done")
            status, _ = post(gate_port, {"model": "local-model-a", "messages": []})
            assert status == 200, status
            print("concurrency_release: PASS next request 200")
        finally:
            stop(gate, echo)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

