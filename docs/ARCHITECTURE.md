# 架构与线程模型

ModelGate 是独立 C++17 模型 API 网关。推理由外部 llama.cpp/OpenAI-compatible 服务提供；网关不下载权重、不调度 GPU、不编排 Agent。

```mermaid
flowchart LR
  A[Agent / API Client] --> N[Acceptor + IO Reactor\nHTTP parser / Connection]
  N --> W[普通 Worker\nProcess / Authenticate / Validate]
  N --> C[Control Worker\nAdmin / If-Match]
  W --> T[TrafficController\n三 scope 令牌桶 + 租约]
  T <--> R[(Redis)]
  W --> E[Execute / Router / curl]
  W --> S[Stream Worker\nExecute / curl SSE]
  E --> U[独立模型服务]
  S --> U
  E --> F[Finalize\nterminal CAS]
  S --> F
  F --> P[有界审计队列 → WAL spool → Writer]
  P --> D[(MySQL)]
  C --> D
  D --> Q[配置 Poll → immutable Snapshot]
  Q --> W
  Q --> C
```

## 线程与所有权

| 执行者 | 职责/等待边界 |
|---|---|
| main Reactor | accept，分配到 IO loop，信号停机 |
| IO loop | readv、HTTP 边界、连接/Channel/Buffer、send、超时扫描；不执行 Redis/MySQL/curl |
| work pool | Process 鉴权/ACL/预算/Acquire；非流式 Execute |
| control pool | 管理查询/事务，与普通请求队列隔离；control_timeout_ms 是排队时限 |
| stream pool | SSE Execute；不在 work pool 等待整个生成过程 |
| health / config / lease threads | 独立健康探测、配置轮询、Redis 续租；健康探测自身按上游串行 |
| spool / writer / logger | WAL fdatasync、MySQL 批量事务、异步日志 |

work、control、stream 是 `WorkThreadPool` 的三个独立实例；`IoThreadPool` 管理网络事件循环。

网络对象由所属 loop 持有，异步 callback 捕获 weak_ptr 或显式业务持有的 shared_ptr。fd 只在 loop 最终关闭，epoll 使用 fd+generation 避免旧事件击中新连接。loop 的 eventfd 队列承载 IO 回调；WorkThreadPool/Connection 队列承载业务任务，职责不同。

## 一条请求

`Acceptor::handleAccept → IoThreadPool::submit → Connection::read/drainFrames → HttpProtocol::parse → Task → WorkThreadPool → main.cpp handler → ModelGateService::Process → Authenticate/ACL/token policy → TrafficController::Acquire → Execute → UpstreamRegistry::Pick → UpstreamClient::Complete/Stream → Sink → Connection::sendRaw → runInLoop → Connection::enqueueEncoded → EPOLLOUT/send`。

SSE 的 Process 仍先在 work pool 校验并准入，随后投到 stream pool 的 Execute。Handle 是复用 Process 的同步嵌入入口。

请求按解析、鉴权、校验、准入、路由和上游调用推进，不保存无人读取的中间状态枚举。`Finalize` 通过 `RequestContext::Finish` 争取一次性收尾权限，随后根据 HTTP 状态和取消标志记录 COMPLETED/FAILED/CANCELLED/TIMEOUT。计数、Release 和审计只尝试一次。它不是远端 exactly-once，也不代表 socket/审计已经持久完成。

## 截止、取消与发送

首字节时间在 Connection 保存，完整解析后传入 HttpRequest.received_at；默认 10000ms 接收总时限从连接建立开始，滴流不能刷新。请求执行 deadline=首字节+request_timeout_ms，业务/stream 排队还受 queue_timeout_ms；控制队列受 control_timeout_ms。Redis 使用 poll 驱动非阻塞 hiredis，等待/连接/AUTH/SELECT/回复共用剩余时间。Redis DNS 只在构造时解析，运行时重连用缓存数字地址。

curl timeout 不超过剩余执行时间。sendRaw 的容量预占覆盖 pending callback、队列和 outBuffer，单块 16KiB，背压等待取绝对发送截止和慢读等待的较小值。整个响应发送截止为执行截止加固定 100ms 收尾宽限，IO 每 100ms 扫描，写回调也检查截止；不是硬实时调度承诺。排队超时不能再进入上游。

客户端断开、停机、续租失败或 steady 有效期过期使请求取消；curl progress/body/header 与路由/发送入口检查。HTTP 200/SSE header 提交后错误只能发送 event:error（若连接还可写），不改 HTTP 状态、不切上游重新生成、不伪造 DONE。租约释放表示上游/网关执行结束，发送缓冲仍可能待排空；这些连接继续受发送截止约束。

管理 DB 已执行事务在客户端超时后可能仍 COMMIT；需读版本确认结果。OS 调度、同步 MySQL/fsync 和上游服务器的取消响应不提供严格中断保证。

## 限流

见 [FINAL_AUDIT.md](FINAL_AUDIT.md)。RPM 速率 L/60 秒，容量 min(L,rpm_burst)，默认 burst=1；TPM 速率 L/60 秒、容量 L。三个 scope 是 global、Agent、Agent+Model；一个 Lua 全检查再扣减，ZSET 并发租约另行维护。local mutex 路径使用同一固定点 refill/refund/debt 语义。Redis 故障拒绝请求，不转本地放行。

## 配置与审计

MySQL control_state.configuration 是动态配置唯一权威，config_history 是历史快照，实体表是同事务投影；请求读 immutable Snapshot，不查实体表。Poll 是最终一致；旧请求留旧快照，节点失联继续 last-known-good，stale 可观察。配置总大小约束在 2MiB 内，为 MySQL 4MiB 单列读取界限留余量。

审计请求线程只入有界队列；可选 Spool→WAL fdatasync→Writer MySQL COMMIT→checkpoint rename+目录 fsync→删已提交 segment。主键 request_id 使重放幂等。API 不等待 fsync，未 durable 队列仍可能丢失，队列/WAL 满会计 dropped/full。

## 停机顺序

主 loop 返回→摘 Acceptor/监听→IO closeAllConnections→BeginStop→排空 work/control→service.Stop（join health/config/lease、排空 stream、停止审计 spool/writer）→关闭剩余连接/IO 回调屏障→stop/join IO。业务和 stream 排空时 IO 仍存活；不先销毁 loop。TTL 回收崩溃残留租约，持久 WAL 留待重启重放。


## 2026-12-12 指标与流观察语义

Work、Control、Stream 的 `modelgate_pool_*{pool="work|control|stream"}` 来自各自实例；`queued/capacity/threads/active` 是当前 Gauge，`queue_peak` 是进程内该队列全生命周期精确峰值（队列锁内更新，包含预热），`rejected/expired/started_total` 是 Counter。pool wait 在实际 submit 记录 `queued_at`，只计实际开始的任务；expired 不混入 started，execution 计 run 含抛异常耗时，不包含 onComplete。原 `modelgate_work_queue_size/active_workers/task_wait_*` 保留历史三个池聚合语义，旧 wait 仍从请求首字节算起，新增池指标应优先使用。

阶段指标均为固定桶全生命周期 Histogram，单位秒：`receive_to_process` 从客户端首字节到 Process，包含收包、解析和普通池排队；`quota_acquire` 包含 local/Redis 准入及失败；`upstream_connect/first_byte/first_body/total` 每次 curl attempt 分别来自连接、上游响应首字节（可能仅 Header）、首次 Body callback、完整 perform 时间（含 SSE 背压）。未连接/未收到对应字节的 attempt 不计入相应 first/connect 分布；total 计失败 attempt。旧 `upstream_latency_seconds_sum/count` 按完成的 attempt 配对，`upstream_requests_total` 另外表示开始次数，不能把在途尝试混进完成耗时的平均值。`response_enqueue` 每次 Execute Sink 耗时，包含 sendRaw 背压等待，不能当客户端接收时间。客户端性能脚本单独测响应头、首个非空 body 和完整读取时间。

桶上界为 0.1/0.5/1/5/10/25/50/100/250/500/1000/5000ms 和 +Inf；`_bucket` 累积，`_sum/_count` 全生命周期。多实例可聚合相同 bucket 后 histogram_quantile；同一时刻原子字段不是事务快照。`modelgate_request_latency_seconds` 保留最近 8192 终态样本的本地 Summary quantile，新增 lifetime sum/count 和 window_samples；不能平均多个实例的 quantile，也不能将它当 lifetime Histogram。Redis 原有分位为最近 4096 次 Borrow/Pipeline 的 Gauge，sum/count 则是各自 lifetime 尝试（一次 Pipeline 可含多个命令）。配置传播分位为最近 1024 样本。

MySQL `mysql_batch_seconds` 覆盖一个逻辑批次 START TRANSACTION 到 COMMIT/异常，包括连接重建，失败尝试也入桶；并非单请求可相加的同步延迟。audit queue size/peak/capacity 和 dropped 必须与 HTTP success 一起看。Writer 每子批至多 64 行、参数目标 256KiB；一个大于目标的单记录单独发送，与旧单记录大小行为一致；所有子批和 audit/usage 仍同一事务、主键幂等，COMMIT 后才 checkpoint。

SSE 仍逐 curl callback 透传原始字节，不做重新序列化。内部仅观察最长 64KiB 行和最长 64KiB 合并 data event，支持 LF/CRLF、跨 callback、多行 data、空 event/注释，提取合法 usage 与独立 DONE。clean HTTP EOF 时容忍最后 data 无换行；HTTP framing 截断即使已经看到 DONE 也失败。超大行/event 主动终止，未实现独立 CR 换行、BOM、EventSource reconnection、id/retry 状态机，不能宣称完整通用 SSE 实现。Content-Type 精确 media type（允许参数），冲突的重复 Content-Type 在提交前拒绝；相同重复值容忍。提交 200 后不重试。日志 response_committed 表示开始尝试提交 SSE Header（Sink 失败或部分入队也保守保持 true），不是确认客户端已接收。


Persistence 创建 spooler/writer 时采用构造异常清理：如果后续线程创建抛异常，Stop 唤醒并 join 已启动线程后再抛出，避免 joinable std::thread 析构 terminate。IO/Work 原有构造失败路径未改变，新增链接器注入测试确认。该测试依赖 GNU libstdc++ 的 thread-start ABI，只在 GNU 构建注册，不给生产加入故障开关。

## 最终性能收口的实现边界

本轮保留 Reactor、Connection 状态机、三业务池、Redis Lua、curl easy 和异步持久化架构。日志宏先检查固定运行级别，再求值消息表达式；开启的日志仍按原路径写入，鉴权/审计/配额不因日志级别改变。Connection 在 Task 初始化器检查消息后，将消息所有权移动到 run 回调，消除两个完整请求拷贝；run/expiry/completion 的认领和 weak_ptr 寿命不变。

SSE Body 在同一 curl callback 内用 memchr 查 LF 并批量追加有界 span，继续逐行调用原 Line/Event 观察器；64KiB 行和合并 event 上限、CRLF、跨 callback、usage/DONE、取消和透明字节转发保持。HTTP chunk 长度用 to_chars 写十六进制并一次预留字符串空间，避免每个 chunk 的 stringstream/locale 开销；不是合并或延迟流式事件。

非 WAL 审计 Writer 收到第一条后最多再等待 5ms 或等到 audit.batch 满，随后按原批次上限、同一事务和实际 COMMIT 执行。原实现队列非空就立即提交，在轻中负载下批次远小于配置的64条，造成大量 durable commit。这个有界合并只增加异步记录的等待，不让 HTTP 等数据库，也不改变 MySQL redo/binlog 或 WAL fdatasync 设置。停机时不再等待合并间隔，仍受原 shutdown_ms 预算约束。

Writer 独占最多8个 prepared INSERT 句柄，按完整 SQL（包括行数）复用。参数每次重新绑定；控制/查询语句不缓存，失败或断线先关闭全部缓存句柄再关闭 audit 连接，重连重新 prepare。所有 SQL 子批仍位于同一事务，audit/usage 主键幂等、COMMIT→checkpoint 顺序及单大记录行为不变。

审计新增 generated/enqueued/queue_full/after_stop/shutdown_dropped/wal_append_dropped/retry_dropped 计数与非WAL inflight Gauge。generated 是启用MySQL后调用Enqueue的次数，不含尚未进入Process的网络拒绝；enqueued 是成功进入内存队列的次数，write_success 是处理完成的记录数（含幂等重复及WAL恢复），不是 INSERT 新行数。队列满仍保留原可见丢弃策略；Stop 有丢弃时输出一次 audit_shutdown 元数据告警。静止且无恢复时 generated=enqueued+queue_full+after_stop；非WAL排空后 enqueued=write_success+retry_dropped+shutdown_dropped。并发采样不构成原子快照；WAL恢复记录另由 wal_recovered_total/pending/sequence 解释，不能把历史重放算本进程新事件。

这些计数用于解释损失，不构成无损审计架构。HTTP成功不等待审计durable；未入队/未fsync的事件在崩溃或掉电时可能丢失。WAL只承诺其 durable 范围内可重放，数据库提交未知时按主键幂等恢复。生产计费无损需要另定义同步接纳合同，本轮未改变现有HTTP语义来制造该承诺。

## 控制台与模型版本映射

`CMakeLists.txt` 在构建时嵌入 `console/` 静态资源。`ModelGateService::Process` 返回不包含机密的页面，运行时接口仍走 `ModelGateService::Admin`；控制端带认证和 `If-Match`，没有独立前端进程或配置缓存写入路径。`UpstreamRegistry::Pick` 对同一公开模型内符合健康、熔断和排除集合的实例做平滑加权轮询；重试不修改首尝试的权重状态。入站的公开模型决定准入与账本聚合；只有配置了 `served_model` 的实例在出站前改写模型名，SSE 提交后仍不得自动切换。
