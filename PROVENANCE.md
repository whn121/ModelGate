# Provenance

## 网络层演进

EchoNet 和 ModelGate 各有独立的 Git 根提交。下表按提交日期列出网络层的演进，日期不代表 GitHub 建仓时间。

| 日期 | 仓库与提交 | 变更 |
| --- | --- | --- |
| 2026-06-03 | [EchoNet `7365a3e`](https://github.com/whn121/EchoNet/commit/7365a3efcd2bc7057c7d7274f46662c6c30adc57) | Socket 回显服务。 |
| 2026-06-14 | [EchoNet `dad74ac`](https://github.com/whn121/EchoNet/commit/dad74acb39329ab3cb859c4b9c504c8af0b735f8) | 引入 EventLoop 和 Channel，由 Reactor 分发连接事件。 |
| 2026-06-23 | [EchoNet `d05ab55`](https://github.com/whn121/EchoNet/commit/d05ab55a68cc0e5027693007630200fa6017e56e) | 演进为多 Reactor，分离 I/O 线程池与工作线程池。 |
| 2026-10-12 | [EchoNet `7f1d4e8`](https://github.com/whn121/EchoNet/commit/7f1d4e83b29bffa9d89a6966aff9e4b8b1883358) | 调整连接生命周期和事件处理。 |
| 2026-12-09 | [ModelGate `5c2414e`](https://github.com/whn121/ModelGate/commit/5c2414e9dd18581a00be9212736be9e11bd6c10a) | 多模型网关初版已包含网络层。 |
| 2026-12-15 | [ModelGate `ecb8989`](https://github.com/whn121/ModelGate/commit/ecb89897d0d713bd0a3425349fd8423968089f49) | 区分写端半关闭与完整挂断，在关闭前处理已收齐的 HTTP 请求。 |

以 `Channel` 为例，EchoNet `7f1d4e8` 与 ModelGate `5c2414e` 中的头文件和实现文件分别逐字节相同。两个仓库在同级目录时，从 ModelGate 根目录运行以下命令可比较两组 Git 对象，结果不受工作区修改影响：

```sh
git -C ../EchoNet ls-tree -r 7f1d4e8 -- include/Reactor/Channel.h src/Reactor/Channel.cpp
git ls-tree -r 5c2414e -- include/Reactor/Channel.h src/Reactor/Channel.cpp
```

网关后续改变了事件处理方式：[Channel](src/Reactor/Channel.cpp) 收到 `EPOLLRDHUP` 时继续读剩余数据，[Connection](src/Net/Connection.cpp) 在响应结束后检查已缓冲的下一条请求。若客户端已经关闭写端，完整请求仍可获得响应，不完整尾部不会转发。[TCP 回归测试](tests/integration_keep_alive.py)同时核对响应正文、EOF 和上游实际收到的请求数，见[运行命令与结果](docs/RESUME_EVIDENCE.md)。

## 复用、新增与个人贡献

ModelGate 沿用并修改了 EchoNet 的 Reactor/epoll、连接管理、缓冲区、线程池、Server 生命周期和信号处理。上述对比只说明代码来源，不用于推断底座的个人分工。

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
