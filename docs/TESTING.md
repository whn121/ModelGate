# 测试

> 下方历史核验命令仅适用于原工作区；新克隆请使用本文的构建和测试命令。 归档说明见[证据索引](validation/README.md)。

2026-12-13断电接续的实际回归、源码指纹和Git清单见 [最终验收](FINAL_VALIDATION.md)。断电前756000条正式性能样本可只读复核（Python 3.12+，不改写原始证据、不启动服务）：

```bash
python3 -B build/local-evidence/performance-freeze/resume-20261213/verify.py
```

该工具还从HEAD及归档补丁还原原始/上一轮应用源码，检查压缩完整性、命令日志和完整SHA清单。性能数据来自断电前的六矩阵；重启后回归独立记录，不混成新的性能对比。

## 构建和运行

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

CTest 向集成脚本传入当前构建的 `MODELGATE_BIN`，避免误用旧二进制。原有 8 个单元测试和 9 个集成测试全部保留；GNU/libstdc++ 构建另注册 3 个启动失败注入测试，共 20 项（历史工程轮）；最终性能冻结构建另增 logger 与 integration_audit_pressure，共 22 项；Python 3 不可用时不会注册集成测试，应先安装 Python 再验收。

## 测试范围

| 测试 | 覆盖 |
|---|---|
| `http_parser` | 请求行、Header、Content-Length、半包、重复关键头及非法控制字符 |
| `router` | `/healthz`、`/v1/models`、未知模型、缺字段 |
| `config` | 配置、URL、线程、配额、健康间隔校验 |
| `traffic` | 配额租约、并发、释放与续租 |
| `quota_regression` | 测试时钟下的桶边界、回拨、退款、欠账、并发重复 ID、中性半开探测 |
| `persistence_queue` | 有界持久化队列；真实数据库 fixture 另验证多行写入幂等及后续子批失败后的整批回滚 |
| `wal_format` | WAL 格式、损坏与写入边界 |
| `deadlines` | 请求与排队 deadline、过期/异常回调、池指标隔离和直方图语义 |
| `integration_round2` | Redis 连接池、MySQL、WAL 崩溃恢复、配置版本 |
| `integration_final` | Lua/池截止、自然分钟边界、慢头/body/读端、Retry-After、配置上限/重启/回滚、日志审计关联 |
| `integration_stream` | 原有 SSE/取消/断流；新增 11 个原字节、usage、DONE、Content-Type、行/event 上限与单次 attempt/lease 回收边界 |
| `integration_quota` | TPM、并发、释放 |
| `integration_failover` | 显式开启 HTTP 错误重试后的 429/500/502/503/504 切换 |
| `integration_bind` | localhost 绑定、非法 host 失败 |
| `integration_cli` | CLI 覆盖后的最终校验 |
| `integration_faults` | deadline、背压、流池隔离、故障和负载 |
| `startup_failure_io/persistence/work` | GNU libstdc++ thread-start 链接器故障注入；第二次线程创建失败，正确抛 EAGAIN、join 已有线程、fd 数恢复；10s 超时防死锁 |
| `integration_governance` | 双进程共享配额、Redis/MySQL 故障、配置和撤权传播 |

`integration_round2`、`integration_final`、`integration_governance` 启动真实临时 Redis/MySQL，需要 `redis-server`、`redis-cli`、`mysqld`、`mysql`；推理由可控 Mock 提供。不要指向生产库。`integration_final` 等待真实 Redis TIME 跨自然分钟，最长接近一分钟，CTest 总超时 180 秒。

`test_redis_pool`、`test_wal_commit_crash`、`test_quota_redis` 是由这些集成 fixture 传入数据库和临时目录参数的辅助程序，不应直接裸运行：

```bash
ctest --test-dir build -R 'integration_(round2|final)' -V
```

quota_regression 的时钟通过链接器 wrapper 注入，应用没有测试时钟开关。integration_governance 显式配置 rpm_burst=1000 以保留原始高并发断言；默认 burst=1 的连续限速由 quota_regression 和 integration_final 覆盖。

## Sanitizer

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_TSAN=ON
cmake --build build-tsan -j4
ctest --test-dir build-tsan --output-on-failure
```

ASan/UBSan 和 TSan 使用独立构建。当前 WSL 环境的默认 TSan 曾遇到 `unexpected memory mapping`；功能收口阶段用 `setarch x86_64 -R ctest ...` 完成过全量运行。该命令只改变当前进程及子进程的 ASLR；默认失败和兼容运行记录分别保留，不能合并成默认环境通过。

## 真实模型与演示

环境变量及完整可见演示见 [DEMO.md](DEMO.md)：

```bash
export MODELGATE_LLAMA_SERVER="/your/llama.cpp/build/bin/llama-server"
export MODELGATE_GGUF="/your/models/model.gguf"
export MODELGATE_BIN="$PWD/build/modelgate"
python3 -B scripts/demo_real_model.py --with-databases --output /tmp/modelgate-demo.json
```

也可注册额外的真实模型 CTest（GNU 构建总数变为 21）：

```bash
cmake -S . -B build-real -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build-real -j4
ctest --test-dir build-real -R '^real_model$' -V
```

没有模型时测试明确失败，不自动用 Mock 替代。`python3 scripts/demo_modelgate.py` 是独立的 Mock 演示，会自清理三个 test double 和网关进程。

## 手动压测

独立 Mock 使用标准库，无模型推理依赖：

```bash
python3 scripts/mock_upstream.py --port 18091 --response-bytes 1024 \
  --chunks 8 --latency-ms 2 --interval-ms 1
# 网关配置 upstream 指向 http://127.0.0.1:18091/v1，逻辑模型为 m
# 若开启鉴权，MODELGATE_BENCH_KEY 从环境读取；不将密钥作为命令行参数。
python3 scripts/bench_modelgate.py --port 18090 --model m --tasks 2000 \
  --concurrency 64 --warmup 200 --repeat 2 --stream --output /tmp/sse-bench.json
python3 scripts/benchmark_matrix.py --current "$PWD/build/modelgate" \
  --requests 2000 --concurrency 1 16 64 128 --warmup 200 --repeat 2 \
  --output /tmp/modelgate-matrix.json
```

矩阵先直连 Mock 再测 Redis/MySQL 四组合、单/双网关、JSON/SSE，逐请求数据写 companion `.samples.jsonl.gz`，正常延迟仅统计完整成功请求，错误单独列出。可用 `--response-bytes/--chunks/--latency-ms/--interval-ms` 改响应 profile；`--databases/--instances` 可缩小矩阵。独立 Mock 的 `--status/--disconnect-after` 用于故障注入。输出已存在时拒绝覆盖。`--build-manifest` 可绑定受测二进制和构建时源 SHA256，工作区 hash 单独记录，不推断它等于基线源码。方法、原始数据和当前结果见 [PERFORMANCE.md](PERFORMANCE.md)。

Redis 对比与 soak 脚本自建隔离服务，推理明确使用 Mock。设置当前构建路径并指定输出；Redis 对比必须提供真实存在的基线二进制：

```bash
MODELGATE_BIN="$PWD/build/modelgate" python3 tests/benchmark_redis.py \
  --baseline /path/to/baseline/modelgate --current "$PWD/build/modelgate" \
  --output /tmp/modelgate-redis-benchmark.json
MODELGATE_BIN="$PWD/build/modelgate" python3 tests/soak.py \
  --seconds 60 --output /tmp/modelgate-soak.json
```

60 秒只是一条可执行命令，不代表完成过长期 soak。CTest/短测不等于生产容量验证。历史验收见 [FINAL_VALIDATION.md](FINAL_VALIDATION.md)，本次清理后的实测见 [CLEANUP.md](CLEANUP.md)。


## 最终性能冻结验收

原20项保留，新 logger 验证被级别关闭的日志不求值、开启的消息只求值一次并实际落日志；integration_audit_pressure 使用两网关/真实Redis/MySQL，分别在WAL开关下核对12200个request_id（含200个403）、SQL锁表下明确的队列满/失败/停机丢弃归属、WAL下数据库断开恢复1200条。不是只检查进程退出或HTTP200。

最终全量验收采用 `ctest --test-dir <build> -V -j1`，控制本机多数据库fixture竞争。保留并行执行和首次Release的失败日志，不增加自动重试、不放宽短TTL/排队截止断言。test_redis_pool 增加续租循环最大间隔诊断，integration_round2 在active请求失败时输出脱敏状态及最近终态日志，帮助调查调度/失租边界。

性能脚本现在记录超时数、响应request_id，并可精确核对独立Mock正文和usage；`--quota-checks`启用有限的RPM/TPM/并发额度，`--wal`给每个进程独立WAL目录并断言运行时确实启用。`--request-bytes`改变请求content长度，响应content长度由`--response-bytes`设置，均不等于HTTP完整包长。`--mysql-profile`在测量窗口外抓聚合等待/状态。停止前等待已发ID集合进入终态，停止后查audit/usage集合，错误请求不会算成功吞吐。

```bash
python3 -B scripts/benchmark_matrix.py --current /tmp/mg-release/modelgate \
  --databases both --requests 2000 --repeat 3 --warmup 200 \
  --concurrency 1 16 64 128 --quota-checks --mysql-profile --output /tmp/small.json
python3 -B scripts/benchmark_matrix.py --current /tmp/mg-release/modelgate \
  --databases both --wal --request-bytes 8192 --response-bytes 65536 \
  --latency-ms 2 --interval-ms 1 --concurrency 16 64 128 \
  --requests 2000 --repeat 3 --warmup 200 --quota-checks --mysql-profile --output /tmp/wal-large.json
```

各版本同参数、三轮全部保留，已存在输出拒绝覆盖。Profile使用另建`-pg` Release和系统已有gprof，以及真实MySQL performance_schema，Profile数据不混入正常QPS。gprof的多线程调用计数及包含时间仅用于热点线索，不假称精确全进程开销归因。最终数值、默认TSan环境失败和未验证边界以FINAL_VALIDATION/PERFORMANCE顶部冻结报告为准。
