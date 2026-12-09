#!/usr/bin/env python3
"""Concurrent non-stream benchmark for ModelGate.

This measures gateway + local test upstream behavior; it is not a real-model
benchmark. Start ModelGate and an upstream first.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import http.client
import json
import statistics
import time


def one(port, model, index):
    start = time.monotonic()
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    body = json.dumps({"model": model, "messages": [{"role": "user", "content": "ping"}]})
    c.request("POST", "/v1/chat/completions", body=body, headers={"Content-Type": "application/json"})
    r = c.getresponse()
    data = r.read()
    c.close()
    return {
        "ok": 200 <= r.status < 300,
        "status": r.status,
        "e2e": time.monotonic() - start,
        "bytes": len(data),
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--port", type=int, default=18090)
    p.add_argument("--model", default="local-model-a")
    p.add_argument("--tasks", type=int, default=100)
    p.add_argument("--concurrency", type=int, default=8)
    args = p.parse_args()

    start = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.concurrency) as ex:
        rows = list(ex.map(lambda i: one(args.port, args.model, i), range(args.tasks)))
    elapsed = time.monotonic() - start
    lat = sorted(r["e2e"] * 1000 for r in rows)
    def pct(p):
        return lat[min(len(lat) - 1, int(len(lat) * p))]
    result = {
        "tasks": args.tasks,
        "concurrency": args.concurrency,
        "wall_sec": round(elapsed, 3),
        "qps": round(args.tasks / elapsed, 2),
        "success": sum(1 for r in rows if r["ok"]),
        "failed": sum(1 for r in rows if not r["ok"]),
        "p50_ms": round(pct(0.50), 1),
        "p95_ms": round(pct(0.95), 1),
        "p99_ms": round(pct(0.99), 1),
        "mean_ms": round(statistics.mean(lat), 1),
        "upstream": "local test double, not a real model",
    }
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0 if result["failed"] == 0 else 2


if __name__ == "__main__":
    raise SystemExit(main())
