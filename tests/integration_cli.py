#!/usr/bin/env python3
"""Verify CLI overrides are re-validated after LoadConfig."""
from __future__ import annotations

import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(os.environ.get("MODELGATE_BIN", ROOT / "build" / "modelgate"))


def run(*args):
    return subprocess.run([str(BIN), *args], cwd=ROOT, capture_output=True,
                          text=True, timeout=10)


def main():
    if not BIN.exists():
        raise SystemExit(f"missing binary: {BIN}")
    bad_port = run("--port=70000")
    assert bad_port.returncode != 0, bad_port.returncode
    assert "INVALID_LISTEN_PORT" in bad_port.stderr, bad_port.stderr

    bad_io = run("--io=0")
    assert bad_io.returncode != 0, bad_io.returncode
    assert "INVALID_THREAD_COUNT" in bad_io.stderr, bad_io.stderr

    print("cli_validation: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
