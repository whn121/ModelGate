# 2026-12-13 断电接续修改

> 历史报告，不作为当前提交的性能或可靠性结论。 归档说明见[证据索引](validation/README.md)。

保留断电前全部229个状态文件。应用源码、构建配置及测试断言未再改变；新建Release与历史14个受测二进制SHA完全一致。本次只补齐工程收口：

| 文件 | 目的和关键改动 |
|---|---|
| `docs/validation/performance-freeze/inventory.json` | 原文件为空对象；补全逐文件字节数和SHA256，不把清单自身放入其递归哈希 |
| `docs/validation/performance-freeze/resume-20261213/verify.py` | 只读核验所有原始样本重算、三版本源码对应、压缩完整性、命令日志引用及清单覆盖范围 |
| 同目录 `run.py`、`metadata-recovery.json`、`metadata-before-recovery.json.gz` | 记录工具append模式导致JSON叠写；保留原始字节、验证两个完整对象并无损恢复，修为非append读写加锁，验证两次结果及拒绝覆盖；测试结果不变 |
| `docs/validation/performance-freeze/resume-20261213/` 其余文件 | 本次重建/回归的命令与压缩日志、恢复指纹及Git状态；原有证据保留，不将本次回归QPS混入原正式矩阵 |
| `docs/FINAL_VALIDATION.md`、`docs/FINAL_AUDIT.md`、`docs/FINAL_CHANGES.md`、`docs/TESTING.md`、`README.md` | 标明断电接续结果、可复核入口与性能目标未全面达成的现状，历史内容保留 |

没有提交、暂存、推送、reset、clean、扩大重构或新增依赖。下方是断电前已实施的完整源码修改记录。

# 最终性能冻结轮修改记录

本轮起点就是下方上一轮未提交工程改进，HEAD仍为2822290；修改前逐文件SHA与历史current-source一致，仓库外保存了完整起点备份，仓库内`validation/performance-freeze/starting-source.patch.gz`可重建上一轮源码。下表仅列本轮新增差异，不把先前改动冒充本轮成果。

| 文件 / 函数 | 起点问题与本轮改变 | 语义、收益证据与风险 |
|---|---|---|
| include/Logger/AsyncLogger.h、src/Logger/AsyncLogger.cpp / enabled、LOG_* | 消息参数在log内部级别判断之前已经构造；终态JSON即使WARN配置仍分配/序列化。宏先enabled再求值 | 没有关闭新增日志或改变已开启级别内容；logger单测验证关闭表达式不执行、开启执行一次并写入。Profile的JSON对象/序列化热点支持，收益需看最终同口径负载 |
| src/Net/Connection.cpp / drainFrames | `std::any`复制到局部、再复制到lambda，完整body重复分配；改在初始化器检查后move到run回调 | 弱引用/线程归属/FIFO/过期完成不变；Profile有std::any::manage信号，大请求矩阵及原HTTP/关闭回归检验；未改getMessage接口语义 |
| src/ModelGate/UpstreamClient.cpp / Usage、Body | usage对象不必要拷贝→const引用；逐字节line追加→memchr找LF、按有界span append | 保留64KiB行/event、CRLF、多行、跨callback、取消和raw转发。Profile Body自身占比前约5.3%后约1.6%，不是全进程性能百分比；新增恰好64KiB行正例，原超界断言保留 |
| src/ModelGate/ModelGateService.cpp / Chunk | 每curl callback构造ostringstream及中间字符串→to_chars十六进制、一次reserve/append | HTTP chunk framing与实时发送不变；未合并事件，不弱化背压；原SSE字节/中断/慢读回归 |
| include/ModelGate/Persistence.h、src/ModelGate/Persistence.cpp / Writer、Execute、DisconnectAudit | 队列非空立刻写导致实际小批次和大量COMMIT；最多5ms或满batch合并；Writer独占8项SQL形状LRU缓存 | 同连接每次重新bind；错误先清缓存再close，控制SQL不缓存。原事务/幂等/COMMIT→checkpoint/默认队列/刷盘设置不变。可能增加异步落库等待≤5ms；数据库不可用/重连/部分子批回滚实测 |
| 同文件 / Enqueue、Writer、Spool、Stop、Stats | 旧total dropped缺归属；新增generated/enqueued/queue_full/after_stop/shutdown/wal_append/retry计数和inflight，停机有损失打一条汇总 | 保留既有可见丢弃合同，不把计数当无损保证；强制锁表300事件精确归属；WAL重放单独用durable/recovered/pending，不把恢复混成新生成 |
| scripts/bench_modelgate.py / one、measure、summarize | 新增request body大小、有限token budget、timeout数、response request_id、独立Mock正文/usage精确验证 | 成功吞吐不含失败；SSE验证所有data内容和usage/DONE。历史轻校验及严格口径区别在性能报告，最终三版本统一严格口径 |
| scripts/benchmark_matrix.py / main、run | WAL/profile/请求体、实际有限配额；runtime assert WAL；停止前等已发ID终态，关闭后精确核对DB集合，附聚合DB等待 | 四种限流安全机制保留；每实例独立WAL目录；多轮/并发/单单双网关，不用退出码代替持久化正确；输出拒绝覆盖 |
| tests/test_logger.cpp、CMakeLists.txt | 新增延迟日志表达式求值单测 | 原20项保留，另新增logger+audit压力，总22项 |
| tests/integration_audit_pressure.py、CMakeLists.txt | 双网关12000成功+200拒绝精确ID集合；WAL开关，队列满/写失败/退出、DB断开后WAL重连 | 正常12200全归属；损失场景必须满足守恒等式，日志和DB核对；原crash窗口测试不删 |
| tests/test_persistence.cpp / main | 补内存队列/重试/停机/after-stop计数守恒 | 不放宽原故障/幂等/回滚断言；缓存参数复用由真实DB测试覆盖 |
| tests/test_redis_pool.cpp、tests/integration_round2.py | 为真实失败增加续租最大循环间隔、active请求失败状态/近期终态诊断 | 原1200ms TTL与成功断言不变，不用增加TTL或跳过测试掩盖失租；失败历史保留 |
| tests/integration_stream.py / protocol_edges | 新增精确64KiB comment行正例 | 保证批量扫描没有把合法边界改成过严拒绝，原超大行/event和协议断言仍保留 |
| README、ARCHITECTURE、DEPLOYMENT、PERFORMANCE、TESTING、FINAL_VALIDATION、PROJECT_SHOWCASE、INTERVIEW_DEEP_DIVE | 当前/历史版本、指标/保证/性能冻结口径同步 | 不删除历史验收；本轮证据使用压缩日志和必要原始样本，构建/大量profiler产物在/tmp |

不采用：Reactor重写、curl_multi、内存池、取消配额、关闭SSE校验/背压、扩大audit队列、降低MySQL刷盘级别。历史性能差值不能全归因于单一模块；SQL等待和CPU Profile只能支持具体优化，最终是否恢复由同环境多轮数据判断。

<!-- PERFORMANCE-FREEZE-CHANGES-END -->

# 2026-12-12 本轮修改与行为记录

初始 HEAD `2822290`、工作区干净。实现范围保持原目录和架构；构建目录与临时数据库均在 /tmp。审计及优先级见 [FINAL_AUDIT.md](FINAL_AUDIT.md)，实际验收见 [FINAL_VALIDATION.md](FINAL_VALIDATION.md)，性能原始样本见 [PERFORMANCE.md](PERFORMANCE.md)。以下旧内容继续作为历史保留。

| 文件 / 函数 | 修改前 → 修改后 / 原因 | 验证与未解决边界 |
|---|---|---|
| `UpstreamClient.h/.cpp` Transfer/Header/Body/Line/Event/Timings/Complete/Stream | 前缀 media type、末个 Content-Type 覆盖、逐行 DONE/usage → 精确 media type、冲突拒绝、64KiB 行/event 有界 data 观察、clean EOF 尾行容忍；返回 curl timing。输出原始字节不重写 | baseline 回归明确 multiline/eof/false_done/bad_type/duplicate_type 失败，新用例通过；保留 LF/CRLF/断流/超大行/空 event。独立 CR/BOM/重连状态机不支持 |
| `WorkThreadPool.h/.cpp` ctor/submit/worker/expireTask/metricsText；`TaskQueue.h/.cpp` tryPush/statistics；`Task.h` | 只有共享 static counters → 兼容旧指标并补每实例 active/rejected/expired/started 与队列精确 size/capacity/peak、wait/execution histogram。queued_at 区分真实入池时间与请求收到时间，避免把收包/Redis 当队列等待 | deadlines 覆盖两池隔离、拒绝/过期、run/complete/expire 抛异常及 histogram；faults 验证 Stream 满时 Work 可用。Gauge 快照非事务，execution 不含 complete |
| `Metrics.h/.cpp` DurationMetric | 单个发送峰值指标 → 固定桶、累计 sum/count 的小型无依赖计时器；标签由调用者固定 | 单测桶边界、+Inf/count/sum；不是复杂监控框架，微秒精度，原子快照近似 |
| `ModelGateService.h/.cpp` Process/Execute/Finalize/MetricsText；`RequestContext.h` | 难定位池/阶段及切换原因 → receive_to_process/quota/connect/TTFB/first body/total/enqueue 指标、lifetime Summary sum/count（上游 count 按完成尝试，长流进行中不提前增加）、window size、Prom TYPE、attempts/switch reason/committed 元数据日志 | 集成/Sanitizer/性能矩阵；没有把 enqueue 耗时叫网络发送完成，窗口分位不能跨实例平均；不加 request_id/prompt/key metric label |
| `Server.h/.cpp` ctor/poolMetricsText；`src/main.cpp` | service 看不到 Server 持有的池 → 启动前注入 provider，Server 有效期覆盖请求处理；池名称为常量 work/control/stream | 完整 shutdown/取消/池隔离测试；没有全局裸指针池注册表，也不改变调度 |
| `RedisPool.h/.cpp` Borrow/Pipeline/Stats | sum 无准确观察 count（commands 不等于 Pipeline 次数）→ 分别记录借池及操作尝试次数，失败也计 | 原 Redis 故障、池耗尽、续租/释放测试；Lua、fail-closed 和配置语义保持 |
| `Persistence.h/.cpp` ctor/Enqueue/WriteBatch/Stats/MetricsText | 第二线程创建失败 terminate → 构造 catch Stop/join；每记录两 SQL → 同事务多行 prepared SQL（子批≤64行、参数目标256KiB）；补批次耗时和队列 peak/capacity | thread-start 注入修复前 SIGABRT；跨子批回滚、重复 ID、断 DB、WAL 崩溃与重放测试。单大记录保留旧单条行为；异步/WAL 未 durable 窗口、队列丢弃合同不变 |
| `bench_modelgate.py` one/measure/summarize/main | 无预热/重复、异常可中止、无首块时间 → 2000默认样本/预热/两轮、closed-loop、read1 首块、成功分位及独立错误、原始请求样本、环境 key | 完整直连/网关矩阵；客户端线程/GIL、同机竞争和新建 TCP 在报告显式说明 |
| `benchmark_matrix.py` main/resources/metrics | 16 请求单并发、缺精确源码对应 → 1/16/64/128、多 profile、四DB组合/单双网关、直连控制、CPU/RSS/threads/队列/阶段快照、gzip原始样本、build manifest、关闭后审计/usage 实际计数；每格持久保存，拒绝覆盖 | 同脚本顺序 baseline/current，2000×2/格；短时间高并发不是生产容量，无推理的 Mock 不冒充真实模型 |
| 新 `scripts/mock_upstream.py` | echo 非可配置固定大小负载 → 独立固定 JSON/SSE、大小、初始延迟、chunk数量/间隔、HTTP错误/中途断开 | 最终两种 profile 矩阵；字节参数表示内容大小，HTTP/SSE envelope 另计；Python 标准库可能成为瓶颈 |
| `tests/integration_stream.py` protocol_edges | 主要正常流/断流断言 → 新增11边界，校验bytes/usage、attempt计数、active lease归零 | 旧测试全部保留；内核可能合并写入，延迟分片增加跨 callback 机会，不伪称穷举所有 TCP 分割 |
| `tests/integration_faults.py`；`test_deadlines.cpp`；`test_persistence.cpp` | 补池隔离、异常回调、histogram、真正 SQL 子批失败后的事务边界 | 原断言不降低，原64MB慢读flood保留；新增测试对应改变的关键语义 |
| 新 `tests/test_startup_failure.cpp`；CMake | 无线程创建异常确定性验收 → GNU/libstdc++ 链接器 wrap 第二次 thread start，IO/Persistence/Work各一测试，10s超时、fd恢复 | 保留原17项，GNU总20项；只测试端依赖实现ABI，生产无故障开关。IO怀疑被实验排除，原实现未改 |
| 现有 README/ARCHITECTURE/PERFORMANCE/TESTING/FINAL_VALIDATION/PROJECT_SHOWCASE/INTERVIEW_DEEP_DIVE/FINAL_AUDIT/FINAL_CHANGES | 旧成果似覆盖新源码、混淆指标与性能边界 → 分离历史和当前，链接实际命令/源码/样本，说明限制和求职展示口径 | 旧证据不删除。未新增重复产品文档；validation下新证据按本轮独立保存 |

没有优化 Reactor、Connection、路由算法或 Redis Lua：原有 generation/weak ownership、CAS、lease mutex、epoch、背压和 shutdown 保护有实现与回归支持。没有测得值得进一步改动的 JSON拷贝/锁/原子热点，不把推测包装成 profiler 结论。curl_multi 未实施。

---

# 本轮实际修改与问题关闭

> 本报告保留功能收口阶段（截至 `4508943`）的结论、源码位置和原始结果；后续工程清理与重新验收见 [CLEANUP.md](CLEANUP.md)。

基线 `6446d20`；原 `src/main.cpp` 用户排版改动保留后在修改范围内统一格式。源码/脚本和文档均已完成，未重写历史、未删有效测试/证据。最终提交号取 DELIVERY_MANIFEST/最终交付答复，避免本文件自引用 commit。

## 问题关闭

| 项目 | 实际变更 | 验证 |
|---|---|---|
| P1-01 deadline | Redis 非阻塞 poll 贯穿借池/初始化/命令截止，首字节→排队/curl/发送绝对截止 | Redis pause、pool wait、迟到任务无上游、慢读 SSE；17 项全回归 |
| P1-02 慢接收 | receive_timeout_ms、firstByte 时间、100ms IO 超时扫描 | 静默、滴流头、缺 body 被关；合法分片通过 |
| P1-03 半开取消 | Report neutral 归还槽位，取消不当成功 | neutral/失败/成功/旧 epoch 与真实 OPEN/恢复 |
| P2-01 重复领取 | local 原子拒绝重复；Redis live/seen 分离；拒绝不占 ID | 32 路重复、释放后重复、旧断言“拒绝后可重试”保留 |
| P2-02 过期退款 | 两 backend 过期均保留预留，steady 有效期保护 | local/真实 Redis actual=0 到期不退款；老 lease 不删新租约 |
| P2-03 Retry-After | 日期/数字校验、单头替换、停止透明重试 | 实际 socket 日期单头/无 fallback；保留数字旧用例 |
| P2-04 不可加载快照 | 配置总量 2MiB、验证约4KiB envelope余量、Save 防御 | 4.9MB 基线复现；新限制拒绝不推进版本；重启/回滚/投影 |
| P2-05 文档链路 | 实际 Process/Execute/Connection 及 IO 最后退出顺序 | 源码入口/相对链接核对 |
| P2-06 request_id | 一次 JSON 终态 metadata 日志，usage token/释放失败计数 | 响应→一次日志→一条 MySQL 审计；无 KEY/ADMIN/Bearer |
| 新 P2-07 原始 header CTL | trim 前校验 VT/FF/NUL | 新 parser 断言与旧协议回归 |
| D-01 固定窗放量 | RPM/TPM 定点令牌桶，RPM默认burst=1，TPM退款/欠债TTL | local时钟、Redis future-at/TTL冻结区间、真实 Redis TIME 边界 1/20 放行，多维原子拒绝 |

已知 3 P1、原 6 P2 及新 1 P2 全部关闭；不通过删除测试或降低断言关闭。保留 JSON 权威/实体投影、Reactor、现有池和 WAL，未引入依赖、Web 后台、微服务或无实际用途抽象。

## 核心源码位置

- `src/ModelGate/TrafficController.cpp:106` — `bool TrafficController::Acquire`。
- `src/ModelGate/TrafficController.cpp:270` — `void TrafficController::Release`。
- `src/ModelGate/TrafficController.cpp:337` — `void TrafficController::Renew`。
- `src/ModelGate/RedisPool.cpp:109` — `std::size_t RedisPool::Borrow`。
- `src/ModelGate/RedisPool.cpp:142` — `bool RedisPool::Connect`。
- `src/ModelGate/RedisPool.cpp:167` — `std::vector<redisReply *> RedisPool::Pipeline`。
- `src/ModelGate/ModelGateService.cpp:340` — `void ModelGateService::Process`。
- `src/ModelGate/ModelGateService.cpp:662` — `void ModelGateService::Execute`。
- `src/ModelGate/ModelGateService.cpp:849` — `void ModelGateService::Finalize`。
- `src/Net/Connection.cpp:320` — `bool Connection::sendRaw`。
- `src/Net/Connection.cpp:986` — `bool Connection::timedOut`。
- `src/ModelGate/ModelGateConfig.cpp:102` — `bool ValidateConfig`。
- `src/ModelGate/UpstreamRegistry.cpp:93` — `void UpstreamRegistry::Report`。
- `src/ModelGate/UpstreamClient.cpp:141` — `else if (name == "retry-after"`。
- `src/ModelGate/Persistence.cpp:222` — `bool Persistence::Save`。
- `src/ModelGate/HttpProtocol.cpp:119` — `const std::string raw_value`。

## 新增/调整的测试和工具

- 新 `test_quota_regression.cpp`：定点 refill、自然分钟不重置、回拨、refund/debt、expiry、32 线程重复 ID、三维失败原子性、half-open neutral 和 epoch。
- 新 `test_quota_redis.cpp`：真实 Redis Lua、repeat/refund/debt TTL/过期不退款、时钟回拨TTL保留、错误类型前置检查、池等待 deadline/恢复；由真实集成 fixture 强制调用，缺环境不静默 PASS。
- 新 `integration_final.py`：socket 行为、Redis deadline/慢接收/慢读、Retry-After、总配置上限/加载/回滚、日志审计和真实分钟边界。
- 调整 `test_config.cpp` 默认/范围/roundtrip/配置容量；`test_http_parser.cpp` 原始控制字符；`integration_governance.py` 仅显式设置 rpm_burst=1000 保留旧 RPM 连续放行断言，默认burst=1另测。
- 原 15 个 CTest 不删，新增 2 项，共 17。direct Redis 程序在 fixture 内执行，未假称额外独立 CTest 个数。
- 新 `scripts/demo_real_model.py`：真实模型可见完整演示；`scripts/benchmark_matrix.py`：同机基线/当前、DB组合、JSON/SSE、实例数对照与资源。
- `scripts/package.py` 默认本轮 base=6446d20；仍从干净已提交 Git archive 打包，原始日志排除、报告保留，manifest 和包 SHA256。

## 配置/升级兼容性

新增 traffic.rpm_burst 默认1、范围1..1000000；traffic.receive_timeout_ms 默认10000ms、范围100..3600000ms，Parse/Validate/ConfigJson roundtrip 都覆盖。RPM桶容量=min(limit,burst)、TPM容量=limit，0关闭维度；连续 refill 不是滑动60秒硬上限。发送允许固定100ms收尾，IO扫描100ms有调度容差。

配额存储由 :counts 改 :bucket；共享prefix实例需停机统一升级，不支持旧/新混跑；不自动删外部Redis数据。Key去重约60s，不是永久业务幂等。Redis hostname 构造时解析一次，DNS变化需重启。总配置大小限制是兼容边界，已有超大快照升级前需缩小，不能静默裁剪。

## 实际验收与剩余边界

干净 Release **17/17**，97.15s；ASan/UBSan **17/17**，89.35s；TSan **兼容子进程 setarch -R 条件下17/17**，90.10s，默认环境2/17/映射失败记录完整保留。最终真实双 llama.cpp+Redis/MySQL/WAL演示 **PASS**（约30.01s）；性能矩阵64格/1024请求零错误，短样本不作提速承诺。命令和环境见 FINAL_VALIDATION。

接受边界：TPM软预算、Redis结果未知/TTL/failover非强计费、失租无法fence远端推理、异步审计可丢、撤权最终一致、MySQL/fsync无强制实时中断、单请求HTTP、无内置TLS/Cluster。没有把这些未实现能力写成支持。未重跑长期soak/真实GPU/跨机failover。

## 本轮文件清单

以下不逐个展开原始证据日志；完整路径/源码指纹在 validation/final，全部纳入Git，正式包排除原始日志。

- `CMakeLists.txt`
- `README.md`
- `deploy/redis-acl.example`
- `docs/API.md`
- `docs/ARCHITECTURE.md`
- `docs/DEMO.md`
- `docs/DEPLOYMENT.md`
- `docs/FINAL_AUDIT.md`
- `docs/FINAL_CHANGES.md`
- `docs/FINAL_VALIDATION.md`
- `docs/INTERVIEW_DEEP_DIVE.md`
- `docs/PERFORMANCE.md`
- `docs/PROJECT_SHOWCASE.md`
- `docs/TESTING.md`
- `include/ModelGate/ModelGateConfig.h`
- `include/ModelGate/ModelGateService.h`
- `include/ModelGate/RedisPool.h`
- `include/ModelGate/RequestContext.h`
- `include/ModelGate/TrafficController.h`
- `include/ModelGate/UpstreamRegistry.h`
- `include/Net/Connection.h`
- `include/Reactor/EventLoop.h`
- `scripts/benchmark_matrix.py`
- `scripts/demo_real_model.py`
- `scripts/package.py`
- `src/ModelGate/HttpProtocol.cpp`
- `src/ModelGate/ModelGateConfig.cpp`
- `src/ModelGate/ModelGateService.cpp`
- `src/ModelGate/Persistence.cpp`
- `src/ModelGate/RedisPool.cpp`
- `src/ModelGate/TrafficController.cpp`
- `src/ModelGate/UpstreamClient.cpp`
- `src/ModelGate/UpstreamRegistry.cpp`
- `src/Net/Connection.cpp`
- `src/Reactor/EventLoop.cpp`
- `src/main.cpp`
- `tests/integration_final.py`
- `tests/integration_governance.py`
- `tests/test_config.cpp`
- `tests/test_http_parser.cpp`
- `tests/test_quota_redis.cpp`
- `tests/test_quota_regression.cpp`

原始证据目录中新增文件数：117；见[当时的证据清单](https://github.com/whn121/ModelGate/blob/450894391f840e00b2344947691344d2eec6c49b/docs/validation/final/evidence-inventory.json)。清单保留旧路径与 SHA-256，按封存提交复验，见[取回与校验说明](https://github.com/whn121/ModelGate/blob/main/docs/validation/README.md#按旧路径复验)。

发布前追加仅修复 bucket TTL 对 Redis 回拨冻结区间的保留，并增加真实 Redis 回归；在原17/17之外重新全量验收最终源代码。源码独立提交，不覆盖先前历史。
