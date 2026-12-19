# Resume evidence

Repository entry points for the resume claims. Each result names the test or
run conditions and separates functional regression from performance evidence.

## C++ / AI: mixed-traffic tail latency and ledger consistency

- **Current 180 s run** (`50fefad`, single-host WSL Release, Mock upstream, 125 offered RPS, 3 JSON : 1 SSE): 22,500 / 22,500 requests succeeded, 5,625 / 5,625 SSE streams completed, SSE time-to-first-content P50 / P95 / P99 **12.008 / 22.611 / 29.769 ms**. Normal MySQL and gateway restarts matched audit, usage and attempt rows by request ID.
- Three interleaved 30 s A/C/S comparisons (A `e6e1c74`, C `50fefad` four-slot, S one-slot) did **not** show lower latency for C; the connection pool is a fault-isolation mechanism, not a normal-latency optimization. [Current run, raw samples and commands](benchmarks/usage-mix-125.md).
- **Historical first pair** (`e6e1c74` → `50fefad`): SSE P99 45.634 → 27.569 ms, worst 4-second-window P99 93.559 → 60.525 ms, each 22,500 requests. This is a historical pair, not the current headline result. [Conditions and samples](benchmarks/mixed-125rps-2026-12-19.md).
- Boundary: single-host Mock; not capacity, real-model latency, complete generation time or a connection-pool-only speedup.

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

## C++: slow usage-intent isolation (`50fefad`)

- Commit: `50fefad` (`fix: isolate usage intent writes and harden gateway shutdown`)
- Test: `tests/integration_tenant_platform.py::intent_isolation`
- Design: at most 4 on-demand MySQL connections per gateway for usage-intent
  writes; the pool lock covers checkout/return only and does not span SQL
  execution.
- Command:

```sh
ctest --test-dir build/local-main-release -R '^integration_tenant_platform$' -V
```

Key output:

```text
{"case": "independent-usage-intent",
 "stream_completed_before_batch_unblocked": true,
 "confirmed_attempts": 2}
1/1 Test #17: integration_tenant_platform ... Passed
```

The test blocks a batch usage-intent insert with a MySQL trigger, then sends an
online SSE request and asserts it completes before the blocked batch insert is
released; both requests end `confirmed`. It covers the intent-write path, not a
whole-database or storage outage. Pool exhaustion still follows the normal
queue timeout path. `intent_pool_exhaustion` holds all four slots, checks
`503 USAGE_INTENT_UNAVAILABLE` before dispatch and no attempt row for that
request, then checks five confirmed attempts after release.

The pre-fix single-connection baseline is `e6e1c74`; in the local fault contrast
the old online SSE returned `503` while the batch intent held the single
connection. The committed regression above asserts the fixed path.

### Intent inserted after the request expired or was cancelled (`0bdeca1`)

- Test: `tests/integration_tenant_platform.py::intent_after_insert`
- The test blocks all four MySQL slots twice and confirms the blocks through
  `processlist`. In the first round four requests exceed their deadline; in the
  second round one JSON and one asynchronous SSE connection receive TCP RST
  while the timer/insert gap is held, and two other requests complete normally.
- Observed/asserted outcome: four `504` timeouts and two cancellations (gateway
  audit `499`, not a client response) were **not dispatched**; their attempts
  are `not_sent` and usage is `NULL`; only the other two requests are
  `confirmed`. The test checks Mock requests, gateway metrics, lease recovery,
  and the three tables joined by request ID.
- Boundary: the eight INSERTs all succeeded; this does not prove SQL can be
  interrupted. It is different from a database-read timeout that leaves a
  `pending` attempt with an unknown upstream result. Details:
  `docs/TESTING.md#意图写入成功后请求已经失效`.

## AI: real-model failover

- Source and recorded acceptance: `docs/REAL_MODEL_ACCEPTANCE.md`
- Test entry: `tests/real_model.py`
- Recorded local result: one real llama.cpp process is stopped and the next
  request switches to the healthy process; after both processes are stopped
  the gateway returns `503 NO_HEALTHY_UPSTREAM`; restarting the second process
  restores `200`.
- Boundary: local CPU-only llama.cpp (Qwen2.5-0.5B) on loopback, not production
  capacity and not part of the default Release CTest suite.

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

- Default WSL Release CTest: **35/35** for `50fefad`. The earlier 32/32 refers to
  the previous default suite, not the new run. Neither count includes optional
  `real_model` tests or Sanitizer runs.
- The real dual-llama.cpp check is a separate local functional acceptance run.
- The TPM experiment and the concurrency-isolation experiment are separate:
  one limits declared Token budgets, the other limits in-flight concurrency.
- The CPU busy-poll comparison is in `docs/BENCHMARK.md` section 4: local 12s,
  two gateway processes, Mock upstream, aggregate CPU time
  `24.33–24.71s → 1.15s`, with 900/900 complete online JSON/SSE responses.
