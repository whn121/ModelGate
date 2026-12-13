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

**历史功能收口证据（不是本轮结果）**：干净 Release 17/17（97.15s）、ASan/UBSan 17/17（89.35s）、TSan 在仅子进程关闭 ASLR 的兼容条件下 17/17（90.10s），默认 TSan 映射失败记录保留。真实 Redis 分钟边界 RPM=100/burst=1 的 20 次调用仅 1 成功；Redis 暂停下 120ms 截止约 121ms 返回且无上游调用。最终真实双 llama.cpp+Redis/MySQL/WAL 演示约 30.01s，显示实际回答、usage、OPEN/恢复和撤权。预发布版本的同机修复前后 64 格/1024 请求性能矩阵零错误，短样本端到端数据见 [PERFORMANCE.md](PERFORMANCE.md)，不宣称生产 QPS 或性能提升。

清理后重新验收及发布见 [CLEANUP.md](CLEANUP.md)。

明确边界：每连接一个 HTTP/1.x 请求，Content-Length 上传；无入站 TLS、Redis/MySQL TLS、Sentinel/Cluster 自动发现、GPU 调度、Agent 编排或 Web 管理后台。HTTP 错误重试默认关闭；跨实例撤权按轮询传播；TSan 是否有效完成必须查看真实验收结果。

演示：[DEMO.md](DEMO.md)；源码与证据：[FINAL_AUDIT.md](FINAL_AUDIT.md)、[FINAL_CHANGES.md](FINAL_CHANGES.md)、[FINAL_VALIDATION.md](FINAL_VALIDATION.md)。简历可据实际代码描述“实现 C++ 模型网关、配额租约、SSE 背压、版本配置与 WAL 恢复”；个人贡献、使用规模和生产收益需由作者本人提供真实事实。


## 2026-12-12 本轮展示口径

围绕三类能力展示：C++ 网络/并发（线程创建异常安全、任务一次完成、池隔离和背压）；模型流量治理（quota/lease、SSE透明转发、提交后的故障边界）；可靠性/验证（SQL事务、WAL恢复、分池指标和足量原始性能样本）。不称云原生平台、推理引擎或已经生产化。

本轮实际代码收益：修复 Persistence 构造线程失败 terminate；SSE 精确 media type 和 event级DONE判断、有界多行usage；Work/Control/Stream独立指标及阶段固定桶；以真实队列满/审计缺失为证据优化 MySQL 多行 prepared写入，并验证子批回滚及原WAL崩溃窗口。Reactor/Connection/Redis Lua和curl easy保留。详细改变与风险见 [FINAL_CHANGES](FINAL_CHANGES.md)。

性能只引用 [PERFORMANCE](PERFORMANCE.md) 中本轮绑定二进制/source hash的数据：2000请求/轮×2、预热200、并发1/16/64/128、JSON/SSE、四DB组合、单双网关、直连Mock对照。最终单网关测量审计完整，但双网关仍有审计队列丢弃；HTTP成功还需核对异步审计dropped及实际入库行数；不能拿Python Mock QPS推导生产容量，也不能把E2E减去配置delay叫纯网关开销。真实模型演示和Sanitizer最后实际结果见 [FINAL_VALIDATION](FINAL_VALIDATION.md)，包括默认TSan与兼容负载下的失败记录。

简历可据代码与证据描述上述实现，不写未经证实的“提速X倍”“百万并发”“零丢失计费”。个人贡献、团队背景和上线规模需由作者提供真实经历。完成本轮后建议转向讲解所有权、终态、租约、重试边界、异步持久化和测量限制的面试训练。


## 最后性能冻结轮

本轮有证据的工程收益是消除已过滤日志的无效构造、减少请求拷贝、保留SSE协议约束下批量扫描、MySQL小批合并/有界连接级LRU语句复用，以及审计阶段守恒与双网关精确ID核验。三版本两profile使用相同有限配额和正文/usage强校验，各三轮，原始数据与负向结果见PERFORMANCE顶部；若某场景未恢复历史吞吐或P99，不写成“全面提速”。

展示重心保持C++网络/并发、流量治理、故障和验证。停止常规功能扩展，准备讲清Profile局限、事务/重放、同步Stream线程上限与异步审计非无损保证。最终测试和间歇性Release短租约失败见FINAL_VALIDATION顶部，不用后一次PASS覆盖前次失败。
