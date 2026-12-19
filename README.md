# ModelGate

ModelGate 是一个 C++17 多租户 LLM API 网关。它让在线对话和离线评测共用 OpenAI 兼容的模型服务（如 llama.cpp、vLLM），负责鉴权、限流、路由、SSE 转发和用量记录，不负责模型推理。

- **流量隔离**：[准入控制](src/ModelGate/TrafficController.cpp)用 Redis Lua 原子检查全局共享、租户、租户 × 模型和离线四个范围的配额；离线流量额外受并发与 TPM 上限约束。
- **流式背压**：[异步 SSE](src/ModelGate/UpstreamClient.cpp)用 libcurl multi 驱动上游；客户端发送缓冲满时通过 `CURL_WRITEFUNC_PAUSE` 只暂停对应的流。
- **用量账本**：[持久化层](src/ModelGate/Persistence.cpp)在派发前写入 `pending` 意图，结束后区分 `confirmed`、`unknown` 和 `not_sent`，缺失用量不记作 0；可选 [WAL](src/ModelGate/AuditWal.cpp) 支持重放已落盘记录。

[运行 Mock 演示](#mock-演示) · [复跑测试](#本地回归) · [查看回归证据](docs/RESUME_EVIDENCE.md) · [查看架构](#架构)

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

| 验证项 | 断言与证据 |
| --- | --- |
| HTTP/1.1 keep-alive | [连接用例](tests/integration_keep_alive.py#L70)覆盖流水线、写侧半关闭和不完整尾包；[SSE 用例](tests/integration_keep_alive.py#L120)验证同步/异步流成功或报错后，仍能在同一连接上发请求。 |
| 双副本共享 TPM | 两个网关共用[临时 Redis](tests/integration_batch_tpm.py#L15)。[限额断言](tests/integration_batch_tpm.py#L46)比较开关前后：未限额时在线被拒（`TPM_LIMIT`）；启用离线 TPM 上限后，离线请求被拒（`BATCH_TPM_LIMIT`），在线返回 `200`。这和 Mock 演示中的并发槽位是两种不同的限制。 |
| 真实模型故障切换 | [本机 llama.cpp 验收](docs/REAL_MODEL_ACCEPTANCE.md)单独记录单上游退出后切换、全部不可用返回 `503`、重启后恢复 `200`，不计入默认 CTest。 |

快速回归使用临时 Redis，不需要 MySQL。上方回归证据记录了 `50fefad` 的 WSL/GCC Release 本地全量回归 **35/35**（不含真实模型）。全量回归使用临时 Redis 和 MySQL，推理走 Mock；[测试指南](docs/TESTING.md)列出数据库、Sanitizer 和真实模型测试依赖。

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

全量回归需额外安装 MySQL 服务端和客户端（`mysqld`、`mysql`）。运行 `bash scripts/test.sh` 构建全部目标并执行默认套件，不需要真实模型。脚本会保存逐项结果：全量为 `build/local-main-release/test-results.log`，快速为 `build/local-main-release/test-results-quick.log`。也可在已完成全量构建后直接运行 `ctest --test-dir build/local-main-release --output-on-failure`。

Mock 脚本优先使用 `MODELGATE_BIN`，其次是 `build/modelgate`，最后是 `build/local-main-release/modelgate`；若同时保留多个构建，可用 `MODELGATE_BIN=build/local-main-release/modelgate` 明确指定。CTest 使用 `--test-dir` 对应的构建。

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
- **路由与配置**：网关在同一模型的健康实例间选择上游。MySQL 保存动态配置的 JSON 快照，各副本轮询并原子替换不可变 Snapshot；管理写入使用 `If-Match` 做乐观并发控制。内置 `/console` 可查看指标、修改上游权重、查询用量。
- **落盘与收尾**：`Finalize` 通过 CAS 保证只有一个路径执行终态收尾。启用 WAL 时，先 `fdatasync` 再写库，数据库 COMMIT 后推进 checkpoint，重启可按本地主键幂等重放。

更多细节见[架构与线程模型](docs/ARCHITECTURE.md)和[设计取舍](docs/DESIGN.md)。

## 一些实验结果

以下是本机 WSL2（4 vCPU）上的 Mock 对照，只用于比较特定负载下的差异，不代表生产容量。完整条件、复跑命令和故障证据见[压测报告](docs/BENCHMARK.md)，另有 [HTTP keep-alive 实验](docs/HTTP_KEEP_ALIVE_BENCHMARK.md)和 [llama.cpp 路由实验](docs/LLAMA_ROUTING_BENCHMARK.md)。

| 场景 | 结果 |
| --- | --- |
| 双网关，8 条离线长流 + 慢读，在线 JSON / SSE 各 25/s | 开启离线并发上限后，两类在线请求的完整数均从 0/189 提升到 189/189，每轮拒绝 4/8 条离线流。 |
| 单 SSE worker，一个慢读客户端 | 在线 SSE 在同步模式下为 0/120（全部排队超时），异步模式下为 120/120。 |
| 修复异步流暂停时 curl multi 忙轮询 | 12 秒内双网关 CPU 时间从约 24.5 秒降到 1.15 秒。 |
| 单机 125 RPS × 180 秒 Mock 混合流量 | 新版复测 22,500 个请求成功、5,625 条 SSE 完整，首内容 P99 29.8 ms；重启逐 ID 对账一致。[复跑、交错对照与满池保护](docs/benchmarks/usage-mix-125.md) · [首次对照](docs/benchmarks/mixed-125rps-2026-12-19.md)。 |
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

[EchoNet](https://github.com/whn121/EchoNet) 从 2026 年 6 月的 Socket 回显服务演进到多 Reactor 网络框架。ModelGate 于同年 12 月在独立仓库中沿用并修改该网络层，接入模型路由、流式转发和用量账本。两个仓库的历史分别保留，见[关键提交与 HTTP 半关闭示例](PROVENANCE.md#网络层演进)。

开发与测试使用过 AI 编程助手，具体范围见[来源记录](PROVENANCE.md)。

## License

[MIT](LICENSE)
