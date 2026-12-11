# 第二轮架构与边界

起点 `26c7aff`。保留 Reactor/EventLoop/Connection、HTTP Parser、RequestContext、ModelGateService、UpstreamRegistry/Client、TrafficController/Persistence 和真实 SSE 路径。第一轮文档/原始证据保留；本文件覆盖本轮改变的并发与持久化语义。

## 数据路径和线程

```mermaid
flowchart TD
    TCP[可信 Socket 对端] --> IO[Connection IO / HttpProtocol::parse]
    IO --> INIT[main 注入 Task initializer: 来源、deadline、control 分类]
    INIT -->|admin / metrics / healthz| CONTROL[有界 controlpool]
    INIT -->|模型业务| DATA[有界 workpool]
    CONTROL --> PROCESS[ModelGateService::Process]
    DATA --> PROCESS
    PROCESS --> AUTH[快照 key 索引 / 模型 ACL / 参数策略]
    AUTH --> QUOTA[TrafficController / RedisPool 独占槽 / 原 Lua]
    QUOTA --> COMPLETE[同步 Complete 或有界 SSE pool]
    COMPLETE --> SOCKET[sendRaw 有界背压 / IO send]
    COMPLETE --> FINISH[CAS Finalize / 释放租约 / Enqueue审计]
    FINISH --> SPOOL[WAL spooler: append + fdatasync]
    SPOOL --> REPLAY[MySQL writer: Read -> transaction COMMIT]
    REPLAY --> CHECKPOINT[WAL checkpoint + sync + segment cleanup]
    MYSQL[(MySQL 权威配置)] --> CONFIG[独立 ConfigLoop / 专属 read connection]
    CONFIG --> SNAPSHOT[原子不可变 Snapshot]
```

每个工作池多一个定时清理线程；工作线程数和队列容量仍受配置上限约束，不是无限线程。普通、控制、SSE 三个池各自有界。Control 分类仅由已经解析的 HTTP path 决定，仍需管理员认证，不把普通 Agent 升为管理权限；HTTP 细节通过 main 的 initializer 注入，Connection 不解析 JSON 或管理 API。

每个 MySQL 模式进程最多三个角色连接：控制查询/写入连接、独立配置轮询连接、审计 writer 连接。MySQL 库先 `mysql_library_init`，再启动并发控制/重放线程；不允许两个线程首次隐式初始化客户端库。

停止：关闭监听 -> 关闭 Connection、取消上游 -> BeginStop -> 普通/控制工作池停止/排空 -> join config/health/lease/SSE -> WAL spooler 刷入待处理内存批次，MySQL writer 尝试排空 -> IO callbacks/barriers -> 销毁 IO。未写 MySQL 的 durable WAL 保留，下次启动重放。关机预算不是抢占 fsync 或 MySQL 系统调用的硬实时保证。

## Redis 并发模型

RedisPool 固定 `pool_size` 个槽（1..32），借槽受 `pool_wait_ms`（1..2000）约束。每个槽的 busy 标记由短 mutex 保护；借出后连接的建立、AUTH、SELECT、命令和销毁全部由唯一 borrower 执行，不持全局状态锁。失败连接立即销毁，下次重建。池耗尽返回 REDIS_POOL_EXHAUSTED，HTTP 503；网络故障 REDIS_UNAVAILABLE，继续 deny，不切换本地无限放行。

TrafficController 原 acquire/release/renew Lua 的多维原子性、Redis TIME、唯一 ID、TTL、ZSET 成员和计数结算保持。全局 mutex 只保护本地状态和活动租约 map：

- Acquire 网络成功后，短锁登记已分配的 lease。未确认结果（例如响应断线）不会放行业务，远端可能已扣款/建租约，靠 TTL 回收；没有自动重发造成重复扣款。
- Release 先取得该 lease 的 mutex，认领一次 released 并从 map 摘除，再用池发幂等 Lua。不同 lease 的 Release/Acquire 可以并行。
- Renew 周期只允许运行一个，用短锁复制活动 shared_ptr，再按 `renew_batch`（1..128）尝试取得各 lease 的 mutex，跳过正在释放者。每批用一个借槽 pipeline 发原 renew Lua，消除逐租约 RTT；最多持一批 lease 锁跨一次有界网络操作。
- Release 与 Renew 对同一 lease 不能交错：Renew 先完成后才 release，或 release 后 renew 看见 released 并跳过；旧快照不能复活租约。Lua 另外检查 lease key 与所有未过期 member，不延长已过期请求。
- Renew 遇到无法确认成功的网络/池错误会取消涉及请求，默认偏保守。释放失败由 TTL 回收。连接池并发不改变 Redis 单服务器 Lua 串行执行的事实；主要改善网络等待和客户端锁竞争，不代表 Redis 服务端吞吐无限增长。

指标来自实际 borrow/command 时间：pool capacity/in_use/timeouts、reconnects、operation count/sum、wait sum；最近4096样本的 operation/wait P50/P95/P99（秒），包含 connect/auth/select 的首次开销。pipeline 的 operation 延迟按批次采样，operation count 按其中命令数量统计。active_leases 来自活动 map，续租失败和跳过有独立计数。与基线比较使用原实现加只读计时补丁，补丁在 validation 中提供。

## 工作队列、过期和控制隔离

Task 增加 deadline 和 onExpire_。HTTP 初次入队就根据 received_at + queue_timeout_ms 或 control_timeout_ms 固定 deadline；进入 SSE 池时沿用请求起点。后续热更新不会改变已排队任务 deadline。

TaskQueue 的 mutex 串行认领 pop 与 expired 移除。每个池的 reaper 每10ms扫描有界等待队列，移除全部到期任务，释放容量；不需要等待所有前置 worker 结束。队列中尚未过期任务保持 FIFO。Worker 在 pop 后再核查 deadline，覆盖扫描间隙。

HTTP 过期回调只发送固定 503 QUEUE_TIMEOUT，标记 finishResponse；随后恰好一次 onComplete，恢复 Connection 的任务状态并在 IO 排空后关闭。回调与 onComplete 分别受异常保护。SSE 排队已经准入，其 onExpire 返回同类错误，再执行唯一 Finalize、审计和租约释放。reaper 上的回调必须有界；SSE 的释放受池/Redis网络超时影响，故10ms是扫描间隔而不是所有故障下的严格响应 SLA。任务取消/服务停止不执行上游；满队列快速 503 WORK_QUEUE_FULL。静态 work_queue 指标是所有池聚合值，work_queue_expired_total 来源是 reaper/worker 唯一认领的到期任务数，不是上游超时。

Controlpool 独立线程/队列，MySQL 管理查询不消耗 data worker。数据库阻塞仍能占用 control worker，管理池也可能超时/拒绝；它不保证在 MySQL 故障时所有管理查询成功。配置轮询另有专属连接，不与控制连接 mutex 争用。

## Audit WAL 格式、刷盘与恢复

可选 `audit.wal.enabled`，要求 MySQL enabled。每实例使用**独立的持久目录**；flock 防止两个进程共享同一目录。新建目录使用0700；已有目录必须由当前有效用户拥有且精确为0700，否则拒绝启动，不自动chmod；路径逐级以openat/O_NOFOLLOW检查，符号链接、非目录和`..`组件拒绝。文件0600/O_NOFOLLOW/CLOEXEC。部署需事先创建并持久化父目录路径，保证新WAL目录的父目录项不会在存储断电时丢失；本次验证是进程SIGKILL，不是硬件断电试验。WAL不含 Prompt/输出/密钥，只有最终审计和真实 usage。

每帧小端固定24字节头：

| 偏移/长度 | 含义 |
|---|---|
| 0 / 4 | magic `MGW1` |
| 4 / 4 | version=1 |
| 8 / 4 | JSON payload 字节长度，最大1MiB |
| 12 / 4 | CRC32（0..11头、16..23序列及完整payload） |
| 16 / 8 | 严格递增 sequence |
| 24 / length | JSON，含唯一 request_id |

段名 segment-20位序列.wal。段达到 segment_bytes 后轮转，单帧可超过段目标但受1MiB限制。WAL总帧字节由 max_bytes 限制；另有固定 lock、16字节 checkpoint/临时checkpoint及文件系统元数据开销。满额/ENOSPC/写失败采用明确的 **drop-new-batch + audit_dropped_total / wal_full_total / wal_errors_total** 策略，不阻断模型请求，不覆盖旧未提交记录。

业务线程 Finalize 只入有界内存队列，IO EventLoop 不写盘。spooler 最多 audit_batch 条 group commit：等待 sync_ms 组批，write全部帧，轮转时同步旧段，最后 fdatasync；只有成功后更新 durable_sequence、交给数据库重放。文件创建/删除/rename 后同步目录。写失败尝试截断回原已确认边界；无法安全回滚时置 wal_faulted，停止接受追加，避免把后续内容接到坏尾。

**Durability：API响应不等待WAL。sync_ms是名义组批延迟，不是最大崩溃丢失窗口。** 内存排队、线程调度、磁盘阻塞可能延长未刷盘时间；最坏可能丢失内存队列和当前未刷盘批次，队列/批次数量有界，无硬时间上限。只有已观察到 durable_sequence 推进的帧才承诺已调用并成功完成 fdatasync；底层设备/文件系统必须兑现该语义。没有将 write 或未刷盘数据称为持久化。模型延迟只包含内存入队成本，不包含同步fsync等待；磁盘成本在独立spooler及指标中体现。

启动同步扫描段文件，校验 magic/version/长度/sequence/CRC/JSON；最高段最后一个不完整头/体被截断并同步，前面有效帧保留。完整帧 CRC 错、内部段截断、序列缺口、checkpoint CRC 错均**拒绝启动并保留文件**，不静默跳过损坏审计。需要操作员从备份修复或隔离坏段，不可把不完整恢复描述成无损。

checkpoint是16字节：MGC1 + uint64 sequence + CRC32。MySQL 批次事务同时写 audit/usage并 COMMIT 后，写checkpoint.tmp -> fdatasync -> rename -> fsync目录，然后清理完全提交的段。数据库已提交而checkpoint未更新就崩溃时会再次重放，MySQL request_id主键幂等，最终仅一条。尚未提交批次永久保留、有限节奏重试，直到恢复/关闭，不沿用非WAL模式重试耗尽丢弃旧记录的策略。坏业务记录会阻止checkpoint继续前进（保留证据而非跳过）；该策略可能积压至磁盘上限，需要告警和人工修复。

恢复索引内存与 WAL 上限成比例；不是把所有payload加载内存，writer每次仅pread一个有界批次。读取时重新核验CRC。只有追加/读取/检查点需要WAL mutex，不在请求IO线程使用。

## 独立配置传播与观测

ConfigLoop 每 config_sync.poll_ms 通过独立MySQL连接读取权威 version/configuration/updated_at；与上游Probe线程分离。迁移002把updated_at提高到TIMESTAMP(3)。旧v1 schema仍可读取但时间精度只有秒，生产应执行002。只有版本更大且配置有效才Publish；失败/旧版/不变不替换快照，旧SSE保持shared_ptr。

/admin/status.config_sync与metrics暴露当前版本、最近观察到的权威版本、落后版本数、最近尝试/成功Unix毫秒、失败计数、传播延迟（数据库当前时间减配置更新时间）、最近1024次新版本观测的P50/P95/P99。传播样本用数据库时间避免网关间时钟误差，但不含查询返回后的线程调度；测试另外用客户端单调时钟实测A提交到B可见。

stale在从未成功或距离成功超过stale_ms时为true；MySQL不可用时不能知道最新权威版本，因此“versions_behind=0”不能证明没落后，必须结合stale。MySQL恢复自动重连/收敛；未承诺瞬时一致。管理员变更持锁时Publish仍须串行，这可能增加传播尾延迟，但不会混用快照。

## TPM与认证

TPM仍为显式预留、真实usage结算、未知usage不退款，超额形成债务；无可信tokenizer，**不承诺实际Token硬限额**。新增models[].max_completion_tokens是真实校验/转发策略：客户端超限400，未给输出上限时注入；n>1时检查总声明输出预算。context_tokens只限制声明总budget/输出上界，并校验输出策略不超过context；没有tokenizer，不能证明实际prompt+completion满足模型上下文，上游仍负责实际context拒绝。

每快照构建digest索引，认证查找无需线性遍历全部key。无效key失败计数按getpeername得到的Socket来源IPv4/IPv6分桶，容量source_capacity、每分钟failures_per_minute，过期桶清理，满容量保守拒绝无效key。达到阈值对无效认证返回429 AUTH_SOURCE_LIMIT；有效启用且未过期key始终可用，即使同IP已被攻击。仍需网关全局容量保护和边缘请求限流，不能把这项保护称为完整DDoS防护。

不信任X-Forwarded-For。反向代理后Socket来源是代理本身，因此外部来源限流由可信代理执行；有效Key仍不会被其他无效调用者锁死。管理key、Agent key、上游key不混用，管理API还应加管理网段/TLS限制，见安全部署说明。
