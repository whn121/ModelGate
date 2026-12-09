# ModelGate

**基于 C++17 的多模型服务接入与推理流量治理网关。**

ModelGate 面向需要统一接入多个 OpenAI 兼容模型服务的业务系统，提供统一 HTTP API、模型路由、流式响应、健康检查、故障切换、限流和指标。

它不是 Agent 平台，也不是推理引擎；它位于业务与模型服务之间，负责“把请求可靠、可治理地送到正确的上游”。

## 它解决什么问题

- 业务系统不想分别适配多个模型服务地址；
- 模型实例会下线、超时或变慢；
- 需要按模型路由、健康过滤和基础故障切换；
- 需要 SSE 流式返回，而不是等完整响应；
- 需要 RPM/TPM/并发限制和基础可观测性。

## 架构

```text
Client
  → HTTP API（Reactor/epoll + IO/Worker 线程池）
  → RequestRouter / UpstreamRegistry
  → HealthChecker + 故障摘除
  → libcurl OpenAI-compatible upstream
  → 非流式响应 / SSE chunked 响应
  → Metrics / Quota
```

## 能力

### 已实现并测试

- `GET /healthz`
- `GET /v1/models`
- `POST /v1/chat/completions` 非流式
- `POST /v1/chat/completions` + `stream=true` SSE
- 多模型路由
- 同模型多实例轮询
- bind-host 支持 IPv4 和主机名解析，解析失败拒绝启动，不回退 0.0.0.0
- 命令行覆盖后重新执行最终配置校验
- 上游健康检查
- 不健康实例摘除与恢复
- 上游连接错误/超时映射
- 上游 429/500/502/503/504 在未向客户端发送字节前尝试同模型其他实例
- SSE 中途失败语义：已发送部分内容后不伪装成功、不切换上游
- 全局 RPM / TPM / 并发上限
- `/metrics` Prometheus 文本指标

### 明确没有做

- Agent 规划/工具执行/审批；
- 模型训练、GPU 调度、vLLM 内核；
- 分布式限流/多实例共享配额；
- 生产级认证体系。

## 快速开始

依赖：

```bash
sudo apt install -y build-essential cmake libcurl4-openssl-dev nlohmann-json3-dev
```

构建：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

启动本地测试上游（明确是 test double，不是真实模型）：

```bash
python3 scripts/echo_upstream.py --port=18081
python3 scripts/echo_upstream.py --port=18082
python3 scripts/echo_upstream.py --port=18083
```

启动 ModelGate：

```bash
./build/modelgate --config=config/modelgate.example.json --port=18090
```

非流式：

```bash
curl -s http://127.0.0.1:18090/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","messages":[{"role":"user","content":"hi"}]}'
```

流式：

```bash
curl -N http://127.0.0.1:18090/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","stream":true,"messages":[{"role":"user","content":"hi"}]}'
```

## 真实模型验收

2026-12-09 已用本地 llama.cpp + `qwen2.5-0.5b-instruct-q4_k_m.gguf` 完成真实非流式、SSE、单上游进程故障/恢复和客户端断开测试。详细记录见 [docs/REAL_MODEL_ACCEPTANCE.md](docs/REAL_MODEL_ACCEPTANCE.md)。

这是 0.5B CPU 模型的本机验收，不是生产 QPS 或 TTFT 数据。

## 一条命令演示

```bash
python3 scripts/demo_modelgate.py
```

脚本会启动三个明确标记为 test double 的本地上游，再启动 ModelGate，展示：

- `/healthz`；
- 两个模型的非流式请求；
- 一次 SSE 分块请求；
- `/metrics`。

它不需要真实模型，适合本地验收和面试演示。

## 配置

见 [`config/modelgate.example.json`](config/modelgate.example.json)。

关键字段：

```json
{
  "listen": {
    "host": "127.0.0.1",
    "port": 8080,
    "io_threads": 2,
    "work_threads": 4,
    "health_interval_ms": 1000,
    "rpm_limit": 120,
    "tpm_limit": 200000,
    "max_concurrency": 8
  },
  "upstreams": [
    {
      "name": "local-a-1",
      "model": "local-model-a",
      "base_url": "http://127.0.0.1:18081/v1",
      "timeout_ms": 5000,
      "enabled": true
    }
  ]
}
```

`rpm_limit` / `tpm_limit` / `max_concurrency` 为 0 表示关闭。TPM 使用请求体字符数 / 4 估算，不是 tokenizer。

## 测试

```bash
ctest --test-dir build --output-on-failure
```

当前测试：

- `http_parser`：HTTP 请求行/头/体/半包/非法请求；
- `router`：模型列表、未知模型、错误路径；
- `integration_stream`：正常 SSE、客户端断开、非 2xx、上游中途失败、长流；
- `integration_quota`：TPM 429、并发 429、流结束释放配额；
- `config`：重复上游名、非法 URL、线程数、负配额、健康间隔；
- `integration_failover`：非流式/流式 5xx 切换、502/503/504、全部 429 保留上游错误；
- `integration_bind`：localhost 绑定和非法 host 启动失败；
- `integration_cli`：CLI 覆盖后的非法端口/线程数被拒绝。

集成测试会启动本地 `scripts/echo_upstream.py`，它是 test double，不是真实模型。

## 性能基准

```bash
python3 scripts/bench_modelgate.py --port=18090 --model=local-model-a \
  --tasks=100 --concurrency=8
```

本地 test double、100 请求 / 8 并发实测：

```text
success=100, failed=0
QPS=2368.94
P50=2.8ms, P95=4.3ms, P99=6.9ms
```

这是网关路径基准，不是真实模型吞吐，不能当作生产 QPS 或模型 TTFT。

结果记录：[docs/PERFORMANCE.md](docs/PERFORMANCE.md)

## 边界

- 真实模型已用本机 llama.cpp + Qwen2.5-0.5B 验证，生产级真实服务仍未验收；
- 没有认证、租户、持久化配额；
- 没有 namespace/cgroup 沙箱；
- 没有生产部署/压测数据；
- 健康检查依赖上游 `GET /v1/models`；
- SSE 使用 `Connection: close` + chunked，不是 HTTP/2 多路复用；
- HTTP 请求解析只支持 `Content-Length`，不支持 chunked 请求体；
- HTTP/1.1 要求 Host，拒绝重复 Content-Length/Host 和非法头字段名；
- 监听地址只做 IPv4/主机名解析，不包含 TLS/认证层；
- 健康检查固定为 `GET /v1/models`，未做可配置探测路径；
- 5xx/429 只做请求内切换，不是熔断半开状态机；
- 真实模型验收使用 0.5B CPU 模型，未做生产容量、真实 429/5xx 注入和长稳测试。
