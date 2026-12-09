# Real Model Acceptance

Date: 2026-12-09  
Environment: WSL2 Ubuntu 24.04, loopback only

## Runtime

```text
llama-server: /home/whn/src/llama.cpp/build/bin/llama-server
version: 0.6.0-dev (build 11580, commit 4413a1924)
model: /home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf
alias: qwen2.5-0.5b-instruct
upstreams: 127.0.0.1:19081 and 127.0.0.1:19082
gateway: 127.0.0.1:19090
```

## Results

### Non-stream

```text
health 200, healthy=2
POST /v1/chat/completions 200
X-ModelGate-Upstream: qwen-real-1
content: "你好"
latency: about 0.235s
```

A longer prompt also returned a real completion:

```text
content: "我是来自阿里云的超大规模语言模型，我叫通义千问。"
```

### SSE

```text
200 text/event-stream; charset=utf-8
Transfer-Encoding: chunked
first chunk: about 0.006s
delta.content chunks observed
data: [DONE] observed
```

### Real upstream failure

```text
kill 19081 -> health healthy=1, request 200 via qwen-real-2
kill 19082 too -> health healthy=0, request 503 NO_HEALTHY_UPSTREAM
restart 19082 -> health healthy=1, request 200 via qwen-real-2
```

### Client disconnect

```text
stream 200 text/event-stream
first 256 bytes received, then client closed
health after disconnect: 200, active=0
```

## Boundary

- This is a 0.5B CPU model on loopback, not production capacity.
- Real HTTP 429/500/502/503/504 injection was not performed; those paths are covered by the test double in `integration_failover`.
- No API key/TLS/auth was involved.
- Do not cite this run as production QPS, TTFT, or model quality evidence.
