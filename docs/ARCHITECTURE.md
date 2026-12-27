# 架构与线程模型

ModelGate 是独立 C++17 模型 API 网关。推理由外部 llama.cpp/OpenAI-compatible 服务提供；网关不下载权重、不调度 GPU、不编排 Agent。

下图是默认路径。可选 [DispatchQueue、推理压力路由、共享发送预算与任务关联](FIVE.md) 的边界见下文，均不代表模型服务器内部调度。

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
| work pool | Process 鉴权/ACL/预算；默认继续 Admit、Acquire、非流式 Execute |
| 可选 DispatchQueue | 队列准入和选取后执行 Admit；调度槽持续至结算，定时线程处理等候超时与取消 |
| control pool | 管理查询/事务，与普通请求队列隔离；control_timeout_ms 是排队时限 |
| stream pool | 同步 SSE Execute；异步流需要重试时在此重做意图提交 |
| 可选 curl multi / 完成线程 | 异步流连接、写入尝试与暂停；完成线程处理结果、失败分流和结算 |
| health / config / lease threads | 独立健康探测、配置轮询、Redis 续租；健康探测自身按上游串行 |
| spool / writer / logger | WAL fdatasync、MySQL 批量事务、异步日志 |

work、control、stream 是 `WorkThreadPool` 的三个独立实例；`IoThreadPool` 管理网络事件循环。

网络对象由所属 loop 持有，异步 callback 捕获 weak_ptr 或显式业务持有的 shared_ptr。fd 只在 loop 最终关闭，epoll 使用 fd+generation 避免旧事件击中新连接。loop 的 eventfd 队列承载 IO 回调；WorkThreadPool/Connection 队列承载业务任务，职责不同。

## 一条请求

`Acceptor::handleAccept → IoThreadPool::submit → Connection::read/drainFrames → HttpProtocol::parse → Task → WorkThreadPool → main.cpp handler → ModelGateService::Process → Authenticate/ACL/token policy → TrafficController::Acquire → Execute → UpstreamRegistry::Pick → UpstreamClient::Complete/Stream → Sink → Connection::sendRaw → runInLoop → Connection::enqueueEncoded → EPOLLOUT/send`。

普通 POST 带 [Idempotency-Key](API.md#普通-post-幂等与状态查询可选) 时，work pool 在鉴权、校验之后，进入 DispatchQueue 或 Admit 之前执行 `Persistence::ClaimClientRequest`（独立 MySQL 连接）。[006](../migrations/006_client_claim_lifecycle.sql) 中，新认领为 `owned`；绑定不删除，只有 `retryable` 可按作用域、指纹、原 `request_id` 条件轮换。每代使用新的随机 192 位请求 ID，唯一索引和状态条件隔离迟到收尾。INSERT 或单行轮换提交确认后才可准入，不因超时接管。启动不检查迁移；缺表或缺列时带键请求返回 503，无键不依赖该表。这与任务关联 v1 在准入后提交 `task_claims` 的事务不同，两种协议不能混用。

- 认领后的入队前超时、调度拒绝/排队过期、批处理或流式许可拒绝均在额度之前。`Acquire` 入口先撤销可重试证明（运行异常也可能触发队列过期回调）。仅预算/调用前截止、Redis 借池明确耗尽、本地扣减循环前或 Lua 写入循环前的 RPM、TPM、并发及批配额拒绝可恢复证明；Redis 必须精确返回 `[对应字符串, 整数 0]`。`Finalize` 一次性收尾，且无租约、无尝试时才按持有者将 `owned` 改为 `retryable`。
- 配额状态故障、重复租约、Redis 命令超时/断连/异常回包不构成证明。准入成功后，工作池满、无可用上游、意图写入失败、未发送、上游错误或超时都不再放行。MySQL 异常关闭连接，后续请求以主库唯一约束和当前状态为准；CAS 落败只读胜者，不自动竞争下一代。
- 只有正常成功、用量可知且额度结算确认，才随审计写入结案证据。审计/用量提交后再次核对成功审计、非空用量和可选账本确认，再按原 ID 将 `owned` 改为 `completed`；不延长旧截止时间。确认失败或缺失宁可不回收，不阻塞 WAL 检查点。API 的 `COMPLETED` 是审计成功，不等同于可回收。

SSE 默认在 work pool 校验并准入，随后投到 stream pool 的 Execute。可选调度在校验后、配额前接管；启用异步 SSE 且提供非阻塞输出回调时改走 StartAsyncStream。Handle 是复用 Process 的同步嵌入入口。

请求按解析、鉴权、校验、准入、路由和上游调用推进，不保存无人读取的中间状态枚举。`Finalize` 通过 `RequestContext::Finish` 争取一次性收尾权限，随后根据 HTTP 状态和取消标志记录 COMPLETED/FAILED/CANCELLED/TIMEOUT。计数、Release 和审计只尝试一次。它不是远端 exactly-once，也不代表 socket/审计已经持久完成。

## 截止、取消与发送

首字节时间在 Connection 保存，完整解析后传入 HttpRequest.received_at；默认 10000ms 接收总时限首轮从连接建立开始，复用时在上一响应排空、恢复读时重置；滴流不能刷新。请求执行 deadline 默认是首字节加 request_timeout_ms，v1 还受客户端绝对截止约束，业务/stream 排队还受 queue_timeout_ms；控制队列受 control_timeout_ms。Redis 使用 poll 驱动非阻塞 hiredis，等待/连接/AUTH/SELECT/回复共用剩余时间。Redis DNS 只在构造时解析，运行时重连用缓存数字地址。

curl timeout 不超过剩余执行时间。sendRaw 的容量预占覆盖 pending callback、队列和 outBuffer，单块 16KiB，背压等待取绝对发送截止和慢读等待的较小值。整个响应发送截止为执行截止加固定 100ms 收尾宽限，IO 每 100ms 扫描，写回调也检查截止；不是硬实时调度承诺。排队超时不能再进入上游。

客户端断开、停机、续租失败或 steady 有效期过期使请求取消；curl progress/body/header 与路由/发送入口检查。HTTP 200/SSE header 提交后错误只能发送 event:error（若连接还可写），不改 HTTP 状态、不切上游重新生成、不伪造 DONE。租约释放表示上游/网关执行结束，发送缓冲仍可能待排空；这些连接继续受发送截止约束。

管理 DB 已执行事务在客户端超时后可能仍 COMMIT；需读版本确认结果。OS 调度、同步 MySQL/fsync 和上游服务器的取消响应不提供严格中断保证。

## 限流

RPM 速率 L/60 秒，容量 min(L,rpm_burst)，默认 burst=1；TPM 速率 L/60 秒、容量 L。三个 scope 是 global、Agent、Agent+Model；一个 Lua 全检查再扣减，ZSET 并发租约另行维护。local mutex 路径使用同一固定点 refill/refund/debt 语义。Redis 故障拒绝请求，不转本地放行。

## 配置与审计

MySQL control_state.configuration 是动态配置唯一权威，config_history 同事务保留最近 64 版供回滚。请求读 immutable Snapshot；旧的四张实体投影已停写，不能据此鉴权或做运维判断，见[切换边界](DEPLOYMENT.md#配置投影停写)。Poll 是最终一致；旧请求留旧快照，节点失联继续 last-known-good，stale 可观察。配置总大小约束在 2MiB 内，为 MySQL 4MiB 单列读取界限留余量。

审计请求线程只入有界队列；可选 Spool→WAL fdatasync→Writer MySQL COMMIT→checkpoint rename+目录 fsync→删已提交 segment。主键 request_id 使重放幂等。API 不等待 fsync，未 durable 队列仍可能丢失，队列/WAL 满会计 dropped/full。

`request_audits` 与 `usage_records` 新记录同事务写入，分别按 `request_time` 和 `created_at` 查询。两边独立以 `request_id` 去重，没有外键；历史单边记录、不同时间和 NULL 用量不能靠另一边重建。`usage_attempts` 是派发前写入的逐次意图，一次请求可以有多条，也可能没有最终审计。

## 停机顺序

主 loop 返回→摘 Acceptor/监听→IO closeAllConnections→BeginStop→排空 work/control→service.Stop（join health/config/lease/load、停调度、排空 stream/batch、停止异步流、停止审计 spool/writer）→关闭剩余连接/IO 回调屏障→stop/join IO。业务和 stream 排空时 IO 仍存活；不先销毁 loop。TTL 回收崩溃残留租约，持久 WAL 留待重启重放。


## 指标与流观察语义

Work、Control、Stream 的 `modelgate_pool_*{pool="work|control|stream"}` 来自各自实例；`queued/capacity/threads/active` 是当前 Gauge，`queue_peak` 是进程内该队列全生命周期精确峰值（队列锁内更新，包含预热），`rejected/expired/started_total` 是 Counter。pool wait 在实际 submit 记录 `queued_at`，只计实际开始的任务；expired 不混入 started，execution 计 run 含抛异常耗时，不包含 onComplete。原 `modelgate_work_queue_size/active_workers/task_wait_*` 保留历史三个池聚合语义，旧 wait 仍从请求首字节算起，新增池指标应优先使用。

阶段指标均为固定桶全生命周期 Histogram，单位秒：`receive_to_process` 从客户端首字节到 Process，包含收包、解析和普通池排队；`quota_acquire` 包含 local/Redis 准入及失败；`upstream_connect/first_byte/first_body/total` 每次 curl attempt 分别来自连接、上游响应首字节（可能仅 Header）、首次 Body callback、完整 perform 时间（含 SSE 背压）。未连接/未收到对应字节的 attempt 不计入相应 first/connect 分布；total 计失败 attempt。旧 `upstream_latency_seconds_sum/count` 按完成的 attempt 配对，`upstream_requests_total` 另外表示开始次数，不能把在途尝试混进完成耗时的平均值。`response_enqueue` 每次 Execute Sink 耗时，包含 sendRaw 背压等待，不能当客户端接收时间。客户端性能脚本单独测响应头、首个非空 body 和完整读取时间。

桶上界为 0.1/0.5/1/5/10/25/50/100/250/500/1000/5000ms 和 +Inf；`_bucket` 累积，`_sum/_count` 全生命周期。多实例可聚合相同 bucket 后 histogram_quantile；同一时刻原子字段不是事务快照。`modelgate_request_latency_seconds` 保留最近 8192 终态样本的本地 Summary quantile，新增 lifetime sum/count 和 window_samples；不能平均多个实例的 quantile，也不能将它当 lifetime Histogram。Redis 原有分位为最近 4096 次 Borrow/Pipeline 的 Gauge，sum/count 则是各自 lifetime 尝试（一次 Pipeline 可含多个命令）。配置传播分位为最近 1024 样本。

MySQL `mysql_batch_seconds` 覆盖一个逻辑批次 START TRANSACTION 到 COMMIT/异常，包括连接重建，失败尝试也入桶；并非单请求可相加的同步延迟。audit queue size/peak/capacity 和 dropped 必须与 HTTP success 一起看。Writer 每子批至多 64 行、参数目标 256KiB；一个大于目标的单记录单独发送，与旧单记录大小行为一致；所有子批和 audit/usage 仍同一事务、主键幂等，COMMIT 后才 checkpoint。

SSE 仍逐 curl callback 透传原始字节，不做重新序列化。内部仅观察最长 64KiB 行和最长 64KiB 合并 data event，支持 LF/CRLF、跨 callback、多行 data、空 event/注释，提取合法 usage 与独立 DONE。clean HTTP EOF 时容忍最后 data 无换行；HTTP framing 截断即使已经看到 DONE 也失败。超大行/event 主动终止，未实现独立 CR 换行、BOM、EventSource reconnection、id/retry 状态机，不能宣称完整通用 SSE 实现。Content-Type 精确 media type（允许参数），冲突的重复 Content-Type 在提交前拒绝；相同重复值容忍。提交 200 后不重试。日志 response_committed 表示开始尝试提交 SSE Header（Sink 失败或部分入队也保守保持 true），不是确认客户端已接收。


Persistence 创建 spooler/writer 时采用构造异常清理：如果后续线程创建抛异常，Stop 唤醒并 join 已启动线程后再抛出，避免 joinable std::thread 析构 terminate。用链接器注入线程创建失败来测试。该测试依赖 GNU libstdc++ 的 thread-start ABI，只在 GNU 构建注册，不给生产加入故障开关。

## 热点优化

日志宏先检查固定运行级别，再求值消息表达式；开启的日志仍按原路径写入，鉴权/审计/配额不因日志级别改变。Connection 在 Task 初始化器检查消息后，将消息所有权移动到 run 回调，消除两个完整请求拷贝；run/expiry/completion 的认领和 weak_ptr 寿命不变。

SSE Body 在同一 curl callback 内用 memchr 查 LF 并批量追加有界 span，继续逐行调用原 Line/Event 观察器；64KiB 行和合并 event 上限、CRLF、跨 callback、usage/DONE、取消和透明字节转发保持。HTTP chunk 长度用 to_chars 写十六进制并一次预留字符串空间，避免每个 chunk 的 stringstream/locale 开销；不是合并或延迟流式事件。

非 WAL 审计 Writer 收到第一条后最多再等待 5ms 或等到 audit.batch 满，随后按原批次上限、同一事务和实际 COMMIT 执行。原实现队列非空就立即提交，在轻中负载下批次远小于配置的64条，造成大量 durable commit。这个有界合并只增加异步记录的等待，不让 HTTP 等数据库，也不改变 MySQL redo/binlog 或 WAL fdatasync 设置。停机时不再等待合并间隔，仍受原 shutdown_ms 预算约束。

Writer 独占最多8个 prepared INSERT 句柄，按完整 SQL（包括行数）复用。参数每次重新绑定；控制/查询语句不缓存，失败或断线先关闭全部缓存句柄再关闭 audit 连接，重连重新 prepare。所有 SQL 子批仍位于同一事务，audit/usage 主键幂等、COMMIT→checkpoint 顺序及单大记录行为不变。

审计有 generated/enqueued/queue_full/after_stop/shutdown_dropped/wal_append_dropped/retry_dropped 计数与非WAL inflight Gauge。generated 是启用MySQL后调用Enqueue的次数，不含尚未进入Process的网络拒绝；enqueued 是成功进入内存队列的次数，write_success 是处理完成的记录数（含幂等重复及WAL恢复），不是 INSERT 新行数。队列满仍保留原可见丢弃策略；Stop 有丢弃时输出一次 audit_shutdown 元数据告警。静止且无恢复时 generated=enqueued+queue_full+after_stop；非WAL排空后 enqueued=write_success+retry_dropped+shutdown_dropped。并发采样不构成原子快照；WAL恢复记录另由 wal_recovered_total/pending/sequence 解释，不能把历史重放算本进程新事件。

这些计数用于解释损失，不构成无损审计架构。HTTP成功不等待审计durable；未入队/未fsync的事件在崩溃或掉电时可能丢失。WAL只承诺其 durable 范围内可重放，数据库提交未知时按主键幂等恢复。如果要做到计费无损，需要让 HTTP 响应等待审计落盘，目前没有这样做。

## 控制台与模型版本映射

`CMakeLists.txt` 在构建时嵌入 `console/` 静态资源。`ModelGateService::Process` 返回不包含机密的页面，运行时接口仍走 `ModelGateService::Admin`；控制端带认证和 `If-Match`，没有独立前端进程或配置缓存写入路径。`UpstreamRegistry::Pick` 对同一公开模型内符合健康、熔断和排除集合的实例做平滑加权轮询；重试不修改首尝试的权重状态。入站的公开模型决定准入与账本聚合；只有配置了 `served_model` 的实例在出站前改写模型名，SSE 提交后仍不得自动切换。

## 来源与贡献

ModelGate 采用 [MIT 许可](../LICENSE)。网络层沿用并修改自我此前编写的 [EchoNet](https://github.com/whn121/EchoNet)，包括 Reactor/epoll、连接管理、缓冲区、线程池、Server 生命周期和信号处理。libcurl、hiredis、MySQL 等是第三方依赖，与这部分源码复用不同。

网关层新增 HTTP/1.1 请求解析、OpenAI 兼容非流式调用、模型路由、健康检查与故障摘除、SSE 分块转发、全局 RPM/TPM/并发配额、Prometheus 文本指标及相应配置和测试。旧 Agent 项目的工具治理、审批、任务 lease/reaper、审计链和 MySQL 任务状态机已移除；网关不运行 Agent 业务，也不负责推理。

网关层的实现与验证范围以 Git 历史、源码和测试结果为准；网络底座沿用并修改自我此前编写的 EchoNet，底座分工以 EchoNet 原项目记录为准。

### 网络层演进

EchoNet 和 ModelGate 的 Git 根提交相互独立。以下日期是提交日期，不是 GitHub 建仓时间。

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

网关后续改变了事件处理方式：[Channel](../src/Reactor/Channel.cpp) 收到 `EPOLLRDHUP` 时继续读剩余数据，[Connection](../src/Net/Connection.cpp) 在响应结束后检查已缓冲的下一条请求。若客户端已经关闭写端，完整请求仍可获得响应，不完整尾部不会转发。[TCP 回归测试](../tests/integration_keep_alive.py)同时核对响应正文、EOF 和上游实际收到的请求数，见[测试指南](TESTING.md)。

### 交付与验收记录

- **2026-12-10 首轮**：从 `main` 干净基线 `63137ae` 开始，保留 Reactor、Connection、EventLoop 和 HTTP 基础。`a605924` 引入鉴权、共享配额和持久化管理。Redis/MySQL 与双进程测试使用专用临时本地服务。报告见 `git show 8977cb1:docs/TEST_REPORT.md`，交付包的 `DELIVERY_MANIFEST.json` 记录最终提交和变更。
- **2026-12-10 第二轮**：从干净基线 `26c7aff` 开始，`3a06bff` 在原 Reactor、HTTP 解析、请求生命周期和上游/SSE 机制上加入 Redis 连接预算和 WAL 恢复；迁移 `092e2c5` 只提高配置时间戳精度。使用本机 Redis/MySQL 和两个网关进程验证。报告见 `git show 8977cb1:docs/round2/README.md`，归档清单记录全部提交和逐文件 SHA-256。后续 `b021b14` 涉及流量隔离、异步流与账本验证。
- **2026-12-14 复验**：WSL 从 `72def1f` 开始，保留已有的 SSE 故障回归和容量脚本改动。性能、故障和真实模型的实测范围见[复验记录](RELEASE_VALIDATION.md)。

[真实模型验收](REAL_MODEL_ACCEPTANCE.md)使用本机 llama.cpp 和 Qwen2.5-0.5B GGUF，与 Mock 压测分开。当前用法和限制见[部署](DEPLOYMENT.md)与[测试指南](TESTING.md)。
