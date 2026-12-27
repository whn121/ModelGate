# 测试

## 构建和运行

在项目根目录运行：

```bash
bash scripts/test.sh          # 全量本地回归，逐项显示结果与测试输出
bash scripts/test.sh --quick  # keep-alive 和双实例 batch TPM
```

终端的 `Passed` / `Failed` 是 CTest 判定；`Evidence:`、HTTP 状态码、运行指标等是测试程序输出。日志路径分别是 `build/local-main-release/test-results.log` 和 `build/local-main-release/test-results-quick.log`，同一模式下次运行会覆盖。要单独跑一个已构建的测试，例如 `ctest --test-dir build/local-main-release -R '^http_parser$' -V`。

脚本配置并增量构建 Release，不启用真实模型或 Sanitizer，也不执行此文档下方的长时压测。快速回归依赖 Redis；全量另需 MySQL。CTest 向集成脚本传入当前构建的 `MODELGATE_BIN`，避免误用旧二进制。需要 Python 3 注册并运行集成测试。全量构建后，也可直接运行 `ctest --test-dir build/local-main-release --output-on-failure`，不加过滤条件。

仅验证 Python 集成入口时，按 [README](../README.md#构建依赖)构建网关后运行：

```bash
python3 -B tests/integration_keep_alive.py
python3 -B tests/integration_batch_tpm.py
```

Python 测试优先采用 `MODELGATE_BIN`，其次是 `build/local-main-release/modelgate`，最后是 `build/modelgate`。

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
| [`integration_reclaim`](../tests/integration_reclaim.py) | 005 升级及 006 重跑，配额/流许可拒绝、异文冲突、双副本再竞争、提交回执丢失、上游 429、迟到收尾、保留与限批并发回收；核对 Redis、实收和审计账本。需一并构建 `test_claim_commit`。 |
| [`integration_idempotency`](../tests/integration_idempotency.py) | 普通 POST 双副本同键竞争、指纹冲突、租户隔离、缺表、Redis 回执丢失、派发后崩溃与重启、JSON/SSE 状态查询、无键兼容。用临时 MySQL/Redis 和回环上游，列入全量而非 `--quick`。 |
| [`integration_schema`](../tests/integration_schema.py) | 临时 MySQL 验证投影停写和移出后的配置保存、重复摘要、事务回滚、审计与用量孤行/空值/分页。 |
| `integration_round2` | Redis 连接池、MySQL、WAL 崩溃恢复、配置版本 |
| `integration_final` | Lua/池截止、自然分钟边界、慢头/body/读端、Retry-After、配置上限/重启/回滚、日志审计关联 |
| `integration_stream` | SSE/取消/断流，原字节、usage、DONE、Content-Type、行/event 上限与单次 attempt/lease 回收边界 |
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
ctest --test-dir build/local-main-release -R 'integration_(round2|final)' -V
```

quota_regression 的时钟通过链接器 wrapper 注入，应用没有测试时钟开关。integration_governance 显式配置 rpm_burst=1000 以保留原始高并发断言；默认 burst=1 的连续限速由 quota_regression 和 integration_final 覆盖。

### 意图写入成功后，请求已经失效

全量构建后运行 `ctest --test-dir build/local-main-release -R '^integration_tenant_platform$' -V`。查看 [intent-after-insert](../tests/integration_tenant_platform.py)：在同一网关进程中用临时 MySQL 触发器两次阻塞四个槽，均由 `processlist` 确认。第一轮让四个请求超过截止时间再解锁；第二轮在锁内对一条 JSON 和一条异步 SSE 连接发送 TCP RST，另两条正常完成。

预期 4 次 `504` 和 2 次取消（审计 `499`，不是客户端响应）都未派发，尝试为 `not_sent`、用量为 `NULL`；仅另外 2 次为 `confirmed`。测试检查 Mock、网关指标、租约回收和按请求 ID 关联的三张表。与数据库读超时后提交结果不明的 `pending` 不同，本例要求八次 INSERT 均成功；不验证 SQL 能被及时中断。

负对照：以下命令仅对本次临时库篡改结算结果，**应在 `check_intent_settlement` 断言失败**，实际 `unknown`、预期 `not_sent`。从仓库根目录以非 root 用户运行，不启用 Python `-O`。

```bash
PYTHONPATH=tests python3 -B - <<'PY'
import integration_tenant_platform as t
with t.upstream() as up, t.TemporaryDirectory() as tmp, t.Processes(tmp) as proc, t.services(proc) as svc:
    svc['sql']("USE modelgate; CREATE TRIGGER corrupt_settlement BEFORE UPDATE ON usage_attempts "
               "FOR EACH ROW SET NEW.meter_state = IF(NEW.meter_state='not_sent', 'unknown', NEW.meter_state)")
    t.intent_after_insert(proc, up, svc)
PY
```

## Sanitizer

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_TSAN=ON
cmake --build build-tsan -j4
ctest --test-dir build-tsan --output-on-failure
```

ASan/UBSan 和 TSan 使用独立构建。当前 WSL 环境的默认 TSan 曾遇到 `unexpected memory mapping`，曾另用 `setarch x86_64 -R` 做兼容运行；默认失败和兼容结果均见[历史证据](validation/README.md)。

## 真实模型与演示

环境变量及完整可见演示见 [DEMO.md](DEMO.md)：

```bash
export MODELGATE_LLAMA_SERVER="/your/llama.cpp/build/bin/llama-server"
export MODELGATE_GGUF="/your/models/model.gguf"
export MODELGATE_BIN="$PWD/build/modelgate"
python3 -B scripts/demo_real_model.py --with-databases --output /tmp/modelgate-demo.json
```

也可以注册额外的真实模型 CTest：

```bash
cmake -S . -B build-real -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build-real -j4
ctest --test-dir build-real -R '^real_model$' -V
```

没有模型时真实模型测试会明确失败。`python3 -B scripts/demo_modelgate.py` 独立演示单实例离线并发隔离。`--smoke` 查看健康检查、普通路由、SSE 和完整指标样本。两种模式退出时均清理临时资源。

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

矩阵先直连 Mock 再测 Redis/MySQL 四组合、单/双网关、JSON/SSE，逐请求数据写 companion `.samples.jsonl.gz`，正常延迟仅统计完整成功请求，错误单独列出。可用 `--response-bytes/--chunks/--latency-ms/--interval-ms` 改响应 profile；`--databases/--instances` 可缩小矩阵。独立 Mock 的 `--status/--disconnect-after` 用于故障注入。输出已存在时拒绝覆盖。`--build-manifest` 可绑定受测二进制和构建时源 SHA256，工作区 hash 单独记录，不推断它等于基线源码。测量方法见 [BENCHMARK.md](BENCHMARK.md)，历史验收结果见[证据索引](validation/README.md)。

Redis 对比与 soak 脚本自建隔离服务，推理明确使用 Mock。设置当前构建路径并指定输出；Redis 对比必须提供真实存在的基线二进制：

```bash
MODELGATE_BIN="$PWD/build/modelgate" python3 tests/benchmark_redis.py \
  --baseline /path/to/baseline/modelgate --current "$PWD/build/modelgate" \
  --output /tmp/modelgate-redis-benchmark.json
MODELGATE_BIN="$PWD/build/modelgate" python3 tests/soak.py \
  --seconds 60 --output /tmp/modelgate-soak.json
```

60 秒只是一条可执行命令，不代表完成过长期 soak；短测不等于生产容量验证。
