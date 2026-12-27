# 可选的单实例调度、发送预算与任务尝试关联

2026-12-26 增量：单实例调度、发送预算与任务尝试关联。既有 ModelGate 与 EchoNet 的来源、许可和贡献归属见[架构说明](ARCHITECTURE.md#来源与贡献)。历史测试附件和 README 中的数字不代表此增量的结果。

## 增量配置

以下为片段，合并到现有配置对应节（不包含凭据、地址或模型），启动时加载。默认仍为平滑加权轮询、无额外调度队列、仅连接发送水位、原有配额与审计选项。不同选项可分开验证；任务关联另需鉴权、MySQL 和 `audit.usage_ledger=true`。

```json
{
  "routing": {"policy":"llama_pressure", "sample_interval_ms":500, "sample_stale_ms":1500,
              "queue_weight":1, "running_weight":1, "pressure_weight":1, "require_kv":false},
  "traffic": {"dispatch_slots":2, "dispatch_queue":10, "service_ms":130,
              "token_fair":true, "aging_ms":500,
              "send_high_bytes":32768, "send_tenant_bytes":65536, "send_global_bytes":98304}
}
```

- `llama_least_load` 保留旧评分；`llama_pressure` 在相同采样、健康检查、半开探针和故障回退路径计入可回收的选中预留。设排队 `D=llamacpp:requests_deferred`，运行 `P=llamacpp:requests_processing`，槽数 `S=/slots` 数组长度。按采样开始时刻划分本节点尚未归还的选中：之前 O、之后 N。评分为 `(queue_weight*D + running_weight*(max(P,O-D)+N))/S + pressure_weight*压力`，取最小值，平分按原有权重。权重为 1–1000。这是保守估计，并非原子快照或延迟预测。旧代次的报告不能释放新代次，终态/中立报告归还，健康代次变化清旧样本和压力预留。计量单位是配置上游，不跨别名合并预留。候选有缺样或过期则全组回退；采样失败不会立刻抹掉尚未过期的样本。
- 显式比例接口为 `llamacpp:kv_cache_usage_ratio`（0–1，可选，只有上游确实输出该语义时才使用）。本机实测版本未输出此量。`llamacpp:n_tokens_max` 是观测过的最大序列长度，不是实时占用。比例缺失时默认用活动槽 `n_prompt_tokens` 之和除以全部 `n_ctx` 之和作为**上下文代理**；不含空闲可驱逐前缀，不能表征实际 KV 内存。`require_kv=true` 则缺比例回退。仍要求有效 `/slots`、排队与运行样本。查看 `modelgate_routing_{kv_picks_total,proxy_picks_total,weighted_fallback_picks_total,live_reservations}`。抓取只接受根路径或 `/v1` 上游；注意 `/slots` 只应在可信网络内开放。
- `dispatch_slots=0` 禁用；开启后 1–64 个实例内执行槽，另加 0–4096 个待调度名额。HTTP 连接首字节起算总时间，收包另有限时；普通池/控制池仍有自身上限。业务校验后、申请原有 permit/配额前，若待处理数已达 `slots + queue`，返回 503 `DISPATCH_FULL`。以 `floor((运行+排队)/slots)*service_ms` 粗估等待，预计超过排队截止或加一轮服务后超过总截止则 503 `SLO_OVERLOAD`。`service_ms=0` 不估服务时长。排队截止为接收时刻加 `listen.queue_timeout_ms` 与总截止的较早者；队列超时 503 `QUEUE_TIMEOUT`、总超时 504；已发 SSE 头不能改状态。网关队列拒绝不代表已申请共享额度；原配额 429、依赖错误 503 和重试策略仍独立。已进入阻塞 SQL 的调用不保证能被截止强制打断，但返回时复核，不晚派发。发送预留最多另留 100 ms 给错误响应；客户端必须独立执行截止，可能只看到断连。
- `token_fair` 要求鉴权和非零队列。每租户 `agents[].token_weight` 为 1–100。选最小的（累计已结算服务 + 在途预扣 + 本次估计）按权重折算的虚拟完成值；同值先进先出，最老等待达到 `aging_ms` 后优先释放最老请求。新租户从活动租户最小已结算值起步；空闲不积信用。估计优先使用总预留，缺失用输出上限（默认 128）乘 n 加请求字节数/4，不是 tokenizer。未派发归零；有确认用量按实际修正；缺可信用量保留估计。完整尝试级核算使用 ledger 模式。请求占槽到结算，即使异步 SSE 已交给 curl；队列取消不持有租约。`modelgate_dispatch_*` 与 `request_audits.record.dispatch`（顺序、权重、估计、实际；-1 未知）可核对。调度按活跃工作集，既不保证抢占、跨实例公平，也不保证在截止前必能轮到。避免过大队列与请求体上限相乘。
- `send_tenant_bytes` 与 `send_global_bytes` 必须一起开启，`32768 <= tenant <= global`，均为 0 时关闭。每连接绑定鉴权所得租户；未鉴权、控制及解析错误共享空租户。一个互斥量下同时检查连接、租户和实例三层，整块可容纳才预留；遇满等回到不高于半水位且整块可容纳。入队前至 `send(2)` 成功按实际字节释放，拒绝、关停和关闭归还；锁内不投递 I/O、不取任务或发送队列锁。异步 curl 正文在压力下暂停并重放；首部未能入队时与首块一起重试。`modelgate_send_global_bytes`、`send_active_tenants`、`send_{global,tenant,pending}_peak_bytes` 是应用发送预留，不包含内核、curl、响应生成、关闭后待销毁回调和容器容量；不是 RSS 上限。持续慢读到超时会显式取消连接，不能将其计作完整成功。异步安全重试的意图提交已从唯一完成线程转入有界 Stream pool；满时 503 `STREAM_QUEUE_FULL`，不保证 Redis 结算或末块写永不阻塞。

## 本机任务契约 v1

应用 `migrations/001…004`，不要只升级程序。原请求省略以下全部头可继续使用。普通 `Authorization: Bearer …` 必须有效，不能用任务键替代。POST `/v1/chat/completions` 同时提供以下单值头（HTTP 字段名不区分大小写）：

| 字段 | 约束 |
|---|---|
| `X-ModelGate-Version` | `1` |
| `X-ModelGate-Task-Id`, `X-ModelGate-Attempt-Id` | 各 1–96 个 ASCII 字母、数字、`_.:-`，值区分大小写，不传用户内容或秘密 |
| `X-ModelGate-Deadline-Ms` | 正十进制 Unix 毫秒，最多 13 位、无前导零，与本地总截止取早 |
| `X-ModelGate-Retries` | 0–8 次**额外**网关重试，只允许可安全判定的连接前失败，受 `traffic.retry_attempts` 总次数和剩余节点限制；外层持有重试预算时建议 0 |

正文 `modelgate_token_budget` 必填，1–10⁹，代表含输入估计的总预留，不能小于输出上限；`max_tokens` 和 `max_completion_tokens` 恰有一个，`n` 缺省或 1。不是实际总用量硬截断。非法组合 400，未开启鉴权或 ledger 时 v1 失败关闭。任务键只在鉴权租户下解释。首次 `task_claims` 与 `usage_attempts` 同事务提交后才允许发出；重复 `(agent_id,task_id,client_attempt_id)` 返回 409 `ATTEMPT_CONFLICT`，不回放输出。预派发失败可无声明，冲突仍可能先经过准入；`task_claims` 不自动过期。重启须复用同一数据库。

响应 `X-Request-Id` 是网关生成的 48 位十六进制 ID；早期失败或断连可能没有。只把 `X-ModelGate-Request-Id` 和从 1 开始的 `X-ModelGate-Attempt-No` 发给模型端做本机实际接收见证。按请求 ID 联结声明、用量尝试及审计；SQL 意图不是上游收据。`pending` 未完成账务、`not_sent` 确定未发、`confirmed` 确认用量、`unknown` 不可判定；后两类未知状态（pending/unknown）均不得擅自按零、成功或安全重发处理。外层跨尝试累计 Token、重试与任务生命周期仍由调用方负责。没有 exactly-once 推理承诺。

## 复验

在仓库根，依赖见 [STAGE_VALIDATION](STAGE_VALIDATION.md)。仅本机隔离依赖，使用空构建目录；不设置真模型变量时省略 `--real`。构建和运行时将重负载串行。

```bash
export PYTHONDONTWRITEBYTECODE=1 GIT_OPTIONAL_LOCKS=0
B=$(mktemp -d); L=/tmp/modelgate-verify-heavy.lock
cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$B/installed"
flock "$L" cmake --build "$B" -j2
cmake --install "$B"
flock "$L" ctest --test-dir "$B" -V --output-on-failure
export MODELGATE_BIN="$B/installed/bin/modelgate"
flock "$L" python3 tests/bench_five.py >"$B/synthetic.jsonl"
# 预先指定已获许可的 MODELGATE_LLAMA_SERVER、MODELGATE_GGUF
flock "$L" python3 tests/bench_five.py --real >"$B/real.jsonl"
```

`tests/bench_five.py` 从计划发送到首个非空 `delta.content` 计首内容；TPOT 代理为最后与首个非空内容事件之差除以事件数减一，少于两次为 null，不假定一事件等于一 Token。完整成功要求 HTTP 正常读尽、非空内容、usage、DONE、无错误，合成夹具另核长度。延迟条件缺值不达标。合成阈值为 180/30/380 ms（首内容/间隔/总耗时），真模型 1500/300/5000 ms。Goodput 是满足全部条件的完整成功数除以包含排空在内的窗口（不短于计划窗口）。逐租户同时报告全部计划与有响应头到达见证的分母；无响应头不能排除服务端已收到，另看 `modelgate_requests_total`。拒绝、错误、超时不从计划分母剔除。
