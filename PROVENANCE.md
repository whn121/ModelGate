# Provenance

ModelGate 的网络底座复用了作者此前自研的 EchoNet：Reactor/epoll、连接管理、缓冲区、线程池、Server 生命周期和信号收口。

ModelGate 新增/重写：

- HTTP/1.1 请求解析；
- OpenAI 兼容非流式上游调用；
- 模型到上游的路由；
- 上游健康检查与故障摘除；
- SSE chunked 流式转发；
- 全局 RPM/TPM/并发配额；
- Prometheus 文本指标；
- 面向模型网关的配置和测试。

旧 Agent 项目的工具治理、审批、任务 lease/reaper、审计链、MySQL 任务状态机等业务代码已经移除，不参与 ModelGate 的运行时。

边界：

- EchoNet 是作者自己的代码，不是第三方依赖；
- ModelGate 不是 Agent 平台，也不是推理引擎；
- 真实模型验收使用本机 llama.cpp + Qwen2.5-0.5B，详见 `docs/REAL_MODEL_ACCEPTANCE.md`。

## 2026-12-10 governed gateway delivery

This delivery starts from clean `63137ae` on main. Existing Reactor, Connection,
EventLoop and HTTP foundations are retained. Redis/MySQL and two-process tests
use dedicated ephemeral local services. Real inference acceptance uses the
existing local llama.cpp and Qwen2.5-0.5B GGUF, separately from mock load tests.
The historical report is available with `git show 8977cb1:docs/TEST_REPORT.md`. The
archive's DELIVERY_MANIFEST.json records the exact final Git commit and changes.

## 2026-12-10 second engineering round

Starts from clean 26c7aff. Implementation 3a06bff retains the original Reactor,
HTTP parser, request lifecycle and upstream/SSE mechanisms. Migration 092e2c5
only increases config timestamp precision. New verification uses real local
Redis/MySQL, two gateway processes and a separately marked real llama.cpp test;
load generation is explicitly mock inference. The historical report is available with `git show 8977cb1:docs/round2/README.md`.
Current usage and boundaries are documented in [DEPLOYMENT](docs/DEPLOYMENT.md)
and [TESTING](docs/TESTING.md). Final
archive manifest records all commits and per-file SHA-256 checksums.
