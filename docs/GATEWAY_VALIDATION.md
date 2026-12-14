# 网关验收：过载、取消和账本恢复

## 混合故障与容量复核

复核日期：2026-12-14。

产品二进制沿用 `72def1f`（Release ELF SHA-256 `7c74a918abb8b08efd799e4109479e2756994e7c4c12927810d4c29b2e945d73`）。本节只新增测试与观测，不改变默认配置、Reactor、Finisher 或账本语义。下文的测试计数与吞吐数字属于对应的历史版本。

```bash
MODELGATE_BIN="$PWD/build/modelgate" python3 -B tests/integration_stream_recovery.py \
  --rounds 3 --output build/stream-recovery.jsonl
python3 -B tests/gateway_capacity.py --binary build/modelgate \
  --case mixed-100 --work-threads 4 --shared-slots 8 --output build/capacity-8.jsonl
python3 -B tests/gateway_capacity.py --binary build/modelgate \
  --case mixed-100 --work-threads 4 --shared-slots 10 --output build/capacity-10.jsonl
```

**SSE 收尾。** 两个网关、临时 Redis/MySQL、各副本独立 WAL、固定 Mock 上游；在线 JSON 和 SSE 各 25/s，1.5 秒 × 3，种子 `411/412/413`。每轮四条离线流分别在上游响应头前断开、暂停背压时断开、首内容后截断、首内容后上游超时。断开和截断在同一注入点，超时由 1200 ms 的**上游请求超时**触发；该用例采用 10000 ms 的产品默认租约，原独立 1200 ms 短租约试验不改。短租约配置下的早期样本有一轮提前取消，未计为传输用例通过。

- 在线 JSON、SSE 各 **114/114**；首个有效 SSE 内容事件 P99 各轮 **9.23–15.74 ms**，发生器派发 P99 **0.75–1.13 ms**。截断和超时各返回一个带原请求 ID 和准确错误码的 SSE 错误事件，不返回 `[DONE]`。四种故障流在 Mock 及账本中均只有一次上游尝试。
- 12 条故障请求均有对应的审计终态和一条 `unknown` 用量尝试（用量为 `NULL`）；事件计数与实际落库对账。活动流、许可、两端请求 TCP socket、Redis 本地租约和 WAL/审计待处理量在注入后 **1.37–1.41 秒**采样回到零；包含在线波次剩余时间和采样间隔，不是单个取消调用的延迟。依赖连接池保留的连接不算请求泄漏。
- 入口为 `ModelGateService::AsyncStream::Complete/Finish`、`AsyncUpstreamStreams::Impl::Run/Finish` 和 `TrafficController::Release`。这次没有注入持续 Redis/MySQL 中断；不能据此确认依赖故障下 Finisher 不积压，也不承诺审计无丢失。Release 全套 **30/30**（含两个本地真模型用例），ASan/UBSan 流式定向 **4/4**；调整新用例的夹具后，两种构建均单独重跑新用例通过。

**容量。** 同一二进制、双网关、共享 Redis、Mock、MySQL 关闭，2.5 秒 × 3；在线 JSON/SSE **各自**使用表中速率。验收仍为完整率 ≥99%、有效 SSE 首事件 P99 ≤100 ms、派发 P99 ≤20 ms。背景流不保持到观察结束的轮次保留原始数据但标为无效。

| 在线档 | worker/副本 | 共享槽位 | JSON 完整 | SSE 完整 | 达标 / 有效 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 25/s，不保护离线占用 | 1 | 8 | 0/189 | 0/189 | 0/3 |
| 25/s，保护在线余量 | 1 | 8 | 189/189 | 189/189 | 3/3 |
| 75/s | 1 | 8 | 537/564 | 546/564 | 0/3 |
| 75/s | 2 | 8 | 564/564 | 564/564 | 3/3 |
| 100/s | 4 | 8 | 749/750 | 748/750 | 3/3，有拒绝 |
| 100/s | 4 | 10 | 750/750 | 750/750 | 3/3，无拒绝 |

`100/s` 的 1/2 worker 基线各有一轮背景流提前退出，原因未确定。追加带续租等计数的三轮对照未重现背景流提前退出，但仍出现 `CONCURRENCY_LIMIT`；1 worker 组也有 `QUEUE_TIMEOUT`。采样未观察到持续的完成队列积压，不用低频采样排除短时排队。10 槽是给上游更多在途额度，不是同配额提速；不改默认配置，不把结果外推到其他模型或生产流量。

**共享 TPM。** 固定总并发 8、全局 TPM 60。只有一条离线流在途，预留 60 Token 时，另一副本的在线请求预留 12 Token 被 `TPM_LIMIT` 拒绝；仅把离线预留改到 12，在线请求正常完成。`TrafficController::Acquire` 中离线 scope 只加并发限制，不能隔离全局桶。这是有意测出的策略边界；现有默认未启用全局 TPM，没有业务预算要求前不新增分层预算或借用策略。

**短租约首次失效。** 原样专项复跑第 1 轮通过，第 2 轮断言失败：墙钟与单调时钟的采样差值跳变约 **1166 ms**；首次失租时本地仍剩 **1095 ms**，Redis `PTTL=-2`，三个 scope 分数均已落在 Redis `TIME` 之前，Redis 传输和池等待错误计数为零。只在独立 Redis 测试进程中把墙钟拨快 2 秒，复现键提前过期、续租失败但无传输错误；另做的 Redis 停答 750 ms 对照有传输错误，停止网关 1500 ms 的对照则跨过本地有效期。该证据确认**本次过期机制**，不能证明墙钟变化来源或每一次历史失败都相同。`TrafficController::Renew` 继续在未确认续期时取消，不重建失效租约、不放宽原测试；否则可能让网关在共享槽位已被他人使用时继续执行。

本机原始运行（含失败、无效样本和时钟注入脚本）见 `build/local-evidence/stream-recovery-72def1f/`。没有新增吞吐提速、常态连接零泄漏、零丢失、真实断电或生产容量保证。

## 多模型轮询与真实上游路由复核（2026-12-14）

- `UpstreamRegistry::Pick` 原先让所有模型共用轮询游标。两个模型各有两个健康端点、交替请求 A/B 时，修复前连续四组都是 `a1 b2`；修复后依次是 `a1 b1`、`a2 b2`、`a1 b1`、`a2 b2`。`tests/test_router.cpp` 保留这个回归，并检查健康和故障重试排除规则。
- 在 WSL 的独立 Release 构建中启用 `MODELGATE_REAL_MODEL_TEST`，**29/29** 通过。`tests/real_model.py` 启动同一份 Qwen2.5-0.5B GGUF 的两个本机 llama.cpp 进程：配置禁用后 JSON 和完整 SSE 都走剩余端点，回滚后两个端点恢复可选；仍检查进程故障和客户端断开。`real_model_tenant` 另外核对了在线/离线 JSON/SSE 的 MySQL 用量，四个样本合计 160 tokens。这验证的是网关路由与用量记录，不是双引擎兼容、模型部署或计费准确度。
- 独立 ASan/UBSan 构建定向通过 **3/3**：`router`、`integration_stream_async_protocol`、`integration_failover`。本轮未重测吞吐或 TSan；历史数据和限制见下文。原始日志、最小复现和发布测试二进制指纹保留在本机忽略目录 `build/local-evidence/routing-closeout/`。

## 续租和完成队列复核

本轮基线：WSL 真实仓库 `main` 的 `b021b14`。只修改 Redis 回复处理、租约初始化顺序及对应测试；下文其他章节保留上一轮网关交付的结果。

- **已复现并修复：** `RedisPool::Pipeline` 收到一个 Redis 命令错误后曾丢弃整个批次的回复。用独立 Redis、1200 ms TTL 创建三条租约，把中间一条的 key 改成错误类型：基线 3 次均取消 `3/3`，修复后只取消 `1/3`。传输中断则保留已读到的回复前缀、断开未对齐的连接；未收到成功确认的租约仍取消，不重试不延长。`RedisPool::Command` 继续向单条命令调用者返回失败。`CheckPartialPipeline` 也检查重连后不会误读上一批的回复。
- **源码确认：** `TrafficController::Acquire` 此前先将对象登记进 `leases_`，再读取可能已被 `Renew` 修改的 `valid_until`。现在先初始化请求的本地截止时间，再在控制器锁保护下发布。`Renew` 与 `Release` 仍由每条 Lease 自有锁串行化，Redis Lua 的过期、释放和结算语义没有变。
- **历史偶发原因仍未知：** 历史 1200 ms 用例失败时 Redis 错误计数为 0，与注入故障的表现不一致。重建的 Release 基线和修复版分别连跑原 1200 ms 用例 8/8 通过，TTL、调度周期和既有断言未放宽。首失租诊断现检查真正被取消的对象及全部 scope；进程或 Redis 时钟异常仍不能据现有数据排除。

单网关短 SSE 测量开启真实本机 Redis、MySQL 用量意图和 WAL；上游为固定短响应 Mock，每组 3 轮，各轮使用独立 WAL 目录，停机后核对 MySQL 的审计和用量入库数。临时探针记录 `Publish` 入队深度、到 Finisher 出队的等待、完成回调与出队后整个收尾耗时；收尾后才写测量文件，不进入发布二进制。下表 P99 为各轮的范围，深度包含刚入队的任务、不含正在运行的回调。

| 负载 | 队列深度峰值 | 等待 P99 | 回调 P99 | Finisher 收尾 P99 |
| --- | ---: | ---: | ---: | ---: |
| 每秒 100 条短流，4 秒/轮 | 1 | 0.199–0.208 ms | 0.555–0.651 ms | 0.558–0.653 ms |
| 每轮 8 波、每波 16 条 | 6 | 0.737–1.605 ms | 0.363–0.685 ms | 0.363–0.687 ms |
| 同上，先预热两波 | 9 | 0.868–2.074 ms | 0.336–0.563 ms | 0.337–0.564 ms |

基线和修复版的普通二进制分别完整返回 `1200/1200` 条固定速率请求，以及每组 `384/384` 条突发请求。固定速率端到端 P99 基线为 14.40–15.26 ms、修复后为 13.87–48.13 ms；没有额外预热的突发组为 50.41–96.16 ms 对 54.15–61.79 ms，预热后为 50.92–58.20 ms 对 51.47–60.15 ms。探针版曾在一轮突发里测到 357.93 ms 的端到端 P99，该轮队列等待 P99 为 1.61 ms，不能把端到端异常归因于 Finisher。结果不支持性能改善或稳定退化的结论，也没有覆盖高并发数据库/Redis 故障时的持续积压。

`AsyncUpstreamStreams::Impl::Run` 持有 CURLM，先摘掉 easy handle 再把 Job 交给 Finisher；`AsyncStream::Complete/Finish` 才处理重试、终态、租约、审计和归还许可。停机先停止并排空异步流，再停持久化。当前短流样本没有显示需要并行化 Finisher；`AsyncStream` 已集中一次流的快照、租约、许可和回调，保留原边界。串行健康探测、同步 curl 连接复用、JSON/请求体复制和审计 Writer 没有新的热点证据，不改。

Release 全套 27/27；ASan/UBSan 定向 8/8；Redis 用例在 TSan 默认环境因地址映射未能运行，使用 `setarch x86_64 -R` 后定向用例通过。Redis 复现入口为 `ctest --test-dir build --output-on-failure -R '^integration_round2$'`。本机原始记录和临时探针保留在 `build/local-evidence/lease-final-review/`。

## 复测：100/s 档、TSan 和审计边界

同一 `3369863` Release 二进制，两副本网关、本地 Mock 和 Redis，MySQL 关闭；每种配置跑 2.5 秒 × 3 轮，种子 `411/412/413`。离线共享并发上限始终为 4，每轮核对背景流准入、发生器派发和请求完整性。首先只改普通 worker，再固定 4 worker/副本单独对照共享配额。沿用完整率 ≥99%、首内容事件 P99 ≤100 ms 和派发 P99 ≤20 ms 的验收线。

| 对照 | 在线档（JSON、SSE 各自） | worker/副本 | 共享总槽位 | JSON 完整 | SSE 完整 | 达标轮数 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| worker 配对 | 75/s | 2 | 8 | 564/564 | 564/564 | 3/3 |
| worker 配对 | 75/s | 4 | 8 | 564/564 | 564/564 | 3/3 |
| worker 配对 | 100/s | 2 | 8 | 702/750 | 689/750 | 0/3 |
| worker 配对 | 100/s | 4 | 8 | 744/750 | 747/750 | 2/3 |
| 槽位配对 | 100/s | 4 | 8 | 745/750 | 749/750 | 3/3，有拒绝 |
| 槽位配对 | 100/s | 4 | 10 | 750/750 | 750/750 | 3/3，无拒绝 |

在这些样本里，增加 worker 能减少但不能消除 `CONCURRENCY_LIMIT`；总槽位 8 在两次对照中都有拒绝，达标也不等于请求全完成。总槽位 10 允许更多实际在途上游请求；这是提高治理额度后的本机工作点，不是同配额提速。未变更默认配置，不向其他模型、负载或机器外推。历史 JSON64 的 `2327.68` 和 `2472.82 QPS` 是另一负载、不同运行窗口，不能拿此结果证明吞吐全面恢复。

Redis 定向 TSan 复跑：默认配置 3 次均未完成（一次 `unexpected memory mapping`、两次 `SIGSEGV` 无诊断，不把后两次也断言为同一原因）；`setarch x86_64 -R` 下 3/3 通过。原 1200 ms 断言保留，历史偶发原因仍未知；这不是全套 TSan 或无数据竞争的证明。

`wal_format` 和 `integration_audit_pressure` 本次 2/2。禁用 WAL、锁住审计表且压满有界队列：300 个 HTTP 请求成功，后端账目上 273 条未能入队、11 条重试放弃、16 条停机超预算，全部可计数，不等于零丢失。另一个开启 WAL 的 MySQL 中断场景，1200 条记录已 durable，恢复后审计 ID 集合完整、usage 行数为 1200。本次只核对故障窗口，不把 HTTP 响应改成持久化确认，也不承诺财务级计费。

本机原始记录和配对运行脚本：`build/local-evidence/capacity-tsan-audit-recheck/`。公开的固定种子负载和判定保留在 `tests/gateway_capacity.py`。

## 源码核对

基线来自 Ubuntu 24.04 WSL 的 `/home/whn/ModelGate`，`main` 当时指向 `2822290`，实验使用其上已有未提交源码，不把它当作裸 HEAD。原有流量分级、异步 SSE 和账本不用重写：

| 链路 | 实现 | 当时能证实什么 |
| --- | --- | --- |
| 准入和 Token | `ModelGateService::Process`、`TrafficController::Acquire/Release` | 真实 Redis 租约、准入、用量补差已有用例；并发隔离不阻止离线消耗全局 RPM/TPM |
| SSE | `Connection::sendRaw/trySendRaw`、`AsyncUpstreamStreams::Impl::Run` | 同步等待发送预算；异步使用 pause/resume，现有协议测试检查字节完整性、取消和许可释放 |
| 账本 | `Persistence::BeginUsageAttempt/WriteBatch/Writer`、`AuditWal::Append/Scan/Commit` | 有意图、幂等终态、进程退出重放；未覆盖意图读超时后服务器已写入、客户端提交返回不明和部分刷盘边界 |

## 容量对照

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
python3 -B tests/gateway_capacity.py --binary build/modelgate --output build/capacity-1w.jsonl
python3 -B tests/gateway_capacity.py --binary build/modelgate --work-threads 2 \
  --case mixed-50 --case mixed-75 --case mixed-100 --case mixed-200 --output build/capacity-2w.jsonl
python3 -B tests/gateway_capacity.py --binary build/modelgate --seconds 12 \
  --case mixed --case mixed-scrape --case mixed-warn --output build/capacity-observe.jsonl
```

输出路径必须不存在。两网关、共享本地 Redis，MySQL 关闭；Mock 最少等待 20 ms（JSON）或 6 ms（短 SSE）再发响应，长流发送一个事件后挂起，慢读客户端只读完响应头。慢读起跑验证要求两个实例都观察到异步暂停；结束验证背景流仍占许可，客户端关闭后许可回到零。过载试验每格 2.5 秒，固定种子 `411/412/413`，按到达计划发送短流，不等上一次完成；每副本网关先经 JSON/SSE 探测预热。采集网关、Redis、生成器 CPU 时钟、进程线程、RSS 和 socket FD，另保存工作池和准入指标。

验收按每轮判定：在线 JSON、SSE 分别至少 **99% 完整**，短 SSE **首内容事件 P99 ≤ 100 ms**，发生器派发落后 P99 ≤ 20 ms。长流在窗口内持有，不算业务完成；慢读流未被完整消费。阈值用于受控对照，不是生产 SLO，也不是模型 TTFT。

总共享并发 8，隔离后离线上限 4；同一测试种子、负载、二进制和配额下，只调整每副本普通工作线程数。表中是最终二进制三轮加总的完整数（标明修复前的行除外），合格按单轮阈值而非加总判断。

| 场景（在线 JSON、SSE 各自的发送档） | 普通工作线程/副本 | 在线 JSON | 在线 SSE | 达标轮数 |
| --- | ---: | ---: | ---: | ---: |
| 无背景，25/s | 1 | 189/189 | 189/189 | 3/3 |
| 无背景，100/s（修复前对照） | 1 | 695/750 | 702/750 | 0/3 |
| 组合争用，25/s，无保护 | 1 | 0/189 | 0/189 | 0/3 |
| 组合争用，25/s，有保护 | 1 | 189/189 | 189/189 | 3/3 |
| 组合争用，50/s，有保护 | 1 | 375/375 | 375/375 | 3/3 |
| 组合争用，75/s，有保护 | 1 | 538/564 | 547/564 | 0/3 |
| 组合争用，75/s，有保护 | 2 | 564/564 | 564/564 | 3/3 |
| 组合争用，100/s，有保护 | 1 | 592/750 | 600/750 | 0/3 |
| 组合争用，100/s，有保护 | 2 | 711/750 | 718/750 | 0/3 |

**怎么解释：** 无保护组 8 条背景流占满共享租约；限制离线后每轮拒绝 4/8 条背景流，留出在线余量。75/s 档的第一个异常是普通工作队列开始堆积，部分短请求最后以 `CONCURRENCY_LIMIT` 拒绝。增加普通工作线程后该档队列峰值由两副本最高 9 降到 1，达到验收线。100/s 档仍有共享并发拒绝，不能说所有容量问题都解决。这里选择**配置调优和运维说明**，不重写传输层、扩大默认并发或改 Token 策略。

**系统容量和策略容量不是一个数。** 无背景组只采样 25、100/s 两档，不能用它找出裸系统上限；有背景组在约定配额下每轮持有 4/4 个离线许可、拒绝 4 次，不代表完成了 4 个离线任务。相同 25/s 组合负载下，策略交换的是离线准入机会，不是关闭在线观测或少发在线请求。两线程通过的最高实测档为在线 JSON 与 SSE 各 75/s，不外推到机器、正常长流持续时间或加 MySQL 后的容量。

### 慢读还暴露了一个 CPU 问题

短流完整率仍正常时，单因素对照显示两个网关的 CPU 异常只在慢读出现。`AsyncUpstreamStreams::Impl::Run` 在暂停的 easy handle 存在时可能反复快速返回，没有传输进展也继续轮询。修复只在已有暂停且一轮不足 1 ms 时等待剩余时间；新任务提交和停机可打断等待，不改变原有暂停超时、恢复、取消和收尾语义。

相同 12 秒组合负载、正常采集下，两网关合计消耗从 **24.33–24.71 CPU 秒**降到 **1.15 CPU 秒**，在线 JSON 和 SSE 修复前后各完整 **900/900**。复测要求各轮保留原在线验收线、背景流触发暂停并按预期释放，以及两网关合计低于 12 CPU 秒。这个结果不代表其他流量或接近饱和时没有延迟代价。

## MySQL 与 WAL 故障

```bash
ctest --test-dir build --output-on-failure \
  -R '^(wal_format|integration_tenant_platform|integration_audit_pressure)$'
```

- **意图读超时：** 私有 MySQL 在插入意图时延迟返回；网关拒绝派发，Mock 独立确认无请求，而数据库最终确有 `pending`。移除故障后，后续请求能正常派发。
- **终态回执不明：** 在真实 COMMIT 成功后，让测试端的 `mysql_query` 返回失败，验证重试后只有一条结算和一条用量记录。该钩子模拟失败回执，不是网络丢包。
- **重放再次退出：** 在真实 COMMIT 之后、WAL 检查点重命名前退出；重放时在同一边界再退出，随后两次启动，确认仅有一条结算。触发器让意外的重复结算直接失败。
- **刷盘与截断：** 测试独立子进程在 `fdatasync` 前后退出，另注入同步错误。已确认写入仍能读取，刷盘失败会回滚未确认追加；已有尾部短帧与非尾段损坏测试验证截断边界。未刷盘的数据可能留在内核缓存，**不等于验证了断电恢复**。
- **积压恢复：** MySQL 停止期间存下审计记录，恢复后用精确请求 ID 集合对比 1,200 条记录，不用计数相等代替集合相等。它不是跨 Redis/MySQL 事务验证。

## 观测和排障

| 采集与日志（每组 3 × 12 秒） | 修复后双网关 CPU 秒/轮 | 首内容事件 P99/轮 |
| --- | ---: | ---: |
| 约 2 Hz，INFO | 1.15–1.15 | 10.07–10.48 ms |
| 约 40 Hz，INFO | 1.51–1.55 | 10.06–10.25 ms |
| 约 2 Hz，WARN | 1.05–1.08 | 10.01–10.50 ms |

每种采集组在线 JSON、SSE 各完整 900/900，未观测到抓取失败；高频抓取与 INFO 日志并非零成本。20 秒方案中，修复后两次运行分别留下八个、三个通过背景流校验的试验，随后均因背景流提前退出而中止，原样保留。该窗口跨过 `CURLOPT_LOW_SPEED_TIME` 的 15 秒设置，不能把提前退出视为同等慢读对照，也不能仅凭当前记录确定每个退出的原因。表格是修复前后各用同样 12 秒协议重跑的结果。容量档原始数据仍使用原 2.5 秒协议。


`DurationMetric` 使用固定桶和原子计数，线程池标签来自固定名称；请求 ID 不作为指标标签。`MetricsText` 采样需要读取持久化/配额状态并访问聚合锁，并非零成本。`AsyncLogger` 在互斥锁内入队、锁外写磁盘，低等级日志在队列满时可能被丢弃。这个对照不等于磁盘故障、指标锁极限或高基数注入测试。

| 现象 | 先查什么 |
| --- | --- |
| 在线、离线返回 429 | 先看错误码和总租约；`BATCH_SHARED_LIMIT` 是预期的离线保护，`CONCURRENCY_LIMIT` 才要查共享总槽位。 |
| 首事件慢或排队超时 | 查 `modelgate_pool_queue_peak{pool="work"}`、`modelgate_pool_expired_total`，再比同档 JSON 与 SSE。 |
| 慢读拖住流 | 查 `modelgate_send_budget_waits_total`、`modelgate_stream_async_pauses_total`，以及取消后 `modelgate_stream_admission_inflight` 是否回落。 |
| 上游 HTTP 错误或流截断 | 对照上游状态、终态日志与请求 ID；已提交 SSE 的连接不做透明切换。 |
| 账本迟迟不完成 | 查 `audit_write_failed_total`、`wal_pending_records` 和丢弃计数；核对 `pending`、`unknown`，不把数据库恢复误判成账本已经追平。 |

## 证据和未验证项

修复前后的样本、构建指纹、完整回归和账本故障输出保留在[本机验收归档](validation/README.md#本机历史附件)。公开仓库提供复现代码和汇总，不附原始运行文件。最终 Release ELF SHA-256：`ab2cc9b7a77d195ffb20b604d8f15e650f2ad97b3852856cc13eece19665a8ed`。

最终 Release 回归 27/27。两份本地 GGUF 分别通过在线／离线 × JSON／SSE 四样本用量核对，共 160 与 108 Token。修复前的附加复跑中，4B 模型有一次连接被远端关闭；最终两份模型均通过，不能据此承诺长时稳定性。模型接入只有一个本机 llama.cpp 实现，两份权重不代表两个上游供应商。

没有真实断电、跨机、独立第三方复跑或生产容量证据。全局 Token 隔离和第二种真实供应商未验证，不作为本轮新增功能。
