# Resume evidence

Generated 2026-12-18 for the resume claims. This page is intentionally small and
records only evidence that can be reproduced locally.

## C++: keep-alive / half-close

- Base: `610d3700b9baedacffe53506db73e79efb7b1e47`
- Test assertion commit: `54a501f` (`test: assert half-close forwards only complete chat requests`)
- Test: `tests/integration_keep_alive.py::verify_receive_and_eof`
- Code path: `src/Net/Connection.cpp` (read-side EOF and buffered request draining)

Command:

```sh
ctest --test-dir build/local-main-release -R '^integration_keep_alive$' -V
```

Key output:

```text
write half-close: [200, 200, 200], expected=[200, 200, 200], forwarded_chat_posts=1
EOF with incomplete tail: [200], expected=[200], forwarded_chat_posts=1
explicit close discards pipeline: [200], expected=[200], forwarded_chat_posts=0
1/1 Test #21: integration_keep_alive ... Passed
100% tests passed, 0 tests failed out of 1
```

The added assertion counts requests that reach the Mock upstream. In the
half-closed and incomplete-tail cases exactly one chat request is forwarded;
the explicit-close case forwards zero. This is a local TCP/Mock-upstream test,
not a production network test.

## AI: real-model failover

- Source and recorded acceptance: `docs/REAL_MODEL_ACCEPTANCE.md`
- Test entry: `tests/real_model.py`
- Recorded local result: one real llama.cpp process is stopped and the next
  request switches to the healthy process; after both processes are stopped
  the gateway returns `503 NO_HEALTHY_UPSTREAM`; restarting the second process
  restores `200`.
- Boundary: local CPU-only llama.cpp (Qwen2.5-0.5B) on loopback, not production
  capacity and not part of the default 32 CTest regression.

## AI: cross-replica TPM admission

Command:

```sh
python3 -B tests/integration_batch_tpm.py
```

Key output:

```text
Evidence (batch TPM cap disabled):
{"batch_tpm": 0, "batch_status": 200, "batch_error": null,
 "global_slots_used": 1, "online_status": 429, "online_error": "TPM_LIMIT"}
Evidence (batch TPM cap enabled):
{"batch_tpm": 30, "batch_status": 429, "batch_error": "BATCH_TPM_LIMIT",
 "global_slots_used": 0, "online_status": 200, "online_error": null}
```

Test source: `tests/integration_batch_tpm.py`. The test starts two gateway
processes sharing a private local Redis; the upstream is a Mock. It does not
prove token consumption or production capacity. The request carries a declared
`modelgate_token_budget`; the gateway reserves that budget before dispatch.

## AI: least-load routing

- Code commits: `b4dbbaa` (sampled queue/slot/context-pressure routing) and
  `224f205` (stale-load generation and bounded recovery probes).
- Tests and benchmark entry: `tests/integration_llama_routing.py`,
  `scripts/bench_llama_routing.py`, `docs/LLAMA_ROUTING_BENCHMARK.md`.
- Recorded local 48-token-background workload: two single-slot CPU models,
  54 requests per policy; p95/p99 fell about 10.7%/11.9%, while p50 rose 9.0%.
  This is a local policy trade-off, not a production throughput guarantee.

## Local regression boundary

- `WSL Release 本地回归 32/32` is the local CTest count and does **not** include the
  optional `real_model` tests.
- The real dual-llama.cpp check is a separate local acceptance run, not part of
  the 32 CTest count.
- The TPM experiment and the concurrency-isolation experiment are separate:
  one limits declared Token budgets, the other limits in-flight concurrency.
- The CPU busy-poll comparison is in `docs/BENCHMARK.md` section 4: local 12s,
  two gateway processes, Mock upstream, aggregate CPU time
  `24.33–24.71s → 1.15s`, with 900/900 complete online JSON/SSE responses.
