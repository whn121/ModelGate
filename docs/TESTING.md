# 测试

## 构建和运行

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

CTest 会把当前构建的 `modelgate` 通过 `MODELGATE_BIN=$<TARGET_FILE:modelgate>` 传给集成脚本，避免误用源码目录里的旧二进制。

## 单元测试

| 测试 | 覆盖 |
|---|---|
| `http_parser` | 请求行、Header、Content-Length、半包、错误请求、重复关键头 |
| `router` | `/healthz`、`/v1/models`、未知模型、缺字段 |
| `config` | 配置、URL、线程、配额、健康间隔校验 |
| `traffic` | 配额租约和并发 |
| `persistence_queue` | 持久化队列 |
| `wal_format` | WAL 格式和写入边界 |
| `deadlines` | 请求 deadline |

`test_redis_pool` 和 `test_wal_commit_crash` 会构建，但没有注册进 CTest；需要手动运行：

```bash
./build/test_redis_pool
./build/test_wal_commit_crash
```

## 集成测试

| 测试 | 覆盖 |
|---|---|
| `integration_round2` | Redis/MySQL/WAL/配置版本 |
| `integration_stream` | 非流式、SSE、客户端断开、上游中途失败 |
| `integration_quota` | TPM、并发、释放 |
| `integration_failover` | 429/500/502/503/504 切换 |
| `integration_bind` | localhost 绑定、非法 host 失败 |
| `integration_cli` | CLI 覆盖后的最终校验 |
| `integration_faults` | 故障和负载 |
| `integration_governance` | 多进程、Redis/MySQL 治理 |

`integration_round2` 和 `integration_governance` 需要本地 Redis 和 MySQL；它们使用临时目录/测试数据库，不应指向生产库。

## 手动测试

```bash
python3 scripts/bench_modelgate.py --port=18090 --model=local-model-a
python3 scripts/benchmark_redis.py
python3 scripts/soak.py
```

真实 llama.cpp 测试默认不启用：

```bash
export MODELGATE_LLAMA_SERVER=/home/whn/src/llama.cpp/build/bin/llama-server
export MODELGATE_GGUF=/home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf
cmake -S . -B build-real -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build-real -j4
ctest --test-dir build-real -R real_model -V
```

真实模型测试需要本机 GGUF；没有模型时应明确失败，不能用 Mock 代替。

## 演示

```bash
python3 scripts/demo_modelgate.py
```

脚本会启动三个 test double 和 ModelGate，输出 health、非流式、SSE 和 metrics，结束后清理进程。它不代表真实模型。

## 边界

- CTest 通过不等于生产容量验证。
- Mock/短测不能替代真实模型、多机网络和依赖故障验收。
- Redis/MySQL 不可用时，相关集成测试失败是预期结果，不应伪造通过。
