# ModelGate 架构与实现

> 以下保留第一轮架构记录。第二轮改变的并发、WAL、队列、配置同步和认证语义以 [第二轮文档](round2/README.md) 为准；第一轮原始验证输出继续保留。

## 定位与保留的基础

C++17 单服务模型接入与流量治理网关。保留 Socket/Buffer、Channel、EventLoop、Acceptor、Connection、IO/工作线程池及 HTTP 实现；没有另外启动一个网关进程。Agent 编排、工具调用、推理和 GPU/KV Cache 调度属于调用端或上游。

基线审查见 [REVIEW.md](REVIEW.md)。最终调用链如下，箭头中的函数是真实源码路径。

```mermaid
sequenceDiagram
    participant A as Agent
    participant M as main EventLoop
    participant I as Connection IO EventLoop
    participant W as WorkThreadPool
    participant P as ModelGateService
    participant S as SSE WorkThreadPool
    participant U as Upstream HTTP
    participant D as Persistence writer
    A->>M: TCP connect
    M->>I: Acceptor::handleAccept -> IoThreadPool::submit
    A->>I: HTTP bytes
    I->>I: Channel::handleEvent -> Connection::read -> drainFrames -> HttpProtocol::parse
    I->>W: enqueueTask -> WorkThreadPool::submit
    W->>P: main business handler -> Process
    P->>P: JSON parse, Authenticate, ACL, model, TrafficController::Acquire
    alt Non-stream
        P->>U: Execute -> Pick -> UpstreamClient::Complete -> curl_easy_perform
        U-->>W: Header/Body callbacks, bounded response, actual usage
    else SSE
        P->>S: stream_pool_.submit -> Execute
        S->>U: UpstreamClient::Stream -> curl_easy_perform
        U-->>S: Header/Body callbacks
        S->>I: sink -> sendRaw capacity reservation -> runInLoop
        I-->>A: enqueueEncoded -> flushSendQueue -> write/send
    end
    P->>P: Finalize CAS -> TrafficController::Release
    P->>D: bounded Enqueue audit record
    D->>D: prepared statements, transaction batch, MySQL commit
    P->>I: done -> finishResponse
    I-->>A: close after pending writes drain
```

## 线程与所有权

- 主线程运行监听 EventLoop，接收信号并发起停机。
- IO 线程只做 HTTP 解析、fd/Channel 管理、读写和回调调度。JSON 业务解析不在 IO 线程；Redis/MySQL/curl 均不在 IO 线程同步执行。
- 普通工作线程执行校验、认证、管理 API、同步非流式 curl。工作队列默认 128，有界；满时拒绝并关闭该连接。该层拒绝发生在业务上下文创建前，不产生业务审计。管理查询和正常请求共用此池。
- 独立 SSE 工作池默认 4 线程、32 个等待任务。慢流不占用普通工作线程。队列满返回 503；排队时间在业务和上游执行开始时检查，超时任务不再请求上游。此版本未提供独立的排队到期调度器，队列中的错误响应需等待任务被工作线程取出。
- 健康线程串行探测上游，同时轮询 MySQL 控制配置版本。独立租约线程每 `lease_ms/3` 续租，避免健康探测阻塞续租。
- MySQL 有两个固定角色的长连接：控制面连接（互斥保护）和审计写入连接（writer 独占），按需重连，限制连接数量为 2/进程；不是无界连接池。
- `Snapshot` 含完整配置和 router，用 shared_ptr 原子发布；上游配置未变时复用 router，避免 Agent/配额更新重置断路器。请求捕获一个快照，更新不销毁在用上游，也不混用不同版本字段。
- 异步 SSE task 捕获上下文、快照、租约和发送闭包。发送闭包持有 Connection；取消检查只使用 weak_ptr。Connection 的 fd/Buffer 仍只在所属 IO 线程操作。
- epoll 注册使用 fd + generation，丢弃同一事件批次中 fd 复用后的旧事件。

## 统一请求处理

`WantsStream/Chat/HandleStream` 三套路径被 `Process -> Execute -> Finalize` 替代。`Handle` 仅供同步嵌入/单元测试，同样调用 Process；服务网络路径直接调用 Process。

顺序：HTTP 校验 -> route/method -> JSON（一次）-> 结构和参数 -> Agent（一次）-> 模型 ACL -> enabled/路由模型检查 -> token budget -> 原子准入（一次）-> router Pick -> curl -> 响应 -> Finalize -> usage/audit -> 释放租约。

上下文含 request_id、agent_id、model、upstream_id、stream、开始/截止时间、原子状态、取消标记、准入标记、真实 usage、最终错误/HTTP 状态和审计标记。`Finish` 用 compare_exchange 认领终态，重复终结不会重复释放或记账。

```
RECEIVED -> PARSED -> AUTHENTICATED -> VALIDATED -> ADMITTED
         -> ROUTING -> UPSTREAM_ACTIVE -> COMPLETED / FAILED / CANCELLED / TIMEOUT
```

拒绝请求可从任意校验阶段进入 FAILED；未准入不释放并发；RPM/TPM 不按“并发释放”语义回退。所有进入 chat 业务处理的请求（含非法 JSON、认证失败、限流）获得随机 192 位 request_id 和最终审计。协议解析或工作池拒绝发生在该阶段之前。

## SSE、背压和取消

`curl_easy_perform` 和其 header/body/progress 回调在同一 SSE worker。合法 2xx + `text/event-stream` 响应头到达后才提交下游 SSE 头。非 2xx 在提交前转为普通错误。输出开始后绝不切换上游。流错误发送 `event: error`，不伪造 `[DONE]`；成功要求看到上游 `[DONE]` 且 HTTP 传输完整。支持常见 OpenAI 单行 `data: JSON` 格式；单行最多 64 KiB。

`Connection::sendRaw` 在构造跨线程回调前预留容量，计数覆盖尚未执行的回调、sendQueue 和 outBuffer，直到 `send(2)` 接受字节才扣减。数据分为至多 16 KiB 块。达到配置高水位后，worker 用条件变量等待低水位（高水位的一半），IO 线程继续发送；等待超过 slow_client_timeout_ms 就关闭连接，curl body 回调返回失败并停止读取上游。暂停同步 curl 回调即可对 upstream TCP 施加背压，无需引入 multi 线程接口。应用内有界，不代表内核 TCP 缓冲不存在，也不代表 Agent 应用已消费数据。

正常默认高水位 256 KiB，测试用 32 KiB。完整非流式响应仍受 response_max_bytes 限制；SSE 不累积整个流，只保存至多 64 KiB 的一行用于 usage/DONE 识别。

客户端 FIN 被视为放弃请求，或 Socket 错误/服务关闭使 alive 返回 false；无数据期间 curl progress 也检查取消，一般约一秒内响应。此 HTTP 服务不支持上传结束后 SHUT_WR、继续读取响应的半关闭用法。等待背压的 worker 在连接关闭时被唤醒。传输级完成后发送队列仍会排空；业务审计的 COMPLETED 代表上游完成且输出被发送链路接受，不保证远端应用已经读取完全部字节。

## 配额和 Redis

三个 scope：global、Agent、Agent+Model；每个 scope 同时支持 RPM/TPM/concurrency。缺省 Agent 配额与单独 overrides 由快照解析。内存后端在一个 mutex 下先校验全部 scope，再一次扣减。

Redis 使用 hiredis，三个 Lua 脚本在真实调用链内完成 acquire/release/renew。源码内嵌脚本无需手动初始化。Key 含可配置 prefix、共同 `{quota}` hash tag 和 Agent/model 摘要，不把原始密钥写入 Redis。该实现支持单 Redis；共同 hash slot 方便原子操作，但没有 Redis Cluster/Sentinel 自动发现验收。

- 以 Redis TIME 为准，RPM/TPM 为固定分钟窗口。边界两侧可能出现两倍一分钟额度的短时突发；不是滚动窗口。
- acquire 先清理到期 zset lease，再校验全部额度，通过后才递增计数、插入三个租约 zset 和唯一 lease key。
- lease key 保存 request_id，有 TTL；zset member 同样是 request_id，score 为到期时间。释放需匹配 lease ID，不做裸 DECR；旧 ID 无法释放新请求。
- renew 先检查 lease key 和所有未过期 zset member，再整体续期。不允许复活过期租约。续租失败取消请求。
- Redis 故障默认且唯一策略为 deny：新请求 503，不做隐式本地无限放行；已有租约释放失败靠 TTL 回收。进程崩溃 TTL 回收依赖到期时间；查询/下一次准入清理过期 zset。
- Redis 丢失全部内存状态后无法重建旧额度。恢复测试证明可重连，未证明故障期间额度连续性；生产应启用 Redis 持久化并选择合适的运维冗余。

TPM 是“预留 + 实际 usage 结算”，不是 tokenizer：有 TPM 限制时客户端必须提供 `modelgate_token_budget`，仅用于准入预留，转发前删除。真实 usage 存在时在原准入窗口内按 total_tokens 与预留差额结算（计数过期后不重建）；超额形成债务，后续准入被拒。没有 usage 时用量字段 NULL/unavailable，预留不退款，避免未知用量无限释放额度；预留从不写成真实 Token。RPM 通过准入即消耗、不退款，并发在终态释放。过期租约不再修改计数。

**限制：调用者低报 token budget 或上游实际 usage 超出预留时，当前请求可以超过 TPM；此版本没有模型 tokenizer 或可信输入 token 预检，不能宣称严格的实际 Token 硬上限。** TPM 验收证明多实例原子预留、真实 usage 结算与拒绝行为。对于不可信 Agent 的严格 Token 预算，需要接入对应模型的可信 tokenizer/上游预检，并强制足够预留。

## MySQL、审计和配置

迁移包含 agents、agent_api_keys、models、upstreams、request_audits、usage_records、control_state、config_history、schema_migrations。agents 的权限/配额和密钥摘要快照保存在 configuration；独立 key 表提供索引化认证元数据。模型/上游存配置 JSON，避免明文上游凭证，只保存环境变量引用。

管理变更通过 If-Match/version 乐观检查、SELECT FOR UPDATE 和事务修改控制快照及实体表；提交成功后才原子发布，失败保持旧配置。其他进程每个健康周期读取版本并原子更新：多实例控制配置是最终一致，不是跨进程同时切换。MySQL 启用时启动先读取持久化版本，首次引导才使用文件 metadata；数据库不可用时启动失败，避免误用过期身份。

变更动态范围：Agents/Keys、Models、Upstreams、全局配额和默认 Agent 配额。监听、线程、DB/Redis连接、缓冲、日志、超时、断路参数为启动配置；变更需重启。历史保留 64 版；回滚生成新版本。MySQL 关闭时管理状态仅驻留内存、重启丢失，API 返回 persistent=false。

writer 从有界队列最多取 audit_batch 条，参数化 SQL，在同一个事务写 request_audits 和 usage_records；主键 request_id 去重。批次失败关闭连接并整体重试，重试耗尽丢弃该批；队列满丢弃新审计并增加 audit_dropped_total，业务继续。MySQL 故障隔离业务，管理写入返回 503。查询只在普通工作线程，限制页大小、偏移和 7 天时间范围。

队列+在写批次均有界。关闭尝试在 shutdown_ms 内排空，超时丢弃剩余队列；正在执行的数据库调用/当前事务受 MySQL socket timeout 约束，shutdown_ms 不是强制抢占线程的硬期限。没有 WAL，崩溃和长故障都可能丢失审计；不能宣称零丢失。审计持久化指标可见失败、丢弃和积压。

## 上游故障治理

启用/健康/模型一致的实例按 round robin 选择。健康探测只更新 healthy，不清除 circuit。运行时 Report 根据连续失败阈值进入 OPEN，等待 open_ms 后通过业务请求进入 HALF_OPEN，限制 probe 数，成功 CLOSED、失败重新 OPEN。客户端取消不计为上游失败。

默认只重试 DNS/无法建立连接等明确尚未提交 POST 的失败；连接建立后的超时/传输失败不重试。429/5xx 默认直接返回脱敏错误并保留数值 Retry-After。开启 retry_http_errors 表示操作者明确接受可能重复推理/计费，仅在尚未输出且没有 Retry-After 时有限切换，最多 retry_attempts 次；已输出 SSE 不重试。HTTP-date 形式 Retry-After 未解析/转发，只有数值秒数支持。

## 可观测性与安全

/metrics 受管理认证保护（匿名 demo 除外）。请求、上游、断路、线程池、配额、Redis/MySQL、审计及发送峰值有指标。请求延迟 quantile 使用最近 8192 个完成请求的有界样本，非全局合并分位数；上游和 task wait 提供 sum/count。upstream 是受配置约束的 label，不把 request_id/agent_id 放进指标。

API Key 来自 OpenSSL RAND_bytes；SHA-256 摘要 + constant-time 比较适用于高熵随机 key，不是密码存储替代方案。Key 明文只在创建/轮换响应出现一次。入站 key 不转发；上游 key 仅从环境读取。认证失败按进程每分钟最多 120 次校验，达到阈值暂停认证直至下个窗口；这是有界的防暴力策略，也可能被攻击者用于短时拒绝服务，不是完整的源 IP 风控。

不记录 Prompt/输出、Authorization、API Key；上游错误体脱敏。上游成功体和 SSE 是透传，信任上游按 API 合约输出；不对任意生成文本做凭证内容扫描。管理独立 key，配置建议 chmod 600。此版本无入站 TLS，应在受信网络运行或由部署层终止 TLS。

## 关闭顺序

SIGINT/SIGTERM -> 主 EventLoop 停止 -> 注销 Acceptor/关闭监听 -> IO 线程关闭连接、唤醒发送等待者 -> BeginStop 禁止新业务、alive 取消 curl -> 普通工作池排空 -> service.Stop join 健康/租约/SSE 工作池并排空审计 -> drainClosingConnections/IO barriers -> IO pools stop/join -> 析构。SSE 工作池在 IO EventLoop 之前排空，避免异步回调访问已销毁 loop。
