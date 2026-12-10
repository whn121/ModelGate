#!/usr/bin/env python3
"""Verify bind-host is resolved or fails closed instead of widening to 0.0.0.0."""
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


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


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


def write_config(tmp, host, port, upstream_port):
    cfg = {
        "listen": {"host": host, "port": port, "io_threads": 1,
                   "work_threads": 2, "health_interval_ms": 500},
        "auth": {"enabled": False}, "upstreams": [{"name": "u", "model": "m",
                       "base_url": f"http://127.0.0.1:{upstream_port}/v1",
                       "timeout_ms": 1000}],
    }
    path = Path(tmp) / f"bind_{host.replace('.', '_')}.json"
    path.write_text(json.dumps(cfg), encoding="utf-8")
    return path


def main():
    if not BIN.exists():
        raise SystemExit(f"missing binary: {BIN}")
    with tempfile.TemporaryDirectory() as tmp:
        # localhost must resolve and listen on loopback, not silently fail.
        port = free_port()
        cfg = write_config(tmp, "localhost", port, free_port())
        p = subprocess.Popen([str(BIN), f"--config={cfg}"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            wait_health(port)
            print("bind_localhost: PASS loopback health")
        finally:
            p.terminate()
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()

        # An unresolvable host must make startup fail, not bind 0.0.0.0.
        port = free_port()
        cfg = write_config(tmp, "no-such-host.invalid", port, free_port())
        p = subprocess.Popen([str(BIN), f"--config={cfg}"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            code = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            raise AssertionError("invalid bind host did not fail startup")
        assert code != 0, code
        err = p.stderr.read()
        assert "拒绝启动" not in err
        print("bind_invalid: PASS fail-closed, exit", code)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
