# ModelGate

面向多 Agent 应用的 C++17 统一模型接入与流量治理网关。Agent 通过 OpenAI-compatible HTTP API 使用逻辑模型，无需持有上游地址/凭证；网关完成认证、模型权限、准入、路由、JSON/SSE 转发、健康治理和审计。保留 Linux epoll/Reactor 网络基础，不负责 Agent 编排、模型推理、GPU 调度或 KV Cache。

```
Agents -> ModelGate (HTTP/Auth/Quota/Router/Lifecycle) -> model services
                 |                    |
              Redis                MySQL
          shared quotas       identities/config/audit/usage
```

核心能力：

- 一个请求处理入口、一次 JSON 解析、一次认证、一次原子准入、CAS 唯一终态。
- 入站 Agent key 与上游 key 分离；高熵随机 key、SHA-256 摘要、模型 ACL、轮换、禁用和过期。
- 非流式有界响应、连接/整体超时；SSE 真实逐块转发、断开取消、发送链路容量预留和高低水位背压。
- 有界普通、控制面和 SSE 独立线程池；在 IO loop 销毁前排空异步任务。
- Redis Lua 共享 Global/Agent/Agent+Model RPM、TPM 预留和并发租约；唯一 ID、TTL、续租、幂等释放、默认故障拒绝。
- MySQL 8 参数化持久化身份/配置、配置版本/回滚、后台事务批次审计和真实 usage；队列有界、失败可观察。
- 独立管理认证的 HTTP API；不可变快照热更新，多实例轮询配置版本。
- 健康检查、轮询、CLOSED/OPEN/HALF_OPEN 断路；默认仅安全的连接前重试，SSE 提交后不透明重试。
- 请求/上游/线程池/配额/持久化指标及有界样本 P50/P95/P99。

## 当前实现

有界 Redis 连接池、批量续租、队列主动过期、独立控制池、可选 Audit WAL、配置同步指标、来源认证保护和模型输出策略均已接入请求链路。当前架构与安全边界见 [架构说明](docs/round2/ARCHITECTURE.md) 和 [配置/API 增量](docs/round2/API_AND_CONFIG.md)；本次修复与实际回归见 [收口记录](docs/CLOSEOUT.md)。

## 构建和启动

Ubuntu 24.04 / Linux：

```bash
sudo apt-get install -y build-essential cmake libcurl4-openssl-dev nlohmann-json3-dev \
  libssl-dev libhiredis-dev default-libmysqlclient-dev redis-server mysql-server
cmake -S . -B build-local -DCMAKE_BUILD_TYPE=Release
cmake --build build-local -j4
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
./build-local/modelgate --config=config/modelgate.example.json
```

默认监听 127.0.0.1:8080，认证开启。示例 Agent 列表为空：按 [API](docs/API.md) 与 [当前配置说明](docs/round2/API_AND_CONFIG.md) 读取配置版本，创建 Agent，再生成仅展示一次的 key。上游需单独运行。Redis/MySQL 在基础示例中默认关闭；启用方法、迁移、环境变量和完整本地 Compose 见 [部署说明](docs/DEPLOYMENT.md)。

```bash
curl -H "Authorization: Bearer $AGENT_KEY" -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","messages":[{"role":"user","content":"你好"}],"stream":true,"max_tokens":64}' \
  -N http://127.0.0.1:8080/v1/chat/completions
ctest --test-dir build-local --output-on-failure
```

匿名本地 Mock 演示使用 `config/modelgate.demo.json`，不能作为生产配置；`scripts/echo_upstream.py` 是测试替身，绝不代表真实模型。

## 交付文档

| 内容 | 文档 |
|---|---|
| 基线问题与真实调用链 | [审查](docs/REVIEW.md) |
| 当前线程、Redis 并发、队列、WAL、配置传播 | [架构](docs/round2/ARCHITECTURE.md) |
| Agent/管理 API、认证、示例和错误码 | [API](docs/API.md) |
| 依赖、构建、启动 | [部署](docs/DEPLOYMENT.md) |
| WAL 权限、迁移 002、代理与安全部署 | [当前配置](docs/round2/API_AND_CONFIG.md) / [安全部署](docs/round2/SECURE_DEPLOYMENT.md) |
| 本次修复、测试、清理与交付 | [收口记录](docs/CLOSEOUT.md) |
| 历史同条件性能、一小时负载与模型验收 | [性能](docs/round2/PERFORMANCE.md) / [长稳](docs/round2/LONG_RUN.md) / [真实模型](docs/REAL_MODEL_ACCEPTANCE.md) |
| 历史工程记录（保留供核验） | [第一轮](docs/TEST_REPORT.md) / [第二轮](docs/round2/TEST_REPORT.md) |

## 当前限制

TPM 按显式 token budget 预留，再按上游 usage 结算；没有 tokenizer，调用者低报或真实 usage 超出预留时不能保证实际 Token 硬上限。没有 usage 就记录 NULL/unavailable，不用 bytes/4 冒充真实用量。

审计默认使用内存队列，可选开启本地WAL，已确认刷盘记录支持崩溃重放；API不等待fsync，未刷盘队列仍可能丢失，磁盘上限/错误采用drop-new-batch并计数。跨实例配置按周期传播，撤销权限不是瞬时全局生效。HTTP 仅 Content-Length 上传、每连接一个请求、Connection: close；不支持 HTTP/2、入站 TLS 或上传后半关闭。Redis/MySQL 客户端 TLS、Sentinel/Cluster 自动发现未提供。管理查询使用独立有界控制工作池，普通/控制/SSE队列主动清理过期任务。

已完成本机一小时 Mock 推理长稳；生产容量、多机网络和真实服务计费边界未认证；短测 QPS 只能代表明确环境中的网关/Mock 路径。本次实际验收与未验证部分以 [收口记录](docs/CLOSEOUT.md) 为准，不沿用旧提交的性能或验收结论。

发布包从已提交的 Git 快照生成：`python3 scripts/package.py --binary <Release构建目录>/modelgate`。
包内保留源码、测试、配置、迁移、必要文档和逐文件校验清单；历史原始验证输出留在 Git，构建目录、日志和本机缓存不入包。
