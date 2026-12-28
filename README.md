# ModelGate

ModelGate 是一个 **C++17 多租户 LLM API 网关**。在线对话和离线评测共用模型服务时，可以单独限制离线任务的并发数和每分钟 Token 额度（TPM），为在线请求留出余量。

网关负责鉴权、路由、SSE 流式转发和用量记录，推理由 llama.cpp、vLLM 等 OpenAI 兼容服务完成。

[![CI](https://github.com/whn121/ModelGate/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/whn121/ModelGate/actions/workflows/ci.yml)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](CMakeLists.txt)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

## 核心特性

- **多租户鉴权**：Agent / API Key 分级，SHA-256 摘要存储，按租户控制权限与配额。
- **流量治理**：Redis Lua 原子实现 RPM / TPM / 并发配额，在线与离线任务隔离。
- **SSE 流式转发**：同步与异步 libcurl multi 传输，支持背压暂停和慢读隔离。
- **路由与容错**：平滑加权轮询、健康检查、熔断和连接前安全重试。
- **用量账本**：MySQL 审计与可选 WAL，派发前写意图、CAS 收尾、幂等对账。
- **网络底座**：Reactor / epoll、事件循环与多线程池，复用并改进自 EchoNet。

[运行 Mock 演示](#mock-演示) · [本地回归](#本地回归) · [复现混合压测](docs/benchmarks/usage-mix-125.md#复跑) · [架构与源码](#架构)

[可选增量：指标路由、过载准入、发送预算、Token 公平及任务关联 v1](docs/FIVE.md)

## 单机实测（WSL2，Mock 上游）

| 场景 | 结果 |
| --- | --- |
| [双网关共享 8 个并发槽](docs/BENCHMARK.md)：8 条离线长流和一个慢读客户端，在线 JSON、SSE 各 25 次/秒 | 离线并发上限设为 4 后，两类在线请求的完成数均从 0/189 变为 **189/189**，每轮拒绝 4 条离线流。 |
| [混合请求复测](docs/benchmarks/usage-mix-125.md)：125 RPS × 180 秒，JSON 与 SSE 比例为 3:1 | **22,500** 个请求全部成功，其中 **5,625** 条 SSE 均完整接收，首内容延迟 P99 为 **29.8 ms**。正常重启后，账本按请求 ID 核对一致。 |

SSE 首内容延迟从客户端计划发送请求的时刻算起，到收到首个非空内容事件为止，不是整条流的耗时。Mock 结果不代表真实模型生成速度或生产容量。

## 本地上手

### Mock 演示

在 Linux / WSL 的仓库根目录[构建网关](#构建依赖)后运行：

```bash
python3 -B scripts/demo_modelgate.py
```

首条离线评测请求占住一个并发槽位后，第二条收到 `429 BATCH_SHARED_LIMIT`，在线对话仍返回 `200`。不需要模型权重、外部密钥或 Redis/MySQL 服务。加 `--smoke` 可查看普通路由、SSE 和指标；详见 [Mock 并发演示](docs/DEMO.md#mock-并发演示)。

### 本地回归

```bash
bash scripts/test.sh --quick
```

快速回归只跑以下两项，脚本会启动临时 Redis，无需 MySQL。

| 验证项 | 断言与证据 |
| --- | --- |
| HTTP/1.1 keep-alive | [连接用例](tests/integration_keep_alive.py#L70)覆盖流水线、写侧半关闭和不完整尾包；[SSE 用例](tests/integration_keep_alive.py#L120)验证同步/异步流成功或报错后，仍能在同一连接上发请求。 |
| 双副本共享 TPM | 两个网关共用[临时 Redis](tests/integration_batch_tpm.py#L15)。[限额断言](tests/integration_batch_tpm.py#L46)对比离线 TPM 上限开关：关闭时在线请求被拒（`TPM_LIMIT`）；开启后离线请求被拒（`BATCH_TPM_LIMIT`），在线返回 `200`。 |

[全量回归](docs/TESTING.md)当前共 **45 项**，在 WSL/GCC Release 下通过（临时 Redis 和 MySQL，Mock 上游）。[本机 llama.cpp 验收](docs/REAL_MODEL_ACCEPTANCE.md)单独验证故障切换、全部上游不可用时返回 `503` 及重启后恢复 `200`，不计入默认套件。

<a name="构建"></a>
<a name="构建和试跑"></a>

### 构建依赖

Ubuntu 24.04 / WSL 首次运行：

```bash
sudo apt-get install -y build-essential cmake python3 libcurl4-openssl-dev \
  nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev redis-server redis-tools
cmake -S . -B build/local-main-release -DCMAKE_BUILD_TYPE=Release
cmake --build build/local-main-release --target modelgate --parallel 4
```

全量回归需额外安装 MySQL 服务端和客户端（`mysqld`、`mysql`），然后运行 `bash scripts/test.sh`。全量和快速回归的日志分别在 `build/local-main-release/` 下的 `test-results.log` 和 `test-results-quick.log`。更多命令及依赖见[测试指南](docs/TESTING.md)。

Mock 脚本优先使用 `MODELGATE_BIN`，其次是 `build/modelgate`，最后是 `build/local-main-release/modelgate`；若同时保留多个构建，可用 `MODELGATE_BIN=build/local-main-release/modelgate` 明确指定。

## 架构

```text
Client ──► Acceptor + IO Reactor（epoll LT，HTTP/1.1 解析）
             ├─► work pool：鉴权 / 校验 / TrafficController::Acquire（Redis Lua）
             │     ├─► JSON：UpstreamClient（curl easy）
             │     └─► SSE：stream pool（同步）或 curl multi 线程（异步）
             └─► control pool：管理接口 / MySQL 配置事务

JSON / SSE 终态 ──► Finalize（CAS） ──► 审计队列 ──► 可选 WAL ──► MySQL
```

- **线程与连接**：主 Reactor accept，每个 IO 线程一个事件循环。epoll 事件携带 fd + generation，避免 fd 复用时旧事件命中新连接。IO 线程只负责解析和收发，不执行 Redis/MySQL/curl；业务、管理和同步流式使用独立的有界池，过期任务由 reaper 回收。意图写入使用最多 4 条按需 MySQL 连接，连接池锁只保护借还、不跨 SQL 执行；正常关停会排空已同步的 WAL 批次。
- **流量隔离**：[准入控制](src/ModelGate/TrafficController.cpp)用 Redis Lua 原子检查全局、租户、租户 × 模型和离线配额。
- **流式背压**：[异步 SSE](src/ModelGate/UpstreamClient.cpp) 用 libcurl multi 驱动上游；客户端发送缓冲满时，`CURL_WRITEFUNC_PAUSE` 只暂停对应的流。
- **路由与配置**：网关在同一模型的健康实例间选择上游。MySQL 保存动态配置的 JSON 快照，各副本轮询并原子替换不可变 Snapshot；管理写入使用 `If-Match` 做乐观并发控制。内置 `/console` 可查看指标、修改上游权重、查询用量。
- **客户端重发**：普通 POST 可选 [Idempotency-Key](docs/API.md#普通-post-幂等与状态查询可选)，在准入前按已鉴权 Agent 和端点持久认领，只允许确证未扣额且未派发的拒绝由客户端原键原文再竞争；其余重发在保留期内只查询状态，不回放 JSON 或 SSE。需先完成[迁移 005、006 与全副本升级](docs/DEPLOYMENT.md#客户端幂等)。
- **用量账本**：[持久化层](src/ModelGate/Persistence.cpp)在派发前写入 `pending`，`Finalize` 通过 CAS 只收尾一次，终态区分 `confirmed`、`unknown` 和 `not_sent`，缺失用量不记作 0。启用 [WAL](src/ModelGate/AuditWal.cpp) 时，先 `fdatasync` 再写库，提交后推进 checkpoint，重启可按本地主键幂等重放。

更多细节见[架构与线程模型](docs/ARCHITECTURE.md)和[设计取舍](docs/DESIGN.md)。

<a name="一些实验结果"></a>

## 其他单机实验

下表使用单机 WSL2（4 vCPU）和 Mock 上游，复跑命令见[压测报告](docs/BENCHMARK.md)。另见 [HTTP keep-alive 实验](docs/HTTP_KEEP_ALIVE_BENCHMARK.md)、[llama.cpp 路由实验](docs/LLAMA_ROUTING_BENCHMARK.md)和[混合流量首次对照](docs/benchmarks/mixed-125rps-2026-12-19.md)。

| 场景 | 结果 |
| --- | --- |
| 单 SSE worker，一个慢读客户端 | 在线 SSE 在同步模式下为 0/120（全部排队超时），异步模式下为 120/120。 |
| 修复异步流暂停时 curl multi 忙轮询 | 12 秒内双网关 CPU 时间从约 24.5 秒降到 1.15 秒。 |
| 单网关 JSON，并发 64，Redis + MySQL 全链路 | 约 2300 QPS，P99 约 36 ms。 |

## 已知限制

- 下游支持 HTTP/1.1 keep-alive 和带 `Content-Length` 的请求；HTTP/1.0 使用短连接。HTTP/2 和 TLS 终止需由前置代理处理。
- 离线限额不等于端到端优先级：全局 RPM 仍然共享，Token 预留来自调用方声明，不是 tokenizer 算出的硬上限。
- HTTP 响应不等 WAL 落盘，崩溃时内存队列里的终态可能丢失；本地幂等不等于上游只调用一次，也不能当作供应商账单。
- Redis 不支持 Sentinel/Cluster 自动发现，Redis/MySQL 客户端没有 TLS。
- 上述验收是单机实验，不涵盖跨机部署或真实生产流量。

## 目录导航

| 用途 | 入口 |
| --- | --- |
| 网关与构建 | [`src/`](src/)、[`include/`](include/) 是网关、网络、线程池和日志代码；[`console/`](console/) 的管理页面由 [CMake](CMakeLists.txt) 嵌入二进制。 |
| 测试与文档 | [`tests/`](tests/) 存放 C++ 和 Python 用例，[`scripts/`](scripts/) 存放测试入口、演示及打包脚本，[`.github/workflows/`](.github/workflows/) 是 CI；另见 [API](docs/API.md)、[演示](docs/DEMO.md)、[控制台](docs/CONSOLE.md)。 |
| 运行与部署 | [`config/`](config/)、[`deploy/`](deploy/) 存放示例配置、Compose 和运维样例，[`migrations/`](migrations/) 存放 MySQL 迁移，[`Dockerfile`](Dockerfile) 定义容器构建；详见[部署文档](docs/DEPLOYMENT.md)。 |

本地构建及测试日志位于 Git 忽略的 `build/`，本地交付及验证产物位于 `dist/`。历史实验见[验收报告](docs/FINAL_VALIDATION.md)；[证据索引](docs/validation/README.md)列出保留的原始记录和公开固定历史取回方法；原始附件不随发布压缩包分发。

## 来源说明

ModelGate 的网络层沿用并修改自我此前编写的 [EchoNet](https://github.com/whn121/EchoNet)，网关层在此基础上实现。详见[来源与贡献](docs/ARCHITECTURE.md#来源与贡献)。

## License

[MIT](LICENSE)
