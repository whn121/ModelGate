# 2026-12-13 断电接续与最终交付

> 历史报告，不作为当前提交的性能或可靠性结论。 归档说明见[证据索引](validation/README.md)。

**工程接续和复验完成；全面性能恢复目标仍未达成。** 已有最后性能轮基本完成并落盘，本次从其现场继续，没有重新制造优化成果。当前HEAD仍为 `28222900c2d9304cf7ae756711e1009259efe272`、分支main，源码与断电前最终受测指纹一致。初始41个受跟踪修改、188个未跟踪文件全部保留；修改前在 `/tmp/modelgate-resume-20261213/` 备份229个状态文件。下方保留断电前全部验收和历史失败，旧Git状态只表示当时快照。

## 现场恢复与本次修改

核对完整源码清单，重新从HEAD和归档补丁分别还原原始版、上一轮版；逐文件SHA全部匹配。新建Release的网关及全部13个测试辅助程序，与断电前受测二进制逐字节一致，网关SHA256为 `b00ed09d26f094309c2c1e6d9d31628aadc2aa9237032d98996717d908a98a44`。应用源码、构建配置、测试断言均未改变；C++17、Reactor/三池、curl easy、Redis Lua、异步MySQL与可选WAL架构保持。

发现最后的 `inventory.json` 是空对象。本次补全证据清单，增加只读核验工具和重启后回归记录，更新文档入口。756000条原始样本重算出的JSON/CSV与原摘要逐字节一致；压缩证据、所有命令日志引用和上一轮142个证据文件完整。恢复指纹及87个应用/测试/脚本文件SHA见 recovery.json（本机历史附件）。逐文件修改说明见 [FINAL_CHANGES](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/FINAL_CHANGES.md) 顶部。

本次新记录工具曾用append模式重写命令JSON，造成两个完整对象相连；保留原始压缩文件后，验证旧命令在后对象中全部相同，再无损恢复完整元数据。工具已改为非append读写加文件锁；连续记录exit0/exit7及拒绝覆盖检查通过。此记录错误未改变测试执行或结果，详见 metadata-recovery.json（本机历史附件）。

## 重启后实际重新执行

三种全新独立构建均成功，构建日志无编译warning/error。数据库和Mock/模型仅用隔离临时数据；全套回归按-j1运行。没有删除断言、调大TTL、跳过失败项、添加Sanitizer suppression或修改全局ASLR。完整命令、UTC、退出码和日志见 commands.json（本机历史附件）。

| 验收 | 实际结果 | 用时 | 原始证据（resume-20261213/） |
|---|---|---:|---|
| 全新Release构建 | exit0；配置和构建完成 | 10.23+33.20s | configure/build.log.gz |
| Release沙箱首次 | exit8；13/22，9项socket权限失败 | 2.82s | release-ctest.log.gz |
| Release真实本地服务 | exit0；22/22 | 126.99s | release-ctest-unrestricted.log.gz |
| ASan/UBSan | exit0；22/22，无检测错误 | 154.60s | asan-ctest.log.gz |
| 默认TSan | exit8；1/22，21项失败 | 82.19s | tsan-default-ctest.log.gz |
| TSan兼容运行 | exit0；22/22，无数据竞争报告 | 156.86s | tsan-compatible-ctest.log.gz |
| 真实双上游模型+Redis/MySQL/WAL | exit0；PASS | 10.96s | real-model.log.gz / real-model.json |

默认TSan出现16条 `unexpected memory mapping`，另有一次网关启动退出-11且无诊断；不能把无诊断退出直接证明为映射问题，也没有数据竞争报告据此修复。兼容运行仅 `setarch x86_64 -R` 作用于该CTest及子进程；它不替代默认环境失败。两个TSan日志直接保存CTest的完整LastTest.log，时间采用CTest报告值。首次Release沙箱socket失败也完整保留，随后按相同断言在允许本地socket的环境重跑全部22项。

完整套件覆盖真实Redis三scope配额/续租/故障恢复、MySQL重连/事务回滚、WAL durable后SIGKILL及COMMIT后checkpoint前崩溃重放、SSE合法64KiB及超界/多行/CRLF/DONE/Content-Type、64MB慢客户端背压、取消/超时/关闭/线程生命周期。历史1200ms短租约用例本次Release和Sanitizer均通过，但先前偶发失败根因仍未确定，不据此宣称已修复。

真实模型使用本机既有llama.cpp/Qwen2.5-0.5B Q4_K_M双进程；覆盖真实回答/usage、SSE、路由、配额、熔断恢复、取消、审计和Key撤权，没有用Mock替代。结果见 real-model.json（本机历史附件）。宿主进程核对未见本次遗留服务，见 process-audit.json（本机历史附件）。

## 性能判断与双网关审计

本次没有再跑三版本性能矩阵；保留并核验断电前完整六矩阵、全部逐请求样本及Profile。以下是同次small/单网关/JSON/并发64三轮合并值，均6000个正确成功响应、错误与超时0，审计缺失0；不能将本次Sanitizer/功能回归的QPS混入此表。

| 指标 | 原始版复测 | 上一轮复测 | 最终版 |
|---|---:|---:|---:|
| 成功QPS | 2180.62 | 2328.10 | 2327.68 |
| P50 / P95 / P99 ms | 27.11 / 33.32 / 36.02 | 25.52 / 30.78 / 36.99 | 25.24 / 31.81 / 36.37 |
| 网关CPU%（100%=一核） | 97.04 | 86.53 | 87.29 |
| 网关RSS峰KiB | 21572 | 21968 | 22320 |
| 错误率 / 超时率 / 审计缺失 | 0 / 0 / 0 | 0 / 0 / 0 | 0 / 0 / 0 |

最终QPS较同次原始+6.74%，较上轮-0.02%；P99较原始+0.97%（退步）。最终仍低于历史2472.82点，多格SSE和高并发也有退步，**不能宣称全面恢复性能**。gprof和SQL等待仅支持关闭日志的无效JSON构造、请求复制、SSE扫描和小批次COMMIT/prepare成本等具体优化；未稳定重现历史固定14.4%降幅，不能把它全部归因于MySQL。所有轮次、请求体/响应体/并发/单双网关/WAL场景、Profile及剩余瓶颈见 [PERFORMANCE](PERFORMANCE.md) 顶部。

本次Release双网关压力重新核对：WAL关/开分别12000成功+200业务403，共12200事件，生成ID集合=audit集合=usage集合，缺失0；数据库中断时1200条WAL记录恢复后全部提交。锁表/满队列300条损失分解为入队满273、重试放弃11、停机超预算16，总数精确守恒；对应Sanitizer场景的比例随调度变化，以各自日志为准。

历史正式矩阵原始small双网关缺2852个ID，上轮和最终矩阵缺失0；旧版本计数只能支持队列/消费能力和停机预算边界，不能追溯每个历史缺失ID的精确阶段，也没有稳定重现上一轮必然缺失。不得把容量内测试通过包装为普遍无损或宣称所有历史根因已彻底消除。

## 最终保证、限制与冻结判定

正常容量内审计通过有界队列异步提交audit/usage事务；优雅退出仅在既有预算内排空，队列满、有限重试失败及停机超预算有计数/汇总告警，仍会丢记录。进程崩溃只由已durable的WAL覆盖，内存及未fsync窗口可能丢失；COMMIT后checkpoint前重放依赖request_id幂等。机器掉电还依赖文件系统/设备fsync，未做物理掉电测试。API成功不表示审计已持久化，不是财务级无损计费。

剩余限制：全面性能恢复未达成；同机负载端/Mock/磁盘调度与32MiB数据库工作集限制因果推断；curl easy长流占Stream线程，高并发有界排队；历史短租约偶发失败未定根因；默认TSan启动环境及无诊断退出仍保留。长期稳态、跨机网络分区、GPU/供应商全集、Redis Sentinel/Cluster和物理磁盘故障未验证。

建议停止常规功能扩展，以受测源码及证据冻结求职展示版本；**整体性能验收不记全面达标**，后续仅处理确定缺陷。打包准备已有完整源码/二进制指纹和可重建记录；正式打包仍要求干净提交，本次未暂存、提交、发布或push。当前逐文件Git状态、新增/删除数量见 git-state.json（本机历史附件）；完整证据SHA见 inventory.json（本机历史附件），只读复核命令见 [TESTING](TESTING.md)。下方所有记录为断电前历史。

# 最后一轮性能优化与冻结验收

事实基线：HEAD `28222900c2d9304cf7ae756711e1009259efe272`，main，初始已有上一轮35个受跟踪修改和相关证据，逐文件SHA与上一轮最终受测源码一致。本轮先在/tmp完整备份、保存起点manifest及可重建源码patch，然后修改；未reset/clean/提交/push。当前最终源码与二进制指纹见 final-source.json（本机历史附件），本节及PERFORMANCE顶部为最后一轮结果，下方报告继续保留历史。

## 架构、发现与实际改进

保留C++17 Reactor/Connection、三个业务池、curl easy、Lua三scope配额和租约、异步MySQL/可选WAL。没有新基础设施/依赖，没有降低协议、限流、背压、事务或刷盘保证。具体逐文件/函数见FINAL_CHANGES顶部。

实际证据支持的优化：关闭级别的日志先判断再构造（开启日志保留）；任务消息move避免两次完整请求拷贝；SSE有界逐span扫描替代逐字节追加，Chunk用to_chars/reserve；非WAL Writer≤5ms合并小批、连接所属8项LRU prepared INSERT；审计按生成、入队、队列满、写失败/重试、WAL append、停机分别计量，损失有最终告警。原Redis Lua、重试/终态/租约语义及WAL提交顺序未改。

gprof采样证明JSON和SSE扫描存在实际CPU消耗；MySQL等待显示COMMIT/redo/binlog/fsync是消费成本，未见行锁热点。历史两窗口2472.82→2116.92不是控制所有同机负载的因果实验；修改前counterbalanced三版本探针未稳定重现固定14.4%降幅，不能预设MySQL是唯一根因。最终全部场景/各轮见PERFORMANCE和summary.csv，不用Profile QPS当容量。

## 实际验收

原20项全部保留，新logger及双网关审计压力，共22项。序列运行-j1，避免主动并行多个真实数据库fixture；未改已有成功/1200ms续租/排队截止断言。

| 项目 | 结果 | 墙钟 | 证据（validation/performance-freeze/） |
|---|---|---|---|
| 全新Release构建 | exit=0，执行完成 | 49.01s | `commands.json`中final-release-build / `.log.gz` |
| Release首次 | exit=8，21/22 | 120.44s | `commands.json`中release-ctest / `.log.gz` |
| Release缓存小修后 | exit=8，21/22 | 132.73s | `commands.json`中release-final-ctest / `.log.gz` |
| Release诊断重跑 | exit=0，22/22 | 104.72s | `commands.json`中release-diagnostic-ctest / `.log.gz` |
| ASan/UBSan最终 | exit=0，22/22 | 135.41s | `commands.json`中asan-final-ctest / `.log.gz` |
| TSan默认最终 | exit=8，4/22 | 78.34s | `commands.json`中tsan-final-default-ctest / `.log.gz` |
| TSan兼容最终 | exit=0，22/22 | 145.46s | `commands.json`中tsan-final-compatible-ctest / `.log.gz` |
| 真实模型最终 | exit=0，执行完成 | 10.84s | `commands.json`中real-final-model / `.log.gz` |

ASan/UBSan与TSan独立Debug构建，兼容TSan只用setarch x86_64 -R关闭本次进程/子进程ASLR，无suppression或全局sysctl变化。默认环境真实失败完整保留。没有把候选或上轮通过冒充最终源码。最后只读诊断修改了测试stdout，应用二进制未改变，最终Release诊断套件使用更新后的helper。

失败调查：首次Release integration_round2中active slow请求收到RemoteDisconnected；第二次Release在原1200ms租约续租断言失败，最大cycle约105ms、SQL/Redis网络错误为0，但远端续租失败。先前归因“纯调度长暂停”的证据不足。本轮加入clock step/Redis TIME/PTTL/ZSCORE/本地剩余有效期诊断，单独连续5轮通过（max step1ms），随后全套22/22通过；根因仍未确定，不能证明偶发失败消失，原失败日志保留。ASan/TSan兼容完整通过不替代这个限制。早期并行targeted也有原短租约/SSE失败，随后隔离通过；没有用提高TTL掩盖。

真实模型使用本机既有llama.cpp/Qwen2.5-0.5B Q4_K_M双进程，最终Release+真实Redis/MySQL/WAL。验收含回答/usage、SSE/DONE、双上游轮询、限流、OPEN/安全切换与恢复、客户端取消、审计关联、Key撤权；不是Mock替代，也不是长期真实模型容量矩阵。

Redis/MySQL/WAL、SSE协议/64KiB合法与超界、多行/CRLF/跨chunk/falseDONE/Content-Type、64MB慢读、取消/deadline、fd/Connection/任务生命周期及shutdown都由原全套执行。缓存重连/事务回滚、COMMIT后checkpoint前崩溃、WALdurable后SIGKILL重放断言保留。

## 性能与审计结果

三版本×两个profile正式矩阵：756000个测量请求（另有预热），HTTP/Body错误 0，超时 0；已发响应ID关闭后缺失总数 2852。每格2000×3，原始三轮数据完整保留；small为1/16/64/128与1024B响应，wal-large为16/64/128、8KiB请求/64KiB响应、真实WAL/延迟chunk，均JSON/SSE、单/双网关、有限配额实际执行。不同场景独立报告，不合并成一个QPS。

关键small单网关JSON64最终对原始QPS +6.74%，P99 +0.97%；对上一轮QPS -0.02%，P99 -1.68%。是否全面达到“恢复或超过原基线”须同时看各场景、轮间变化和历史2472.82点，不以单格提升包装普遍恢复。

正常审计压力测试：两网关在WAL关/开下，各12000成功+200业务403共12200事件，生成集合=audit集合=usage集合；不能忽略失败事件。强制锁表300条曾得到queue_full270、retry_dropped14、shutdown_dropped16，合计300，DB为0；后续每次具体比例随调度变化，以实际日志为准。WAL模式数据库中断时1200条全部durable，恢复后audit/usage1200、missing0。每次都核对原始request_id，不只检查退出。

历史缺失表现是队列满和消费/停机预算不足，旧SQL错误计数0；本轮新数据集修改前也可完整入库，因此不能称已复现所有历史条件或已证明无任何实现缺陷。新增带65536个700B历史审计seed、相同32MiB buffer pool的双网关previous/final场景，复现/界定工作集和磁盘边界：

| 版本 | 新生成ID | 关闭后已提交ID | 缺失 |
|---|---:|---:|---:|
| previous | 19200 | 19200 | 0 |
| final | 19200 | 19200 | 0 |

详细每实例队列、generated/enqueued/retry/shutdown计数及最终告警见aged-audit-v2.json/audit_attribution；若有缺失仍按事实列为容量限制，不能宣称修复成任意负载无损。

## 审计保证与剩余限制

正常运行容量内：事件进入有界内存队列，按事务写audit/usage；优雅退出在原shutdown_ms预算内排空，超预算/入队满会计丢弃并告警。进程崩溃：非WAL或尚未spool/fsync的队列可能丢失；WAL只对确认durable的记录提供重放。DB提交后checkpoint前重放依赖request_id幂等；机器掉电还依赖文件系统/磁盘fsync可靠性，物理掉电未测。没有将异步队列改成同步财务账本，也没有通过降低durability换QPS。

持续双网关/老数据工作集/低内存磁盘性能仍可能超消费容量，单机Mock测量不代表生产容量；无法保证所有负载下P99或吞吐均回到历史点。curl easy每长流占一Stream线程，超过线程数会有界排队；SSE仍是有界观察子集。未验证GPU、供应商全集、长期稳态/多机网络分区、Sentinel/Cluster和物理磁盘故障。

建议冻结功能与架构，保留本轮受测source hash；报告可以说明Profile、失败证据、事务/租约和容量边界。默认TSan环境与尚未解释的间歇性短租约测试是明确限制，不能写成“全部环境稳定通过”或“无损审计”。若后续复现P0或确定的数据竞争再修；常规扩展暂停。正式包仍要求review后的干净提交，当前未获提交授权，故只完成构建/指纹/复现与打包准备，未把脏工作区冒充已发布包。

最终Git清单、源码/证据核对在本节末尾追加；下方开始是上一轮历史。

## 冻结判定：工程改进完成，全面性能恢复目标未达成

本轮已完成源码优化、Profile、22项回归、真实模型、六矩阵及审计压力。关键JSON64成功QPS较同次原始版+6.74%，但较上轮-0.02%；P99较原始+0.97%（更差），较上轮-1.68%。最终2327.68 QPS仍低于历史2472.82点，不能宣称全面恢复或超过历史基线。small多格仍有吞吐/P99退步，wal-large的JSON多格改善较大、部分SSE仍退步。所有场景包括负向结果均保留。

审计正式矩阵中，原始small双网关缺2852个ID，上一轮/最终small及WAL大响应均完整；带65536条历史seed的额外双网关场景，上一轮与最终各19200新ID也均完整。因此本轮没有稳定重现“上一轮必然双网关缺失”，不能把新无缺失冒称所有历史问题已修复。真实队列满/写失败/停机故障场景已精确核账，保证边界仍是有限队列和有限停机预算。

建议以最终source hash冻结为求职展示版本，停止常规功能开发。目标中“各场景全面恢复性能”标为未达成，而不是把未完成包装成成功。没有发现可确认的未修复P0或数据竞争；间歇性短租约/active请求Release失败仍未解释，作为可复现调查入口保留，不能承诺所有主机时钟/调度环境稳定。后续若要继续，只针对确定故障或新的目标负载复现，不再为追QPS扩大架构。

全新 `/tmp/mg-freeze-final-clean`构建的网关及全部13个测试helper（共14个二进制）与已执行Release验收构建逐字节SHA相同；最后只改测试诊断，不改变应用源码。证据见 `clean-build-verification.json`。打包脚本要求干净已提交源，本轮未提交/发布，不绕过该要求制造“正式包”。

## 证据整理

本轮正式原始样本、六矩阵JSON/CSV、最终验收日志和源码manifest直接保留在 `validation/performance-freeze/`。命令/UTC/退出码集中到commands.json；候选Profile、早期基线、交错探针、首次工具失败及其原始样本无损归档diagnostics.tar.gz，内部保留原文件名，commands的log_archive标明位置。执行脚本归档execution-scripts.tar.gz，构建、gmon和私有数据库在/tmp。压缩整理只针对本轮新产物，上一轮142个证据文件逐字节未改，没有删除历史失败。

## 最终Git状态

HEAD `28222900c2d9304cf7ae756711e1009259efe272`，分支main；受跟踪修改41个，未跟踪188个，总状态文件229个。相对本轮起点，修改已有文件23个，新增44个，其中本轮证据目录42个，其余为logger与审计压力测试；初始用户/上一轮文件删除0个。未暂存、未提交、未push。逐文件列表见 git-state.json（本机历史附件）。

上一轮35个修改及142个证据被保留；当前改变叠加其上，不能仅凭HEAD重建最终源码。所有构建/private DB/gmon在/tmp；已有dist未动，modelgate.log维持初始474986字节。本轮无遗留网关/数据库/负载进程（final-process-audit只见当次只读核对进程）。最终manifest/原始样本/历史证据/文档链接核验结果为PASS，清单见 inventory.json（本机历史附件）。

<!-- PERFORMANCE-FREEZE-VALIDATION-END -->

# 2026-12-12 工程优化与最终验收

本轮以实际 HEAD `28222900c2d9304cf7ae756711e1009259efe272` 的干净工作区为起点；全部改变保持未提交。当前受测源码逐文件 SHA256、Release 二进制 SHA256 在 current-source.json（本机历史附件）。HEAD 相同不代表二进制相同：本轮有未提交改动，必须同时核对 source manifest。下方原有报告为历史，不能冒充本轮 PASS。

| 验收项 | 实际结果 | 证据 | 条件 |
|---|---|---|---|
| Release 构建 | exit=0；构建完成；36.02s | acceptance-clean-build.log（本机历史附件） / command.json | 最终源码全新 /tmp/modelgate-eng-acceptance Release 构建，与同源码先前构建二进制 SHA256 完全一致 |
| Release CTest | exit=0；100% tests passed, 0 tests failed out of 20；80.17s | acceptance-clean-ctest.log（本机历史附件） / command.json | 20 项，包括原17项及3项线程启动故障注入 |
| ASan/UBSan | exit=0；100% tests passed, 0 tests failed out of 20；85.53s | acceptance-asan-ctest.log（本机历史附件） / command.json | Debug + MODELGATE_SANITIZE=ON；全套20项 |
| TSan 默认 | exit=8；15% tests passed, 17 tests failed out of 20；58.42s | acceptance-tsan-default-ctest.log（本机历史附件） / command.json | Debug + MODELGATE_TSAN=ON；默认 ASLR，不掩盖环境映射错误 |
| TSan 兼容（并行负载） | exit=8；95% tests passed, 1 tests failed out of 20；87.35s | acceptance-tsan-compatible-ctest.log（本机历史附件） / command.json | setarch x86_64 -R，仅本次CTest及子进程；不使用suppression，不改全局sysctl |
| TSan 兼容（隔离重跑） | exit=0；100% tests passed, 0 tests failed out of 20；69.83s | acceptance-tsan-isolated-ctest.log（本机历史附件） / command.json | 其他构建与验收结束；相同断言、相同ASLR条件、完整20项重新运行 |

构建无新增第三方依赖，沿用 C++17、libcurl、OpenSSL、hiredis、mysqlclient、nlohmann/json；-Wall/-Wextra/-Wpedantic 构建日志未见 warning/error。Release 使用全新 `/tmp/modelgate-eng-acceptance`，ASan 与 TSan 为独立目录，并在最后统计修正后重建。更早候选的17/17、20/20与最终口径分别记录，不互相代替。

实际功能验证覆盖：Redis/MySQL 真实临时进程（不是数据库 Mock）、Redis 断开/恢复/池耗尽、三 scope 原子配额/退款/租约竞争、两网关共享配额/配置版本和撤权、MySQL 故障恢复、WAL durable 后 SIGKILL、数据库 COMMIT 后 checkpoint rename 前退出的真实幂等重放。SSE 原测试和64MB慢读flood保留；新增11个协议边界校验透明字节、usage、单次attempt、租约归零；池隔离和 callback 抛异常不丢后续任务也已执行。

确定性缺陷复现：`sse-baseline-regression.log` 对原二进制出现 multiline/eof/false_done/bad_type/duplicate_type 五类失败；`startup-before-ctest.log` 中原 Persistence 在线程创建失败后 SIGABRT，IO/Work 正对照通过。最终测试分别检验修复行为；不把被实验排除的 IO 死锁推测算成修复成果。MySQL 事务回归使用66记录，第一64行子批已执行后制造后续 usage 类型错误，断言 audit/usage 均不留先前子批记录，WAL仍待重放。

本轮失败和中止记录未删：初始 baseline-ctest 沙箱禁止socket（退出8），unrestricted随即17/17；默认TSan各次mapping失败；首个矩阵summary被命令元数据同名覆盖，raw JSONL和stdout完整保留为lossless gzip及partial说明，正式数据用baseline-matrix-v2重跑；measurement-sequence被有意停止以加入构造异常修复；候选final-measurement-sequence/current-matrix因上游count口径修正有意中止（complete缺失），不纳入最终统计。原有历史失败证据全部保留。没有通过放宽断言、自动替换真实模型或sanitizer suppression取得PASS。

真实模型、性能、最终 Git 状态见本节后续结果表。未跑的边界：跨机器网络分区/长期稳态容量、GPU、所有模型供应商、Redis Sentinel/Cluster、物理掉电/磁盘损坏、生产计费对账、全供应商完整SSE/HTTP2协议。测试通过不是无缺陷形式化证明。

## 最终功能、模型与性能交付

| 验收项 | 实际结果 | 证据 |
|---|---|---|
| Redis/MySQL | PASS；真实临时数据库，含配额/续租竞争、断开恢复、配置传播、事务/重放；压力下审计丢弃另列 | acceptance-clean-ctest.log 的 integration_round2/final/governance |
| SSE | PASS；11个新增边界 + 原有正常/取消/断流/64MB慢读与池隔离 | 同一完整CTest的 integration_stream/faults；ASan/TSan亦执行 |
| 故障注入 | PASS；第二线程创建失败、过期/拒绝/回调异常、Redis/MySQL故障、WAL两类crash窗口、safe retry/Retry-After | startup_failure_*/deadlines/integration_*；修复前失败日志保留 |
| 真实模型 | PASS，exit0，25.73s（脚本端到端墙钟） | acceptance-real-demo.log（本机历史附件） / JSON（本机历史附件） / command.json |
| 基线Mock矩阵 | PASS执行，144窗口/288000测量请求、HTTP错误0；审计缺记录不隐瞒 | baseline-matrix-v2.json（本机历史附件） / gzip逐请求数据 |
| 最终Mock矩阵 | PASS执行，144窗口/288000测量请求、HTTP错误0；双实例审计仍丢弃 | acceptance-matrix.json（本机历史附件） / gzip逐请求数据 |
| 大响应/延迟chunk | PASS执行，48窗口/96000测量请求、HTTP错误0 | acceptance-large-delayed.json（本机历史附件） / gzip逐请求数据 |
| 原始数据核验 | PASS；336窗口逐请求数/成功数与摘要一致，源hash一致，文档链接及git diff --check通过 | artifact-verification.log（本机历史附件）；最终核验另存artifact-verification-final |

真实模型命令中的二进制为 `/tmp/modelgate-eng-acceptance/modelgate`，本机已有 llama.cpp/Qwen2.5-0.5B Q4_K_M 双上游及临时 Redis/MySQL/WAL；无Mock替代。演示记录含实际回答、JSON usage、SSE usage/DONE、双路轮询、RPM/TPM/并发拒绝、真实连接拒绝后的OPEN/切换、重启恢复、审计关联和Key禁用。只是功能验收，不是足量真实推理性能矩阵。

正式性能基线+最终+大响应合计672000次测量，另有预热不计统计；每格2000×2，closed-loop 1/16/64/128。完整P50/P95/P99、success QPS/error、CPU/RSS、各池/阶段数据见 [PERFORMANCE](PERFORMANCE.md) 和 CSV（本机历史附件）。单实例mysql和both各35200条（含预热）审计，基线分别缺3404/3257，最终均audit/usage完整35200；双实例最终仍缺7591/6117，未标成无损。前台吞吐/尾延迟有升有降，没有普遍提速结论。

## 剩余问题与结论

未发现尚未修复的P0崩溃或可复现数据竞争，但测试和源码审计不是无缺陷证明。仍有明确边界：双网关持续压测使共享MySQL消费不足，WAL关闭时审计可丢；未建立生产计费无损承诺；8线程同步Stream在高并发下排队；SSE是有界观察子集；旧静态池指标仍为兼容聚合。默认TSan不能在此环境可靠启动；兼容并行负载下还曾出现1200ms续租断言失败，隔离全套重跑20/20并不能证明任意调度暂停安全，失租仍按fail-closed取消。

不继续做没有profiler/负载证据的JSON、锁或Reactor改造；未实施curl_multi。未跑长期稳态、多机分区、GPU、供应商全集、Sentinel/Cluster、磁盘物理损坏和生产账务验证。项目可作为普通 C++/模型平台/LLM Gateway 方向的工程展示，须能解释上述边界和真实失败。建议结束功能扩展，转向并发所有权、租约、SSE提交边界、持久化事务和测量方法的进一步验证。

Git与逐文件修改记录见本节最后状态及 [FINAL_CHANGES](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/FINAL_CHANGES.md)，原有历史报告从下方开始。

## 最终Git与工作区

HEAD `28222900c2d9304cf7ae756711e1009259efe272`，分支 `main`。受跟踪修改 **35** 个，新增 **144** 个（其中 **142** 个为本轮验收证据，另有Mock工具和启动故障测试），总状态文件 **179** 个。全部未提交、未暂存，未push、reset/clean或改写历史。完整逐文件列表见 final-git-state.json（本机历史附件）。

构建及临时数据库在 `/tmp`，本轮临时网关/Mock/MySQL在结束后无遗留（进程核对（本机历史附件））。已有忽略的dist未动；原有modelgate.log只被基线复现追加过本轮日志，追加内容保存为证据后恢复原474986字节内容。新证据目录有意保留，不属于编译/临时配置污染。源码指纹与所有正式样本已校验，最终证据清单见 evidence-inventory.json（本机历史附件）。

<!-- ENGINEERING-CURRENT-END -->

# 最终实际验收记录

> 本报告保留功能收口阶段（截至 `4508943`）的结论、源码位置和原始结果；后续工程清理与重新验收见 [CLEANUP.md](CLEANUP.md)。

日期 2026-12-11，基线 `6446d20`。最终源码哈希见[封存的校验值](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/validation/final/final-source-sha256.json)；发布 commit 和二进制哈希见正式包 DELIVERY_MANIFEST。报告不把旧 15/15 当作本轮结论，也不覆盖首次失败。

## 结论

- **Release：17/17 PASS**，全新构建目录，完整 CTest 97.15s。
- **ASan/UBSan：17/17 PASS**，独立构建并重编最后补丁，完整 CTest 89.35s，无 sanitizer 错误。
- **TSan：兼容执行条件下 17/17 PASS**，90.10s，无数据竞争报告。命令使用 `setarch x86_64 -R ctest ...`，仅该进程及子进程关闭 ASLR；没有改全局 sysctl、关闭 TSan 或配置 suppressions。
- **TSan 默认环境：FAIL，2/17 PASS、15/17 失败**，54.68s，多为运行时 unexpected memory mapping/启动失败。该记录保留，不与兼容执行合并成“默认通过”。
- **最终 Release3 真实双 llama.cpp + Redis/MySQL/WAL 演示 PASS**，约 30.006s；动态 API、JSON/SSE、真实 usage、OPEN/安全切换/恢复、断连/限流、审计和撤权全部观察到。
- **预发布 Release2 的同机修复前后性能矩阵：64 格/1024 个测量请求，0 错误**，涵盖 Mock/真实模型、Redis/MySQL 四组合、JSON/SSE、单/双实例。是短样本 E2E 证据，不是性能提升或生产容量声明。

## 环境

WSL2 Linux x86_64 6.6.114.1，Ubuntu 24.04 用户态，GCC 13.3.0、Python 3.12.3、libcurl 8.5.0、OpenSSL 3.0.13、hiredis/MySQL client、Redis 7.0.15、MySQL 8.0.46，约 7.8GiB RAM/2GiB swap。精确 CPU、模型大小/SHA256、内核等见 `environment.json`。

真实推理：本机已有 llama.cpp，Qwen2.5-0.5B Q4_K_M，模型文件 491400032 bytes，两个独立进程 `--alias m -c 2048 -t 2 --parallel 1`；权重未进入仓库/包。功能测试临时 Redis/MySQL 使用随机端口和私有目录/socket，不触碰系统生产数据。构建 -j2；Release/ASan 和部分 fixture 同机并行，不能把其压测值当隔离容量。

## 完整执行命令、耗时、结果

以下每项 JSON 元数据含 UTC、实际 argv、exit code、耗时和原始 stdout/stderr 日志。没有记录的耗时不补造。表中原文件名均可在[归档前的原始记录目录](https://github.com/whn121/ModelGate/tree/39683c72d43bf373c253f19393c17047995b571c/docs/validation/final)查阅。

| 项目 | 实际命令 | 耗时秒 | 结果/证据 |
|---|---|---:|---|
| release3-configure | `cmake -S /home/whn/ModelGate -B /tmp/modelgate-delivery-release3 -DCMAKE_BUILD_TYPE=Release` | 4.396 | PASS；`release3-configure.log` |
| release3-build | `cmake --build /tmp/modelgate-delivery-release3 -j2` | 35.780 | PASS；`release3-build.log` |
| release3-ctest | `ctest --test-dir /tmp/modelgate-delivery-release3 -V -j2` | 97.151 | PASS，17/17；`release3-ctest.log` |
| asan2-configure | `cmake -S /home/whn/ModelGate -B /tmp/modelgate-delivery-asan2 -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON` | 4.774 | PASS；`asan2-configure.log` |
| asan2-build | `cmake --build /tmp/modelgate-delivery-asan2 -j2` | 50.685 | PASS；`asan2-build.log` |
| asan2-ctest-clock | `ctest --test-dir /tmp/modelgate-delivery-asan2 -V -j2` | 89.346 | PASS，17/17；`asan2-ctest-clock.log` |
| tsan2-configure | `cmake -S /home/whn/ModelGate -B /tmp/modelgate-delivery-tsan2 -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_TSAN=ON` | 5.470 | PASS；`tsan2-configure.log` |
| tsan2-build | `cmake --build /tmp/modelgate-delivery-tsan2 -j2` | 39.359 | PASS；`tsan2-build.log` |
| tsan2-ctest | `ctest --test-dir /tmp/modelgate-delivery-tsan2 -V -j2` | 54.677 | FAIL，2/17，默认映射错误；`tsan2-ctest.log` |
| tsan-compatible-clock-ctest | `setarch x86_64 -R ctest --test-dir /tmp/modelgate-delivery-tsan2 -V -j2` | 90.099 | PASS，17/17；`tsan-compatible-clock-ctest.log` |

直接复现路径：`ctest --test-dir /tmp/modelgate-delivery-release3 -V -j2`；ASan 同理替换目录；TSan 运行 `setarch x86_64 -R ctest --test-dir /tmp/modelgate-delivery-tsan2 -V -j2`。构建选项见上表，不混用 sanitizer。最后 TTL 修正后 sanitizer 在相同配置目录增量重建（ASan/UBSan 与 TSan 的增量构建输出逐字节相同，见[保留的完整 build 日志](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/validation/final/modelgate-asan-final-clock-build.log)及[旧路径索引](validation/README.md#日志去重索引)；未单独计墙钟耗时），再全量执行。Release3 则为全新干净构建。

## 验收要求映射

| 要求 | 本轮实际行为与测试 | 结果/证据 |
|---|---|---|
| 干净 Release / 原有回归 | 新目录编译，无 warning；原 15 项均保留，新增 quota_regression/integration_final，共 17 项 | PASS，release3-* |
| ASan/UBSan | 相同全套正常/失败/并发和真实 Redis/MySQL fixture | PASS 17/17，asan2-* |
| TSan | 默认环境失败；进程局部 ASLR 兼容条件下所有 17 项实际执行 | 条件 PASS 17/17，tsan2-* 与 tsan-compatible-* 同时保留 |
| HTTP 异常与接收 | 重复关键头、CRLF、TE/CL/过长、VT/FF/NUL；single-response/pipelining 隔离；静默/滴流头/缺 body、合法分片 | PASS，http_parser、integration_faults/final |
| deadline / late task | Redis pause=400ms、请求 120ms，约 121ms 504 且无上游；池满短 deadline；300ms 请求压过 5000ms 慢读等待；队列任务过期不调用上游 | PASS，integration_final/round2/deadlines |
| local 并发 Acquire/Release | 32 路同 ID 仅一个成功、失败不扣、释放后重复拒绝、过期不退款、真实 clock rollback、欠账 refill | PASS，quota_regression；local 测试时钟用 link wrapper，无应用测试开关 |
| Redis 边界/原子性 | Redis TIME 跨自然分钟，RPM=100 burst=1，20 请求仅 1 成功/19 拒绝；三 scope 拒绝不扣、wrong type 先拒绝，TPM refund/debt TTL | PASS，integration_final/test_quota_redis |
| lease / 续租竞争 | 128 活租约续过三个 TTL，8 线程并发 Release+Renew，重复释放不复活；老 lease 不删新 lease；失租/TTL 回收 | PASS，round2/traffic/governance 子程序 |
| 上游超时/重试/熔断 | 连接前安全切换；默认 POST 500 不重试；数字/HTTP-date Retry-After 单头；半开 neutral/失败/成功/旧 epoch；真实 OPEN 和重启恢复 | PASS，faults/failover/quota_regression/真实演示 |
| SSE 断流/慢客户端 | 无 DONE 发送 error、FIN 取消、64MB Mock flood 有界 pending、流池满不阻塞普通请求、真实 SSE 中断归还 active | PASS，faults/stream/final/真实演示 |
| 真实 Redis 故障恢复 | 断 Redis 503 fail closed、重启连接恢复、池耗尽/短截止/重连；不自动转 local | PASS，governance/round2/final |
| 多实例配额/配置 | 两实例共享 RPM/TPM/并发、并发争抢；配置版本冲突/模型状态/Key 轮换禁用传播；B-only DB 权限故障 stale 与恢复 | PASS，governance/round2；本机多进程，不是多机 failover |
| MySQL 配置 | 事务乐观锁、restart Load、回滚新版本、实体投影；2MiB 累积上限拒绝且版本/DB 不变 | PASS，final/governance/round2 |
| WAL / MySQL 失败 | DB 不可用隔离、重连；确认 fdatasync 后 SIGKILL 重放；DB COMMIT 后 checkpoint rename 前 exit 注入，唯一 audit/usage 行 | PASS，round2/persistence_queue/wal_format |
| 管理/Agent 安全 | 管理 Key/Agent Key 隔离，ACL、轮换、disabled/expired、If-Match、伪造 XFF 忽略、有效 key 不被来源 quarantine 误锁 | PASS，governance/round2/真实演示 |
| 日志/指标 | request_id 在响应→一次终态日志→一条 MySQL 行；日志无 KEY/ADMIN/Bearer；usage counters 和 WAL/限流可见 | PASS，final/真实演示 |
| Shutdown / queue expiry | 取消 silent curl，排空 work/control/stream/IO callback；过期任务快速 503，lease 结算 | PASS，faults/round2/deadlines |

NOT RUN：Redis Sentinel/Cluster/主从切换、跨机器网络分区、真实 GPU、所有供应商、长期生产负载、物理磁盘损坏、线上计费对账。无内置相关能力时也不冒称“设计支持且已验证”。本轮不重新执行历史一小时 soak；旧记录未删改。

## 真实模型可见证据

实际命令：

```bash
env MODELGATE_BIN=/tmp/modelgate-delivery-release3/modelgate \
  MODELGATE_LLAMA_SERVER=/home/whn/src/llama.cpp/build/bin/llama-server \
  MODELGATE_GGUF=/home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf \
  python3 -B scripts/demo_real_model.py --with-databases --output /tmp/modelgate-real-demo-release3.json
```

这些绝对路径仅是本机执行记录；交付脚本通过环境变量获取，没有写死开发机路径。

首个真实回答片段：`An API gateway is a software component that manages and routes API requests to different services, ensuring that only authorized endpoints are accessed`。请求 ID `609878af9a2e339698d90ab9f99098f1fbd00b5aba4cc2a3`，upstream `real-0`，usage `{"completion_tokens": 24, "prompt_tokens": 42, "total_tokens": 66, "prompt_tokens_details": {"cached_tokens": 0}}`。脚本同时打印真实 SSE 内容和最终 usage/DONE，不只输出 PASS。

`modelgate-real-demo-release3.log/.json` 记录动态创建两个上游、逻辑 m、Agent/Key，key 明文从未打印；routes 两者；RPM/TPM/并发拒绝；真实连接拒绝后 circuit=OPEN、tried=2、切 real-1；真实进程重启后两路恢复；响应 ID 关联实际 MySQL usage；Key DELETE 后下一请求 401。日志和 output JSON 不保存环境/密钥/config。

## 性能与资源：范围和限制

最后仅补时钟回拨 TTL 防护，正常时钟路径未变；矩阵测量的 Release2 与最终 Release3 二进制 SHA 不同，未将候选样本冒充最终二进制。完整对照见 [PERFORMANCE.md](PERFORMANCE.md)，原始 `modelgate-matrix-mock.json`、`modelgate-matrix-real.json`。每个 backend 下：基线/当前 × Redis/MySQL 四组合 × 单/双网关 × JSON/SSE，各 16 请求/并发4，有 P50/P95/P99、错误、QPS、网关 CPU、RSS 和 50ms 抽样队列峰。

包含真实推理的 E2E 不能当纯网关延迟；短样本 P95/P99 相同不表示完美尾延迟。两矩阵在同机部分并行、同矩阵顺序基线→当前、真实模型 KV 缓存和调度不隔离。所有 1024 测量请求零错误，但没有“网关提速 x%”结论。CPU/RSS 不包含模型/DB，队列采样 0 不证明没瞬时队列。没有用更弱断言掩盖负向性能数据。

## 失败记录完整性

- `modelgate-final-initial-ctest.log`：首次被沙箱禁止 socket；非应用 PASS，获准沙箱外执行。
- `modelgate-final-initial-ctest-unrestricted.log`：控制面 queue timeout 被误作执行预算造成旧 round2 失败，修正配置语义，原断言保留。
- `modelgate-final-targeted.log`：活 lease key 被 tombstone 占用；改独立 seen key，保留旧“Release 后活 key 不存在”的断言。
- `release-ctest.log`、`asan-ctest.log`：各 16/17，Redis 拒绝时误占本地 ID；修正为拒绝不占 ID，新的干净 Release3/ASan2 17/17 通过，旧失败未覆盖。
- `modelgate-final-config-cap-before.log`：首次容量实验数据库临时错误；`...before-rerun.log` 随后真实完成 4.9MB 保存→重启失败复现。两者保留。
- `modelgate-real-demo-initial.log`：真实 SSE content=null 让新脚本抛 TypeError；脚本修正 null 处理，`...rerun`、`...release2` 完整通过。
- `tsan-ctest.log`：一次默认环境 0/17；最终 `tsan2-ctest.log` 默认 2/17；`tsan-compatible-clock-ctest.log` 在明确兼容条件下 17/17，没有删失败、重试挑选或 sanitizer suppression。
- Mock handler 在故意断连接时可能输出 Python ConnectionResetError/BrokenPipeError traceback；若 CTest exit=0 且行为断言通过，不是 sanitizer 报错。没有把这类 stdout 内容删除。

## 发布可复现性

正式包由已提交的干净 Git archive 制作，排除 build、日志、临时配置、个人环境、旧包和原始证据目录；原始证据在 Git 保留，报告和可运行脚本进入包。DELIVERY_MANIFEST 包含 base/commit/逐文件 SHA256/二进制 SHA256。ZIP 外侧 `.zip.sha256` 给整个包校验值，避免文档自引用哈希。

发布包解压重建/manifest 校验、Git 提交与远端核验记录另见 `dist/` 的最终校验文件；最终答复提供 HEAD、路径和 SHA256。候选 6ea3b69（最终 TTL 防护前）已解压重建、8/8 核心测试与包内真实演示通过（16.14s），证据 modelgate-archive-*；最终正式包重新逐文件校验并验证构建，结果保存在 dist 的交付元数据，不用旧候选记录冒充最终 ZIP。

最后追加：Redis TIME 回拨冻结区间也纳入 bucket TTL，真实 Redis future-at 注入检查 PTTL>冻结时长。最终 Release3/ASan clock/TSan compatible-clock 全套均17/17；默认 TSan2 记录在此小修前执行，仍作为环境失败记录保留。未再次修改服务器系统时钟或全局 ASLR。
