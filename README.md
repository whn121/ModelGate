# ModelGate

ModelGate 是一个 C++17 模型接入和流量治理网关。业务服务通过 OpenAI-compatible HTTP API 使用逻辑模型，上游地址和凭证由网关管理。

它负责鉴权、模型权限、配额、路由、非流式/SSE 转发、健康检查和审计；不负责 Agent 编排、模型推理、GPU 调度。

## 架构

```text
Client / Agent
      |
      v
ModelGate
  HTTP parser -> RequestContext -> auth -> quota -> router
      |                                   |
      |                                   +-- Redis: shared RPM/TPM/concurrency leases
      +-- libcurl -> model service
      |
      +-- MySQL: identities/config/audit/usage
```

网络层保留原来的 epoll/Reactor、Connection、Buffer、IO/Worker 线程池。业务层分为 HTTP、路由、上游客户端、配额、Redis、MySQL、审计 WAL 和请求生命周期几部分。

## 功能

- OpenAI-compatible `/v1/chat/completions`，支持非流式和 SSE。
- 入站 Agent key 与上游 key 分离；SHA-256 摘要、模型 ACL、轮换、禁用和过期。
- 多模型、多上游轮询；健康检查、摘除、恢复和断路状态。
- 非流式完整响应；SSE 逐块转发，客户端断开时取消上游。
- 启动配置和动态配置快照；配置版本、乐观锁和回滚。
- Redis 共享配额（RPM/TPM/并发租约）、连接池和续租。
- MySQL 身份、配置、审计和 usage 持久化；可选本地审计 WAL。
- Prometheus 文本指标、请求 ID、线程池和队列统计。

## 构建

Ubuntu 24.04 依赖：

```bash
sudo apt-get install -y build-essential cmake libcurl4-openssl-dev \
  nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev \
  redis-server mysql-server
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

如果只跑基础单元测试，Redis 和 MySQL 可以不启动；完整集成测试需要本地 Redis 7 和 MySQL 8。

## 运行

默认示例开启了 Agent 认证：

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
./build/modelgate --config=config/modelgate.example.json
```

示例配置里的 `agents` 为空。第一次使用要通过管理 API 创建 Agent 和 key，然后才能调用 `/v1/chat/completions`。接口和示例见 [docs/API.md](docs/API.md)。

快速查看 Mock 转发、SSE 和指标，可以直接运行：

```bash
python3 scripts/demo_modelgate.py
```

这个脚本使用临时的匿名配置和三个 test double，不代表真实模型。

## 配置

- `config/modelgate.example.json`：默认示例，认证开启，Redis/MySQL 关闭。
- `config/modelgate.demo.json`：本地匿名 Mock 演示。
- `config/modelgate.compose.json`：Compose 全栈配置。

上游指向任意 OpenAI-compatible 服务：

```json
{
  "name": "local-a-1",
  "model": "local-model-a",
  "base_url": "http://127.0.0.1:18081/v1",
  "timeout_ms": 30000,
  "enabled": true
}
```

Redis、MySQL、WAL 和动态配置字段见 [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md)。

## 测试

```bash
ctest --test-dir build --output-on-failure
```

默认包含 HTTP parser、路由、配置、配额、WAL、deadline、MySQL 持久化和 Redis/治理集成测试。测试列表和手动测试命令见 [docs/TESTING.md](docs/TESTING.md)。

## 真实模型

本机 llama.cpp + Qwen2.5-0.5B 做过非流式、SSE、双上游故障切换和客户端断开验收。记录见 [docs/REAL_MODEL_ACCEPTANCE.md](docs/REAL_MODEL_ACCEPTANCE.md)。

这是 0.5B CPU 模型的本机结果，不是生产 QPS 或 TTFT。

## 文档

- [架构与线程模型](docs/ARCHITECTURE.md)
- [HTTP API](docs/API.md)
- [部署和依赖](docs/DEPLOYMENT.md)
- [测试](docs/TESTING.md)
- [真实模型验收](docs/REAL_MODEL_ACCEPTANCE.md)

## 边界

- 只支持 HTTP/1.0、HTTP/1.1 和 `Content-Length` 上传；每连接一个请求，响应 `Connection: close`。
- 不提供内置 TLS，部署时由 Nginx/负载均衡器终止 TLS。
- TPM 是准入预留，不是 tokenizer 计算出的硬上限；没有上游 usage 时不做假账。
- Redis/MySQL 客户端没有内置 TLS、Sentinel/Cluster 自动发现。
- 审计 WAL 默认关闭；开启后 API 不等待 fsync，进程崩溃仍可能丢失未刷盘队列。
- 真实模型验收只覆盖本机 0.5B 模型，生产容量、多机网络和计费边界未验证。
