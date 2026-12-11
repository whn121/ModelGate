# 本轮实际验证：当前工作区、修复前

2026-12-11。对应 HEAD `6446d20205183434f3c8d725bece49dbe63a4efc` 加原有 `src/main.cpp` 排版差异。**尚未确认与 ModelGate(8).zip 相同，不是修复后的发布验收。** 本轮没有修改应用源码、降低测试断言或改写历史结果。

## 环境与证据

- Linux x86_64 / WSL2 `6.6.114.1-microsoft-standard-WSL2`，Ubuntu 24.04 用户态，GCC 13.3.0、Python 3.12.3。
- libcurl 8.5.0、OpenSSL 3.0.13，Redis 7.0.15、MySQL 8.0.46；Redis/MySQL fixture 使用临时数据目录，无生产服务/账户数据。
- 内存约 7.8GiB、swap 2GiB；构建 `-j2`。未独立记录 CPU 型号/全程资源曲线，不能将本次数据作为硬件容量报告。
- Release、ASan、TSan 在三个新 `/tmp` 构建目录；ASan 和 TSan 编译/测试在部分时间段并行，数据不是严格隔离的性能环境。
- 原始日志见 [validation/final-audit-current](validation/final-audit-current/)。CTest LastTest.log 包含各用例命令、输出、时间；各构建的完整 configure/build 输出，ASan/TSan 已保存。本次 Release 编译终端输出未另存完整日志，CMake configure 成功且全部目标完成，不能补造日志或精确构建耗时。
- 源码清单/哈希见该目录 `source-inventory.json`；它描述测试时读取的已有受跟踪文件，审计文档不计入受测代码。

## 命令与结果

| 验证 | 实际执行命令 | 结果 | 耗时 / 证据 |
|---|---|---|---|
| 新目录 Release 构建 | `cmake -S . -B /tmp/modelgate-final-baseline -DCMAKE_BUILD_TYPE=Release`；`cmake --build /tmp/modelgate-final-baseline -j2` | PASS，所有目标完成 | 未单独计完整墙钟耗时；不写虚构数字 |
| 完整 CTest | `ctest --test-dir /tmp/modelgate-final-baseline --output-on-failure -j2` | **15/15 PASS** | **47.65s**，`release-ctest.log` |
| ASan/UBSan 构建 | `cmake -S . -B /tmp/modelgate-final-audit-asan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON`；`cmake --build /tmp/modelgate-final-audit-asan -j2` | PASS | configure 2.5s，完整 build 未单独计时；`asan-configure.log`、`asan-build.log` |
| ASan/UBSan 完整 CTest | `ctest --test-dir /tmp/modelgate-final-audit-asan --output-on-failure -j2` | **15/15 PASS**，该次运行无 sanitizer 报错 | **52.63s**，`asan-ctest.log` |
| TSan 构建 | `cmake -S . -B /tmp/modelgate-final-audit-tsan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_TSAN=ON`；`cmake --build /tmp/modelgate-final-audit-tsan -j2` | PASS | build 未单独计时；`tsan-configure.log`、`tsan-build.log` |
| TSan 完整 CTest | `ctest --test-dir /tmp/modelgate-final-audit-tsan --output-on-failure -j2` | **FAIL，2/15 PASS、13/15 失败**，exit 8；多项 `unexpected memory mapping`，wal_format SegFault，网关启动失败使集成用例无法执行 | **51.84s**，`tsan-ctest.log`；不是并发验收通过 |
| 真实模型已有验收 | `env MODELGATE_BIN=/tmp/modelgate-final-baseline/modelgate MODELGATE_LLAMA_SERVER=/home/whn/src/llama.cpp/build/bin/llama-server MODELGATE_GGUF=/home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf python3 -B tests/real_model.py` | PASS，exit 0；实际启动两个 llama.cpp 模型进程 | 原脚本未计总时；`real-model.log`。这些是本机执行路径，演示接口本身通过环境变量接收路径 |
| 直接状态/重复租约复现 | `c++ -std=c++17 -O2 -Iinclude -Iinclude/ModelGate /tmp/modelgate-final-audit/invariants.cpp /tmp/modelgate-final-baseline/libmodelgate_core.a -lcurl -lcrypto -lhiredis -lmysqlclient -pthread -o /tmp/modelgate-final-audit/invariants`；运行该程序 | 成功复现 local 重复 Acquire 和取消用 false 报告关闭半开 | 程序含 210ms 等待，未计总时；`invariants.cpp`、`invariants.log` |
| Redis deadline 复现 | `env MODELGATE_BIN=/tmp/modelgate-final-baseline/modelgate python3 -B /tmp/modelgate-final-audit/probe.py`（stdout/stderr 重定向证据） | **确认缺陷**，request_timeout=50ms、Redis 暂停 350ms，实际 **426.219ms** 才 504 | `probes-unrestricted-rerun.log` |
| 持续慢请求头 | 同一个 probe.py：未结束 Host，每 10 秒发送一个字节，70 秒后完成 | **确认缺陷**，**70.002s** 后仍处理并返回 HTTP 200 | 同上，不能因此声称已测试无限时长 |
| 远端核验 | `git fetch origin`，`git rev-list --left-right --count HEAD...origin/main` | fetch 成功，**0 0**，远端 main 同为 6446d20 | 未独立计时；`git-baseline.txt`；无本轮新提交或 push |

TSan 的 mapping 错误发生在运行时初始化附近，当前不能据此定位为应用数据竞争，也不能据此豁免 TSan 要求。应在支持的原生 Linux/兼容 sanitizer 地址布局的环境中重新跑完整套件；未更改系统 ASLR 或用重试挑选成功来制造 PASS。

独立 probe 首次因沙箱禁止 socket（`probes.log`）失败，获准脱离沙箱后又遇到夹具 Redis 进程尚未就绪（`probes-unrestricted.log`）。随后仅修复临时复现夹具的就绪检查，原失败保留；第三次成功复现。应用 CTest 原脚本未被修改。

## 用户要求的逐项验收映射

| 项目 | 当前结果与实际覆盖 | 限制 |
|---|---|---|
| 全新干净 Release 构建 | PASS，新目录完成 | 源码工作区有用户排版改动，指定 zip 尚未核验；不是最终发布树构建 |
| 完整 CTest | PASS 15/15 | 只覆盖现有断言，不覆盖新发现所有问题 |
| ASan/UBSan | PASS 15/15 | 动态覆盖不代表证明全部路径安全 |
| TSan | FAIL 13/15 | 有环境运行时错误，不能标 PASS/跳过 |
| Redis/MySQL 真实集成 | PASS：integration_governance 33.99s、integration_round2 36.37s | 模型故障注入使用明确 Mock，上游真实模型另测 |
| 多实例配额、配置传播 | PASS：共享 Redis、两网关、配置禁用/轮换/回滚、B 单节点 DB 账户故障及恢复 | 本机多进程，非跨机器/主从切换 |
| 真实 llama.cpp | PASS：两个 Qwen2.5-0.5B Q4_K_M 服务，3 次 JSON 交替路由、SSE、停止上游后切另一实例、客户端断开 | 未跑真实模型恢复重启/真实配额治理全流程；未打印真实密钥 |
| JSON、SSE | PASS：原测试和真实模型；SSE DONE/usage/中途截断 | 非通用 OpenAI 所有 API/schema 兼容测试 |
| 上游故障与恢复 | PASS：Mock 重试/健康摘除恢复、真实停止一个模型后切换 | 真实模型重启恢复本轮 NOT RUN；半开取消尚有缺陷 |
| 断连、慢客户端 | PASS：integration_faults；另确认慢请求头缺陷 | 通过当前断言不等于全请求 deadline 正确 |
| Redis 故障恢复 | PASS：断 Redis fail closed、重启重新连接；pool exhaustion/renew-release race 由 round2 子程序执行 | Sentinel/Cluster/failover NOT RUN，当前客户端也不宣称支持 |
| MySQL/WAL 崩溃恢复 | PASS：DB 断连、durable 后 SIGKILL 重放、COMMIT 后 checkpoint rename 前 crash、重复审计行幂等 | API ACK→未 durable 队列可丢；不是无损审计承诺 |
| 管理与 Agent 认证 | PASS：隔离/ACL/轮换/过期/禁用/If-Match/伪造 XFF 等已有用例 | 跨实例传播不是立即撤权 |
| 限流边界、多维原子性 | 部分 PASS：现有拒绝不扣费/重复释放/过期租约不删新 lease；直接 local 重复 Acquire 复现缺陷 | 固定窗口两侧真实 Redis 边界压测 **NOT RUN**；数学允许 2 倍突发；local/Redis 过期退款对比 NOT RUN |
| Shutdown 与队列过期 | PASS：deadline 单测、data/control/stream 队列过期、活跃流停机取消 | MySQL/磁盘阻塞下 shutdown 硬上限没有保证 |
| 修复后全量验收 | **NOT RUN** | 没有修改源码，等待正确基线 |
| 最终演示脚本/正式发布包/SHA-256/提交同步 | **NOT RUN** | 不将当前树打包冒充最终交付 |

## 真实输出与容量数据的范围

真实模型测试观察到 JSON usage：第 1 次 prompt=30/completion=10/total=40，上游 up-a；第 2 次 30/16/46，上游 up-b；第 3 次 30/16/46，上游 up-a。有真实 SSE delta、usage、DONE；停 up-a 后 up-b 完成请求，断连后 active 回到 0。原脚本不输出具体回答文本，因此**尚未满足面试可见内容演示交付要求**，但没有用 Mock 冒充实际推理。

已有 CTest fixture 输出的本机 Mock 样本（修复前、并发测试环境，不能当优化前后对比）：

| 路径 | 请求 / 并发 | QPS | P50/P95/P99 ms | 错误率 |
|---|---:|---:|---|---:|
| governance fixture，Redis/MySQL 关 | 200 / 4 | 2104.88 | 1.685 / 3.407 / 4.163 | 0%，用例断言所有 200 |
| 同 fixture，Redis/MySQL 同开 | 200 / 4 | 2018.19 | 1.768 / 3.342 / 3.770 | 0%，用例断言所有 200 |
| faults fixture，带额外故障配置，Redis/MySQL 关 | 200 / 4 | 1179.75 | 3.178 / 5.567 / 6.290 | 0%，用例断言所有 200 |

三行不得当成算法性能提升证明；前两行是在一个 fixture 中顺序测量，非隔离重复采样。Mock SSE：16 请求、并发 8、每请求 20 块/80ms 间隔，总 3.219s，未输出 SSE P50/P95/P99。慢读 64MB 注入：RSS 增量峰 156KiB、pending peak=32431 bytes、cap=32768。8 次配置传播最大 199.576ms（原值在日志），仅本机测试数据。

真实模型 JSON/SSE latency 分位、CPU 曲线、全程队列积压、Redis 单开/MySQL 单开、单/多实例同负载吞吐、严格修复前后同环境对比均 **NOT RUN**。不能从模型推理总耗时推导网关自身 overhead，也不将 ASan/TSan 的运行时间与 Release 比较性能。

## 下一步验收门槛

确认 ModelGate(8).zip 实际位置/身份 → 复核工作区差异 → 保留本报告发现记录 → 最小范围修复与新增定向测试 → 修复后重新干净构建及全量验收 → 真实可见演示/题库/展示 → 最终提交、干净包和 SHA-256、远端 commit 核验。

当前结果足以支持修复范围决策，**不足以宣布项目最终收口**。
