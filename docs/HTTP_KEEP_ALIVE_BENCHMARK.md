# HTTP/1.1 connection reuse benchmark

The baseline is commit `639341a` from source branch `main`. The source checkout also held staged documentation and packaging changes. Both releases were built in Ubuntu 24.04 WSL2 with GCC 13.3 and the distribution's shared libcurl 8.5.0. The baseline passed 30 of 30 CTest tests.

```sh
tmp=$(mktemp -d)
git archive 639341a | tar -x -C "$tmp"
for version in baseline p0; do
    source=.
    [ "$version" != baseline ] || source="$tmp"
    cmake -S "$source" -B "build-optimization/$version" -DCMAKE_BUILD_TYPE=Release \
        -DCURL_LIBRARY=/usr/lib/x86_64-linux-gnu/libcurl.so \
        -DCURL_INCLUDE_DIR=/usr/include/x86_64-linux-gnu
    cmake --build "build-optimization/$version" -j 3
done
python3 scripts/bench_http_keep_alive.py \
    --old build-optimization/baseline/modelgate --new build-optimization/p0/modelgate
```

## Conditions

WSL2 kernel `6.6.114.1-microsoft-standard-WSL2`, Intel Core i7-13650HX, four visible logical CPUs, and Debian wrk `4.1.0-4build2`. `taskset` pinned wrk to CPU 0, gateways to CPUs 1–2, and the single asyncio Mock process to CPU 3. WSL exposed sibling pairs 0–1 and 2–3. CPU isolation here is logical, with shared physical execution resources. The three paths ran one at a time in rotating order. Each sample followed two 2-second warm-ups, then ran for 6 configured seconds at one wrk thread, 32 concurrent connections, and a 2-second wrk timeout. Actual timed intervals reported by wrk were 6.00–6.10 seconds.

Every path sent the same fixed OpenAI-compatible POST and used the same Mock. wrk attempted HTTP/1.1 persistence without pipelining. The baseline closed after one response. The new gateway and direct Mock supported client reuse. The gateway-to-Mock transport, authentication, local admission and logging settings were identical for old and new. Redis, MySQL and WAL were disabled. The Mock returned fixed JSON with no inference delay. The benchmark script also accepts `--close` to request explicit client closes.

## Results

Latency values are in milliseconds. Errors are the sum of wrk status errors (HTTP status 400 or higher) and reported socket connect, read, write and timeout counts. Each run reported zero in all of these categories.

| Round | Path | Requests | Errors | Requests/s | p50 | p90 | p95 | p99 | p99.9 |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | Old gateway | 58,609 | 0 | 9,761.90 | 3.126 | 3.915 | 4.340 | 5.899 | 10.601 |
| 1 | New gateway | 45,529 | 0 | 7,585.98 | 3.917 | 6.053 | 6.996 | 9.940 | 21.804 |
| 1 | Direct Mock | 255,777 | 0 | 41,929.74 | 0.782 | 0.847 | 0.882 | 1.087 | 1.479 |
| 2 | New gateway | 67,481 | 0 | 11,063.02 | 2.799 | 3.369 | 3.606 | 4.829 | 15.916 |
| 2 | Direct Mock | 259,936 | 0 | 42,615.96 | 0.772 | 0.859 | 0.914 | 1.085 | 1.481 |
| 2 | Old gateway | 61,856 | 0 | 10,140.77 | 3.042 | 3.582 | 3.826 | 5.249 | 16.736 |
| 3 | Direct Mock | 251,301 | 0 | 41,198.07 | 0.791 | 0.851 | 0.888 | 1.015 | 1.270 |
| 3 | Old gateway | 62,098 | 0 | 10,180.39 | 3.038 | 3.559 | 3.783 | 4.989 | 16.651 |
| 3 | New gateway | 64,674 | 0 | 10,602.47 | 2.931 | 3.482 | 3.728 | 5.099 | 18.778 |

The median of three QPS readings was 10,140.77 old, 10,602.47 new, and 41,929.74 direct. Total completed requests were 182,563 old, 177,684 new, and 767,014 direct. New was slower in round 1 and faster in rounds 2 and 3. Its median-run p99.9 increased from 16.651 to 18.778 ms.

For each round and percentile, subtract the direct Mock percentile from the corresponding gateway percentile, then take the median of the three differences.

| Gateway minus direct Mock | p50 | p90 | p95 | p99 | p99.9 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Old gateway | +2.270 | +2.723 | +2.912 | +4.164 | +15.255 |
| New gateway | +2.140 | +2.631 | +2.840 | +4.084 | +17.508 |

These differences describe end-to-end latency under fixed client concurrency. The paths completed different request rates, and a difference between percentile estimates does not measure per-request gateway processing time. WSL scheduling, SMT sharing, short sample duration, and local Mock behavior limit inference about production throughput and tail latency.
