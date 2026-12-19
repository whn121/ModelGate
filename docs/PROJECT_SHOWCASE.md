# ModelGate 项目讲解

ModelGate 是 C++17 LLM API 网关，不是模型推理平台。它处理两个问题：**离线长流和慢客户端如何不拖垮在线短请求**，以及**请求失败时如何记录调用结果、释放租约并恢复已持久化的终态**。租户配置和版本传播可以在被问到时再展开，不必在开场罗列。

## 主讲一：隔离与 SSE 背压

1. **问题。** 在线短请求和离线长流共享租约；即使上游响应快，慢客户端也可能耗尽下游发送预算。
2. **设计。** 离线并发上限给在线留出共享槽位，但不是全局 RPM/TPM 隔离。同步 SSE 使用流式工作池；开启异步后，普通 worker 完成准入，CURLM Reactor 推进传输，发送预算不足只暂停受影响的流。完成队列把潜在阻塞的终态操作交给 Finisher。尝试发送 SSE 头时就禁止透明切换上游，不等到第一个内容事件。
3. **验证和代价。** 本机双网关、在线短请求与离线长流/慢读同时竞争，启用离线准入保护后，在线短 JSON、SSE 分别从 `0/189` 到 `189/189`，代价是每轮拒绝 `4/8` 条背景流。在线 JSON、SSE 各 `75/s` 要普通 worker 从每副本 1 个增至 2 个才达试验线；`100/s` 档仍有拒绝。这是配置和负载下的边界，不是生产吞吐。

**源码入口：** [`ModelGateService::Process / AsyncStream / CommitStream`](../src/ModelGate/ModelGateService.cpp) → [`TrafficController::Acquire`](../src/ModelGate/TrafficController.cpp) → [`AsyncUpstreamStreams::Impl::Run / Finish`](../src/ModelGate/UpstreamClient.cpp) → [`Connection::trySendRaw`](../src/Net/Connection.cpp)。[容量复现](GATEWAY_VALIDATION.md#容量对照)。

## 主讲二：故障后的收尾与账本

1. **问题。** 上游可能已执行但网关未收到确认；客户端收到成功也不代表异步审计已经落库。
2. **设计。** 启用用量账本时，先持久化调用意图，再派发；没有可靠 usage 就记为未知，不编造零。`RequestContext::Finish` 的 CAS 只让一个进程内请求对象进入终态处理，不担保 Redis、MySQL 和上游一起成功。启用 WAL 时，已 `fdatasync` 的记录才能供 Writer 读取，MySQL COMMIT 后才推进 checkpoint；提交回执不明或进程崩溃重放由本地数据库幂等约束处理，不保证上游执行恰好一次。
3. **验证和代价。** 故障测试覆盖意图读超时后 DB 实际可能已写入、COMMIT 到 checkpoint 之间崩溃后重放，以及数据库恢复后核对实际入库请求 ID。队列满、停机超预算、WAL 落盘前仍可能丢终态；HTTP 响应不等待审计持久化。

**源码入口：** [`ModelGateService::StartAttempt / Finalize`](../src/ModelGate/ModelGateService.cpp)、[`RequestContext::Finish`](../include/ModelGate/RequestContext.h)、[`Persistence::BeginUsageAttempt / Enqueue / Writer`](../src/ModelGate/Persistence.cpp)、[`AuditWal::Append / Commit`](../src/ModelGate/AuditWal.cpp)。[故障矩阵](GATEWAY_VALIDATION.md#mysql-与-wal-故障)。

## 备讲：为什么一个失败不该取消整个 Redis 批次

每条续租是一条 Lua 命令；Pipeline 不是多条命令组成的一笔事务。`3369863` 修复前同批中间命令返回错误，三个租约全取消；修复后仅未确认成功的租约取消。读回复中途超时只保留已读到的前缀，并关闭不再对齐的连接；`Renew` 和 `Release` 通过每条 Lease 的锁串行化。TTL 仍为 1200 ms，历史偶发失败根因仍未知。

**源码和用例：** [`RedisPool::Pipeline`](../src/ModelGate/RedisPool.cpp)、[`TrafficController::Renew / Release`](../src/ModelGate/TrafficController.cpp)、[`CheckRenewalIsolation / CheckPartialPipeline`](../tests/test_redis_pool.cpp)；[本轮复核](GATEWAY_VALIDATION.md#续租和完成队列复核)。

## 个人贡献怎么核对

[来源与贡献](ARCHITECTURE.md#来源与贡献)区分 EchoNet 底座和网关层增量。上述案例均为维护者实现并验证的网关层生产代码；网络底座来自维护者此前编写的 EchoNet。讲个人贡献时，选一个实际做过的案例，用四件事交代：**我的实际动作 → 当时排除了什么方案 → 对应源码/测试 → 仍未解决什么**。只有复核代码，就说复核；独立重跑后才能认领复现；新实验有可比较的结果后，才能认领实验设计与验证。AI 编程助手仅辅助部分测试代码与测试脚本，不参与生产代码实现。

建议从 Redis 回归开始：不看题库画出 `Acquire → Renew → Release`，按 [README](../README.md#构建和试跑) 从当前源码构建，再独立跑一次 `ctest --test-dir build --output-on-failure -R '^integration_round2$'`；最后亲自设计一组对照，例如控制 lease 与 Redis 暂停时间，分别记录返回结果、取消时点和许可回收。提前写预期、保留失败数据，结论只限于该环境。该实验不是历史短租约问题的根因证明，也不要求往产品里加功能。

## 数字和部署边界

- 历史关键单网关 JSON64 场景为 `2327.68 QPS`，早期不同运行窗口有 `2472.82 QPS`；不是同条件因果对照，也不能把任一数字当作最新通用容量。[历史性能记录](PERFORMANCE.md)
- `3369863` 对应 Release 27/27、ASan/UBSan 定向 8/8；默认 TSan 因地址映射未能运行，Redis 定向用例在兼容配置下通过。不宣称没有数据竞争。[验收结果](GATEWAY_VALIDATION.md#续租和完成队列复核)
- 只有本机受控演示和测试；无已证实的生产用户或跨机容量。TLS 由入口部署层终止，Redis/MySQL 客户端没有 TLS，Redis 不支持 Sentinel/Cluster 自动发现；管理端面向可信管理员，租户不等于独立安全域。[部署边界](DEPLOYMENT.md#安全边界)
