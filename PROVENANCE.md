# Provenance

## 复用、新增与个人贡献

按项目原有来源记录，ModelGate 的网络底座来自此前的 EchoNet：Reactor/epoll、连接管理、缓冲区、线程池、Server 生命周期和信号收口。初始提交 `5c2414e` 已包含 [`src/Reactor`](src/Reactor)、[`src/Net`](src/Net) 和 [`src/ThreadPool`](src/ThreadPool)。ModelGate 的历史可核对这些文件在网关中的变更，不能证明底座最初的个人分工，也不把已有底座算作本项目新写。

以下是 ModelGate 网关层相对于底座的功能增量，不是个人独立完成清单：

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

- EchoNet 与 libcurl、hiredis、MySQL 等第三方依赖不是同一类复用；如要说明底座个人贡献，应以原项目记录为准；
- ModelGate 不是 Agent 平台，也不是推理引擎；
- 真实模型验收使用本机 llama.cpp + Qwen2.5-0.5B，详见 `docs/REAL_MODEL_ACCEPTANCE.md`。

后续网关实现分别见 `a605924`（鉴权、共享配额和持久化管理）、`3a06bff`（Redis 连接预算和 WAL 恢复）、`b021b14`（流量隔离、异步流与账本验证）。提交和用例说明仓库有哪些实现，不单凭 Git 作者字段认定谁提出、写出或亲自验证了它们。

Redis 收口补丁 `3369863` 的故障隔离实现与测试执行由 AI 编码助手完成，依据维护者提出的排查目标和约束。测试结果是代码证据，不等于维护者本人完成了根因定位或实现。本次逐模型轮询修复和验收也有 AI 编码助手参与。用作个人经历时，只陈述能核对且亲自做过的设计、编码、复核或复现实验；没有记录的部分不补造分工。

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

## 2026-12-14 路由、配额与控制台复验

WSL 起点 `72def1f`，保留开始前已有的 SSE 故障回归及容量脚本改动。离线 TPM、权重路由/模型名映射、控制台及相应验证由 Codex 辅助实施，不认定为维护者独立手写。性能、故障及真实模型仅按实测边界记录，见 [本轮复验](docs/RELEASE_VALIDATION.md)。
