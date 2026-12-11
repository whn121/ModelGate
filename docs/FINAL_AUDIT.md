# ModelGate 最终审计

> 本报告保留功能收口阶段（截至 `4508943`）的结论、源码位置和原始结果；后续工程清理与重新验收见 [CLEANUP.md](CLEANUP.md)。

日期：2026-12-11。用户已明确授权以当前仓库 `6446d20205183434f3c8d725bece49dbe63a4efc` 为基线，无需 ZIP。原始只读审计、失败复现和验证完整保留在 `docs/validation/final-audit-current/PRE_REPAIR_*.md`，本报告描述最终实现与关闭状态，不覆盖历史。

## 1. 基线和范围

初始分支 main，101 个受跟踪文件，只有 src/main.cpp 的开括号排版差异；未还原用户修改。初始 fetch 后本地/远端 main 同为 6446d20。没有发现 Python 可执行位变化：原 7 个可执行 Python 文件磁盘与 Git 都是 755；没有制造 chmod 提交。修复沿用 C++17/Linux LT Reactor、三个业务池、HTTP、curl、Redis、MySQL、SSE、配置快照和 WAL，没有微服务拆分、新中间件或大型前端。

本轮发现 **P0=0、P1=3、P2=7**：修复前是 6 项 P2，本轮额外确认原始 HTTP header 控制字符可被 trim 隐去，列 P2-07。原 3 项 P1 和 6 项 P2 均实施修复，新增 P2-07 也修复。固定窗口边界放量单列设计变更 D-01，不把已知算法取舍伪装成新崩溃缺陷。

源码定位以下按最终文件/函数给出；精确行号与受测源码指纹另见 FINAL_CHANGES 和验证清单。原始触发调用链及修复前行号仍在 PRE_REPAIR_AUDIT。

## 2. 问题关闭表

| ID / 等级 | 文件、函数与根因 | 修复与模块影响 | 复现/验证与最终状态 |
|---|---|---|---|
| P1-01 | RedisPool::Borrow/Connect/Pipeline 使用独立阻塞超时；Connection::sendRaw 每块重置等待；Process 只在依赖返回后检查 deadline | 非阻塞 hiredis+poll，借池/连接/AUTH/SELECT/命令共用剩余截止；firstByte→Task→Context→curl→发送绝对截止，发送仅固定 100ms 收尾宽限；接收/写/定时扫描关闭迟到连接 | 修复前 50ms 配置实测约 426ms；修复后 120ms 约 121ms、无迟到上游；池等待短截止、慢读 300ms 覆盖 5000ms 单次等待。**已关闭**，OS/DB/远端硬中断边界见下文 |
| P1-02 | Connection::read 只刷新 idle，parser 构造 HttpRequest 时间代替首字节；滴流长期占连接 | accept 起 receive_timeout_ms 总时限，记录 firstByte，100ms IO 定时扫描；不重写 Reactor | 修复前滴流 70s 后仍 200；修复后静默/头/body 250ms 左右关闭，合法分片通过。**已关闭** |
| P1-03 | Execute 对取消传 Report(false)，HALF_OPEN 被当成功关闭 | Report neutral 参数归还 half_active、保持原熔断，不清失败；取消/失租/请求 deadline 用中性结果；旧 epoch 仍无效 | neutral→HALF_OPEN 槽位归零、失败 OPEN、旧成功不关路、后续真成功 CLOSED；真实 OPEN/恢复演示。**已关闭** |
| P2-01 | local Acquire 未检查重复 ID，覆盖 map，释放一份丢另一份跟踪 | local 同锁检查/扣减/注册，独立 seen 去重；Redis 活 lease/seen key 分开；拒绝不占 ID，成功去重约 60s | 32 路同 ID 仅 1 次成功；重复/释放后重复拒绝；原并发拒绝后同 Context 重试断言保留。**已关闭** |
| P2-02 | local 过期 Release 仍退款，Redis 不退款 | local 同时检查租约 score 和 steady 有效期；两路径过期保留预留，不复活旧租约；连续桶无跨窗口退款歧义 | local/真实 Redis 过期 actual=0 仍无法重新申请满 TPM；旧 ID 不删新 lease。**已关闭** |
| P2-03 | UpstreamClient::Header 忽略合法 HTTP-date，Error 追加两个 Retry-After | 接受有界合法数字/HTTP-date；保留上游值时替换默认头；禁止透明 HTTP 错误重试 | 日期 429 不切备用、只有 1 个 Retry-After；保留已有数字用例。**已关闭** |
| P2-04 | Save 可累计大配置而 Load/Poll 单列读取上限 4MiB | 验证完整元数据大小，预留约 4KiB envelope；Persistence::Save 再限 2MiB；同事务快照/历史/投影不变 | 基线 7 次合法约 700KB 写成 4.9MB，重启 MYSQL_RESULT_TOO_LARGE；修复后第三次拒绝、版本不推进，重启/回滚/投影通过。**已关闭** |
| P2-05 | 架构文档写不存在 HandleStream、错误对象方法与 IO 停止顺序 | 按 Process→Acquire→Execute→Connection::enqueueEncoded 重画；描述 IO 最后退出 | 文档/源码入口和演示对照。**已关闭** |
| P2-06 | 响应/审计有 request_id，运行日志没有 | Finalize CAS 后输出一次 JSON metadata 终态日志，不含 key/prompt/output；增加有效 usage token counters、释放失败计数 | 实际响应 ID 在日志一次并有同 ID MySQL 行；KEY/ADMIN/Bearer 不在日志。**已关闭** |
| P2-07 | HttpProtocol::parse 先 trim 再验证 value，VT/FF 等可被去掉 | 原始 raw_value 先验证控制字符，再 trim OWS | VT、FF、NUL 新单测；保留已有 CRLF/重复头/TE/CL 全断言。**已关闭** |
| D-01 | 固定分钟窗在边界两侧可各放行满额，RPM=100 可约 200ms 内 200 次，TPM 同样重置 | RPM/TPM 改连续定点令牌桶，保留三 scope Lua 原子准入和独立并发租约；新增 rpm_burst 默认/范围/文档 | local 跨分钟/回拨；真实 Redis TIME 边界 20 次仅 1 成功、19 拒绝（RPM=100 burst=1）；TPM退款/欠账/TTL。**已实施** |

首次修复后全量发现的 rejected-ID 去重问题已修正，原失败日志保存；不是放宽旧断言。正式测试结果以 FINAL_VALIDATION 的最后完整运行计，TSan 不因环境错误改标 PASS。

## 3. 限流方案选择与严格语义

| 方案 | 边界/精度 | Redis 状态/代价 | TPM 预留结算 | 本项目结论 |
|---|---|---|---|---|
| 固定分钟窗 | 每窗精确；边界可近两倍 | 常数计数，容易解释自然分钟账 | 原窗口退款，长任务结算涉及旧窗口 | 原实现；不能以 TTL 消除突发，本轮替换 |
| 精确滑动日志 | 可约束任意 60s | 每请求日志、ZSET 清理 O(log n)，高流量内存更大 | 每记录预算和实际值要保留到对应窗口结束 | 若明确要求严格滑动上限才选；未实现 |
| 滑动计数近似 | 缓解边界但有权重误差 | 常数状态 | 退款到旧桶及权重需说明 | 不假称精确，未采用 |
| 令牌桶 | 连续 refill，无整分钟重置；显式 capacity 突发 | 每 scope 常数余额/时间，仍需并发 ZSET | 先预扣、后 refill+退款/欠账，跨分钟自然延续 | **采用**，对应平均速率与可控突发需求 |

RPM：配置限额 L，速率 L/60 秒，容量 min(L,traffic.rpm_burst)，默认 burst=1，范围 1..1000000。L=100 时空桶约 600ms 再放行一个；提高 burst 显式接受更大短时突发。TPM：速率 L/60 秒、容量 L，能接纳一个不超过分钟预算的大请求。限额 0 关闭该维度；所有三个 scope 都需通过。

**桶不是严格滑动 60 秒上限。** 任意 T 的准入费用包络是 capacity+rate*T；TPM 容量=L 时任意一分钟内仍可能接近 2L，这是持续 refill 与允许完整预算请求的明确合同，不再有分钟边界重置带来的不连续。若业务要求任意 60s 严格上限，应改精确滑动算法；不能给令牌桶贴错标签。

所有 token 用 60000 credit 定点整数表示，每毫秒补 L credit，避免小数累计；Redis TIME 为共享时间，local UnixMillis 同算法，stamp=max(now,last) 防回拨加币；bucket TTL 同时加上 last-now 的冻结差值，避免在时钟追平前过期重建。超过填满时间先直接置 cap，避免 elapsed*rate 无界乘法。rate 最大 INT_MAX，cap<2^47 credit；余额限制在 2^52 精确整数范围，极端欠债越界置 fault 且持久拒绝，不能溢出变正余额。真实系统时钟回拨没有修改；local 回拨及真实 Redis 注入未来 last-refill 时间后 TTL 保留冻结区间均已测。

TPM budget 必须正且 <=1e9；输出 cap/n 做一致性校验，但没有 tokenizer，低报不能阻止已经发生的真实推理。usage 只有 prompt/completion/total 非负、<=1e9 且和一致才可信。Release delta=actual-budget，先 refill、退款 capped，actual 高于预留形成负债阻挡后续准入；TTL 覆盖恢复到满加 60s，负债不靠固定 TTL 抹除。缺 usage/失租/未知回复保留预算；不是精准财务账本。

## 4. Lua 原子性、幂等和故障

Acquire 使用 **8 个 KEYS**：活 lease、3 对 bucket/ZSET、seen key；Renew 4 个；Release 同 8 个。所有 key 带 `{quota}`，prefix 不允许花括号注入。Acquire ARGV 为 id/ttl/budget/burst+三个三元限额；先验证状态/额度，再同一 Lua 写所有 scope。拒绝不扣额度；local mutex 路径保持相同扣费/退款/过期/去重语义。

192bit 随机 request_id 极低碰撞，不能由客户端覆写。活租约和约 60s seen 分开：Release 删除活 key 和 ZSET，不把释放记录冒充活 lease；同 Lease mutex/released 防重复退款。去重不是永久业务幂等，过期/重启后不承诺同 ID 永远不能重用。

脚本原子执行不等于错误回滚；类型/数值前置检查覆盖可预期错误，但 Redis OOM/ACL/运行时错误仍可能出现未知/部分写入。namespace 必须独占、ACL 正确，部署不能人工改 bucket 类型。Pipeline 不是事务，部分续租已成功但后续回复失败时整批按未知处理，保守取消可能误拒绝。

Borrow、连接、AUTH/SELECT、flush/read 共用绝对剩余时间；失败销毁 context/所有已持有 replies，RAII 归还 slot。Redis unavailable 返回 503，deadline 504；**不会自动切 local**。Redis enabled=false 的 local 是显式单进程部署，重启清状态。DNS 只在 RedisPool 构造解析，运行时重连复用数字地址；DNS 变更需重启，启动解析不在请求 deadline 内。

Acquire 网络结果未知时不透明重发；远端可能已经扣费，租约 TTL 清理并保留预留。这种保守误拒绝无法靠客户端网络分区凭空消除。Release 失败计数并依赖 TTL，超额实际结算在故障时可能无法补记；未宣称无损计费。

续租需要 key 和全部 ZSET score 尚活跃；过期不能复活。每批受维护预算限制，mutex 防 Renew/Release 交叉。Context 的 steady lease 有效期从请求发出前保守计算，Pick/curl/Sink 检查，失租取消不必等待下一轮扫描。TTL 不会杀死远端推理，Redis failover 丢写/进程暂停仍可短时超发；没有 fencing。Sentinel/Cluster 自动发现、MOVED/ASK、Redis TLS 均未实现，同 slot 只是脚本条件。

## 5. HTTP / RequestContext / 生命周期

真实链路：Acceptor→IO readv/parser→Task/work pool→Process→认证/ACL/模型政策→Acquire→Execute（SSE 移到 stream pool）→Pick/curl→Sink/sendRaw→IO send→Finalize/Release/审计。Finalize CAS 只让本地终态逻辑一次，不保证 Redis/DB/对端消费成功。

接收总时限 accept 起默认 10s，firstByte 固定，完整 body 到达后不会重置业务计时。queue_timeout 和 control_timeout 约束对应排队；request_timeout 从首字节计，Redis/curl/流队列共享；发送截止为执行截止+固定 100ms 收尾，IO 扫描周期 100ms，系统调度有容差。sendRaw 每 16KiB 预占整个发送链路字节，慢读等待不再每块延长总截止。正常 Response 已接受不代表 TCP/应用 ACK。

SSE 200 提交后仅用 event:error（若可发送），缺 DONE 为 truncated，绝不切换上游重新生成。客户端 FIN 是取消，通用 shutdown(SHUT_WR) 等待响应不支持。lease 释放时仍可能有输出缓冲，但连接继续有发送截止；并发配额表示网关/推理执行占用，不表示所有下载连接数。

TaskQueue 接受才转移所有权；拒绝由调用方收尾，worker 与 reaper 同锁取任务、回调锁外运行，每 10ms 扫描过期。stream/control/work 有界隔离，但共享 CPU/内存/Redis；不能称完全资源隔离。RequestContext atomic 状态/取消/终态/lease 时间，deadline 赋值后只读，usage 由执行线程更新；Snapshot 原子 shared_ptr，旧请求保留旧对象。Lease mutex 跨维护 Redis I/O，全局配额 mutex 不跨网络，无已知锁反转。

fd+generation 防同批次 fd 复用，weak_ptr callback 和延迟 pendingConnections 防回调对象失效。eventfd callback 队列用于 IO、业务 TaskQueue 用于 worker，职责未合并。stop 拒绝新跨线程 callback 并排空已接受 callback，IO 在 worker/stream/审计收尾后退出。同步 MySQL/fsync、OS 调度和远端取消不是硬实时中断；已开始的管理事务可能在客户端超时后提交，客户端必须重读版本确认。

## 6. 上游与重试

Pick 在锁内按 enabled/healthy/model/exclude 过滤，round robin；OPEN 到期 HALF_OPEN 有限探测，Report epoch 拒绝旧代报告，neutral 归还槽位但不判成功。MarkHealthy 仅改健康位，不关闭熔断。热更上游创建新 registry，旧请求留旧快照；仅 Agent/模型变更复用 router，避免无故清断路状态。

默认只重试无法解析/无法连接等连接前安全错误。HTTP 429/5xx 重试默认关闭；开启时接受已推理/重复费用风险，最终 usage 不是所有 attempt 的账单。合法 Retry-After 数字或日期阻止透明重试并单头透传；不在 worker sleep。每 attempt 受原 deadline，SSE committed 后不重试。

健康线程串行探测，每个约 500ms，可拖延后续探测；配置 Poll、lease 维护各自独立。当前 curl easy per transfer，没有持久的跨请求连接池，也不宣称已经优化 keep-alive。逻辑 model 不重写 provider model 字段，上游需接受同名 alias。

## 7. 认证与安全边界

Admin env key、Agent digest key、上游 env key 互相隔离。高熵 key 明文只在创建/轮换响应返回，快照/历史/DB 存摘要。Agent/key disabled/expired、ACL/模型状态检查在 Acquire 之前；有效 key 索引查询优先，无效来源失败 quarantine 有容量上限。peer 来自 getpeername，忽略 XFF；代理后共享来源限制由代理入口补充。

所有 /admin/ 子路由先鉴权；If-Match+实例 mutex+DB 行锁核对版本。unknown 顶层动态配置拒绝；agents/models 可保留 metadata，整体受大小上限，不能说所有字段严格白名单。URL/identifier/type/数值和 SQL prepared 参数校验，错误 body 标准化避免反射 provider debug；trusted admin 可配置任意上游，非多租户管理员 SSRF 隔离层。

配置更新对本实例新请求立即，对在途 SSE 不撤权；跨实例 Poll 最终一致，失联仍用旧配置且 stale 可观察。没有“全局即时禁用”的虚构保证。

原始 header 控制字符在 trim 前拒绝。HTTP 特性边界见 README/API：单请求 Connection:close、Content-Length 上传；无 keepalive/pipelining/TE/HTTP2。入站 TLS 由代理终止；上游 HTTPS 用 curl 默认校验证书；Redis/MySQL TLS 未配置。WAL 私有 0700 目录、0600 新文件、拒绝符号链接/不安全权限、flock 独占；日志/配置文件权限依赖部署 umask/用户。

## 8. 配置事实来源和事务

**保留 JSON 快照权威、实体表同事务投影。** control_state.configuration 是 Load/Poll 来源；config_history 是历史回滚内容；实体表目前没有请求业务读取方，保留 SQL 查询/索引/运维投影价值。人工修改投影不会改运行配置，应限制写权限，不删除既有表来制造“精简”。

Save 事务内 singleton 行锁/version check→权威 JSON→history→删除 absent/upsert 投影→COMMIT，之后 Publish。回滚创建新递增版本，不倒退版本号。多实例冲突 409，传播按 Poll；控制面 DB 出错拒绝写，数据面继续旧快照。总 Dynamic 2MiB 上限和验证 envelope 余量避免写成功后加载不了；升级已有大快照需先减小，不能自动裁剪。

## 9. WAL、持久化与可观察性

队列→Spool Append+fdatasync→durable Read→MySQL 两表 COMMIT→checkpoint.tmp fdatasync/rename/fsync dir→清段。durable 后 COMMIT 前 crash 重放；COMMIT 后 checkpoint 前 crash 重放重复但 request_id 主键 no-op。尾部不完整最终 frame 可截断，完整 CRC 错或内部缺帧拒绝启动，不静默跳过。

API 不等审计 fsync；内存/未 durable 数据在 crash/shutdown 超预算可能丢，audit_queue/WAL max_bytes 有界，满/权限/磁盘错误会计 dropped/full/errors。无 WAL 时有限 retries 后丢批；有 WAL 的 durable 未提交记录留待恢复。顺序是完成队列/sequence 顺序，不保证请求到达总序，查询按 request_time/request_id。不是每笔计费强 ACK。

请求终态日志只含 ID、主体/模型/上游、状态/错误和耗时；不记录 prompt、输出、密钥。usage counters 仅累加已取得有效 usage 的终态请求；缺失不填零假账。有 Redis pool/reconnect/renew/release、MySQL/WAL 积压/丢弃、配置版本/stale 指标。请求分位来自最后 8192 样本，Redis 最后 4096、配置最后 1024，floor((n-1)*p)，不是 histogram。上游名是受控 label，request_id 不作 label；WorkThreadPool 指标仍汇总三个池。

## 10. 收口边界

已完成定向修复，不追加非必要架构。演示、题库、源码、包的状态以 FINAL_CHANGES/FINAL_VALIDATION 和 DELIVERY_MANIFEST 为准。技术面试最值得讲的五点：三 scope 令牌桶和 TPM 欠账；租约续期与 fencing 边界；CAS/SSE 背压与截止；JSON 权威+事务投影+版本传播；WAL COMMIT/checkpoint 幂等恢复。

仍接受的边界：TPM 软预算、Redis failover 非强一致、异步审计可能丢失、撤权最终一致、MySQL/fsync 无强制实时取消、每连接单请求、缺内置 TLS/Cluster、默认 TSan 运行环境错误（兼容子进程条件下已全量通过）。它们没有伪装为已支持能力。适合作为可复现 C++/AI 后端主项目展示，不等于金融计费级零丢失服务或生产多地域认证。
