# 2026-12-14 升级复验

基线：WSL `/home/whn/ModelGate`，`72def1f`，叠加开始前已有的 5 个文件的本地 SSE 故障与容量验收改动。旧实验证据未替换。本轮记录是本机实验，不是生产上线和容量承诺。

| 项目 | 结果与边界 |
| --- | --- |
| 离线 TPM 双网关 | 全局 TPM=60、共享并发=8；同一条预留 60 的离线流在关闭额外上限时拿到一个槽位，另一副本的在线预留 12 得到 `429 TPM_LIMIT`。打开离线 TPM=30 后，该离线流得到 `429 BATCH_TPM_LIMIT`，没有扣总桶或占槽位，在线请求返回 200。Redis 单测还覆盖跨租户共享、已知退款和未知用量。 |
| Release | TPM 版本 30/30；加入路由及控制台后第一轮 30/31，`integration_governance.py` 热更新时一条在途 SSE 不完整，保留 `IncompleteRead`。同二进制隔离复跑 2/2，原完整套件复跑 31/31。双网关 TPM 用例单独验证后补入 CTest；通过不抹去首轮失败。配置写入冲突、流式故障混合、WAL 审计压力、本机 llama.cpp 两项各自通过。 |
| Sanitizer | 非 PIE 构建 ASan/UBSan 定向 9/9，另单跑双网关 TPM 通过。默认 TSan 的 `router` 因地址映射失败，`traffic` 通过；`setarch x86_64 -R` 同两项 2/2。不是全量验证或无数据竞争证明。 |
| 控制台与容器 | Edge 实测登录、采样、版本化修改和回读。测试 Docker 镜像成功构建，两只独立网关容器连接临时 Redis 与本机 llama.cpp/Qwen2.5-0.5B，各验证 JSON 和 SSE，SSE 有 `[DONE]`。容器测试未启用 MySQL；MySQL/WAL 走独立进程的原有 CTest。此主机无 `docker compose` 插件，未验完整 Compose 或跨机集群。 |

## 复现

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build/release -j4
export MODELGATE_LLAMA_SERVER=/path/to/llama-server MODELGATE_GGUF=/path/to/model.gguf
ctest --test-dir build/release --output-on-failure
ctest --test-dir build/release -R "^integration_batch_tpm$" --output-on-failure
python3 -B tests/gateway_capacity.py --binary build/release/modelgate \
  --output build/release-capacity.jsonl --work-threads 2 --rounds 3 --case mixed-75 --case mixed-100
```

## 容量对照

基线二进制 SHA-256 `7c74a918abb8b08efd799e4109479e2756994e7c4c12927810d4c29b2e945d73`；当前 `d2fc12a752d91a8643c1ccd9cb9675f497c917f3b8cf7692528a892c4cd6c4e5`。两 WSL 网关、每实例两个普通 worker、临时 Redis、8 个共享槽；每档 2.5 秒，固定样本/种子 411–413，离线长流与慢读同时存在，模型响应为测试替身，未启 MySQL。每档速率按 JSON 和 SSE **各自**的计划发送率计算。全部六对运行均满足压测端与背景负载有效性检查。

| 负载 | 基线 JSON / SSE | 本轮 JSON / SSE | 验收 |
| --- | --- | --- | --- |
| 每类 75/s | 564/564 · 564/564 | 564/564 · 564/564 | 两版本 3/3 |
| 每类 100/s | 732/750 · 730/750 | 723/750 · 728/750 | 两版本 0/3；不宣称性能提升 |

100/s 未完成均为 `CONCURRENCY_LIMIT`；各轮已收到首内容的 SSE P99 最大值为基线 12.871 ms / 当前 14.739 ms。该延迟不包含被拒的请求，不能替代完整率。此比较不包含实际模型推理与本轮新增离线 TPM 启用后的容量成本。原始样本见本机 `build/local-evidence/dual-20261214/`，历史容量与失败轮次仍见 [此前实验](GATEWAY_VALIDATION.md)。

## 未关闭的风险

- Redis 过期按服务端墙钟，网关的本地有效期按单调钟。一次历史 1200 ms 失败观测到 Redis 三 scope 提前消失；对专用 Redis 进程调整墙钟也复现该机制。**未证明本轮 SSE 截断由时钟引起，也未确认全部历史失败的根因。** 未延长 TTL、未在续租失败后重建租约。现有检查只能在发现失效后取消；发现前不提供跨主机任意时钟跳变下的强互斥。要做更强保证，需限制 Redis 时钟严重跳变并另行设计上游可验证的 fencing/协调协议，不能只改本地时钟。
- 未测跨机动态健康、GPU 容量、稳定分群、集群级 tracing 或生产 SLO；没有供应商成本配置，不输出成本。运行时现有租约数不是所有网关的聚合。
- HTTP 成功不等待 WAL 刷盘；内存队列满、停机超过预算和未刷盘记录都有丢失窗口。本地幂等不是供应商调用 Exactly Once。没有观察到需要并行 Finisher 的证据，本轮未改。
