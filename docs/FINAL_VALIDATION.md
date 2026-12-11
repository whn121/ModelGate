# 最终实际验收记录

> 本报告保留功能收口阶段（截至 `4508943`）的结论、源码位置和原始结果；后续工程清理与重新验收见 [CLEANUP.md](CLEANUP.md)。

日期 2026-12-11，基线 `6446d20`。最终源码哈希见 `docs/validation/final/final-source-sha256.json`；发布 commit 和二进制哈希见正式包 DELIVERY_MANIFEST。报告不把旧 15/15 当作本轮结论，也不覆盖首次失败。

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

以下每项 JSON 元数据含 UTC、实际 argv、exit code、耗时和原始 stdout/stderr 日志。没有记录的耗时不补造。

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

直接复现路径：`ctest --test-dir /tmp/modelgate-delivery-release3 -V -j2`；ASan 同理替换目录；TSan 运行 `setarch x86_64 -R ctest --test-dir /tmp/modelgate-delivery-tsan2 -V -j2`。构建选项见上表，不混用 sanitizer。最后 TTL 修正后 sanitizer 在相同配置目录增量重建（完整 build 日志 modelgate-asan-final-clock-build.log / modelgate-tsan-final-clock-build.log，未单独计墙钟耗时），再全量执行。Release3 则为全新干净构建。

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
