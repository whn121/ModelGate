# ModelGate 最终轮审计：第一阶段只读结果

审计日期：2026-12-11。**这是当前工作区的修复前报告，不是最终交付通过声明。指定的 `ModelGate(8).zip` 尚未找到，基线身份待确认。** 不以 `/home/whn/ModelGate.zip` 或其他旧包代替。后续源码修复、最终验收、提交和发布应在基线确认后进行。

## 1. 实际基线与方法

- 工作目录 `/home/whn/ModelGate`，分支 `main`，HEAD `6446d20205183434f3c8d725bece49dbe63a4efc`，101 个受跟踪文件。
- 初始工作区只有 `src/main.cpp` 修改：3 处 lambda/if 的开括号换行，6 行增加、3 行删除；没有业务内容变化，审计未覆盖或还原用户改动。
- `git fetch origin` 最初因沙箱 `.git` 只读失败；获准重试成功。随后 `HEAD...origin/main` 为 `0 0`。本轮未提交、未 push、未改写历史。
- 最近提交：`6446d20` 文档精简；`8256d83` WAL 目录权限/拒绝任务回调；`8977cb1` 上轮验收；`092e2c5` 配置时间精度；`3a06bff` Redis 池/队列过期/WAL；`a605924` 治理请求链路。
- 搜索工作目录、`/home/whn`、`/tmp` 和常用挂载下载/桌面目录，没有找到指定 `(8)` 包。不据此断言文件在所有设备上不存在。
- 当前 Git 索引和磁盘中下列 7 个文件**均为 100755/755**，`git diff --summary` 没有权限差异：`scripts/bench_modelgate.py`、`scripts/demo_modelgate.py`、`tests/integration_bind.py`、`tests/integration_cli.py`、`tests/integration_failover.py`、`tests/integration_quota.py`、`tests/integration_stream.py`。它们恰好是索引中 7 个可执行 Python 文件，但未见目标压缩包，不能确认包内差异或内容相同。若目标包确实只是这些文件变为 644，CTest/`python3 script.py` 不依赖可执行位，应按归档噪声处理，不制造 chmod 修复提交。
- 审计读取实际 C++ 实现、头文件、迁移、配置、测试和脚本；历史 README/报告只用于比对文档。下文行号对应本次未修复工作区。
- 临时构建位于 `/tmp/modelgate-final-*`；原始证据和复现代码见 [validation/final-audit-current](validation/final-audit-current/)。独立复现不改应用源码，不删改历史测试。

## 2. 分级问题清单

当前确认 **P0 0 项、P1 3 项、P2 6 项**。P2-04 的触发链由源码确认，容量压力复现尚未执行。设计取舍和未验证部署场景单列，不计作已经发生的故障。

### P1-01 请求 deadline 没有贯穿 Redis 和响应背压

- 位置：`src/ModelGate/ModelGateService.cpp:418` `Process` 设置 deadline；`:615` 调用 `TrafficController::Acquire`；`src/ModelGate/TrafficController.cpp:76` 调用 `RedisPool::Command`；`src/ModelGate/RedisPool.cpp:22` `Borrow`、`:28` 固定 `pool_wait_ms`；`:54` `Connect`、`:60` 固定连接/命令 timeout；`src/Net/Connection.cpp:307` `sendRaw`、`:319` 每次固定 `outputTimeoutMs_`。
- 当前调用链：解析完成 → 工作队列 → Process → Redis 池等待/连接/AUTH/SELECT/EVAL → Execute 检查 deadline → curl → Sink → sendRaw 等待输出容量。Redis API 没有传入 RequestContext deadline；输出每 16KiB 可以重新等待一次。
- 触发：Redis 暂停或池满、认证/SELECT 慢，或客户端持续缓慢读取。整体剩余时间小于独立依赖超时。
- 影响：响应和工作线程占用可以突破 `request_timeout_ms`。超时后的 Acquire 还可能扣到 RPM/预算，随后才拒绝上游；不能把该配置称作端到端硬时限。异步 socket 排空也不等于推理完成时刻。
- 复现：**已复现 Redis 命令分支**。真实 Redis `CLIENT PAUSE 350 ALL`，配置 50ms，返回 504，实测 426.219ms。池等待和背压分支为源码确认，尚无本轮专门时限复现。见 `probes-unrestricted-rerun.log`；首次 socket 沙箱失败、夹具启动就绪失败均保留。
- 修复建议：Redis Command/Pipeline/Borrow 接受可选绝对 steady deadline，等待用两者最小值；连接、认证和每次 I/O 重新按剩余时间设置 timeout，过期不提交新命令。Acquire 后再检查取消/超时并释放。向 Sink/Connection 传同一响应 deadline，背压用 `wait_until`。Release/Renew 使用独立维护预算，不能因业务 deadline 已到而完全跳过回收。
- 验证：池满、命令暂停、冷连接/AUTH/SELECT 慢、50ms deadline 与长慢客户端；断言耗时上界容差、没有上游调用、配额不漏释放。响应最终传输时限应与推理完成时限分别定义。

### P1-02 入站持续滴流没有绝对接收时限

- 位置：`src/Net/Connection.cpp:39` `read`、`:88` 每次读取更新活跃时间；`src/Reactor/EventLoop.cpp:30` 每 5 秒空闲扫描、`:513` `checkIdleConnections`；`src/ModelGate/HttpProtocol.cpp:90` 创建 HttpRequest；`include/ModelGate/HttpRequest.h` 的 `received_at` 在解析临时请求构造时取时间。
- 调用链：accept → readv → NEED_MORE → 每次新字节刷新 idle → 直到完整请求才提交 Task/建立业务 deadline。
- 触发：客户端每隔不到 60 秒发少量头/body 字节，始终不完成请求。
- 影响：在 4096 个连接总上限以内可长期占用连接和缓冲区；业务队列过期机制还未介入。header/body 字节上限不能限制接收时间。
- 复现：独立实验发送未完成 Host 头，连续 70 秒每 10 秒补字节，最后完成请求观察服务响应；结果见证据日志。依据源码可以构造无限持续滴流，不能据单次实验声称验证无限时间。
- 修复建议：记录首字节时间，增加有默认值和范围校验的 header/body 接收总时限，在 loop 定时扫描中关闭超时未派发连接；需要时交给前置代理同时限制最低上传速率。不要将每次活动刷新当作绝对时限。
- 验证：静默连接、持续滴流、合法分片、较大 body、服务 shutdown，以及另一个正常连接不受影响。

### P1-03 HALF_OPEN 客户端取消被报告为探测成功

- 位置：`src/ModelGate/ModelGateService.cpp:768` `Execute` 的 `failure` 排除 cancelled/dead client；`:770` 无条件 `Report`；`src/ModelGate/UpstreamRegistry.cpp:93` `Report`、`:112` `failed=false` 关闭 HALF_OPEN 并清零失败次数。
- 调用链：Pick 进入 HALF_OPEN、递增 half_active → curl 被客户端取消 → failure=false → Report → circuit=CLOSED → Finalize(499)。
- 触发：半开唯一探测尚未得到有效响应，客户端断开或取消。
- 影响：没有成功推理证据就恢复全部流量；可让仍有问题的上游重新获得正常请求。
- 复现：**状态机已复现**。独立 C++ 程序执行实际 Report 参数后得到 `CLOSED, failures=0, half_open_active=0`，见 `invariants.log`。本轮未通过实际 HTTP 断连强制命中半开时机，后续测试应覆盖。
- 修复建议：Report 使用 success/failure/neutral 三态；neutral 归还 half_active，但不把 HALF_OPEN 判成功、不清零失败。若选择退回 OPEN，应有明确的重新探测延迟和 epoch 规则。
- 验证：半开成功、失败、取消、deadline、多个 probes、旧 epoch 迟到报告；保证槽位归还且取消不关闭断路器。

### P2-01 本地重复 Acquire 与 Redis 语义不一致

- 位置：`src/ModelGate/TrafficController.cpp:12` Lua 拒绝重复 key；`:103` 本地路径没有重复 ID 检查；`:146` 覆盖 scope lease；`:151` 覆盖 `leases_[id]`；`:167` 任一 Release 删除该 ID。
- 触发/影响：对同一 RequestContext 调两次 Acquire，未配置并发限制时两次通过；RPM/TPM 扣两次，但只跟踪一份并发。释放第一份后第二份未 released，却无续租跟踪。HTTP 当前每请求只调用一次，因此不提升到生产正常路径的 P1。
- 复现：**已复现**，输出 `local_duplicate_acquire_accepted=1`、`tracked_after_first_release=0 second_released=0`。
- 建议/验证：本地 mutex 下先检查 ID，拒绝 `DUPLICATE_LEASE`，并将本地扣减和跟踪注册置于同一临界区。增加串行/并发重复 ID、失败不扣费、两份 Release 的测试。

### P2-02 租约到期后本地/Redis TPM 结算不同

- 位置：`src/ModelGate/TrafficController.cpp:33` Redis Release 要求 lease key 尚存；`:188` 本地 Release 只检查 map 中 ID 和窗口，没有验证 expiry。
- 触发：Acquire 后超过 TTL，未执行 Renew，也没有新 Acquire 主动清除同 scope，再执行 actual=0 的 Release。
- 影响：Redis 保留预留，local 会退款；同一请求序列结果取决于 backend。正常 LeaseLoop 降低概率，暂停进程/测试接口可触发。更重要的是，过期后真实 usage 的超额无法可靠补记，TPM 不能作强计费边界。
- 复现状态：源码条件确定，本轮独立到期退款对比 **NOT RUN**；不能拿已有普通 Release 测试代替。
- 建议/验证：确定到期不退款的共同语义，在 local 检查过期；跨窗口 Release、续租延迟、Redis 结果未知和重复释放均测试。若业务要求结算不依赖活租约，应单设有幂等标识的结算记录，不盲目延长并发租约。

### P2-03 Retry-After 只识别数字，HTTP-date 被忽略

- 位置：`src/ModelGate/UpstreamClient.cpp:140` `Header` 只接收全数字且 <=64 字符的 Retry-After；`src/ModelGate/ModelGateService.cpp:779` `Execute` 在 retry_http_errors=true 且 retry_after 为空时重试；`:805` 标准化错误时原来的 Error 会先插入默认 Retry-After，再追加上游值。
- 触发：上游 429/503 使用合法 HTTP-date；或者数字 Retry-After 产生重复响应头。
- 影响：启用不安全 HTTP 重试时，合法退避信息会被忽略，可能切换到其他上游重复推理。数字分支可能同时产生默认和上游两个 Retry-After，消费者行为不一致。默认 retry_http_errors=false，不影响默认安全重试。
- 复现状态：源码确认；本轮只运行已有数字 Retry-After 用例，HTTP-date 和重复响应头专门断言 **NOT RUN**。
- 建议/验证：保存经过 CRLF/长度校验的合法日期或数字，看到合法 Retry-After 就停止透明重试，明确是否只是透传而不在 worker sleep；用替换而非追加保证一个头。测试日期、数字、非法值、大小写和 SSE 提交前后。

### P2-04 动态配置累计容量缺少可加载上限

- 位置：`src/ModelGate/ModelGateService.cpp:1044` 只限制单次 body，`:1173` 累计追加，`:1206` Save；`src/ModelGate/ModelGateConfig.cpp:201` 校验类型而不限制总集合/额外 metadata；`src/ModelGate/Persistence.cpp:158` `Execute` 单列结果超过 4MiB 抛异常；`:180` Load 和 `:202` Poll 读取全量 JSON。
- 触发：有管理权限者用多个合法的小请求累积 >4MiB configuration。
- 影响：事务可能保存成功，但其他实例 Poll 无法加载、重启 Load 无法启动；即使未到该值，全量重建 key_index/镜像表和线性校验也限制控制面规模。不是外部匿名权限绕过。
- 复现状态：读写不对称由源码确认；容量压力/MySQL 写入复现 **NOT RUN**，不能声称已观察到重启失败。
- 建议/验证：在事务前限制规范化 Dynamic JSON 字节数和集合大小，留出 MySQL 返回上限余量；限制未知 metadata 或明确保留策略。测试多次小写跨越总上限时拒绝且版本不推进、重启可加载、投影不变。

### P2-05 架构文档引用不存在的链路和错误停机顺序

- 位置：`docs/ARCHITECTURE.md` 请求路径写 Handle/HandleStream 和 EventLoop::enqueueEncoded；实际主入口 `src/main.cpp:96` 调 Process，流任务 `ModelGateService.cpp:646` 调 Execute，enqueueEncoded 属于 Connection。文档写先停 IO 再排空业务，实际 `Server.cpp:132` 起在 IO 存活时取消连接、排空 worker/service 后才停 IO。
- 影响：面试描述与真实代码相悖；把“先并发租约再 RPM/TPM”写成分步操作，掩盖一个 Lua 的统一准入。
- 复现：逐函数对照已确认。
- 建议/验证：仅修文档，请求图改成 Process→Acquire→Execute；停机按源码列出，检查所有图中函数存在。无须重构正确实现。

### P2-06 请求 ID 没有进入运行日志

- 位置：`ModelGateService.cpp:827` Finalize 生成审计记录；`:867` request_id 进入审计；成功/失败响应带 X-Request-Id；`src/Logger/AsyncLogger.cpp` 和网络日志只有 fd、通用错误，没有请求级结构化终态日志。
- 影响：可按响应 ID 查数据库审计，但 MySQL/WAL 排队或丢弃期间不能按 ID 追踪普通日志；不符合“日志、响应、审计贯通”的完整表述。
- 复现：搜索实际 log 调用和 Finalize 路径确认。
- 建议/验证：Finalize 增加仅含 request_id、agent/model/upstream、状态、耗时和错误码的单条终态日志，不记录 Prompt/模型输出/Authorization/完整 key。并发正常、拒绝、取消测试检查每 ID 恰好一次，敏感字段缺席。

## 3. A：限流算法、额度与租约

### 固定窗口的准确语义

Lua 用 Redis TIME 的毫秒时间 `floor(now/60000)`，local 用 UnixMillis；不是滑动 60 秒。RPM=100 时 12:00:59.900 放行 100、12:01:00.100 再放行 100，约 200ms 内可放行 200。是否真的发得出取决于并发/worker/上游能力，但限流算法允许。TPM=10000 时同样可在边界两侧分别预留 10000。TTL 清理无助于阻止这个突发。

| 算法 | 边界、精度 | Redis 成本/内存 | 多 scope 原子性 | TPM 预留和恢复 | 可解释性 |
|---|---|---|---|---|---|
| 当前固定分钟窗 | 边界约 2 倍突发；分钟内计数准确 | 每 scope 少量 hash 字段 + 每活请求 ZSET/lease | 单 Lua 两段检查/扣减 | 按准入窗口结算；缺 usage 保留预算；依赖幂等 lease | 对应自然分钟账本，易解释 |
| 精确滑动日志窗 | 任意 60 秒上限，毫秒粒度 | 每个请求时间/预算记录；O(log n) 清理；需限制日志大小 | 同一 slot 可单 Lua，删除开销随流量 | 对窗口内预留逐条结算，跨窗口结果和历史到期策略更复杂 | 严格，但账本/清理成本更高 |
| 滑动计数近似 | 缓解边界，仍有分布近似误差 | 两个时间桶，O(1) 状态 | 单 Lua 可行 | actual 应返还哪个加权桶需定义 | 要解释误差，不能宣称精确 |
| 令牌桶 | 容量 C 的显式突发，速率 L/60；任意 T 可放行 C+rT，不是严格滑动上限 | 每 scope token/time 常数状态，仍需并发 ZSET | 单 Lua 可行 | 退款前先补充，退款 capped；低报形成欠债，TTL 不得抹掉负债 | 能解释平均速率与突发容量，但不是自然分钟 quota |

**本轮建议保留固定分钟 RPM 和 TPM**，不在收口时把账户契约改成平滑速率。理由是当前需求为共享分钟配额 + 可追溯预留结算，并发租约和有界队列另做保护；没有证据表明需要为上游提供平滑整形。接受边界突发，部署时配合 max_concurrency；依赖方若要求任意 60 秒硬上限，当前方案不满足，应选精确滑动窗，而不能声称换成容量=RPM 的令牌桶即可解决。如果后续需求是限制平均速率且允许确定突发，可用令牌桶并单设容量，TPM 是否改桶需重新定义退款/欠债契约。此处没有实施令牌桶，没有新增 bucket 配置，也不声称有时间回拨/浮点算法验证。

### 预留/结算及异常

- 每次成功准入在三个 scope 同时增加 RPM=1、TPM=budget，并登记相同随机 lease ID；所有限额为 0 的维度也有计数维护。
- Lua 第一轮只主动删除过期 ZSET 成员并检查 RPM/TPM/concurrency，第二轮才扣计数和加租约。某 scope 被拒绝时没有业务配额部分扣减；第一轮的过期清理不是扣费。**Redis Lua 原子执行不提供运行时错误回滚**：若运维写入错误类型/计数溢出导致第二轮报错，可能留下部分写入；namespace 必须独占。未验证 OOM/ACL 在脚本中途失败，不能作强一致事务承诺。
- 有 TPM 限制必须显式正 budget。output cap 与 n 校验能挡住部分低报，但没有 tokenizer，Prompt 和上游真实输出不保证在预算内。模型 policy 可以注入默认输出 cap；没有 cap 的其他上游仍可能消费更多 token。
- actual 合法时以 `actual-budget` 结算；超过预留可使该分钟用量超限，只阻挡后续准入，不回滚已发生推理，也不从上游收回费用。低报不能被称为硬预算约束。
- usage 必须同时含非负 prompt/completion/total、各 <=1e9 且和一致。没有有效 usage 时 actual=-1，不退款、不伪造 token；上游错误、超时、断连通常同样保留预留。SSE 在取消前已捕获有效 usage 时可结算已有 usage。
- Release 使用准入 window，不给完成分钟退款；local 若已换窗则不调整当前窗，Redis 只改旧字段。跨窗不会给当前分钟充值。旧窗口也不追溯拦截新分钟，因此它不是跨分钟未完成预算池。
- Release 的 l->mutex/released 让同一个 Lease 对象幂等；Redis GET/DEL 使远端成功释放幂等。Release 失败不重试，租约 TTL 回收，预算保留；低报 actual 的补记可能丢失，当前无释放失败专门计数。
- request_id 来自 OpenSSL RAND_bytes(24)，192bit 随机，无客户端覆写；跨进程冲突概率极低，不宣称数学绝不冲突。重复 Acquire local 问题见 P2-01。
- Renew 每 cycle try_lock、每 lease try_lock，bounded pipeline；仅 key 和所有 ZSET score 都活跃才整体续租。失效/Redis 失败设置 ctx.cancelled。LeaseLoop 与健康/配置线程分开，不被串行健康探测直接阻塞。
- 多批次 renewal 总时间可能超过 TTL，网络抖动可误取消；原请求不可能被 Redis TTL 强制终止。租约过期至 curl 观察取消存在时间差，其他请求可获得槽位，故这是故障时有界回收机制，**不是对上游执行的 fencing**。Redis 主从切换丢写/恢复后缺 key 也可造成临时并发超发。尚未验证主从切换，不声称强一致配额或 exactly-once 计费。
- counts TTL 180s、ZSET TTL=2*lease_ms、lease key TTL=lease_ms；准入主动删除 score<=now；Renew 不复活到期 lease。HDEL 只删除 win-2 两个字段，历史字段清理不是完整时间扫描，长活跃且间歇访问可留旧字段；不会约束当前分钟。TIME 回拨可退回旧窗/延长实际租约寿命，未防御。
- 所有 7 个 Acquire/Release KEYS、4 个 Renew KEYS 含同一 `{quota}` hash tag；prefix 校验不允许用户注入括号，ARGV 为 id/ttl/budget+3*3 限额，循环索引匹配。所有 scope 放同一 slot 是原子性与热点的取舍。
- **未实现 Redis Cluster 客户端**：hiredis 不自动处理 MOVED/ASK/节点发现，Connect 每次 SELECT，Cluster 对非 0 DB 不兼容；hash tag 正确不等于端到端支持 Cluster。也没有 Sentinel/TLS。

## 4. B：生命周期、共享访问与停机

实际主链：`src/main.cpp:96 Process` → PARSED → AUTHENTICATED → VALIDATED → Acquire → ADMITTED → ROUTING/Pick → UPSTREAM_ACTIVE/curl → Finalize。状态是可观测枚举，并不是逐边强制校验的状态机。

| 阶段 | 主要退出 | 租约/结算 |
|---|---|---|
| HTTP 解析/业务池排队 | 协议 400/413、队列满/超时 503、断连 | 尚无 RequestContext/Acquire；不写聊天审计 |
| Process 建立 ctx 后 | shutdown、JSON/参数、认证、ACL、模型不存在、预算拒绝 | reject→Finalize(nullptr)，有聊天审计尝试 |
| Acquire | Redis unavailable、RPM/TPM/并发拒绝 | 不进入 active；ctx 失败终态 |
| stream 排队 | full 或 deadline | Finalize(lease)，归还 active/stream_active；expiry 回调随后释放其任务完成权 |
| Execute | queue/deadline/cancel、无可用上游、curl/SSE/HTTP 错误、正常结束、异常 | 正常控制流都到 Finalize(lease)；Done RAII 调 done |

Finalize 先 terminal CAS，只有赢家减少 active、Release、入审计队列。第二次调用不会二次结算。terminal 仅保证这段控制逻辑最多一次；不保证 fd 已传完响应、Redis 结算成功、审计已落盘。内存耗尽等异常不属于有保证的业务恢复；Finalize 自身不是 noexcept，不能把所有异常情况下都释放成功写成绝对承诺。

cancelled/state/terminal 是 atomic；deadline/start 在准入发布前赋值后只读；usage、model/upstream/error 由请求执行线程串行处理，renew 只写 cancelled。Snapshot 用 atomic_load/store shared_ptr，旧请求保留配置/router 生命周期；history 发布/管理回滚受 admin_mutex。Lease released 由 lease mutex 保护，leases/local 由 controller mutex 保护；Renew 先快照后锁 lease，Release 先 lease 再 controller，没有反向持锁等待 lease 的路径。每个 lease 锁会跨 Redis I/O，Release 可能等正在执行的 Renew，控制器全局 mutex 不跨网络。

TaskQueue tryPush 拒绝保留调用方所有权，WorkThreadPool 不替调用方执行拒绝回调；Connection 对 accepted task 的 onComplete 驱动 taskRunning 归零。队列 reaper 每 10ms 扫描过期，回调在队列锁外运行，worker pop 与 reaper 通过同一 mutex 竞争，避免同一 Task 被两者处理。回调自身可能阻塞，10ms 是扫描周期不是严格响应上界。

SSE 先在普通池做验证/Acquire，再移到 stream_pool；control_pool 独立。长流不会占住普通 worker 的整个生成过程，但共享 CPU、Redis、网络和内存，不是完全资源隔离。sendRaw 16KiB 分块，在捕获 runInLoop 字节前预占 outstandingBytes，高水位涵盖 pending callback/queue/outBuffer，IO 继续排空，慢读超时关闭并取消 curl。成功 sendRaw 是排队/写入接受，不代表对端应用已消费。

SSE header 一提交则 HTTP 状态固定 200；错误用 event:error + chunked 终止（若链路仍可写）；断连不保证能传达错误；不透明重新生成被禁止。缺少 [DONE] 判 truncated，不假造成功。租约 release 时 socket 可仍有 buffered 输出，这里的并发含义是网关执行/上游推理占用，不是所有客户端正在下载的连接数。

实际停机：主 loop 返回 → Acceptor/监听关闭 → IO loops closeAllConnections → BeginStop → work/control pool 排空 → service.Stop 加入 health/config/lease 线程 → stream pool 排空 → Persistence.Stop 刷 WAL/写审计 → IO 屏障/关闭 → stop/join IO。该顺序保留到业务/SSE 结束为止的 loop 生命周期。lease 线程先停、流取消后稍后释放，依赖 TTL 保底；不是无限等待全部外部服务。MySQL/Redis 同步调用和文件系统 fsync 可超过配置的排空预算，shutdown timeout 不是 kill watchdog。

TSan 未完成有效全量运行，故并发访问结论为静态审查和已通过测试范围内成立，不是无竞态证明。Connection fd 的跨线程错误日志读写、异常构造/线程创建失败的资源兜底需要进一步故障注入，不以猜测列作已复现 P1。

## 5. C/D：路由、重试、健康检查与 Redis 池

- Pick mutex 下过滤 enabled/healthy/model/exclude、round robin 候选，OPEN 等待 open_ms 后 HALF_OPEN，half_active 限 probe 数。Report epoch 拒绝开路后旧报告，MarkHealthy 只改 healthy，不直接把 OPEN 改 CLOSED。客户端取消的错误成功归因见 P1-03。
- 安全重试仅 curl 的无法解析 host/proxy、无法 connect；发送后 reset/timeout 不在 Safe 中。连接建立失败与响应失败有区别，但一般 Error 文本 `UPSTREAM_CONNECT_ERROR` 也覆盖非 committed 的其他传输错误，不应仅看该错误名推断请求未到达上游。
- 默认 retry_http_errors=false。显式打开后 429/5xx 也许已经触发推理/扣费，且最终只记录最后一次路由/usage，不能给计费幂等承诺。没有 provider idempotency key 或 attempt 账本。即使 SSE 未发字节，上游 POST 也可能执行过；只在连接前安全错误默认重试。
- committed 后决不 continue 切上游；流 headers 检查 content-type，解析限长 SSE 行，只收 usage/DONE，透明转发其他数据；非流式作为代理转发成功 body，不验证所有 OpenAI schema。
- UpstreamConfig 从快照复制，热更重建 router 时旧请求继续旧 router；只改 Agent/模型配置时复用 router，避免清空断路状态。主动探测 serial，每个最多约 500ms，一次慢探测会推迟后续上游和该轮 health，配置轮询在线程/连接上独立，续租也独立。未实现并发 health probe，不为名义性能改架构。
- Redis Slot 只供一个 borrower 使用，Borrow/Return mutex+CV，RAII Return。Connect 错误/缺密码/AUTH/SELECT 失败会使 Pipeline 走失败分支，free context 并设 nullptr；下次可重建。不能只看到 Connect 的 early return 就误判它被永久错误复用。
- Pipeline append/get replies 逐个管理；收到 Redis error 后结果整体丢弃，所有已持有 redisReply free，context 销毁防止未读残留污染下一次。调用方不能分辨部分命令已执行，Renew 因而可能保守取消已经续成功的请求。这是未知结果故障语义，不是“整个 pipeline 事务回滚”。
- Command 成功依赖完整响应；脚本返回值还由 TrafficController 校验。连接池耗尽报 REDIS_POOL_EXHAUSTED、数据面 503；不会隐式转 local 放行。deadline 缺口见 P1-01。hiredis 普通 I/O timeout 和 DNS/系统调度不提供严格实时保证。

## 6. E：认证与管理安全边界

- /admin/ 在 Process 统一进入 Admin，所有子路由先比较管理 env key，创建/轮换用随机 mg_ key，只在响应返回明文；快照、MySQL、历史存 SHA-256 digest。管理 key 不自动成为 Agent key，Agent key 不获得管理权限。
- 轮换在一次 Dynamic 配置修改中禁旧加新，MySQL 同事务 COMMIT 后 Publish；单实例新请求立即使用新快照。**在途请求保留旧权限，跨实例按 Poll 延迟失效**；MySQL 故障时节点继续旧配置，stale 指标揭示而不 fail closed。这是明确一致性边界，现有集成刻意验证旧快照继续服务。不是全局瞬时撤权。
- model ACL 先于 Acquire/Pick；模型 disabled 拒绝新请求。上游 api_key_env 仅用于 curl Authorization，不传 Agent 入站 key。启用新上游前检查环境值存在；凭证 CRLF 在 Setup 拒绝。
- auth_sources 按 getpeername 的 socket IP 记录、容量有界，满时拒绝新的无效来源；有效 key 优先查索引，仍能调用。忽略 X-Forwarded-For，客户端伪造 IP 不生效；代理后所有失败会归代理 IP，需由代理做来源保护，不声称支持可信代理链解析。
- 管理写 If-Match 必需，缺失 428、版本不符 409；admin_mutex 内重新读取快照，MySQL FOR UPDATE 再核对跨实例 expected。输入类型/数值/URL/identifier 校验和 SQL prepared params 阻止 SQL 拼接注入。
- 顶层动态字段白名单存在，但 agents/models 内未知 metadata 可保留，上游未知字段经 ParseConfig 丢弃；不是所有配置层严格拒绝 unknown。identifier 允许 `/`，部分管理路径（如包含 `/keys` 的 Agent ID）存在路由歧义，建议演示使用简单无斜线 ID，后续定向处理。
- 上游 >=400 body 被标准化，不反射 provider debug/key；成功输出本来就是模型内容，不承诺对可信上游恶意泄密做内容审查。正常日志不主动记录 Prompt/Authorization，WAL/审计仅 metadata+usage。运行日志 request_id 缺口见 P2-06。
- WAL 私有目录 owner=effective uid 且严格 0700，组件不随符号链接，文件创建 0600，flock 防多实例共享目录。配置/log 权限由部署 umask/用户负责，不宣称自动修复任意已有文件权限。
- 入站只有明文 HTTP，TLS 由 Nginx/负载均衡终止；上游 HTTPS 由 libcurl 默认校验证书；Redis/MySQL 客户端没有显式 TLS/Sentinel/Cluster 能力配置。管理 key 为全局管理员，API 不是不可信多租户管理员的 SSRF 隔离层。

## 7. F：权威配置、事务和审计 WAL

**结论：保留 JSON 快照权威、实体表作为同事务投影。** 开启 MySQL 时启动 Load、后台 Poll、历史回滚都从 control_state/config_history JSON 读取；关闭 MySQL 时初始文件+单进程内存快照为权威，重启不保留管理写。

agents/models/upstreams/agent_api_keys 当前没有网关业务读取方，价值是数据库运维查询/索引、身份投影检查和未来查询接口，不能宣称认证在逐请求查实体表。Save 在一个 InnoDB 事务内锁单行版本、更新 JSON、追加 history、删除 absent/upsert 投影、COMMIT。应用正常路径不会长期双写不一致；人工直接改投影会造成差异且不影响网关，必须禁止或显式重建。删除这些表只会降低已有投影价值，不是本轮必要修复。

版本冲突拒绝整个事务；传播为轮询最终一致，各节点继续 last-known-good。Poll 专用连接/mutex 避免 health 阻塞和 control 查询抢连接；数据库故障时 stale 标记、错误计数上升。未验证 MySQL 主从只读节点/网络分区一致性，也未提供多中心控制面。

| 崩溃/故障位置 | 真实恢复语义 |
|---|---|
| HTTP 成功后、Enqueue 或 WAL fdatasync 前 | HTTP 先发送；内存队列/未刷盘记录可能丢失，没有 audit ACK 保证 |
| WAL 已 fdatasync、MySQL 未 COMMIT | Scan 恢复连续 CRC frame，Writer 重放；两张审计表同事务，失败关闭连接回滚 |
| MySQL 已 COMMIT、checkpoint 前 | 重放重复 request_id；两表主键 ON DUPLICATE KEY no-op，避免重复行，不代表上游推理 exactly-once |
| checkpoint.tmp 已 sync、rename 前 | 旧 checkpoint 仍生效，允许安全重放；不是缺记录 |
| rename+directory fsync 后 | checkpoint 推进，可删完整已提交 segment，再同步目录 |
| final segment 不完整尾帧 | 截断到最后完整 frame 并 fdatasync；完整 frame CRC 错误/内部缺帧等拒绝启动，不静默跳过 |
| 磁盘满/权限/append 错误 | Append 尝试回滚批次，失败置 faulted；队列批次计 dropped，暴露 wal_errors/full；恢复并非无限重试全部未 durable 数据 |
| MySQL 长期不可用 | WAL 有 max_bytes、内存有 audit_queue；Writer 重试，WAL 满时新记录被丢弃并计数，不无限增长 |
| Shutdown 超预算 | 未刷盘内存可能丢弃；已 durable 未提交 WAL 留待重启；已开始的阻塞 DB/fsync 可能延长退出 |

WAL 默认为关闭；未开 WAL 时 bounded queue+有限 MySQL retries 失败后直接丢批。Enqueue 无返回值，audit_recorded/audit_finalized_total 表示终态逻辑尝试入队，不是可靠落库计数。异步排队导致 request completion 和 DB 可查询之间有间隔；多线程按完成时刻入队，不保证原请求到达顺序。查询按 request_time/request_id 排序；不是总序事务日志。故障时有限审计丢失是已设计可观测边界，若业务必须每笔计费留痕，应另行定义 audit ACK/拒绝成功，不假称当前满足。

## 8. G/H：HTTP、网络、指标与运维

- parser 64KiB header、可配置 <=1MiB body，Content-Length 纯十进制且有溢出检查；HTTP/1.1 要 Host；重复 Host/Authorization/Content-Length/If-Match/Content-Type 拒绝；TE 一律拒绝。CR/LF 形状检查、header token/control 检查存在。不是通用 RFC 全特性服务器（请求行 stream 提取较宽松、Expect/Upgrade/trailers/HTTP2 均未实现）。
- 每 TCP 连接只派发一个请求，后续字节丢弃，响应 Connection:close；没有 keep-alive/pipelining/upload chunked。协议失败有 400/413 并关闭，半包分片重解析会复制 buffer，最大请求已限制，未以基准证明需要重写增量 parser。
- requestAlive 将 peerReadClosed 当取消；**客户端 shutdown(SHUT_WR) 后继续收响应的半关闭用法不受支持**，虽 Channel/read 代码保留旧注释，业务 Sink 会拒绝。这是单请求 API 的明确兼容边界，不能声称支持一般半关闭完成响应。
- socket nonblocking+CLOEXEC，LT epoll；read 每轮最多 256KiB 后返回，LT 会再唤醒。fd+generation 放入 epoll data，避免同一 event batch 的旧 fd 命中新连接；32bit generation 回绕极端压力没有本轮验证。
- runInLoop 跨线程 mutex 入队+eventfd 唤醒，stop 在同一锁下关入口，loop 退出排空已接受任务；weak_ptr callback 避免环引用，pendingConnections 延迟销毁防回调中对象失效。网络 buffer/channel/last_active 主动读写归 IO 线程，业务只调用线程安全发送/关闭接口。
- 指标主体无 request_id/Agent key 标签，upstream 名字来自受控配置且 identifier 限制可安全输出，数量仍受管理配置规模影响。请求 latency 是最后 8192 个已 Finalize 聊天请求的排序样本，Redis 是最后 4096 批/等待，配置传播最后 1024 次；采用 floor((n-1)*p)，不是 Prometheus histogram，也不是全历史 P99。
- 请求 latency 包含排队、推理和部分背压，不等于纯网关 overhead；upstream_latency_sum 也包含模型时间。WorkThreadPool static counters 汇总普通/control/stream 三个池，名称 work_queue 容易误读，不能据此分别推断各池负载。
- 有限流拒绝、active/stream、Redis pool/errors/reconnect/renew、MySQL/audit_dropped/WAL积压、版本落后/stale 指标。普通日志缺请求 ID；Release 没单独错误计数；不宣称 metrics 覆盖每一次错误和磁盘操作。
- 本轮没有做同负载修复前后性能优化对比，因此**没有性能提升声明**。CTest 内的 Mock 数据只代表各自 fixture；真实模型现有测试只给功能/usage，不能混合为网关 QPS。

## 9. 修复建议和收口判断

基线确认后建议仅修 P1-01/02/03，并修低成本 P2-01/02/03/05/06；P2-04 先做容量复现再给保守总大小上限。保持固定窗和 JSON 权威/实体投影，保留 Reactor、三个线程池、curl 和 WAL。

当前**不能宣布最终收口**：目标压缩包未核验；P1 尚未修复；TSan 有运行环境失败；新增演示/展示/题库、修复后全量验收、正式源码包/SHA-256/新 Git 提交同步均未完成。本报告避免用“现有测试全 PASS”代替这些缺口。

最值得面试展开的五个现有设计：三 scope Lua 统一准入与 TPM 预留语义；分布式租约/续租与 fencing 边界；RequestContext 终态 CAS 和 SSE 背压取消；权威 JSON+事务投影+跨实例版本传播；WAL durable→DB COMMIT→checkpoint 的幂等重放。它们有实际代码与部分故障测试，不需要扩建大型前端或拆微服务来增加深度。
