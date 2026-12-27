# ModelGate 源码深挖题库

这是按历史版本积累的源码问题集，不是个人贡献陈述。准备面试先看[两条主讲链路](PROJECT_SHOWCASE.md)，再按当前源码核对细节。最新结果见 [GATEWAY_VALIDATION.md](GATEWAY_VALIDATION.md)，更早的结果见 [FINAL_VALIDATION.md](FINAL_VALIDATION.md)；TSan 默认环境失败不能视作并发测试通过。

状态说明：**实现**=当前有源码；**验证**=有记录的测试；**未验证**=设计边界/部署场景未实测；**演进**=尚未实现。每题递进链提供四层追问，面试时先讲动机和当前失败语义，再谈规模演进。

## 1. 为什么用 LT epoll，而不是为了性能直接换 ET？

**为什么问 / 考察：** 面试官想确认 Reactor 是实际实现选择。考察就绪通知、非阻塞 I/O 与公平性。

**当前准确答案：** Socket/accept4 使用 NONBLOCK；Channel 注册 EPOLLIN/EPOLLOUT，没有 EPOLLET。Connection::read 到 EAGAIN，且每轮最多读取 256KiB；LT 会再次通知未读数据，允许主动让出 loop。写事件只在有数据时开启，排空后关闭，避免空转。

**源码入口：** `src/Net/Connection.cpp read/write；src/Reactor/EventLoop.cpp updateChannel/updateChannelEvent；src/Reactor/Acceptor.cpp handleAccept`。

**四层追问：** 读未到 EAGAIN 就返回为什么不丢通知 → ET 下会怎样 → 一个连接长时间可读如何公平 → 如何用同负载证据判断要不要改 ET。

**局限与下一步：** 未做 LT/ET 同环境性能比较，不能说 LT 更快。扩大规模先观察 loop 延迟、活跃 fd、CPU 和唤醒成本，再决定事件预算与触发方式。

**实现与验证状态：** HTTP/慢读/并发集成已验证 LT 当前路径；ET 不是已实现能力。

## 2. eventfd 队列与业务 TaskQueue 有什么区别？

**为什么问 / 考察：** 面试官要确认跨线程调度边界。考察唤醒、所有权和停止时的回调语义。

**当前准确答案：** EventLoop::runInLoop 同线程直接执行，异线程在 mutex 下加入 callback 队列并写 eventfd。loop 读 eventfd 后取出队列执行，eventfd 计数只用于唤醒，不代表恰好一个 callback。TaskQueue 保存业务 Task，work/control/stream worker 消费；业务线程通过 Sink 投递 IO，不能直接改 Channel。

**源码入口：** `src/Reactor/EventLoop.cpp runInLoop/wakeUp/loop/stop；src/ThreadPool/TaskQueue.cpp tryPush/pop`。

**四层追问：** 多个 producer 合并唤醒为何安全 → eventfd EAGAIN 表示什么 → stop 与入队如何串行 → 已接受 callback 为何退出前还要排空。

**局限与下一步：** IO callback 队列不是通用消息队列；发送字节由 outstandingBytes 预占约束，但任意未来 callback 扩展仍需资源预算。规模扩大可测 callback 批量执行预算，不能无证据再加消息中间件。

**实现与验证状态：** 存在 mutex/停止排空源码和 shutdown 集成；没有高强度 eventfd 内核错误专项注入。

## 3. fd 复用时，旧 epoll 事件为何不能关闭新连接？

**为什么问 / 考察：** 面试官通常在追问异步生命周期。考察 fd 只是整数、事件批次和对象销毁顺序。

**当前准确答案：** 注册时生成 generation，将 generation 和 fd 编码进 epoll data.u64。派发前先核对当前 generations_；旧 fd 的旧事件即使出现在同一 epoll_wait 批次，也不能命中新注册代次。removeConnection 关闭 fd 并把 shared_ptr 放 pendingConnections 延迟销毁，防止 read callback 返回前对象消失。

**源码入口：** `src/Reactor/EventLoop.cpp updateChannel/loop/removeConnection；src/Net/Connection.cpp handleClose/finishClose`。

**四层追问：** 只检查 map 有没有 fd 为什么不够 → callback 中 erase 为什么危险 → weak_ptr 与延迟销毁各防什么 → 32bit generation 回绕怎么处理。

**局限与下一步：** generation 回绕的极端事件没有实测，不能宣称绝对不冲突。更大规模可改为更宽 generation 或稳定 token，并补 fd 复用压力测试。

**实现与验证状态：** 实现存在；正常高并发/断连/shutdown 集成覆盖相关路径，回绕未验证。

## 4. IO、普通业务、控制和流式线程为什么隔离？

**为什么问 / 考察：** 面试官想判断是否理解慢调用的传染。考察阻塞点与过载处理。

**当前准确答案：** IO loop 做解析和字节读写；普通 worker 做 Process 和 JSON curl；同步 SSE 准入后进入 stream_pool；开启异步时提交给 CURLM Reactor，Finisher 消费完成队列。开启离线 JSON 分流后也可走独立工作池。管理和 MySQL 控制操作走 control_pool。长 SSE 不长期占普通 worker，DB 控制锁不占数据 worker。各池有独立有界队列；新增 modelgate_pool_* 按固定 pool 标签独立计量，static counters 和旧指标保留三个池汇总兼容语义。新 wait 从实际 submit 的 queued_at 算起，旧累计 wait 仍包含收包/解析。

**源码入口：** `src/Server/Server.cpp 构造/start；src/main.cpp task initializer；src/ModelGate/ModelGateService.cpp Process；src/ThreadPool/WorkThreadPool.cpp`。

**四层追问：** SSE 准入为什么还经过普通池 → stream pool 满如何拒绝并 Release → control DB 卡住影响什么 → 若所有池 CPU 都满隔离还有效吗。

**局限与下一步：** 隔离不隔离 CPU/内存/Redis，共享依赖仍会反压。先判定是普通工作队列、共享配额还是完成队列先堆积，再决定是否改变线程数。异步传输也不能使终态处理不阻塞。

**实现与验证状态：** integration_faults/round2 验证慢流、工作队列饱和、控制面锁隔离。

## 5. 队列里的过期任务如何及时释放，onComplete 归谁？

**为什么问 / 考察：** 面试官在查漏执行、双完成和排队内存。考察移动所有权及取消协作。

**当前准确答案：** tryPush 成功才转移 Task，失败仍归调用方；WorkThreadPool 不代调用方运行拒绝回调。worker pop 和 reaper expired 竞争同一队列锁，只有一方拿到 Task；reaper 每 10ms 扫描，在队列锁外执行 onExpire/onComplete。Connection 用 accepted task 的 onComplete 清 taskRunning；SSE 的 done 表示异步响应结束，与初始普通任务完成不是同一个事件。

**源码入口：** `src/ThreadPool/TaskQueue.cpp；src/ThreadPool/WorkThreadPool.cpp submit/worker/reaper/expireTask；src/Net/Connection.cpp onTaskComplete`。

**四层追问：** 拒绝后 moved-from 回调为何危险 → 扫描和 pop 如何不双执行 → 回调抛异常怎么处理 → reaper 的 10ms 是严格上界吗。

**局限与下一步：** 回调自身会消耗时间，10ms 只是扫描周期；不会强杀正在执行的任意 C++ 函数。高负载可按真实队列长度改时间索引，不应先引入复杂调度器。

**实现与验证状态：** test_deadlines 与 round2 的 data/control/stream 队列过期都检查可见行为。

## 6. HTTP parser 支持到什么程度，如何避免请求边界歧义？

**为什么问 / 考察：** 面试官查协议安全与克制。考察长度、重复头和兼容范围。

**当前准确答案：** 支持 HTTP/1.0/1.1、Content-Length 上传，每连接只处理一个请求。拒绝 TE、重复 Host/Content-Length/Authorization/If-Match/Content-Type、非法 CRLF 和控制字符，整数长度检查溢出；头 64KiB、body 最大 1MiB。新修复在 trim 之前检查原始 header value，避免 VT/FF 被 trim 掉后接受。

**源码入口：** `src/ModelGate/HttpProtocol.cpp parse；src/Net/Connection.cpp drainFrames；tests/test_http_parser.cpp`。

**四层追问：** TE+CL 为什么拒绝 → 两个相同 CL 是否也拒绝 → pipelining 第二请求怎么处理 → 代理和后端解析差异如何评估。

**局限与下一步：** 无 keep-alive、chunked 上传、HTTP2、Upgrade、通用多行 SSE 事件聚合或完整 RFC 兼容声明。大规模入口继续交给成熟 TLS/HTTP 代理，不为兼容重写整个协议栈。

**实现与验证状态：** parser 单测和真实 socket 异常输入/单请求关闭集成；全部 HTTP RFC 特性未验证且未实现。

## 7. 慢请求头、半关闭和连接截止如何定义？

**为什么问 / 考察：** 面试官要知道超时是否只存在配置名里。考察接收和执行时钟。

**当前准确答案：** Connection 从 accept 起有 receive_timeout_ms 总时限，firstByte_ 固定记录首个字节；滴流不刷新总时限。完整解析后 received_at 继承 firstByte_，排队/请求执行也计入接收消耗。responseDeadlineNs 控制待发送数据，IO 每 100ms 扫描且写回调检查。客户端 `shutdown(SHUT_WR)` 后仍可读完已收齐请求的响应；不完整的尾帧在 EOF 时丢弃。复用连接的后续接收时限从上一响应排空、恢复读时重新计算。

**源码入口：** `src/Net/Connection.cpp read/timedOut/drainFrames；src/Reactor/EventLoop.cpp setTimer/checkIdleConnections；src/main.cpp`。

**四层追问：** 空闲与持续滴流有何区别 → 为什么 parser 构造时间不是真实到达时间 → 100ms 扫描误差怎么解释 → 对合法大上传如何设置总时限。

**局限与下一步：** 定时器和调度存在容差，不是硬实时保证；默认绝对接收时限 10s。扩大规模可把 header/body 分开设预算或在代理强制最低上传速率。

**实现与验证状态：** integration_final 验证 silent/header/body 约 250ms 关闭与合法分片接受。

## 8. RequestContext terminal CAS 到底保证了什么？

**为什么问 / 考察：** 面试官会区分本地幂等与全系统 exactly-once。考察状态机和结算归属。

**当前准确答案：** Finish 用 compare_exchange_strong 争取 terminal；只有赢家执行 Finalize 的 active 递减、Release、usage 指标、审计尝试和终态日志。deadline 赋值后只读，`cancelled`、`terminal` 和 `lease_until_ns` 是 atomic；usage 在一个执行线程收集。CAS 不保证 Redis 命令成功，不保证审计 durable，不保证上游只推理一次，也不表示所有 socket 字节已送达。

**源码入口：** `include/ModelGate/RequestContext.h Finish/LeaseAlive；src/ModelGate/ModelGateService.cpp Finalize/Execute`。

**四层追问：** 多个取消源同时到达谁写终态 → 普通成员何时安全发布 → CAS 赢后抛异常意味着什么 → 为什么不能用 CAS 宣称 exactly-once 计费。

**局限与下一步：** 内存分配失败等不是完整可恢复路径；状态枚举不是强制所有合法转换的框架。跨 POST 防重由 `Persistence::ClaimClientRequest` 负责，不是 `Finish` 或 attempt 账本的职责。

**实现与验证状态：** Finish 单测、重复 Release、断连和审计唯一行验证；非任意异常下的形式证明。

## 9. Sink 与 sendRaw 如何实现异步响应和背压？

**为什么问 / 考察：** 面试官查接口隐藏的同步等待。考察缓冲上限和 IO 所有权。

**当前准确答案：** Sink 是发送函数，Connection::sendRaw 分块并在捕获异步 callback 前预占 outstandingBytes，计入 pending callback、sendQueue 和 outBuffer。业务线程等待容量；IO 继续排空，成功 send 后减少预占并通知。等待取慢读超时与绝对发送截止最小值，断连/截止返回 false，curl 停止转发。

**源码入口：** `src/Net/Connection.cpp sendRaw/enqueueEncoded/write；src/main.cpp Sink 绑定；src/ModelGate/ModelGateService.cpp Execute`。

**四层追问：** 只限制 outBuffer 为什么不够 → callback 入队前预占有什么用 → 为什么不能在 IO 线程等容量 → sendRaw true 是否等于客户端已收到。

**局限与下一步：** Sink 的 true 是接受发送，不是应用层 ACK。Finalize 与发送排空分离；扩大规模可采用专用异步 curl multi/回压协议，需基准支持。

**实现与验证状态：** 慢读 64MB Mock flood 的 pending cap、RSS、取消路径已测；真实 SSE 中断也测。

## 10. SSE 已经返回 200 后发生错误怎么办？

**为什么问 / 考察：** 面试官关心重试和前端语义。考察 HTTP 提交点和流完整性。

**当前准确答案：** 上游成功且 Content-Type 为 text/event-stream 时，`CommitStream` 在尝试把 200 响应头交给 Sink 之前设置 `response_committed`；即使 Sink 拒绝，这次请求也不再透明切换上游。之后异常只尝试 event:error 并结束 chunked；断连时无法保证送达错误。curl 逐块转发，解析有界 data 行收集最终 usage 和 DONE，缺 DONE 判 truncated。committed 后无切上游重生成，客户端必须判断流结束/错误事件。

**源码入口：** `src/ModelGate/UpstreamClient.cpp Header/Body/Stream；src/ModelGate/ModelGateService.cpp Execute fail lambda`。

**四层追问：** 只发 header 未发 token 可否重试 → DONE 与 HTTP EOF 的差别 → usage 最后一个 chunk 丢了怎么办 → 如何恢复客户端而不重复计费。

**局限与下一步：** 不是持久化可续传事件日志；只在有界范围内观察 SSE 事件（包括多行 `data`）和 OpenAI 兼容的 usage/DONE，不等于支持任意 SSE 扩展。扩大规模应让业务层决定显式重试/幂等标识。

**实现与验证状态：** no_done、silent/flood、已提交不重试、真实 delta/usage/DONE 验证。

## 11. Agent 身份、Agent Key 和上游 Key 为什么分开？

**为什么问 / 考察：** 面试官在判断多租户边界。考察认证凭证、主体与供应商授权。

**当前准确答案：** Agent 是 ACL/limits 主体，可以有多个 key；key 生成 192bit 随机秘密，只在创建/轮换响应展示明文，配置/历史/数据库保存 SHA-256 digest。上游 api_key_env 单独装入 curl Authorization，不向模型传入 Agent Key；管理 env key 只用于 Admin，不能自动调用 Agent API。

**源码入口：** `src/ModelGate/RequestContext.cpp RandomId/Digest/SecureEqual；ModelGateService.cpp Authenticate/Admin；UpstreamClient.cpp Setup`。

**四层追问：** 随机高熵 key 为何不需要密码慢哈希 → digest 泄露影响是什么 → 管理 key 轮换怎样部署 → 谁可以看创建 key 的响应。

**局限与下一步：** 没有外部 IAM/OIDC 或细分管理员角色；admin 是可信超级管理员。扩大规模可接 KMS/IAM、短期 token 和权限分层，不把 env 凭证说成完整密钥管理系统。

**实现与验证状态：** 管理/Agent 隔离、轮换、过期、禁用集成；未完成外部安全审计。

## 12. 撤销 Key 是否立即影响所有请求和实例？

**为什么问 / 考察：** 面试官检查一致性表述。考察快照、撤销和可用性取舍。

**当前准确答案：** 单实例 Publish 后的新请求立即使用新快照；轮换在一次配置事务中禁旧加新。在途请求保留原 Snapshot，跨实例依赖 MySQL Poll 传播；DB 失联继续 last-known-good，会暴露 stale，但不会自动拒绝所有旧 key。不能承诺全局瞬时失效。

**源码入口：** `ModelGateService.cpp SnapshotNow/Publish/ConfigLoop/Authenticate/Admin；tests/integration_round2.py`。

**四层追问：** 轮换与仅禁用有何差别 → SSE 运行中撤权会不会中断 → B 与 MySQL 断开如何处理 → 若法律要求即时撤权该选什么策略。

**局限与下一步：** 当前偏配置可用性，无在线 revocation check。需要强撤权可改 stale fail-closed/短 TTL 凭证/推送失效通道，但必须明确对故障可用性的影响。

**实现与验证状态：** 多实例传播、B-only 账户故障与旧快照持续服务均实际验证。

## 13. 模型 ACL 在哪里检查，逻辑模型是否重写上游 model？

**为什么问 / 考察：** 面试官确认模型路由不是字符串包装。考察授权顺序和绑定契约。

**当前准确答案：** Process 先验证消息、Authenticate，再检查 Agent models ACL、ModelEnabled 和 router.HasModel；通过后才 Acquire/Pick，避免未授权请求消耗业务配额。UpstreamConfig.model 绑定逻辑模型，当前不重写请求 body 的 model，因此上游必须接受相同模型名/alias；演示 llama.cpp 用 --alias m。

**源码入口：** `ModelGateService.cpp Process/ModelEnabled；UpstreamRegistry.cpp HasModel/Pick；scripts/demo_real_model.py`。

**四层追问：** 禁用模型和没有健康上游分别返回什么 → models 列表是否按 ACL 过滤 → 不同供应商模型 ID 不同怎么办 → ACL 更新与老请求什么关系。

**局限与下一步：** 暂无独立 provider_model 映射。扩大接入供应商时可新增明确字段并测试请求重写，不能宣称已有所有供应商适配。

**实现与验证状态：** ACL 禁止、模型禁用、路由与真实 alias 绑定已验证。

## 14. 为什么改令牌桶，没选滑动窗口？

**为什么问 / 考察：** 面试官想听约束推导而不是算法名词。考察边界突发、状态成本和产品语义。

**当前准确答案：** 固定分钟窗允许 59.9 秒和下一分钟 0.1 秒各通过满额；TTL 不解决突发。当前要平均速率和明确突发容量，选择每 scope 常数状态令牌桶：RPM 容量 min(limit,rpm_burst)、默认 1；TPM 容量 limit、持续 refill。精确滑动日志可严格限制任意 60s，但每请求日志/清理成本更高，TPM 逐记录结算复杂。

**源码入口：** `src/ModelGate/TrafficController.cpp bucket_script/acquire_script/Acquire；ModelGateConfig.h rpm_burst`。

**四层追问：** RPM=100 默认最快多久再一个 → burst=100 还能否短时 100 次 → TPM 桶是否也可能 60 秒内接近 2 倍 → 如果业务要求严格滑动 60s 应怎么改。

**局限与下一步：** 桶满足 capacity+rate*T 包络，不是任意一分钟硬上限；TPM 还受实际 usage 延迟影响。更大规模只有出现严格窗需求才选精确滑动窗/专用配额账本。

**实现与验证状态：** 本地定点时钟测试、真实 Redis TIME 分钟边界 1 成功/19 拒绝；未实现滑动窗。

## 15. 三个 scope 的 Lua 原子性是否等于事务回滚？

**为什么问 / 考察：** 面试官会追问脚本运行时失败。考察 Redis 隔离与错误语义。

**当前准确答案：** Acquire 把 global/Agent/Agent+Model 的 bucket 和 lease ZSET 以及唯一 ID key/seen key 放同 hash tag；先检查类型、值和全部限额，再统一扣桶、登记租约。拒绝不会业务配额部分扣减。Lua 的原子性是执行期间无其他命令穿插，不是发生 OOM/ACL/运行时错误自动回滚；预校验降低可预期类型错误，不消除所有基础设施错误。

**源码入口：** `TrafficController.cpp bucket_script/acquire_script/release_script；deploy/redis-acl.example`。

**四层追问：** 为什么三 scope 需要同一个 slot → 错误 key 类型在哪阶段拒绝 → Pipeline 与 Lua 原子性有何差别 → Redis 主从切换丢写怎么办。

**局限与下一步：** 不支持 Cluster MOVED/ASK 自动路由，hash tag 正确不等于支持 Cluster。大规模热点可按租户拆独立预算或集中配额服务，不能随意跨 slot 仍声称原子。

**实现与验证状态：** 多维拒绝不扣、错误类型前置拒绝、两实例共享配额和重连已测；Redis failover 未测。

## 16. TPM 为什么先预留，实际 usage 怎么结算？

**为什么问 / 考察：** 面试官检查 token 计费是否有假账。考察延迟可知信息和欠账。

**当前准确答案：** 有 TPM 限制必须提交 modelgate_token_budget；转上游前删除此字段。Acquire 预扣，Release 用 actual-budget 调整当前连续桶，先 refill 再退款，上限 capped。actual 超预算形成负余额阻挡后续请求，TTL 按恢复到满所需时间延长，不能一分钟到期抹债。缺有效 usage、失租、结果未知时不退款，使用明确 unavailable 来源。

**源码入口：** `ModelGateService.cpp Process/Finalize；UpstreamClient.cpp Usage；TrafficController.cpp Release/release_script`。

**四层追问：** budget 低报可否阻止上游消费 → 退款时桶已经满怎样处理 → 跨分钟完成为什么不再有旧窗口 → actual 负数/不一致为何不信任。

**局限与下一步：** 没有 tokenizer/供应商幂等账本，不是硬成本上限。未来可服务器 tokenizer 估算并限制 max_output，计费强审计需独立契约。

**实现与验证状态：** 本地/Redis refund、负债 TTL、超额/过期不退款、真实 usage+审计关联已测。

## 17. 定点令牌桶如何处理时间回拨和整数精度？

**为什么问 / 考察：** 面试官要确认实现细节不是套公式。考察边界数值和状态过期。

**当前准确答案：** 每 token=60000 credit，每过 1ms 补 limit credit；Redis TIME 提供统一时间，local 使用 UnixMillis。时间戳取 max(now,last)，回拨不补币，TTL 也覆盖冻结差值防止提前重建；补到满的判断先于 elapsed*rate，限制乘法范围。Lua 余额在 2^52 credit 精确范围，异常巨大欠债置 persistent fault 拒绝准入，不能让溢出变成正额度。

**源码入口：** `TrafficController.cpp Scale/MaxCredit/refill/load/save；tests/test_quota_regression.cpp`。

**四层追问：** 为什么不用 double tokens 小数 → elapsed 很大会不会溢出 → debt 的 TTL 为什么不是固定 60s → fault 状态如何诊断和恢复。

**局限与下一步：** fault 是极端 fail-closed，需运维核对账本后处理；本地状态重启不持久，Redis 数据丢失也会重置桶。扩展时应监控额度状态和恢复流程，不能把内存桶当财务账本。

**实现与验证状态：** local 回拨/跨分钟定点行为和真实 Redis 的未来时间戳/TTL 保留已测；真实服务器系统时钟没有修改。

## 18. 分布式并发租约为什么不能宣称严格不超发？

**为什么问 / 考察：** 面试官在追问分布式故障模型。考察 TTL、取消与 fencing。

**当前准确答案：** 每请求唯一 ID、独立 key TTL 和三个基础 scope ZSET；启用共享离线并发上限时还有第四个 scope。Renew 仅在 key 和全部 score 尚活跃时续期；每个 Context 还记录保守 steady 有效期，在 Pick/curl/Sink 检查。Release 幂等，过期不复活，故障 fail-closed。但 Redis 到期无法杀死远端推理，取消可能滞后，主从切换可丢租约，所以不是 fencing。

**源码入口：** `TrafficController.cpp Acquire/Renew/Release；RequestContext.h LeaseAlive；UpstreamClient.cpp Cancelled`。

**四层追问：** 续租批次耗时超过 TTL 会怎样 → Redis 成功但回复丢失怎么办 → Release 与 Renew 竞争靠什么锁 → 如何在线上真正阻止旧 owner 写外部资源。

**局限与下一步：** 严格 fencing 需要上游识别递增 token 或集中执行层。当前上游 API 没有该协议，进一步演进必须联动推理服务，不能仅延长 TTL 解决。

**实现与验证状态：** 128 lease 多周期续租、8 线程 release race、过期不删新租约、故障恢复已测；主从 failover 未测。

## 19. 重复 Acquire 和 Release 的幂等范围多大？

**为什么问 / 考察：** 面试官检查失败重试是否误删他人状态。考察 request ID 和 tombstone 生命周期。

**当前准确答案：** request_id 用 24 随机字节，不能由客户端覆盖。local 在 mutex 下检查当前租约/seen、扣减和注册；Redis 单 Lua 检查活 lease 和单独 seen key。释放删除活 key/ZSET，保留约 60 秒去重记录；同 Lease.released mutex 避免二次结算。这个窗口不是永久业务幂等键。

**源码入口：** `RequestContext.cpp RandomId；TrafficController.cpp Acquire/Release；tests/test_quota_regression.cpp/test_quota_redis.cpp`。

**四层追问：** 同一个 ID 32 个线程同时拿怎样 → 活 key 为什么不作为释放 tombstone → 60 秒以后请求 ID 复用怎样 → 上游超时重发是否天然去重。

**局限与下一步：** 跨窗口/重启不承诺永久请求幂等；额度扣减与业务幂等不同。普通 POST 可另用 [Idempotency-Key](API.md#普通-post-幂等与状态查询可选) 和 MySQL 持久声明防重，租约过期不释放声明。

**实现与验证状态：** 串行/并发重复、释放后重复、老 ID 不删新租约验证；随机碰撞概率不是数学不可能。

## 20. Redis 池如何把绝对 deadline 落实到网络读写？

**为什么问 / 考察：** 面试官会检查借连接与命令 timeout 是否相加。考察非阻塞 hiredis 和错误连接。

**当前准确答案：** Borrow 等待 min(pool_wait,request deadline)。构造时解析一次 DNS；Connect 用 nonblocking socket+poll/SO_ERROR，AUTH/SELECT 与业务 pipeline 使用同一 operation deadline=min(request deadline,开始+timeout_ms)。Flush/Read 用 redisBufferWrite/Read 和 reader，不把请求交给不可控阻塞 redisCommand。Pipeline 按命令顺序交付回复：某条命令报错不影响其他已确认回复；若交换中途断开或超时，保留已经读到的回复前缀并销毁这个 context，避免下次借用读到残留回复。RAII 归还 slot；单命令 API 仍将 Redis 命令错误返回为失败。

**源码入口：** `src/ModelGate/RedisPool.cpp Ready/Flush/Read/Connect/Borrow/Pipeline`。

**四层追问：** DNS 为什么移到构造 → pool slot busy 谁保护 → Pipeline 第一个成功第二个失败是否能当回滚 → 连接恢复后如何避免旧回复污染新命令。

**局限与下一步：** 启动 DNS 受系统解析器影响，运行时 DNS 变化需重启；Redis 结果未知保留预留/TTL，不能保证零误拒绝。更多节点可引入明确支持 Cluster/Sentinel 的客户端，而非现在伪装支持。

**实现与验证状态：** 暂停命令和池等待短 deadline、恢复、pipeline renew race 都有实际 Redis 验证。

## 21. 上游轮询、主动健康和熔断各管什么？

**为什么问 / 考察：** 面试官想看状态隔离是否正确。考察 HALF_OPEN 和旧报告。

**当前准确答案：** Pick 在 mutex 内过滤 disabled/healthy/model/exclude，round robin 选候选。Report 根据推理结果累计失败，OPEN 到期后允许有限 HALF_OPEN；epoch 屏蔽上次开路前的迟到报告。MarkHealthy 只改探测健康位，不直接关闭熔断。取消/deadline 中性报告归还 half_active，不把半开当成功。

**源码入口：** `UpstreamRegistry.cpp Pick/Report/MarkHealthy；ModelGateService.cpp Execute/HealthLoop`。

**四层追问：** models probe 成功但推理失败会怎样 → 半开探测客户端断开怎么办 → 为什么报告带 epoch → 改上游配置为何创建新 router。

**局限与下一步：** 健康探测串行，慢上游会延迟该轮后续探测；config/lease 独立线程不被它直接阻塞。更多上游可限制并发 probe 并加入抖动，需控制探测负载。

**实现与验证状态：** neutral/失败/成功/旧 epoch 单测，Mock 恢复和真实 OPEN→切换→重启恢复已测。

## 22. POST 哪些错误允许重试，Retry-After 如何影响？

**为什么问 / 考察：** 面试官关心重复推理和扣费。考察“没收到响应”和“没执行”的区别。

**当前准确答案：** 普通 POST 带 `Idempotency-Key` 时仅允许一次尝试。无键时，默认只对 curl DNS/无法 connect 等连接前安全错误换未试过的上游；reset/timeout 不自动重发。retry_http_errors 默认 false，打开后 429/5xx 才可能被重试，存在重复推理费用。合法数字/HTTP-date Retry-After 透传且禁止透明重试，不在 worker 内 sleep；SSE committed 后绝不重试，总 attempt 都用原 deadline。

**源码入口：** `UpstreamClient.cpp Safe/Header/Complete/Stream；ModelGateService.cpp Execute`。

**四层追问：** 500 能否证明没有推理 → 只有 SSE header 时为什么也不切换 → Retry-After 日期过去了要不要自动重试 → 跨上游 provider 支持 idempotency key 怎么利用。

**局限与下一步：** 最终审计不是每 attempt 的供应商计费账本；非安全重试的风险由配置显式接受。未来可加可验证 provider 幂等契约/attempt audit，不能以一个 client request_id 当供应商去重保证。

**实现与验证状态：** 默认不重试 500、Retry-After 单头/日期、故障切换、流提交后不重试验证。

## 23. JSON 快照、config_history 和实体表为什么一起保留？

**为什么问 / 考察：** 面试官会问是不是重复设计。考察权威来源和事务投影。

**当前准确答案：** 开启 MySQL 时 control_state.configuration 是唯一权威，Load/Poll 读取它；config_history 保留版本化快照供回滚；agents/models/upstreams/agent_api_keys 是同事务维护的 SQL 投影，可做查询/索引/运维检查，当前请求认证没有实体表读取方。不能直接改实体表来改运行配置。

**源码入口：** `Persistence.cpp Save/Load/Poll/History；migrations/001_modelgate.sql；ModelGateService.cpp Dynamic/Merge`。

**四层追问：** 删投影会失去什么 → 修改投影但不改 JSON 会发生什么 → 回滚应读哪份 → 若未来实体表权威，怎样迁移而不双权威。

**局限与下一步：** 每次 Save 重写投影，规模大时有写放大；2MiB 上限控制当前范围。未来有明确独立查询/更新需求时才做实体权威或增量投影，并保持版本事务契约。

**实现与验证状态：** 事务/冲突/重启/回滚/投影清除/容量拒绝真实 MySQL 验证。

## 24. If-Match、多实例配置传播和保存后读失败怎么处理？

**为什么问 / 考察：** 面试官在查控制面一致性。考察乐观锁与可加载性。

**当前准确答案：** Admin mutex 下重读当前快照并检查 If-Match；MySQL Save 在事务内 FOR UPDATE 再比较 expected，更新权威/历史/投影后 COMMIT，才 Publish。回滚读取历史内容但创建新递增版本。新增总字节检查使快照始终小于 4MiB 读取上限；超限拒绝且不推进版本。Poll 独立连接，版本只向前。

**源码入口：** `ModelGateService.cpp Admin/Publish/ConfigLoop；Persistence.cpp Save/Execute`。

**四层追问：** 两个实例同时写谁赢 → COMMIT 成功回复丢失怎么确认 → 回滚为何不能直接把版本减回去 → B 断 DB 后新版本如何观测。

**局限与下一步：** DB COMMIT 结果未知时客户端要重读状态，不能盲目重试同一修改。传播为最终一致；未来强控制面可以引入订阅加轮询兜底，但不消除分区取舍。

**实现与验证状态：** 多实例冲突、账户故障/stale、传播、4.9MB 基线重启失败及修复后拒绝已验证。

## 25. WAL 的 fdatasync、COMMIT、checkpoint 各保证什么？

**为什么问 / 考察：** 面试官要确认崩溃恢复边界。考察落盘顺序和重复交付。

**当前准确答案：** 请求线程只进有界内存队列；Spool Append 写 CRC/sequence frame，fdatasync 后 durable 才可被 Writer 读取。Writer 两表事务 COMMIT 后写 checkpoint.tmp、fdatasync、rename、fsync 目录，再清理已 checkpoint segment。durable 后 DB 前 crash 重放；COMMIT 后 checkpoint 前 crash 重放重复 request_id，主键 no-op 保证一条审计和 usage 行。

**源码入口：** `AuditWal.cpp Append/Scan/Read/Commit/Cleanup；Persistence.cpp Spool/Writer/WriteBatch`。

**四层追问：** write 返回为什么还不算 durable → 为什么还要 fsync 目录 → checksum 错和最终半帧为何不同处理 → checkpoint 先于 COMMIT 会丢什么。

**局限与下一步：** API 不等待 fsync，未 durable 队列可丢；物理存储可靠性依赖系统/磁盘。需要强审计 ACK 时要改变 API 提交契约，不能只把 WAL 开关打开就叫零丢失。

**实现与验证状态：** WAL 格式错误/尾截断、durable SIGKILL、COMMIT-before-checkpoint crash/replay 和幂等真实验证。

## 26. 数据库长时间断开、磁盘满、队列满和停机分别怎样？

**为什么问 / 考察：** 面试官评估服务会不会无限吃内存。考察有界降级和排空顺序。

**当前准确答案：** MySQL 审计失败重建连接；有 WAL 时 durable 记录重试，WAL 有 max_bytes，内存有 audit_queue，满或写失败计 dropped/full。无 WAL 时有限 retries 后丢弃。停机先取消连接/上游，再排空 work/control/stream 和审计，最后停止 IO；已 durable 未提交数据保留重放。

**源码入口：** `Persistence.cpp Enqueue/Writer/Spool/Stop；AuditWal.cpp Append；Server.cpp stop；ModelGateService.cpp Stop`。

**四层追问：** 数据请求和管理写在 DB 故障时有何区别 → shutdown_ms 到了是否强杀 fsync → WAL 恢复后如何避免无限积压 → 生产审计丢弃阈值该怎么告警。

**局限与下一步：** 同步 MySQL/fsync 调用可能延长退出，audit_shutdown_ms 不是进程 kill watchdog。扩大规模可单独审计持久服务/确认协议，但要先有吞吐和留痕需求。

**实现与验证状态：** MySQL 断连/恢复、有界 queue/drop、WAL 满与 crash/shutdown 测试；真实磁盘硬件故障未测。

## 27. 指标、日志和压测如何防止讲出虚假性能？

**为什么问 / 考察：** 面试官在核验项目证据。考察统计范围、采样和故障定位。

**当前准确答案：** 请求计数覆盖聊天 Process；Finalize 输出一次 request_id 终态日志/审计，并按有效 usage 累计 token counter。latency 分位来自最近 8192 个终态请求，排序取 floor((n-1)*p)，包含排队/模型/部分背压；不是纯网关 overhead 或全历史 histogram。Redis/配置分位也有样本上限；新增 pool/阶段使用固定桶 lifetime histogram，可跨实例聚合 bucket，旧分位不可平均。request Summary 补 lifetime sum/count 和 window_samples，Redis 补 Borrow/Pipeline count。标签只用固定池名和配置上游名，不能带 request_id/key/prompt。

**源码入口：** `ModelGateService.cpp Finalize/MetricsText/SyncStats；RedisPool.cpp Stats；Metrics/Metrics.h`。

**四层追问：** 为什么平均 QPS 不够 → 模型缓存和生成时间如何分开 → gauge 与 counter 怎么区别 → Redis/MySQL 开关、SSE、实例数不同能否直接比较。

**局限与下一步：** 未做生产容量/所有组合的隔离长期压测，不把短样本外推。扩大规模可加 histogram、分池资源指标、分段时间与资源曲线，并在同环境同模型同负载下比较。

**实现与验证状态：** FINAL_VALIDATION 记录命令/环境/耗时/失败；TSan 映射错误不能称 PASS。

## 28. 真实模型演示如何证明网关链路真实，哪些不是网关职责？

**为什么问 / 考察：** 面试官需要可复现业务结果。考察接口契约、可观察性和工程边界。

**当前准确答案：** demo_real_model.py 启动独立真实 llama.cpp，再独立启动 ModelGate；通过 Admin 注册两个 alias=m 上游和模型，创建 Agent/Key，打印真实 JSON 回答、SSE 字符、路由、usage、请求 ID、MySQL 审计，并实际停进程/重启验证切换和恢复。ModelGate 不下载权重、不启动 GPU、不做 Agent 编排；脚本是可清理的本地演示编排器。

**源码入口：** `scripts/demo_real_model.py；tests/real_model.py；docs/DEMO.md`。

**四层追问：** 为什么有 Mock 测试还要真实模型 → 如何证明 Key 没打印 → 单模型资源不足如何说明 → 0.5B CPU 数据能否代表线上大模型。

**局限与下一步：** 只验证本机模型和兼容服务，不承诺所有供应商/生产 GPU 性能。继续接入真实供应商需凭证、网络、模型名和失败计费契约验证，不能编造线上使用量或个人贡献。

**实现与验证状态：** 双真实模型 + Redis/MySQL/WAL 完整演示已运行；Mock 故障注入与真实推理结果明确分开。


## 本轮可深挖的证据

MySQL 为什么会 HTTP 全成功但丢审计：请求只入有界异步队列，旧 Writer 每条记录 prepare/execute 两次，峰值流量超过消费速度就触发 dropped。优化仅在同事务内改为最多 64 行、参数目标 256KiB 的多行语句；不是把队列调大或让请求等待数据库。第一 SQL 子批已写入、后续 usage 类型错误时整个事务仍回滚；COMMIT 后 checkpoint 前 crash 的原始重放幂等测试继续执行。最终测量还比较数据库实际行数，不能只看 HTTP success。

SSE 为什么不能逐行找 DONE：同一 event 的多个 data 应用换行合并，单行 [DONE] 后还有 data 不是结束标记。内部有界合并只用于 usage/DONE，不改转发字节；末尾无换行只在 clean HTTP EOF 容忍，截断传输不会因提前看见 DONE 而成功。media type 必须精确匹配，text/event-stream-invalid 不合法。

为什么没有 curl_multi：并发矩阵和延迟/chunk profile 能观察 Stream 排队及同步线程上限，但同机 Python Mock、负载端和 MySQL 共享 4 CPU，不足以证明线程调度是主热点。保留简单同步模型及工作池隔离，既承认长流的线程上限，也不把架构重写当优化成果。详细数值与失败记录见 PERFORMANCE/FINAL_VALIDATION。


## 最后性能轮可追问的证据

**为什么原先CPU降低但QPS也降低不能说更高效？** CPU只统计网关，客户端、Python Mock、Redis和MySQL共享4个逻辑CPU；线程可能在上游/提交/调度等待。同机顺序短窗口的QPS不能只归因于网关代码。最后轮先保存实际上一轮源码与二进制，再以相同严格正文/usage校验、有限配额、三轮及不同版本顺序测量；负向轮次也保留。最终性能恢复与否按PERFORMANCE顶部各场景判断，不能背诵历史14.4%为确定代码退化率。

**有哪些有Profile依据的小优化？** 关闭的INFO消息先构造JSON再被log丢掉，宏级enabled避免求值，不改变开启日志；std::any两次复制完整HTTP请求改move到run；SSE逐字符追加改有界memchr/span，仍调用原Line/Event；Chunk用to_chars；审计非WAL收到首条后最多合并5ms，prepared SQL按连接最多8项LRU复用。没有新内存池或curl_multi。gprof是另建-pg可执行采样，多线程调用数不精确，不能据其百分比宣称全进程提速。

**双网关missing怎么解释？** 先区分事件产生、成功入队、queue_full、writer retry、shutdown、WAL append与durable pending；记录生成数不等于数据库新增行数，重放/重复request_id仍只有一条DB记录。最后测试连业务403也核对ID集合，强制锁表验证每条损失可归属，DB不可用且WALdurable后恢复核对全部ID。历史32MiB MySQL fixture在累计表工作集/磁盘压力下会消费落后，本轮还加入固定历史seed压力，结果不能被“HTTP零错误”掩盖。

**5ms合批有没有降低数据保证？** HTTP原本不等审计DB COMMIT，窗口增加的是异步落库等待，COMMIT/fsync策略和WAL先durable后Writer/COMMIT后checkpoint不变；没有关binlog/redo持久化。停机跳过合批等待、仍受原预算；队列满/未fsync crash可丢，必须明确。语句缓存属于writer和其连接，失败先close statements再close连接，重连必须reprepare，控制连接不共享。

**为什么保留失败？** Release曾active慢请求断开及1200ms续租断言失败；增加clock/Redis TTL/score/steady诊断，不增TTL不删断言；单独5轮及随后完整测试通过仍不证明根因已消失。默认TSan映射失败与兼容PASS分开。能解释失败边界比笼统“全绿生产级”更可信，最终代码冻结不等于所有环境可靠性的数学证明。
