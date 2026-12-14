# HTTP API

所有接口使用同一个服务端口，无 Web 管理后台。只支持 HTTP/1.0、HTTP/1.1，每连接处理一个请求，响应 `Connection: close`，请求体使用 `Content-Length`。不接受 chunked 上传、重复 Host/Content-Length/Authorization。

## 认证

- Agent：`Authorization: Bearer <AGENT_KEY>`，要求 Agent 和 key 都启用且未过期。
- 管理：同一个 Bearer 头，值必须等于 `MODELGATE_ADMIN_KEY`（或 `auth.admin_key_env`），与 Agent key 独立。

管理接口始终需要管理 key，不受 Agent 认证开关影响。

Key 只在创建/轮换响应中返回一次。数据库保存 SHA-256 摘要，不保存明文。`expires_at` 用 Unix 秒，审计查询的 `from/to` 用 Unix 毫秒。

## Agent API

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/healthz` | 存活摘要、健康上游数、活跃请求、配置版本；不是依赖就绪保证 |
| GET | `/v1/models` | 当前 Agent 可用且有启用上游的模型 |
| GET | `/metrics` | Prometheus 文本；auth.enabled=true 时需要管理 key |
| POST | `/v1/chat/completions` | JSON 或 SSE |

```bash
curl -H "Authorization: Bearer $AGENT_KEY" \
  http://127.0.0.1:8080/v1/models
```

非流式：

```bash
curl -H "Authorization: Bearer $AGENT_KEY" \
  -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","messages":[{"role":"user","content":"你好"}],"max_tokens":64}' \
  http://127.0.0.1:8080/v1/chat/completions
```

SSE：

```bash
curl -N -H "Authorization: Bearer $AGENT_KEY" \
  -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","messages":[{"role":"user","content":"你好"}],"stream":true,"max_tokens":64}' \
  http://127.0.0.1:8080/v1/chat/completions
```

成功响应带 `X-Request-Id`，转发成功时带 `X-ModelGate-Upstream`。SSE 使用 chunked，转发前会要求上游返回 usage；不伪造 usage 或 `[DONE]`。

有 TPM 限制时传 `modelgate_token_budget`。它是准入预留，不是实际 Token 数；网关会在转发前删除该字段，最终按上游 usage 结算。

## 管理 API

所有写操作必须带：

```text
If-Match: <当前配置版本整数>
```

先读取 `/admin/config` 或 `/admin/status` 获取版本，每次成功写入返回新版本。并发冲突返回 409，重新读取后再操作。

| 方法 | 路径 | 作用 |
|---|---|---|
| GET | `/admin/status` | 运行状态、配额、审计队列、上游健康 |
| GET | `/admin/metrics` | 指标文本 |
| GET | `/admin/config` | 当前配置版本和脱敏配置 |
| PUT | `/admin/config` | 更新动态配置字段 |
| POST | `/admin/config/rollback` | 回滚到指定版本 |
| GET/POST | `/admin/agents` | 查询 / 创建 Agent |
| PUT/PATCH/DELETE | `/admin/agents/{id}` | 修改 / 禁用 Agent |
| POST | `/admin/agents/{id}/keys` | 创建 key |
| POST | `/admin/agents/{id}/keys/{key_id}/rotate` | 轮换 key |
| PUT/PATCH/DELETE | `/admin/agents/{id}/keys/{key_id}` | 修改 / 禁用 key |
| GET/POST | `/admin/models` | 查询 / 创建模型 |
| PUT/PATCH/DELETE | `/admin/models/{name}` | 修改 / 禁用模型 |
| GET/POST | `/admin/upstreams` | 查询 / 创建上游 |
| PUT/PATCH/DELETE | `/admin/upstreams/{name}` | 修改 / 禁用上游 |
| GET | `/admin/upstreams/health` | 上游健康与断路状态 |
| GET | `/admin/audits` | 请求审计（不含 Prompt/输出/完整 key） |
| GET | `/admin/usage` | 上游返回的真实 usage，缺失时为 NULL |

同一逻辑模型的健康可用上游独立轮询，不受其他模型的请求顺序影响。禁用上游后，采用新配置快照的请求不会选它；已使用旧快照的请求不被强制中断。回滚配置会发布一个新版本，不会回滚推理服务进程或权重。多副本传播不是瞬时生效。

创建 Agent 示例：

```json
{
  "agent_id": "planner",
  "name": "Planning Agent",
  "enabled": true,
  "models": ["local-model-a"],
  "limits": {"rpm": 60, "tpm": 0, "concurrency": 2}
}
```

配额字段中 `0` 表示关闭该维度，缺省值来自 `traffic.agent_defaults`。Agent、模型、上游变更也可以在一次 `PUT /admin/config` 中提交。

## 错误

统一结构：

```json
{"error":{"code":"MODEL_FORBIDDEN","message":"MODEL_FORBIDDEN","type":"modelgate_error"}}
```

常见状态：

| 状态 | code |
|---|---|
| 400 | `BAD_JSON`、`INVALID_MESSAGES`、`INVALID_STREAM`、`TOKEN_BUDGET_REQUIRED` |
| 401 | `INVALID_API_KEY`、`ADMIN_AUTH_REQUIRED` |
| 403 | `MODEL_FORBIDDEN` |
| 404 | `NOT_FOUND`、`MODEL_NOT_FOUND` |
| 409 | `CONFIG_VERSION_CONFLICT`、`ALREADY_EXISTS` |
| 413 | `REQUEST_TOO_LARGE` |
| 428 | `CONFIG_VERSION_REQUIRED` |
| 429 | `RPM_LIMIT`、`TPM_LIMIT`、`CONCURRENCY_LIMIT` |
| 502 | `UPSTREAM_CONNECT_ERROR`、`UPSTREAM_PROTOCOL_ERROR` |
| 503 | `REDIS_UNAVAILABLE`、`NO_HEALTHY_UPSTREAM`、`QUEUE_TIMEOUT`、`PERSISTENCE_UNAVAILABLE` |
| 504 | `UPSTREAM_TIMEOUT` |

上游 >=400 的 body 不会原样反射，错误码替换为 `UPSTREAM_HTTP_xxx`。网关自己产生的 429 返回保守的 `Retry-After: 60`，不是精确的桶可用时间。上游合法数字或 HTTP-date Retry-After 原值透传且只有一个头，并阻止透明 HTTP 错误重试。

## SSE 失败

SSE 已经输出 header 后，HTTP 状态已经是 200。此时上游中断会发送：

```text
event: error
data: {"error":{"code":"STREAM_ABORTED_AFTER_BYTES"},"request_id":"..."}
```

然后终止 chunked 流，不追加另一次生成，不伪造 `[DONE]`。

## 限制

- 每连接一个请求，客户端需要重连。
- 上传只支持 `Content-Length`。
- 不内置 TLS，由外层反向代理终止。
- TPM 是声明预算，不是 tokenizer 计算值。
- 未启用 MySQL 时，管理元数据重启丢失；审计/usage 查询返回 503。

## 额度、截止与一致性

RPM 速率=rpm/60秒，容量=min(rpm,traffic.rpm_burst)，默认 burst=1；TPM 速率=tpm/60秒、容量=tpm。三个 scope 同时检查；拒绝不扣业务额度。不是整分钟重置，也不是严格滑动窗口。RPM 成功准入不退款；TPM 按实际 usage 调整，缺失/失租/未知结果保留预留，超额形成欠账。显式提高 burst 接受更大突发。

接收总时限默认 10s，执行从首字节起计算；超时任务不再调用上游。网络层会关闭超时连接，整个响应发送截止为执行截止加固定 100ms 收尾宽限；已提交 SSE 不保证还能发送错误事件。客户端 FIN 按取消处理，不支持通用半关闭等待响应。

管理写成功表示配置事务完成并发布本实例快照；其他实例 Poll 最终一致。轮换/禁用只影响新请求，旧 SSE 保留快照；DB 失联节点可能继续接受旧 key，以 stale 指标显示。若客户端在写事务中超时，应重新查询版本，不能假定写入没有发生。配置总量 2MiB，超限 400。

所有聊天终态尝试记录 request_id 日志/审计；HTTP 成功不等于审计已 fsync/COMMIT。异步队列/WAL 满可能丢弃并通过指标报告。

### 上游权重与模型名映射

`/admin/upstreams` 中的 `model` 是公开模型别名，应用到权限和配额；`served_model` 是该实例收到的请求模型名，缺省不改写请求。`weight` 为 1–100 的整数，默认 1。同一别名下先筛掉禁用、不健康、熔断和本请求已尝试的端点，再对首尝试做加权轮询。版本更新通过已有的 `If-Match` 接口提交。权重不是稳定用户分桶，重试和动态健康变化也会改变结果，响应体内的模型标识仍以上游为准。
