# ModelGate

一个用 C++17 写的多租户 LLM API 网关，放在 OpenAI 兼容的推理服务（llama.cpp、vLLM 等）前面，负责鉴权、限流、路由、SSE 转发和用量记录。网关本身不做推理。

## 本地上手

### 本地回归

```bash
bash scripts/test.sh          # 全部本地 CTest（当前 WSL/GCC 构建共 32 项）
bash scripts/test.sh --quick  # 只跑下面两条面试回归
```

脚本使用 `build/local-main-release`，按需配置并增量构建。终端逐项显示测试输出、`Passed` / `Failed` 和耗时；完整 CTest 日志保存在构建目录的 `test-results.log`（快速模式：`test-results-quick.log`）。全量回归会启动临时 Redis 和 MySQL，不跑真实模型；依赖见[测试指南](docs/TESTING.md)。

- `integration_batch_tpm` 验证两个网关副本共享 TPM 时，离线配额能够保护在线请求。测试用 `redis-server` 和 `redis-cli` 在回环地址启动并检查临时 Redis，退出时清理。见 [临时 Redis](tests/integration_batch_tpm.py#L15) 和 [限额断言](tests/integration_batch_tpm.py#L46)。
- `integration_keep_alive` 验证 HTTP/1.1 连接复用、流水线请求，以及 SSE 成功或失败后继续处理同一连接上的请求。见 [连接用例](tests/integration_keep_alive.py#L65) 和 [SSE 用例](tests/integration_keep_alive.py#L108)。

如果只需重跑 HTTP/1.1 keep-alive，构建后可直接调用 CTest。

```bash
ctest --test-dir build/local-main-release -R '^integration_keep_alive$' -V
```

### Mock 演示

构建后，在项目根目录运行：

```bash
python3 -B scripts/demo_modelgate.py
```

脚本启动本地网关和一个 Mock 上游。首个离线评测占住一个并发槽位后，第二个离线请求收到 `429 BATCH_SHARED_LIMIT`，在线聊天仍返回 `200`。无需模型权重、外部密钥或 Redis/MySQL 服务。现场讲解和检查顺序见 [Mock 并发演示](docs/DEMO.md#mock-并发演示)。加 `--smoke` 可查看普通路由、SSE 和完整指标样本。

### 构建依赖

首次在 Ubuntu 24.04 / WSL 运行时，先安装依赖。下列 CMake 命令也可用于单独构建网关。

```bash
sudo apt-get install -y build-essential cmake python3 libcurl4-openssl-dev \
  nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev redis-server redis-tools
cmake -S . -B build/local-main-release -DCMAKE_BUILD_TYPE=Release
cmake --build build/local-main-release --target modelgate --parallel 4
```

Mock 脚本优先使用 `MODELGATE_BIN` 指定的二进制，其次是 `build/modelgate`，最后是 `build/local-main-release/modelgate`。CTest 使用 `--test-dir` 对应的构建。全量构建、数据库集成测试和 Sanitizer 见 [测试指南](docs/TESTING.md)。

## 目录导航

| 用途 | 根目录及文件 |
| --- | --- |
| 网关与构建 | `src/`、`include/` 包含网关和网络、线程池、日志等基础模块，`console/` 提供 CMake 嵌入二进制的管理页面，`CMakeLists.txt` 定义构建与测试 |
| 测试、演示与文档 | `scripts/` 提供本地入口、演示、压测和打包工具，`tests/` 存放 C++ 和 Python 测试，`docs/` 存放 [API](docs/API.md)、[演示](docs/DEMO.md)、[控制台](docs/CONSOLE.md)和[部署](docs/DEPLOYMENT.md)文档 |
| 运行与部署 | `config/` 存放示例和 Compose 配置，`deploy/` 存放 Compose 和运维样例，`migrations/` 存放 MySQL 迁移，`Dockerfile` 定义容器构建 |
| 仓库与本地产物 | `.git/` 存放 Git 状态，`.github/` 存放 CI 工作流，`build/` 存放本地构建和测试证据，`dist/` 存放交付和验证产物。Git 忽略 `build/` 和 `dist/` |

## 架构

做这个项目是因为想弄清楚一个具体场景：**在线对话和离线评测共用同一批模型服务时，接入层要怎么做才不互相拖垮，以及出故障时用量怎么记才不出错。** 主要处理了三个问题：

1. **离线流量占满并发。** 离线长请求会把共享并发占完，在线请求全部被拒。租户按 `online` / `batch` 分级，用 Redis Lua 在多个网关副本之间原子地检查总并发、租户、租户×模型、离线四个范围的租约和 Token 桶，离线最多只能占一部分槽位。
2. **慢客户端卡住流式响应。** 同步转发 SSE 时，一个读得很慢的客户端会一直占着 worker 线程，后面的流只能排队超时。可选的异步模式用 libcurl multi 驱动所有上游流，客户端发送缓冲满时只暂停那一条流（`CURL_WRITEFUNC_PAUSE`）。
3. **用量不能丢，也不能记成 0。** 开启用量账本后，调用上游前先在 MySQL 写一条 `pending` 意图，结束时写 `confirmed` / `unknown` / `not_sent`。拿不到可靠 usage 就记 `unknown`，不当成 0。可选 WAL：先 `fdatasync` 再写库，COMMIT 后推进 checkpoint，进程崩溃后能重放。

```
Client ──► Acceptor + IO Reactor (epoll LT, HTTP/1.1 解析)
             │
             ├─► work pool    鉴权 / 校验 / TrafficController::Acquire（Redis Lua）
             │      ├─► JSON：UpstreamClient (curl easy)
             │      └─► SSE ：stream pool（同步） 或 curl multi 线程（异步）
             ├─► control pool 管理接口 / MySQL 配置事务
             └─► Finalize（CAS 收尾）──► 审计队列 ──► WAL ──► MySQL
```

- 网络层是一个 one-loop-per-thread 的 Reactor（主 Reactor accept，多个 IO loop 负责读写），epoll 事件里编码 fd + generation，防止 fd 复用后旧事件打到新连接上。
- IO 线程只做解析和收发，不碰 Redis/MySQL/curl。业务、管理、流式各自一个有界线程池，过期任务由 reaper 回收。
- 动态配置以 MySQL 中的 JSON 快照为准，各副本轮询后原子替换不可变 Snapshot，写入用 `If-Match` 做乐观并发控制。
- 自带一个管理控制台（`/console`），可以查看指标、修改上游权重、查询用量。

更多细节见[架构与线程模型](docs/ARCHITECTURE.md)和[设计取舍](docs/DESIGN.md)。

## 一些实验结果

以下数据都是在本机 WSL2（4 vCPU）上用 Mock 上游测的，只用来对比开关前后的差异，不代表生产容量。完整数据见[压测报告](docs/BENCHMARK.md)，连接复用的数据见 [HTTP keep-alive 实验](docs/HTTP_KEEP_ALIVE_BENCHMARK.md)。

| 场景 | 结果 |
| --- | --- |
| 双网关，8 条离线长流 + 慢读，在线 25/s | 开启离线准入限制后，在线 JSON / SSE 完整数都从 0/189 提升到 189/189，代价是每轮拒绝 4/8 条离线流 |
| 单 SSE worker，一个慢读客户端 | 同步模式下在线 SSE 0/120（全部排队超时），异步模式下 120/120 |
| 异步模式下有流暂停时 curl multi 忙轮询（bug 修复） | 12 秒内双网关的 CPU 时间从约 24.5 秒降到 1.15 秒 |
| 单网关 JSON，并发 64，Redis + MySQL 全链路 | 约 2300 QPS，P99 约 36 ms |

## 已知限制

- 下游支持 HTTP/1.1 keep-alive 和带 `Content-Length` 的请求，HTTP/1.0 使用短连接。HTTP/2 和 TLS 终止需由前置代理处理。
- 离线限额不等于端到端优先级：全局 RPM 仍然共享，Token 预留是调用方声明的值，不是 tokenizer 算出来的硬上限。
- HTTP 响应不等 WAL 落盘，崩溃时内存队列里的终态可能丢失；本地幂等不等于上游只调用一次，也不能当作供应商账单。
- Redis 不支持 Sentinel/Cluster 自动发现，Redis/MySQL 客户端没有 TLS。
- 只做过单机实验，没有做过跨机部署和真实生产流量测试。

## 来源说明

网络底座（Reactor、Connection、Buffer、线程池）来自我之前写的 [EchoNet](https://github.com/whn121/EchoNet)，在本项目中做了修改。网关层是在这个基础上新写的。开发过程中使用了 AI 编程助手辅助实现和写测试。

## License

MIT
