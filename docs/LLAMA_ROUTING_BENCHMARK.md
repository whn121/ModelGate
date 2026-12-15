# llama.cpp least-load routing and streaming TTFT

## Routing and metric semantics

Enable the policy in the gateway JSON with `"routing": {"policy": "llama_least_load", "sample_interval_ms": 1000, "sample_stale_ms": 5000}`. Without that setting the gateway uses its existing smooth weighted round robin and the existing weighted retry selection. The sampler supports llama.cpp origins with a base URL ending at the origin or `/v1`. Enable server metrics and slots with `--metrics --slots`.

The local llama.cpp server was version 0.6.0-dev, build 11580, commit `4413a1924`. Its `tools/server/server-task.cpp` emits `llamacpp:requests_deferred` and `llamacpp:requests_processing` from the deferred task queue and currently processing slots. The `GET /slots` response assembled in `tools/server/server-context.cpp` exposes per-slot `is_processing`, `n_ctx` and `n_prompt_tokens`. This build's `/metrics` did not expose a KV cache utilization gauge. The gateway estimates *active context pressure* as the sum of `n_prompt_tokens` for processing slots divided by the sum of `n_ctx` across slots. This token-based estimate omits idle, evictable prefixes and does not report physical cache allocation, memory fragmentation, or KV bytes. The metrics and slot observations are separate requests and can describe slightly different instants.

Among healthy, circuit-eligible upstreams for the requested model, the gateway minimizes `(deferred + processing + dispatches since last sample) / slots + active_context_fraction`. The existing weighted priority breaks ties. Missing or expired data for any eligible candidate returns the entire choice to the weighted policy. Failures leave the last complete sample available until its deadline, and unhealthy endpoints cannot be selected. The sampler is independent of request and health workers. It uses one serial sampler, groups configured URL/credential aliases, spaces sample starts by at least 200 ms, and caps each of the two HTTP requests at 200 ms and 128 KiB. The configured interval applies to a sampling cycle and locally to one gateway process. The response body from sampling is never logged. The gateway exposes total least-load and fallback decisions through its authenticated metrics endpoint.

## Reproduction and workload

```sh
cmake -S . -B build-optimization/p1 -DCMAKE_BUILD_TYPE=Release \
    -DCURL_LIBRARY=/usr/lib/x86_64-linux-gnu/libcurl.so \
    -DCURL_INCLUDE_DIR=/usr/include/x86_64-linux-gnu
cmake --build build-optimization/p1 -j 3
ctest --test-dir build-optimization/p1 --output-on-failure -j 2

taskset -c 0 python3 scripts/bench_llama_routing.py \
    --gateway build-optimization/p1/modelgate \
    --llama /home/whn/src/llama.cpp/build/bin/llama-server \
    --model /home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf \
    --background-tokens 48
taskset -c 0 python3 scripts/bench_llama_routing.py \
    --gateway build-optimization/p1/modelgate \
    --llama /home/whn/src/llama.cpp/build/bin/llama-server \
    --model /home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf \
    --background-tokens 100
taskset -c 0 python3 scripts/bench_llama_routing.py \
    --gateway build-optimization/p1/modelgate
```

Environment was Ubuntu 24.04 WSL2 kernel 6.6.114.1 on an Intel Core i7-13650HX. Client ran on logical CPU 0, gateway on CPU 1, and two separately running backends on CPUs 2 and 3. These are logical CPUs with sibling pairs 0–1 and 2–3. Each llama.cpp process used CPU-only inference, one generation and one batch thread, one parallel slot, and a 2,048-token context. Both loaded Qwen2.5-0.5B-Instruct Q4_K_M GGUF (491,400,032 bytes, SHA-256 `74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db`). Both gateway variants used the same Release binary, two upstreams with equal weights, the asynchronous SSE gateway transport, and no Redis/MySQL traffic. Only least-load enabled background sampling, at 500 ms with a 2,000 ms expiry.

Each scenario used three policy pairs, with order reversed in round two. Each backend completed a warm-up stream. The client started five concurrent background streams directly against upstream A for each policy and waited for the deferred queue plus one sample interval and 200 ms. It then started 18 interactive streams per policy and round, scheduled every 75 ms, with a 12-output-token maximum, identical prompts and deterministic decoding settings. Request bodies set `cache_prompt=false`. Background streams used a 48- or 100-output-token maximum in the two real scenarios. The Mock used simulated queue/slot data with one slot, a fixed 80 ms to first content, and simulated remaining durations of 80 ms for interactive and 600 ms for background requests. Each request started on a new HTTP connection in both modes. TTFT runs from starting the client POST through receipt of the first nonempty SSE delta content. Streams with HTTP errors, SSE errors, or no terminal `[DONE]` were counted as failures and excluded from TTFT percentiles. Percentiles use the nearest rank over successful requests. With 18 requests in each run, p95 and p99 often select the same observation.

## Results

All latencies are in milliseconds. The direction of the effect varied by percentile and load. No direct background request failed in any scenario. All 162 least-load decisions used fresh measurements, with zero weighted fallbacks in these runs.

| Workload | Round | Policy | Requests | Failures | p50 | p95 | p99 | Successful A/B |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Real, 48 background tokens | 1 | Weighted round robin | 18 | 0 | 3472.80 | 11027.49 | 11027.49 | 9/9 |
| Real, 48 background tokens | 1 | Least-load | 18 | 0 | 3831.24 | 10497.33 | 10497.33 | 5/13 |
| Real, 48 background tokens | 2 | Least-load | 18 | 0 | 3849.45 | 11020.43 | 11020.43 | 6/12 |
| Real, 48 background tokens | 2 | Weighted round robin | 18 | 0 | 3758.08 | 12345.43 | 12345.43 | 9/9 |
| Real, 48 background tokens | 3 | Weighted round robin | 18 | 0 | 3758.70 | 13206.70 | 13206.70 | 9/9 |
| Real, 48 background tokens | 3 | Least-load | 18 | 0 | 4096.59 | 11638.70 | 11638.70 | 6/12 |
| Real, 48 background tokens | All | Weighted round robin | 54 | 0 | 3758.70 | 12345.43 | 13206.70 | 27/27 |
| Real, 48 background tokens | All | Least-load | 54 | 0 | 4096.59 | 11020.43 | 11638.70 | 17/37 |
| Real, 100 background tokens | 1 | Weighted round robin | 18 | 2 | 2815.63 | 19999.71 | 19999.71 | 7/9 |
| Real, 100 background tokens | 1 | Least-load | 18 | 3 | 3518.41 | 20153.72 | 20153.72 | 3/12 |
| Real, 100 background tokens | 2 | Least-load | 18 | 5 | 3250.12 | 20102.24 | 20102.24 | 1/12 |
| Real, 100 background tokens | 2 | Weighted round robin | 18 | 9 | 2570.36 | 5254.22 | 5254.22 | 0/9 |
| Real, 100 background tokens | 3 | Weighted round robin | 18 | 7 | 2116.77 | 20087.99 | 20087.99 | 2/9 |
| Real, 100 background tokens | 3 | Least-load | 18 | 2 | 3785.28 | 20136.94 | 20136.94 | 4/12 |
| Real, 100 background tokens | All | Weighted round robin | 54 | 18 | 2499.13 | 19999.71 | 20087.99 | 9/27 |
| Real, 100 background tokens | All | Least-load | 54 | 10 | 3518.41 | 20102.24 | 20153.72 | 8/36 |
| Mock | 1 | Weighted round robin | 18 | 0 | 165.96 | 2868.00 | 2868.00 | 9/9 |
| Mock | 1 | Least-load | 18 | 0 | 606.63 | 2406.96 | 2406.96 | 4/14 |
| Mock | 2 | Least-load | 18 | 0 | 607.39 | 2407.07 | 2407.07 | 4/14 |
| Mock | 2 | Weighted round robin | 18 | 0 | 167.41 | 2867.50 | 2867.50 | 9/9 |
| Mock | 3 | Weighted round robin | 18 | 0 | 166.77 | 2867.46 | 2867.46 | 9/9 |
| Mock | 3 | Least-load | 18 | 0 | 607.29 | 2407.39 | 2407.39 | 4/14 |
| Mock | All | Weighted round robin | 54 | 0 | 167.41 | 2867.46 | 2868.00 | 27/27 |
| Mock | All | Least-load | 54 | 0 | 607.39 | 2406.96 | 2407.39 | 12/42 |

With the 48-token background load, least-load reduced pooled p95 by 10.7% and p99 by 11.9%, with zero failures in both policies. Pooled p50 rose by 9.0%. Least-load improved p95 in all three pairs, while p50 rose in each pair. Across those rounds, weighted p95 ranged from 11.027 to 13.207 s and least-load p95 from 10.497 to 11.639 s.

With the 100-token real background load, weighted lost 17 requests to HTTP 504 and one to an SSE error. Least-load lost nine to HTTP 504 and one to an SSE error. Among successful requests all three pooled TTFT percentiles rose under least-load, and the failure counts varied across rounds. Weighted round two lost nine of 18 requests, all of its successful requests used B, and its 5.254 s p95 describes those surviving requests. Such censoring prevents a like-for-like interpretation of latency across policies under overload.

The Mock had zero failures and lower p95/p99 with least-load, together with a higher p50 in all three rounds. Its fixed per-stage sleeps and synthetic slot occupancy isolate policy behavior. The real runs include llama.cpp scheduling and token generation, and the smaller number of logical cores shared physical execution resources. These figures describe this local burst on a single model and two one-slot replicas. The raw JSONL from each run is in the workspace under `build-optimization/llama-real-48.jsonl`, `build-optimization/llama-real.jsonl`, and `build-optimization/llama-mock.jsonl`.
