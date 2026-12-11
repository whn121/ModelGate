# ModelGate 项目展示

**C++17 模型 API 网关**：业务 Agent 通过一套 OpenAI-compatible API 接入逻辑模型，网关统一身份、模型 ACL、流量预算、上游故障隔离、usage 和审计。它解决多调用方直接持有供应商密钥、各自实现限流和失败处理的问题；推理由独立 llama.cpp 等服务提供。

```mermaid
flowchart LR
 A[Agent Key] --> B[epoll Reactor / HTTP]
 B --> C[Process: Auth + ACL]
 C --> D[Redis Lua: 3 scopes\nRPM/TPM token buckets + leases]
 D --> E[Router / curl\nJSON or SSE]
 E --> F[真实 llama.cpp A/B]
 E --> G[Finalize CAS]
 G --> H[有界队列 / WAL / MySQL]
 I[Admin API / If-Match] --> J[权威 JSON + 事务投影]
 J --> C
```

请求链：readv→HTTP parser→work pool→Process→鉴权/ACL→Acquire→Execute/Pick→curl→Sink/sendRaw→IO send→Finalize→Release/异步审计。SSE 在独立 stream pool 运行；control pool 与数据面隔离。

| 值得讲的工程决策 | 为什么这样做 | 边界 |
|---|---|---|
| 保留 Reactor，只隔离阻塞业务 | IO 线程处理字节，Redis/curl/MySQL 在对应线程；队列有过期/过载 | CPU/内存仍共享，不是完全资源隔离 |
| 三 scope 单 Lua + 定点令牌桶 | 消除整分钟重置放量；明确速率、突发、预留与退款 | TPM 不是 tokenizer 硬预算；桶不等于严格滑动 60 秒 |
| 并发租约独立于 Token 额度 | 崩溃靠 TTL 回收，续租/steady 截止取消本地任务 | Redis failover 和远端推理不提供 fencing |
| 终态 CAS + SSE 有界发送 | 避免重复结算；慢读不能无限占内存；提交后不透明重试被禁止 | 200 后用 error event；成功入队不代表客户端消费 |
| JSON 权威 + 同事务实体投影 | 版本化加载/回滚一致，保留 SQL 查询价值 | 当前请求不读取实体投影；配置传播最终一致 |
| WAL durable→COMMIT→checkpoint | 已持久记录可恢复，DB 主键幂等抵抗提交后崩溃 | API 不等待 fsync，未落盘队列可以丢 |

**功能收口阶段的真实证据**：干净 Release 17/17（97.15s）、ASan/UBSan 17/17（89.35s）、TSan 在仅子进程关闭 ASLR 的兼容条件下 17/17（90.10s），默认 TSan 映射失败记录保留。真实 Redis 分钟边界 RPM=100/burst=1 的 20 次调用仅 1 成功；Redis 暂停下 120ms 截止约 121ms 返回且无上游调用。最终真实双 llama.cpp+Redis/MySQL/WAL 演示约 30.01s，显示实际回答、usage、OPEN/恢复和撤权。预发布版本的同机修复前后 64 格/1024 请求性能矩阵零错误，短样本端到端数据见 [PERFORMANCE.md](PERFORMANCE.md)，不宣称生产 QPS 或性能提升。

清理后重新验收及发布见 [CLEANUP.md](CLEANUP.md)。

明确边界：每连接一个 HTTP/1.x 请求，Content-Length 上传；无入站 TLS、Redis/MySQL TLS、Sentinel/Cluster 自动发现、GPU 调度、Agent 编排或 Web 管理后台。HTTP 错误重试默认关闭；跨实例撤权按轮询传播；TSan 是否有效完成必须查看真实验收结果。

演示：[DEMO.md](DEMO.md)；源码与证据：[FINAL_AUDIT.md](FINAL_AUDIT.md)、[FINAL_CHANGES.md](FINAL_CHANGES.md)、[FINAL_VALIDATION.md](FINAL_VALIDATION.md)。简历可据实际代码描述“实现 C++ 模型网关、配额租约、SSE 背压、版本配置与 WAL 恢复”；个人贡献、使用规模和生产收益需由作者本人提供真实事实。
