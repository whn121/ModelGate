# 125 RPS 复测：慢写隔离与常态延迟分开看

2026-12-19，单机 WSL2、Release、回环 Mock。结论：单个离线记账写入阻塞时，在线流请求可以完成；四个写入槽全部占用时，后续请求在转发前拒绝。**不把连接池当作常态延迟优化。** [前一组 180 秒对照](mixed-125rps-2026-12-19.md)的 39.6% 降幅没有在下面的短测中重复出现。短测也不能代替多轮长测。

## 交错短测

每轮 157 RPS 直连预检 10 秒，然后按计划发出 125 请求/秒，持续 30 秒。A 是 `e6e1c74`，C 是 `50fefad`（四槽），S 仅将 C 的 `ledger_slots_` 长度改为 1。A 与 C 存在其他实现差异。每行用相同计划，轮间重建依赖。

| 种子 | 顺序 | A P99 (ms) | C P99 (ms) | S P99 (ms) |
|---|---|---:|---:|---:|
|411|A C S|15.452|16.096|15.507|
|412|C S A|15.183|15.967|15.800|
|413|S A C|15.907|16.335|15.899|

9 轮 33,750 个请求均成功，8,436 条 SSE 完整。C 的 P99 三轮均略高于 A 和 S，不能据此断言性能提升，也没有足够重复次数断言回退。[逐轮汇总](usage-mix-125-runs.csv)的 `order` 从 0 开始，第 9 行编号对应下面的长测。各轮均校验正常停机、MySQL 和网关重启后账本逐 ID 一致。

## 当前版 180 秒复测

种子 411，157 RPS 直连预检 30 秒（SSE P99 8.794 ms）。网关 22,500 / 22,500 成功，5,625 / 5,625 条 SSE 完整。计划发出到收到首个非空内容事件的 P50 / P95 / P99 / 最大值为 **12.008 / 22.611 / 29.769 / 95.674 ms**。这是客户端计时，不是真实模型生成速度。使用 [SSE 槽位样本](usage-mix-125-streams.csv) 的 `first_content_ms` 列排序，取第 `ceil(n × p)` 个样本（从 1 开始）。

网关进程平均使用单核 14.71%，RSS 从 17,156 KiB 到峰值 19,648 KiB，FD 峰值 44；[资源快照](usage-mix-125-resources.csv)按单调时间排序，末条为响应结束后的一次采样。CPU 用首个采样到末次响应间的进程 ticks 增量计算。短时采样不证明无泄漏。正式负载审计、用量和尝试各 22,500 行，审计丢弃、写失败、WAL 错误与满计数增量均为 0。含 4 次预热和 1 次非法 JSON 的最终三表分别 22,505、22,505、22,504 行，拒绝请求无上游尝试。

另跑 30 秒 `--profile`，gprofng 的独占 CPU 样本中 `send` 占 17.60%，`connect` 5.96%，`close` 5.57%。此负载每次新建连接。采样不计入对照，不等同于等待时间，更不能据此认定网络是 P99 根因。

## 复跑

按[测试指南](../TESTING.md)安装依赖。需要非 root Linux 用户、CPU 0–3、`taskset`、`/proc/pressure`、MySQL 8 服务端与客户端、Redis 服务端与 CLI。每次在私有 `/tmp/mgmix-run.*` 下使用独立 MySQL socket、Redis、网关和 Mock，不复用日常库。只在可信本机运行。正式 3 JSON : 1 SSE，组内打乱，单请求单连接。CPU 0–3 分别给网关、依赖、发压端、Mock。保持 MySQL `innodb_flush_log_at_trx_commit=1`、`sync_binlog=1`，Redis AOF `everysec`。详细负载参数同前一组。

```bash
cd ~/ModelGate
bash scripts/test.sh
ctest --test-dir build/local-main-release -R '^integration_tenant_platform$' -V
python3 -B scripts/bench_usage_mix.py --seed 411 --seconds 180
# 可选，另跑采样；用首行目录替换 RUN_DIR
python3 -B scripts/bench_usage_mix.py --profile --seconds 30 --direct-seconds 10
gprofng display text -functions RUN_DIR/gateway.er
```

首行是输出目录。检查 `summary.json` 的 `verdict`、成功数、完整流、`ledger.issues`，并核对 `final.check.json`。脚本成功门槛是两类各至少 99% 成功、首内容 P99 ≤ 100 ms 等，不等于全部成功；本表另核对逐请求结果。新脚本整理了实验驱动，补充完整流分位数和 `resources.csv` 输出，不是历史脚本的逐字副本。运行目录含私有配置、日志和临时数据库，不作为发布附件。

重建三种二进制只操作新临时目录，不切换当前分支。以下从仓库根目录执行，需本地有对应历史对象；每轮会保留独立的 MySQL 数据目录，先确认磁盘余量。

```bash
set -eu
work=$(mktemp -d)
for arm in A C S; do
  rev=50fefad
  if [ "$arm" = A ]; then rev=e6e1c74; fi
  mkdir "$work/$arm"
  git archive "$rev" | tar -x -C "$work/$arm"
  if [ "$arm" = S ]; then
    header="$work/S/include/ModelGate/Persistence.h"
    grep -q 'array<LedgerSlot, 4> ledger_slots_' "$header"
    sed -i 's/array<LedgerSlot, 4> ledger_slots_/array<LedgerSlot, 1> ledger_slots_/' "$header"
  fi
  cmake -S "$work/$arm" -B "$work/$arm/build" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$work/$arm/build" --target modelgate --parallel 3
done
for pair in A411 C411 S411 C412 S412 A412 S413 A413 C413; do
  python3 -B scripts/bench_usage_mix.py --seconds 30 --direct-seconds 10 \
    --binary "$work/${pair:0:1}/build/modelgate" --seed "${pair:1}"
done
```

## 故障行为

[租户集成测试](../../tests/integration_tenant_platform.py)在隔离 MySQL 上用触发器阻塞离线请求的 `usage_attempts` 插入，以 `processlist` 确认阻塞。单槽被占时，在线 SSE 在释放锁前完成，两次尝试最终均为 `confirmed`。四槽占满时保留在线工作和准入余量，验证下一请求 `503 USAGE_INTENT_UNAVAILABLE`、池超时计数 +1、无上游转发和尝试行。解除阻塞后四个原请求及一个新请求均确认。这不是整个 MySQL 不可用或掉电恢复测试。
