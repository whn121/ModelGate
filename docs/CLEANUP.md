# 工程清理与一致性收口

起点：`450894391f840e00b2344947691344d2eec6c49b`，2026-12-11。最终提交号由发布包 `DELIVERY_MANIFEST.json` 记录，避免报告自引用提交。此轮只整理已验证的实现，没有增加功能或改变核心算法。

## 删除依据与范围

静态检查覆盖 include/src、CMake 显式源列表、条件编译、虚函数/模板/回调、测试、脚本、Docker/部署和打包流程。项目没有 install/export SDK、动态插件或运行时反射注册；发布接口是 HTTP 服务。未将“只有定义”直接等同于无用：Protocol 虚函数、Channel 回调、RAII 析构、测试使用的 Handle/TaskQueue::push 均保留。

删除的完整文件只有 `include/Common/TokenBucket.h`。它是未接入的浮点令牌桶，没有源码、构建、安装、部署和当前文档使用方；基线 35 个编译依赖文件均不引用它，核心 archive 也没有对应符号。实际定点桶仍在 TrafficController.cpp。历史审计中的旧文件清单保持原样，作为历史证据。

| 删除的代码 | 依据 / 保留的职责 |
|---|---|
| Socket::m_connect / parseAddr / release，IP/Proto 选择分支和 ip_ | 无调用方；Socket 只创建 IPv4 TCP 监听端，出站请求由 libcurl 管理；m_init 收为无参，唯一调用点同步更新 |
| Buffer::getreadptr / getwriteptr | 无调用方，使用者通过可读/可写区域操作缓冲 |
| UpstreamRegistry::All / Size | 无调用方；现用 Models/Status/HealthyCount 保留 |
| Channel::setRevents / getRevents / revents_、disableAll / isReading / isWriting | 就绪事件直接传给 handleEvent，重复缓存从不读取；其他辅助方法无调用方 |
| Connection::myClose | 只转发 close，唯一回调直接绑定 close；弱引用升级的寿命不变 |
| Connection 的 idleTimeoutEnabled_ 及 setter/getter | 全仓库无关闭超时的调用；始终为 true，消除恒真开关，保留同一超时条件 |
| handleTaskSubmitFailure 的 preserveRunningTask 参数及 true 分支 | 两个调用都采用默认 false，删除不可达选项，保持槽位归还行为 |
| HttpProtocol::has_request_ | 只写不读，parse 返回值已表达解析结果 |
| RequestContext 的 error/cancel_reason/http_status/audit_recorded | 无消费者；Finalize 直接用参数写日志/审计，JSON 字段和 terminal CAS 保留 |
| StreamResult::headers_sent/body_sent、Transfer::body_sent | 返回方写入但无消费者；真正控制重试的 committed、safe_retry 与服务 Sink 状态保留 |
| 9 个仅更新不读取的网络计数器 | bytes_read/bytes_written、conn_rejected_pending_full/submit_failed、conn_closed_send_high_water、conn_backpressure_paused/resumed、connection_constructed/destructed 无导出或测试读取方；已导出的 conn_max_send_queue_bytes 保留 |
| Task 的无用 include/前置声明、IoThreadPool 重复 atomic include | 头文件独立编译和全构建验证依赖完整；Socket/Buffer/IO 实现改为直接包含所用标准/系统头 |

没有删除有效测试、历史报告、原始验收证据或有职责的持久化表。没有发现需要新增兼容层或重构才能处理的清理项；不把静态检查表述为所有 C++ 路径无死代码的形式化证明。

## 风格与说明

沿用现有 `.clang-format` 的 Allman 括号、4 空格和 110 列设置，只整理改动的 Socket、Buffer、Channel、Metrics、Task、IoThreadPool 等小文件；没有批量重命名。Connection 回调展开后明确弱引用升级，IO 线程池的 token 比较确认除直接 include 与排序外语句相同。

删去重复的“第二步”、原子操作语法讲解、过期的“新增/兼容旧调用/1a-10”措辞，修正单例错字。保留锁、所有权、延迟析构、停止顺序和失败语义注释。Task 说明改为“捕获决定寿命”，不再错误声称所有业务回调均为弱引用；peerReadClosed_ 注释区分 IO 写入与业务读取，定时扫描说明从过期的 5 秒改为实际 100ms。

README 合并重复验收段落，补齐可执行的管理查询→Agent→Key→JSON/SSE→metrics 示例，密钥仅留在 Python 进程；明确推理由外部服务负责。没有通过改写作者经历或历史提交制造个人贡献，也没有为“去 AI 化”删掉必要的设计边界。

## 文档、配置与部署核对

| 不一致 | 整理结果 |
|---|---|
| README 将上游泛称为任意 OpenAI-compatible 服务 | 明确 chat/completions、SSE、models 探测子集，逻辑模型不会改写，alias 需匹配 |
| 文档易误读为独立 ControlThreadPool 类 | 说明 work/control/stream 为 WorkThreadPool 三实例；网络管理类名称为 IoThreadPool |
| 健康/指标鉴权说明过宽 | healthz 是存活摘要；metrics 在 Agent auth 开启时需管理 key；admin 始终鉴权 |
| 100ms 被描述为仅小错误的宽限 | 按源码说明整个发送截止为执行截止加固定 100ms 收尾，不延长执行 deadline |
| TESTING 引用不存在的 scripts/benchmark_redis.py 和 scripts/soak.py | 改到 tests/，补 required baseline/output 参数和匿名 benchmark 前提 |
| 裸运行 Redis/WAL 辅助程序，测试列表遗漏 | 说明由真实 fixture 调用，列全 8+9=17 项；可选 real_model 为第 18 项 |
| PROVENANCE 链接已移走报告 | 改为可核验的历史 git show 入口和当前部署/测试文档，不抹去历史 |
| 老验收数据看似覆盖新源码 | FINAL_* / PERFORMANCE 标注功能收口快照；原数值、源码位置与失败证据保留 |
| 示例隐式使用 receive_timeout_ms/rpm_burst | 三份 JSON 显式写 10000/1；逐一用真实 LoadConfig/ConfigJson 比较，有效配置与基线完全相同 |

DEPLOYMENT、API、ARCHITECTURE、DEMO、PROJECT_SHOWCASE 和 README 同步交叉引用。INTERVIEW_DEEP_DIVE 依据实际函数核对，没有引用本轮删除的无用 API。Docker/Compose、迁移、CMake、脚本入口也已对照；没有顺手调整功能、SQL 或镜像版本。

单独记录的必要部署修复：`deploy/redis-acl.example` 原文件含注释行，Redis 7 以 “should start with user keyword” 拒绝启动；即使移除注释，原规则也缺 Lua Acquire 使用的 EXISTS 权限。规则文件只保留可解析 user 行，说明移至 DEPLOYMENT，补 EXISTS、去掉算法已不使用的 HGET/HDEL/HINCRBY/ZCARD。用该文件实际启动受限 Redis，验证 AUTH/SELECT、三 scope 准入、超过 lease TTL 的 SSE 续租、Release/TPM 结算、拒绝及后续恢复。不修改 Lua 或放宽 key 范围。

## 行为审查

完整 git diff 已逐项核对。TrafficController（含全部 Lua）、RedisPool、Persistence、AuditWal、RequestContext.cpp、ModelGateConfig.cpp、TaskQueue、WorkThreadPool、main.cpp、CMake 和所有 24 个测试文件与基线逐字节相同。移除内部 C++ 方法/字段不构成 HTTP API 变更；仓库未提供已安装 SDK 的 ABI 承诺。

改变的是无调用接口、只写状态、未导出计数器的更新、冗余包装和恒真配置分支；现用 HTTP、限流、TPM、并发租约、deadline/取消、配置/WAL、鉴权和重试合同保持不变。唯一实际修正运行行为的是部署 ACL 示例从无法启动/无法执行脚本变为可用。未添加依赖或性能优化声明。

## 当前验证

环境：WSL2 Linux 6.6.114.1、Ubuntu 24.04、GCC 13.3、Python 3.12.3、Redis 7.0.15、MySQL 8.0.46。真实模型为本地 Qwen2.5-0.5B Q4_K_M，491400032 bytes；模型 SHA-256 为 `74a4da8c9fdbcd15bd1f6d01d621410d31c6fc00986f5eb687824e7b93d7a9db`，两个独立 llama.cpp 进程，不将权重纳入发布。

首次 Release 使用全新 `/tmp/modelgate-cleanup-release`，执行 `cmake -S . -B /tmp/modelgate-cleanup-release -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON` 与 `cmake --build /tmp/modelgate-cleanup-release -j4`；配置/完整构建日志保留，但未单独计时。ASan/TSan 同样使用各自全新目录。最后注释和回调格式整理后分别重编最终源码，再执行下表回归。

所有命令从仓库根目录运行；下表证据名称相对于 `dist/cleanup-validation/`。每个已计时项目 `.json` 记录 argv、UTC、退出码和墙钟耗时，同名 `.log` 为完整输出；没有将模型延迟算成网关性能。

| 项目 | 实际命令 / 方式 | 结果 | 耗时秒 | 证据 |
|---|---|---|---:|---|
| 最终 Release 重编 | `cmake --build /tmp/modelgate-cleanup-release -j2` | PASS | 17.732 | `release-final-build.json/.log` |
| ASan/UBSan 干净配置 | `cmake -S . -B /tmp/modelgate-cleanup-asan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON` | PASS | 6.621 | `asan-configure.json/.log` |
| ASan/UBSan 完整构建 | `cmake --build /tmp/modelgate-cleanup-asan -j2` | PASS | 45.987 | `asan-build.json/.log` |
| ASan/UBSan 最终重编 | `cmake --build /tmp/modelgate-cleanup-asan -j2` | PASS | 22.757 | `asan-final-build.json/.log` |
| 最终 Release 全量 | `ctest --test-dir /tmp/modelgate-cleanup-release -V -j1` | 17/17 PASS | 122.825 | `release-serial-ctest.json/.log` |
| 最终 ASan/UBSan 全量 | `ctest --test-dir /tmp/modelgate-cleanup-asan -V -j2` | 17/17 PASS | 74.141 | `asan-final-ctest.json/.log` |
| 最终默认 TSan | `ctest --test-dir /tmp/modelgate-cleanup-tsan -V -j2` | 1/17；FAIL，映射/启动失败 | 57.842 | `tsan-default-ctest.json/.log` |
| 最终兼容条件 TSan | `setarch x86_64 -R ctest --test-dir /tmp/modelgate-cleanup-tsan -V -j1` | 17/17 PASS（条件） | 153.708 | `tsan-compatible-ctest.json/.log` |
| 真实双 llama.cpp+DB+WAL | `MODELGATE_BIN=/tmp/modelgate-cleanup-release/modelgate python3 -B scripts/demo_real_model.py --with-databases --output dist/cleanup-validation/real-model-results.json` | PASS | 21.741 | `real-model-demo.json/.log` |
| README/受限 ACL/入口 | `MODELGATE_BIN=/tmp/modelgate-cleanup-release/modelgate python3 -B /tmp/modelgate-cleanup-smoke.py` | PASS | 3.873 | `readme-acl-verified.json/.log` |
| 头文件/源码 token | `python3 /tmp/modelgate-cleanup-static.py` | PASS | 9.877 | `static-final-checks.json/.log` |
| 文档引用 | `python3 /tmp/modelgate-cleanup-links.py` | PASS | 0.035 | `document-links.json/.log` |
| Mock 演示 | `MODELGATE_BIN=/tmp/modelgate-cleanup-release/modelgate python3 -B scripts/demo_modelgate.py` | PASS（Mock） | 0.863 | `mock-demo.json/.log` |

真实模型结果包括：双上游注册、模型/Agent/Key、JSON 与 SSE、轮询、RPM/TPM/并发、客户端断开、OPEN/安全切换/重启恢复、请求 ID 对应 usage/审计、WAL/指标、禁用 key 后 401。README 原样 Python 块另用明确标注的 Mock 核验，不能把该项当真实推理。Mock 演示入口也使用本轮二进制重跑。

28 个头文件逐个 `-fsyntax-only` 编译通过；保护的 34 个实现/测试/构建文件与基线相同；35 份最终 compiler dependency 均不含旧 TokenBucket，移除方法在 archive 符号表中消失。当前文档相对链接与两个历史 git 引用已核验。三份配置经真实解析后的有效 JSON 与基线相同。

### 未隐藏的失败与限制

- 首轮 Release 17/17（87.671s）、ASan 17/17（79.666s）后，最终格式重编的并行 Release 有一次 16/17：integration_final 的第 127 行配置保存返回 PERSISTENCE_UNAVAILABLE/503。同轮最终 ASan 17/17。停止其他套件后 Release 串行全量 17/17；未改源码、未降低断言。高并发验证时资源竞争是可能因素，现有失败日志不足以确定 MySQL 失败根因，保留为偶发验证风险，不宣称所有并行运行无失败。
- 默认 TSan 运行并未完整成功。内存映射/启动失败与兼容条件结果分开报告；不设置 suppressions、不关闭 sanitizer、不修改全局 ASLR。
- ACL 首次实测启动失败的日志和修正后结果均保留。一个外部验证脚本还曾用包含冒号的非法 prefix，被配置校验正确拒绝；修正 fixture 为示例 modelgate 后通过，没有改产品校验。
- 初版外部 token 比较器未排除 include 排序而失败；修正比较器后确认 IO 代码 token 相同，保留两份记录。这不是应用测试失败，也不把初版工具失败改写为通过。
- 本轮未重新压测或执行长期 soak、多机/生产容量及 Docker 镜像构建，标为 NOT RUN；原性能与历史验证数字不变。真实模型验收限本机 0.5B CPU 模型。HTTP/TLS/配置最终一致/WAL 异步持久边界继续适用。

## 发布与复查

普通追加提交并同步 main，不重写历史。新发布包重新从已提交 HEAD 生成，不能沿用旧 SHA。复现命令：

```bash
python3 scripts/package.py --base 450894391f840e00b2344947691344d2eec6c49b \
  --binary /tmp/modelgate-cleanup-release/modelgate --output dist/ModelGate-final.zip
(cd dist && sha256sum -c ModelGate-final.zip.sha256)
```

校验文件记录包的 basename，因此校验命令在 dist 目录内执行；首次从仓库根目录直接检查的路径错误日志也保留。

正式包包含源码、当前文档/配置/测试/脚本、明确标注的已测试 Linux 二进制及 DELIVERY_MANIFEST（commit、变更清单、逐文件 SHA-256）。不含 build、.git、个人配置、权重或运行日志。旧 Git 原始证据保留在历史，按既有打包规则不进入正式包；本轮原始输出和验证辅助程序单独归档为 `dist/ModelGate-cleanup-evidence.zip`，不混入源码或运行时流程。

包内逐文件清单、解包构建/回归、远端 HEAD、干净工作区及最终校验值由本地 `dist/FINAL_DELIVERY.json` 记录。旧包可按基线版本保留，`ModelGate-final.zip` 始终指向本次清理后的发布。

## 修改文件清单

共 42 个文件（含本报告），完整变更可用 `git diff --name-status 450894391f840e00b2344947691344d2eec6c49b HEAD` 复核：

```text
PROVENANCE.md
README.md
config/modelgate.compose.json
config/modelgate.demo.json
config/modelgate.example.json
deploy/redis-acl.example
docs/API.md
docs/ARCHITECTURE.md
docs/CLEANUP.md
docs/DEMO.md
docs/DEPLOYMENT.md
docs/FINAL_AUDIT.md
docs/FINAL_CHANGES.md
docs/FINAL_VALIDATION.md
docs/PERFORMANCE.md
docs/PROJECT_SHOWCASE.md
docs/TESTING.md
include/Common/TokenBucket.h
include/Logger/AsyncLogger.h
include/Metrics/Metrics.h
include/ModelGate/HttpProtocol.h
include/ModelGate/RequestContext.h
include/ModelGate/UpstreamClient.h
include/ModelGate/UpstreamRegistry.h
include/Net/Buffer.h
include/Net/Connection.h
include/Net/Socket.h
include/Reactor/Channel.h
include/ThreadPool/IoThreadPool.h
include/ThreadPool/Task.h
src/Metrics/Metrics.cpp
src/ModelGate/HttpProtocol.cpp
src/ModelGate/ModelGateService.cpp
src/ModelGate/UpstreamClient.cpp
src/ModelGate/UpstreamRegistry.cpp
src/Net/Buffer.cpp
src/Net/Connection.cpp
src/Net/Socket.cpp
src/Reactor/Channel.cpp
src/Reactor/EventLoop.cpp
src/Server/Server.cpp
src/ThreadPool/IoThreadPool.cpp
```

此轮可确认的无用实现已清理；现有核心链路保持原合同。完成以上验证和发布核对后，项目进入面试准备，不再据“代码更高级”扩展功能或重排结构。
