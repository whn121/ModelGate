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

RequestContext 状态：RECEIVED→PARSED→AUTHENTICATED→VALIDATED→ADMITTED→ROUTING→UPSTREAM_ACTIVE→COMPLETED/FAILED/CANCELLED/TIMEOUT。枚举用于观察，非强制逐边状态机。Finalize 的 terminal CAS 让计数、Release 和审计尝试只执行一次。它不是远端 exactly-once，也不代表 socket/审计已经持久完成。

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
