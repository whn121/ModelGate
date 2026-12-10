# 第二轮验证报告

起点26c7aff，工作区初始干净。先确认真实问题并从独立目录重建第一轮基线；原测试未删除，新增测试进入CTest或由明确的真实服务驱动脚本调用。日期2026-12-10，Linux WSL2，本机普通用户，隔离临时服务，无生产环境访问。

| 项目 | 实际结果/原始输出 |
|---|---|
| 第一轮基线 | 独立源码/CMake/Release构建，13/13通过，含真实Redis/MySQL/双实例和真实模型；validation/baseline-*.txt |
| 本轮干净Release | 独立/tmp/modelgate-r2-release，clean-first完整编译，无编译警告；release-configure.txt/release-clean-build.txt |
| 本轮完整CTest | **16/16通过**，89.44秒；release-tests.txt。此后仅增强测试/文档，服务实现未变；增强故障用例再次通过，round2-final-tests.txt |
| ASan/UBSan完整 | Debug独立构建，**15/15通过**，99.72秒；asan-tests.txt。增强控制池阻塞与提交窗口再次通过，asan-round2-final-tests.txt（43.71秒），无诊断 |
| TSan完整 | Clang18独立ThreadSanitizer构建，**15/15通过**，99.30秒；tsan-tests.txt。没有关闭关键代码检测或排除模块；增强用例再次通过，tsan-round2-final-tests.txt（42.68秒） |
| 真实Redis | 原Lua多维原子性、共享RPM/TPM/并发、断开deny/reconnect、双实例和TTL/旧ID/重复释放仍通过；原governance+新round2 |
| 池耗尽 | 真实BLPOP占用唯一槽，20ms借槽期限明确REDIS_POOL_EXHAUSTED，恢复后PING成功；POOL_EXHAUSTION输出 |
| 大量续租与竞争 | 128活动租约，TTL1200ms，续租3800ms跨三个TTL后均有效；8线程Release/重复Release与Renew竞争，最终active_leases=0，远端lease key不存在；LEASE_RENEWAL/RENEW_RELEASE_RACE输出 |
| Redis前后矩阵 | 同机/同请求/同Redis，2/4/8worker×16/64/128并发，1024请求/格；无注入与2ms延迟两矩阵，QPS/P50/P95/P99、Redis操作、锁/池等待、拒绝率/活跃租约有实际数据，见PERFORMANCE |
| 任务到期 | deadline单测确认worker阻塞时reaper主动清队，固定队列Full拒绝，onExpire/onComplete执行一次；真实HTTP饱和时返回503、正常关闭，不增加上游调用 |
| 控制隔离 | 普通worker全忙时admin/status仍可用；MySQL事务锁/审计表锁占满control worker时，控制等待任务及时过期，模型业务仍成功；并未把控制池描述为无阻塞 |
| WAL格式/限界 | 真文件append/fdatasync/reopen、分段/清理、flock、尾部短头/短体截断、完整CRC损坏拒绝、内部段截断拒绝、checkpoint损坏拒绝、最大字节限界、write ENOSPC注入；wal_format通过 |
| WAL真实崩溃 | MySQL实际停机，确认durable_sequence推进后SIGKILL网关；同目录重启恢复、真实MySQL重放，request_id只出现一条audit/usage；再次重启无重复 |
| DB已提交/WAL未checkpoint | 测试链接器wrap仅用于测试helper：真实MySQL COMMIT完成、checkpoint.tmp已fdatasync，在rename边界_exit(88)；重放仍一条audit/usage，segment清理；无生产故障开关 |
| 配置传播 | A更新model/Key，B按poll100ms观察，健康周期故意设60000ms仍收敛；正在执行SSE旧快照完成，新请求遵守禁用；客户端传播延迟8次实际输出（P50 90.32ms / P95 100.81ms / P99 100.81ms，最大 123.00ms） |
| B单独断库 | B使用独立最小权限账号，lock账号并kill其连接；A继续更新，B保持旧有效版本+stale=true；unlock后自动重连/收敛并执行新权限 |
| 认证保护 | 121个伪key使来源127.0.0.1无效认证429，正确Key同来源仍200；绑定127.0.0.2的无效Key仍401，伪造XFF无效，普通Agent不能调用admin |
| 模型策略 | max_completion_tokens=16超限400，缺省输出cap确实写入上游JSON；声明context预算超限400；未用字符数估Token |
| 真实模型 | 仍使用本机两个真实llama.cpp/Qwen2.5-0.5B GGUF进程；模型列表、连续JSON、SSE/usage/DONE、上游退出切换、客户端断开通过；release-tests.txt末尾，非Mock |
| 慢读/故障回归 | 第一轮integration_faults保留：32KiB发送上限、约64MB上游尝试、FIN/静默上游取消、SSE中断/无DONE、429/5xx、停止排空均通过 |
| 静态分析 | clang-tidy对RedisPool/TrafficController/AuditWal/Persistence/TaskQueue/WorkThreadPool；详见static-analysis.txt与下文分析，不声称完全无警告 |
| 独立导出验证 | 从实现/迁移提交导出源码，77个核心源码/迁移/测试文件逐文件一致；独立CMake Release构建与7项组件测试通过，模型列表/JSON/SSE/指标Mock演示通过；archive-*.txt |
| Python/补丁 | py_compile和git diff --check通过；完整配置JSON解析与链接检查在交付前完成 |
| 一小时实际长稳 | 完整3600.197秒，双网关+真实Redis/MySQL，普通/SSE/慢读、Redis与MySQL停止恢复；最终全部租约/队列/WAL排空、dropped=0；[LONG_RUN](LONG_RUN.md)及soak-3600.json/txt |
| nginx/Compose | 安全部署资源提供；本机未安装nginx、无真实证书，Docker无Compose v2，**未进行代理TLS握手/容器构建启动验收**，environment.txt明确记录 |

## 完整输出和测试口径

所有本轮证据在validation目录；第一轮docs/validation不覆盖。Redis/MySQL服务是真实进程（Redis7.0.15、MySQL8.0.46），推理压力请求是Python Mock；真实llama测试单独标记。TSan与ASan不是同一个构建，未把ASan通过当作竞态证明。TSan只使用Clang实际检测，无关键源码no_sanitize或通用抑制规则。

WAL“磁盘满”测试在真实文件追加路径用链接器write包装返回ENOSPC，另外实际触发max_bytes上限；这证明代码的错误策略，不等于把宿主文件系统真正填满或断电测试。没有把普通文件write说成已持久化，只有成功fdatasync后的sequence才作为崩溃恢复起点。测试helper的COMMIT窗口故障通过_wrap_rename且只链接测试可执行文件，生产网关不带该hook。

## 实施发现与修复

- 最后组件回归在沙箱内触发LeakSanitizer的ptrace限制；保留泄漏检测开启，在正常本机权限下重跑。没有设置detect_leaks=0或排除关键代码。
- TSan下WAL重启进程首次连接数据库时持续等候，放宽就绪期仍无进展。定位到新并行恢复writer和主线程同时首次mysql_init的库初始化风险；改为创建线程前mysql_library_init，恢复原8秒就绪期限后通过。没有通过延长等待掩盖问题。
- 新增“只B断库”最初未等待先前Key启用版本收敛，错误断言旧版本；修正为先A/B版本一致，再注入故障。保留诊断，未修改实际传播逻辑迎合测试。
- HTTP队列满测试可能因100ms主动清理已释放容量而返回QUEUE_TIMEOUT；这是允许行为。确定性Full由组件测试在容量满/未到期时验证，HTTP测试同时要求503/无上游调用/正确关闭。
- 初始Python Mock默认accept backlog5造成8worker零延迟场景退化，保留原始JSON，并把前后共同改为256完整重测；不拿不同backlog的数据互相比。
- static-analysis.txt的TaskQueue::push“move后使用”警告属于tryPush契约：只有Success分支移动task，失败保留输入，push仅在失败时取onComplete。真实代码并不在已移动成功分支访问，未隐藏警告、未关闭分析；onComplete在拒绝/到期/正常完成路径均有测试。

## 尚未证明和必须保留的限制

- **TPM不是可信实际Token硬限额**：budget由调用方给出，模型输出上限真正生效，但输入无对应模型tokenizer；低报预算/上游超额可造成当前请求实际超额。已证明原子共享预留和usage结算，不冒充硬限制。需可信tokenizer/上游预检补齐。
- **WAL不保证所有已响应请求零丢失**：API只入内存队列，sync_ms名义组批，排队/调度/磁盘可增加未刷盘窗口；队列满/ENOSPC/max_bytes明确drop-new-batch并计数。已确认刷盘帧支持进程崩溃重放；硬件断电/虚拟盘缓存失效未注入。部署须保证父路径持久化并验证存储语义。
- **校验失败采用停机保护**：完整坏帧/坏checkpoint拒绝启动保留文件，不提供自动跳过坏帧或修复工具；需操作员按备份/审计策略恢复。坏业务记录可挡住重放头，监控积压/磁盘上限。
- **最终一致**：独立轮询和stale/落后指标改善观察，不实现瞬时全局Key撤销。MySQL失联时权威版本未知，需结合stale判断，不能只看versions_behind=0。
- **本机短测和一小时有限负载不等于生产容量**：未证明多机、数千SSE、生产真实模型计费、Redis/MySQL HA或设备级故障。连接池在零额外RTT时部分场景QPS略降，全部结果公开。
- **TLS/容器未验收**：缺nginx/真实证书/Compose v2；提供可信代理、ACL/最小权限和权限示例，需目标部署环境完成配置检查、证书负例、容器持久卷与升级验收。Redis/MySQL客户端TLS仍未实现，不宣称已验证。

长稳最终结果在LONG_RUN.md汇总，必须以真实3600秒完成记录为准；中断的旧实现试跑不计入最终时长。
