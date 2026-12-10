#!/usr/bin/env python3
"""One-command local ModelGate demo.

Starts three explicitly-marked test-double upstreams and ModelGate, then shows:
health, model list, non-stream, SSE, and metrics.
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
ECHO = ROOT / "scripts" / "echo_upstream.py"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def wait_port(port, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"port {port} did not open")


def wait_health(port, timeout=5):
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
    raise RuntimeError("ModelGate health not ready")


def post(port, body):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("POST", "/v1/chat/completions", body=json.dumps(body),
              headers={"Content-Type": "application/json"})
    r = c.getresponse()
    data = r.read().decode()
    upstream = r.getheader("X-ModelGate-Upstream")
    c.close()
    return r.status, upstream, data


def main():
    if not BIN.exists():
        raise SystemExit(f"missing binary: {BIN} (build first)")

    with tempfile.TemporaryDirectory() as tmp:
        echo_procs = []
        gate = None
        try:
            ports = [free_port() for _ in range(3)]
            for port in ports:
                p = subprocess.Popen([sys.executable, str(ECHO), "--port", str(port)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                echo_procs.append(p)
                wait_port(port)

            gate_port = free_port()
            cfg = {
                "listen": {"host": "127.0.0.1", "port": gate_port, "io_threads": 2,
                           "work_threads": 4, "health_interval_ms": 500},
                "auth": {"enabled": False}, "upstreams": [
                    {"name": "test-a-1", "model": "local-model-a",
                     "base_url": f"http://127.0.0.1:{ports[0]}/v1",
                     "timeout_ms": 5000, "enabled": True},
                    {"name": "test-a-2", "model": "local-model-a",
                     "base_url": f"http://127.0.0.1:{ports[1]}/v1",
                     "timeout_ms": 5000, "enabled": True},
                    {"name": "test-b-1", "model": "local-model-b",
                     "base_url": f"http://127.0.0.1:{ports[2]}/v1",
                     "timeout_ms": 5000, "enabled": True},
                ],
            }
            cfg_path = Path(tmp) / "demo.json"
            cfg_path.write_text(json.dumps(cfg), encoding="utf-8")
            gate = subprocess.Popen([str(BIN), f"--config={cfg_path}", f"--port={gate_port}"],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            wait_health(gate_port)

            print("ModelGate demo (all upstreams are test doubles, not real models)")
            print("=" * 64)
            c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=3)
            c.request("GET", "/healthz")
            r = c.getresponse()
            print("health:", r.status, r.read().decode())
            c.close()

            for model in ("local-model-a", "local-model-b"):
                status, upstream, data = post(gate_port, {"model": model,
                                                          "messages": [{"role": "user", "content": "hi"}]})
                body = json.loads(data)
                content = body["choices"][0]["message"]["content"]
                print(f"{model}: {status} upstream={upstream} content={content!r}")

            c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=10)
            body = json.dumps({"model": "local-model-a", "stream": True,
                               "messages": [{"role": "user", "content": "hi"}]})
            start = time.monotonic()
            c.request("POST", "/v1/chat/completions", body=body,
                      headers={"Content-Type": "application/json"})
            r = c.getresponse()
            first = None
            chunks = []
            while True:
                block = r.read(256)
                if not block:
                    break
                if first is None:
                    first = time.monotonic() - start
                chunks.append(block.decode(errors="replace"))
            c.close()
            print(f"SSE: status={r.status} type={r.getheader('Content-Type')} "
                  f"encoding={r.getheader('Transfer-Encoding')} first={first:.3f}s chunks={len(chunks)}")
            print("SSE contains [DONE]:", "[DONE]" in "".join(chunks))

            c = http.client.HTTPConnection("127.0.0.1", gate_port, timeout=3)
            c.request("GET", "/metrics")
            r = c.getresponse()
            metrics = r.read().decode()
            c.close()
            print("metrics:")
            for line in metrics.splitlines():
                if line.startswith("modelgate_") and not line.startswith("modelgate_#"):
                    print("  " + line)
            print("=" * 64)
            print("PASS")
            return 0
        finally:
            if gate and gate.poll() is None:
                gate.terminate()
                try:
                    gate.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    gate.kill()
            for p in echo_procs:
                if p.poll() is None:
                    p.terminate()
                    try:
                        p.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        p.kill()


if __name__ == "__main__":
    raise SystemExit(main())
