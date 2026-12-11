# 测试

## 构建和运行

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

CTest 向集成脚本传入当前构建的 `MODELGATE_BIN`，避免误用旧二进制。默认注册 8 个单元测试和 9 个集成测试，共 17 项；Python 3 不可用时不会注册集成测试，应先安装 Python 再验收。

## 测试范围

| 测试 | 覆盖 |
|---|---|
| `http_parser` | 请求行、Header、Content-Length、半包、重复关键头及非法控制字符 |
| `router` | `/healthz`、`/v1/models`、未知模型、缺字段 |
| `config` | 配置、URL、线程、配额、健康间隔校验 |
| `traffic` | 配额租约、并发、释放与续租 |
| `quota_regression` | 测试时钟下的桶边界、回拨、退款、欠账、并发重复 ID、中性半开探测 |
| `persistence_queue` | 持久化队列 |
| `wal_format` | WAL 格式、损坏与写入边界 |
| `deadlines` | 请求与排队 deadline |
| `integration_round2` | Redis 连接池、MySQL、WAL 崩溃恢复、配置版本 |
| `integration_final` | Lua/池截止、自然分钟边界、慢头/body/读端、Retry-After、配置上限/重启/回滚、日志审计关联 |
| `integration_stream` | JSON、SSE、客户端断开、上游中途失败 |
| `integration_quota` | TPM、并发、释放 |
| `integration_failover` | 显式开启 HTTP 错误重试后的 429/500/502/503/504 切换 |
| `integration_bind` | localhost 绑定、非法 host 失败 |
| `integration_cli` | CLI 覆盖后的最终校验 |
| `integration_faults` | deadline、背压、流池隔离、故障和负载 |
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

也可注册额外的真实模型 CTest（总数变为 18）：

```bash
cmake -S . -B build-real -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build-real -j4
ctest --test-dir build-real -R '^real_model$' -V
```

没有模型时测试明确失败，不自动用 Mock 替代。`python3 scripts/demo_modelgate.py` 是独立的 Mock 演示，会自清理三个 test double 和网关进程。

## 手动压测

bench_modelgate 要求事先启动匿名网关及 Mock 上游；它不携带 Agent key：

```bash
python3 scripts/bench_modelgate.py --port=18090 --model=local-model-a
```

Redis 对比与 soak 脚本自建隔离服务，推理明确使用 Mock。设置当前构建路径并指定输出；Redis 对比必须提供真实存在的基线二进制：

```bash
MODELGATE_BIN="$PWD/build/modelgate" python3 tests/benchmark_redis.py \
  --baseline /path/to/baseline/modelgate --current "$PWD/build/modelgate" \
  --output /tmp/modelgate-redis-benchmark.json
MODELGATE_BIN="$PWD/build/modelgate" python3 tests/soak.py \
  --seconds 60 --output /tmp/modelgate-soak.json
```

60 秒只是一条可执行命令，不代表完成过长期 soak。CTest/短测不等于生产容量验证。历史验收见 [FINAL_VALIDATION.md](FINAL_VALIDATION.md)，本次清理后的实测见 [CLEANUP.md](CLEANUP.md)。
