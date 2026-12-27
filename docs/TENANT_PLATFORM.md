# 在线助手与离线评测共用模型上游

> 原始运行附件仅保留在[本机归档](validation/README.md#本机历史附件)，不随源码发布。

ModelGate 不做推理。它解决接入层的两个实际问题：离线评测长请求占满上游并发，导致实时助手拿不到槽位；模型已收到请求但网关没拿到最终用量时，不能当作 0 扣费或盲目重放。

## 1. 并发隔离

`ModelGateService::Process` 从已认证的租户配置读取 `traffic_class`。请求头不能升级为在线，没配置的租户仍为 `online`。离线 JSON 进入独立 `batch` 工作池；离线 SSE 复用 libcurl multi，但同时受离线与总 SSE 的实例内许可约束。拿到实例许可后，`TrafficController::Acquire` 再原子检查 Redis 的共享总并发、租户、租户模型和离线并发；所有四个范围使用同一生命周期续租和释放。Redis 连接/结果异常不降级到实例内配额。单机不启用 Redis 时，仍执行实例内版本，不提供共享承诺。

示例为现有配置的**增量**，不是完整配置。所有使用同一 Redis 配额前缀的副本必须使用一致的 `traffic.batch_concurrency`，并共享一致的 `traffic.batch_tpm_limit` 和全局上限。先更新所有副本再启用离线租户；不支持混跑旧版本时保证隔离。

```json
{
  "listen": {
    "max_concurrency": 4,
    "tpm_limit": 60000,
    "stream_async": true,
    "stream_admission_limit": 3,
    "batch_admission_limit": 2,
    "batch_threads": 1
  },
  "traffic": {"batch_concurrency": 2, "batch_tpm_limit": 30000},
  "audit": {"usage_ledger": true}
}
```

在对应 `agents[]` 项设置 `"traffic_class": "batch"`。启用共享限制时，离线共享上限必须小于总共享并发，实例离线上限也必须小于实例 SSE 准入上限。运营含义：最多允许离线占 2/4 个共享槽位；在线可使用剩余槽位，离线不借用在线预留，不抢占，不排队等待 Redis 槽位。达到实例离线上限返回 `503 BATCH_ADMISSION_LIMIT`；达到 Redis 离线共享上限返回 `429 BATCH_SHARED_LIMIT`（若总并发先耗尽，仍返回 `CONCURRENCY_LIMIT`）。

这不是端到端优先调度：认证前的请求队列、Redis、MySQL 和上游本身仍是共享资源；全局 RPM 仍共享。离线 TPM 默认也仅共享；设置 `traffic.batch_tpm_limit` 才会启用额外上限（启动配置，须大于 0 且小于 `listen.tpm_limit`）。实际存在多个独立上游池时，不应把这个网关全局并发当作每个供应商的精细容量。也不保证不同离线租户之间的公平性。

### 离线 TPM

离线请求的同一预留值在全局、租户、租户模型、离线 scope 中一起检查，再原子扣减。
离线桶先不足且其他前序检查通过时返回 HTTP 429 `BATCH_TPM_LIMIT`；全局先不足仍返回 `TPM_LIMIT`。
有确认用量时，各 scope 用同一个差值退还或扣成债务；未知用量保留预留，不退。离线配置必须在同 Redis 前缀实例间一致，切换配置应停止/排空旧副本后统一生效。

这里保护的是**离线独占消耗有上限**，不是为在线请求承诺固定 TPM。已有在线负载、超预估实际用量形成的全局债务、租户级限制或 Redis 故障仍能拒绝在线请求。单机模式仅提供本地语义。双进程复现见 `tests/integration_batch_tpm.py`，本地及 Redis 桶回归见 CTest `traffic` / `integration_final`。

## 2. Token 预留和上游尝试账本

先在专用数据库应用 [迁移 003](../migrations/003_usage_attempts.sql)，再启用 `audit.usage_ledger`。跨层[任务关联 v1](FIVE.md) 另需 [迁移 004](../migrations/004_task_claims.sql)，已有数据卷不会自动升级。该模式依赖 MySQL，不能和 `retry_http_errors` 同开。启用 WAL 可让终态写入在 WAL 已同步之后支持掉电/进程重启回放；排队但尚未同步的终态仍可能丢失。账本保留以下区别：

| 状态 | 含义 | Token 填法 |
| --- | --- | --- |
| `pending` | 派发前已写意图，未持久化终态；包括进程崩溃窗口或意图回执不明 | NULL |
| `not_sent` | 网关确认未派发，或传输只发生 DNS/连接前失败 | NULL，不计入已用量 |
| `confirmed` | 完整上游响应含通过校验的用量；SSE 要有 `[DONE]` 并正常结束 | 响应中报告的 Token，可为 0 |
| `unknown` | 未拿到可确认的最终用量，例如无 `usage`、SSE 截断、或只有 429 错误响应 | NULL |

- `ModelGateService::StartAttempt` 在真正调用上游前写 MySQL；意图写入失败或不明，就不派发。不等待无限长的本地锁，但已开始的 MySQL 网络操作仍受客户端超时制约。
- `CommitStream` / `RetryAttempt` 是同步和异步路径共同的提交与重试边界。尝试写 SSE 响应头后禁止切上游；开启账本时，仅允许明确发生在发送请求之前的失败进行故障切换。
- `Persistence::WriteBatch` 在一个事务里写已有审计/请求用量和尝试终态。`(request_id, attempt_no)` 是唯一键，终态只允许从 `pending` 更新；SQL 已提交而 WAL 检查点未落盘时，回放不会重复结算。进程崩溃后网关**不会重新派发**待确认的尝试。
- Redis 处理实时令牌预留与补差，MySQL 保留观测记录；两者不是一个分布式事务。请求提供的 `modelgate_token_budget` 是申报预算，不是推理侧硬限额或 tokenizer 的输出。没有 TPM 的请求可不传，此时账本预留为 0。未确定用量时不凭空退回预留；Redis 没确认释放时不把它当确认结算。账本中的预留量按尝试展示，跨重试累加不是客户重复扣款。

观测：`modelgate_batch_admission_inflight`、两种离线拒绝计数、`modelgate_stream_async_completion_queue`、`modelgate_quota_release_seconds` 和 `modelgate_usage_intent_seconds`。观察到队列堆积时，再区分 Redis 释放时延、终态输出与 MySQL；目前没有证据表明单收尾线程在生产负载下足够。

### 汇总对账

管理员读取 `GET /admin/usage/reconciliation?upstream=up-a&from=<UTC毫秒>&to=<UTC毫秒>`，窗口为按尝试开始时间的 `[from,to)`，最长七天。把返回 JSON 保存为 `summary.json`，并独立取得同一上游账户、窗口和口径的供应商总 Token。以毫秒窗口及供应商导出值运行：

```bash
python3 scripts/reconcile_usage.py summary.json --upstream up-a \
  --from-ms "$FROM_MS" --to-ms "$TO_MS" --provider-tokens "$PROVIDER_TOKENS"
```

`0` 为汇总相符，`1` 为汇总不符，`2` 表示未决、无观测或无效输入。即使差额为 0，只要有待确认或未知尝试，也不报匹配。只有在独占上游账户、时间归属一致、没有跨窗口延迟结算等条件下，汇总差额才有诊断意义；它不是账单、逐笔财务对账或正好一次的上游执行保证。

意图写入使用每个网关进程内最多 4 条按需建立的 MySQL 连接。连接池锁只保护连接借还，不跨 SQL 执行；必须等意图写入确认后才派发上游，写入结果不明时不自动重试。独立连接减少单条慢写入对其他请求的阻塞，但不隔离整个数据库或存储层故障；连接耗尽仍按现有排队超时拒绝。

排查写入延迟时，可分别看 `modelgate_usage_intent_pool_wait_seconds`（借连接等待）、`modelgate_usage_intent_db_seconds`（客户端连接及执行路径，不能当作刷盘时间）、`modelgate_usage_intent_pool_in_use` 和 `modelgate_usage_intent_pool_timeouts_total`。WAL 写入与数据库回放分别唤醒；正常关停时，回放线程在写入线程结束后再次读空 WAL 才退出；关停预算在批次之间检查，未回放的持久记录由重启继续处理。

## 3. 复现

```bash
cmake -S . -B build/tenant-platform -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build/tenant-platform -j 4
ctest --test-dir build/tenant-platform -V -R '^integration_tenant_platform$' --repeat until-fail:3
MODELGATE_LLAMA_SERVER=/path/to/llama-server MODELGATE_GGUF=/path/to/local-model.gguf \
  ctest --test-dir build/tenant-platform -V -R '^real_model_tenant$'
```

测试只用临时 Redis/MySQL 数据目录和本机回环地址。双副本测试用同一二进制关闭-开启隔离；模拟上游让离线 SSE 已收到了响应头却不返回流内容。在线探测是顺序的小样本，截断判定要求完整 SSE 字节，不只检查 HTTP 200。真实模式运行本地 llama.cpp，分别检查在线/离线的 JSON 与 SSE 使用量和 MySQL 逐次记录，不依赖外部供应商或真实业务流量。

## 4. 证据与适用边界

三轮 A/B 原始样本、真模型样本 和源码/二进制/结果 SHA-256 记录的是验收当时的源码快照，与后续清理版及旧同步/异步传输实验分开。

| 受控对照，三轮合计 | 无隔离 | 开启隔离 |
| --- | ---: | ---: |
| 在线 JSON 完整成功 | 0/60 | 60/60 |
| 在线 SSE 完整成功 | 0/60 | 60/60 |
| 每轮已持有离线槽 | 4 | 2 |
| 每轮四次初始尝试中因离线上限被拒 | 0 | 2 |

另外验证了唯一在线工作线程不被慢离线 JSON 占用。两份本地 GGUF 分别完成 4/4 次在线/离线 JSON 和 SSE 验收，账本汇总分别为 160、108 Token；这些是输出用量核对，不是模型性能对比。最终 Release 29/29；定向 ASan/UBSan 复测 5/5。首次 ASan/UBSan 中旧暂停用例未在 750 ms 内观察到暂停，未报告 ASan/UBSan 错误；未据此宣称时序已稳定。没有运行 TSan。

验收覆盖共享槽位耗尽、续租、回收、上游 429 与 `Retry-After`、不完整 SSE、网关被 SIGKILL、账本写入失败不派发，以及数据库 COMMIT 后、WAL 检查点前的进程退出和回放。

- **已证实：** 受控共享并发下的隔离行为；真实 Redis 预留和补差；真实 MySQL 的待确认、终态防重和本地模型用量落库。
- **部分证实：** 本机 Mock 上游和本地真模型均验证过请求链，未验证跨主机网络、第三方 SDK/供应商的全部兼容行为、实际吞吐或尾延迟目标。
- **未证实：** 外部供应商账单核对、生产流量和 SLO、长时间高压下的收尾队列容量、数据库高可用和跨区域故障。不要用本地 A/B 推断这些结果。
