# 慢流隔离案例：排队 SSE 不应占满共享配额

> 原始运行附件仅保留在[本机归档](validation/README.md#本机历史附件)，不随源码发布。

## 问题与改法

Work 和 Stream 是不同线程池，但原路径 `ModelGateService::Process` 先调用 `TrafficController::Acquire`，再把流放进 Stream 队列。客户端读得慢、或上游迟迟不出数据时，**执行中和排队中的流会一起占用共享并发配额**。普通 JSON 即使有空闲 worker，也会被配额拒绝；增加 Stream 队列深度反而允许更多流提前占住租约。

新增启动配置 `listen.stream_admission_limit`（整数 `0..65536`，默认 `0` 关闭）。启用后只对已完成校验的 SSE 请求，在请求共享配额前抢一个实例级许可；上限包括准入中的流、排队流、执行中流。超限直接返回 `503 STREAM_ADMISSION_LIMIT`，不接触共享租约；`429 CONCURRENCY_LIMIT` 仍表示共享配额拒绝。`StreamPermit` 在配额失败、入池失败、过期、断连与完成路径释放；没有改动默认重试、放回共享配额或 SSE 提交协议。

监控：`modelgate_stream_admission_limit`、`modelgate_stream_admission_inflight`、`modelgate_stream_admission_rejected_total`。许可是**实例级保护**，不预留跨实例配额，也不保证任意流量下 JSON 成功。一个活跃 SSE 仍占一个 Stream worker；这项改动不是传输吞吐优化。部署时根据各实例额度、租户额度和流量组成选择配置，不能套用实验值。

## 同一二进制，关闭/开启对照

本机 WSL/Linux，同一进程内的模拟上游和负载端，网关单实例，本地配额模式，无 Redis/MySQL。快请求固定每秒 50 个，目标为发起计划时刻起 100 ms 内收到正确 JSON；每格两轮，每轮 100 个快请求。两个 Stream worker、队列长度 8、共享并发上限 6；对照仅把实例流许可从关闭改为 4。每格新建网关，分别测无流、2 流和 6 流；这不是持续流入的 SSE 容量测量。

| 场景（两轮合计） | 快请求按时完成：关闭 → 开启 | SSE 完整：关闭 → 开启 | 开启后快请求 P99（两轮各自） |
|---|---:|---:|---:|
| 无流 | 200/200 → 200/200 | 不适用 | 4.369 / 4.459 ms |
| 上游等待，6 条流 | **0/200 → 200/200** | 4/12 → 4/12 | 4.374 / 4.266 ms |
| 强制慢读，6 条流 | **0/200 → 200/200** | 0/12 → 0/12 | 4.245 / 3.841 ms |

关闭时，两组 6 流场景的失败都是 `CONCURRENCY_LIMIT`（各 200 次），采样每轮可见 2 条执行、4 条排队，网关活跃请求达 6。开启后每轮 2 条流提前获得 `503 STREAM_ADMISSION_LIMIT`，采样排队峰值降到 2；没有通过拒绝普通请求美化它们的 P99。两组极慢读的流依旧都不完整，**没有改善慢读客户端的体验**。两个对照在所有 2 流格中，快请求均按时完成。

这证明**特定本机配置的隔离机制与取舍**，不证明性能普遍提升、生产容量、集群公平性或真实供应商行为。P99 只对成功请求计算，关闭时无成功样本的格不填 P99。

## 复现及证据

2026-12-13 本轮候选版：全量 Release CTest **23/23 通过**；独立 ASan/UBSan 构建的 `integration_stream`、`integration_stream_admission`、`integration_faults` **3/3 通过**。未重跑全套 ASan/UBSan、TSan 或真实模型验收。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build -R '^integration_stream_admission$' --output-on-failure
python3 -B scripts/bench_mixed_traffic.py --bin build/modelgate \
  --seconds 2 --repeat 2 --streams 2 6 --output /tmp/mixed-off.json
python3 -B scripts/bench_mixed_traffic.py --bin build/modelgate \
  --seconds 2 --repeat 2 --streams 2 6 --stream-admission-limit 4 --output /tmp/mixed-on.json
```

输出路径不得已存在。新回归用本机 Socket 覆盖容量拒绝、共享配额拒绝、排队过期、客户端断连、流正常结束，以及许可回收。原始对照包含请求样本、SSE 判定、调度延迟和网关采样指标：关闭 · 开启 · 版本和指纹。历史验证归档不是本次改动后的验证。
