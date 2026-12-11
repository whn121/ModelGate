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

原始证据目录中新增文件数：117；清单见 `docs/validation/final/evidence-inventory.json`。

发布前追加仅修复 bucket TTL 对 Redis 回拨冻结区间的保留，并增加真实 Redis 回归；在原17/17之外重新全量验收最终源代码。源码独立提交，不覆盖先前历史。
