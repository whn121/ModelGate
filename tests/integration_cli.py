#!/usr/bin/env python3
"""Check that numeric CLI overrides are parsed fully and then range-validated."""
from __future__ import annotations

import json
import os
import subprocess
import tempfile
from pathlib import Path

from support import ADMIN, BIN, Processes, call, config, eventually, port


def rejected(command, env, arg, error):
    try:
        result = subprocess.run([*command, arg], env=env, capture_output=True, text=True, timeout=3)
    except subprocess.TimeoutExpired as exc:
        raise AssertionError(f"{arg!r}: gateway kept running; expected startup rejection") from exc
    assert result.returncode == 1, (arg, result.returncode, result.stderr)
    assert error in result.stderr, (arg, error, result.stderr)
    print(f"Evidence: {arg!r} -> {error} (exit {result.returncode})", flush=True)


def main():
    with tempfile.TemporaryDirectory(prefix="mg-cli-") as tmp, Processes(tmp) as proc:
        root = Path(tmp)
        cfg = config(port(), logging={"path": str(root / "gateway.log")})
        path = root / "gateway.json"
        path.write_text(json.dumps(cfg))
        env = dict(os.environ, MODELGATE_ADMIN_KEY=ADMIN)
        command = [str(BIN.resolve()), f"--config={path}"]

        for arg in ("--io=2threads", "--work=4.5", "--port=18080x", "--io=", "--io=99999999999999999999"):
            rejected(command, env, arg, f"INVALID_CLI_INTEGER ({arg.split('=', 1)[0]})")
        rejected(command, env, "--port=70000", "INVALID_LISTEN_PORT")
        rejected(command, env, "--io=0", "INVALID_THREAD_COUNT")

        listen = port()
        gateway = proc.start([*command, f"--port={listen}", "--io=2", "--work=4"], "valid", env)
        eventually(lambda: gateway.poll() is None and call(listen, "/healthz", "GET", timeout=1)[0] == 200)
        print("Evidence: valid --port, --io and --work overrides -> /healthz HTTP 200", flush=True)


if __name__ == "__main__":
    main()
