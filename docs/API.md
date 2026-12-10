# HTTP API

> 以下保留第一轮API记录。第二轮改变的并发、WAL、队列、配置同步和认证语义以 [第二轮文档](round2/README.md) 为准；第一轮原始验证输出继续保留。

所有接口在 ModelGate 同一服务端口，无 Web 管理后台。仅支持 HTTP/1.0、HTTP/1.1，每连接处理一个请求，响应 Connection: close；客户端每次新建或自动重连。请求支持 Content-Length，不接受 chunked 上传、重复 Host/Content-Length/Authorization 等关键头。头部上限 64 KiB；请求体默认最多 1 MiB，可调小。管理接口不接受普通 Agent key。

## 认证与 Key

Agent：`Authorization: Bearer <AGENT_API_KEY>`；仅 Agent 的 enabled key、未过期 key、已启用 Agent 有效。

管理：相同 Bearer 头，值必须等于 `MODELGATE_ADMIN_KEY`（或 auth.admin_key_env），与 Agent key 独立，至少 24 字符。推荐 `openssl rand -hex 32` 生成。API Key 的 SHA-256 摘要用于查找/比较，数据库及配置无明文 key。普通配置查询也隐藏摘要。Key 创建/轮换响应是获取明文的唯一机会；丢失后再次轮换。expires_at 使用 Unix **秒**，0 永不过期；审计时间与查询 from/to 使用 Unix **毫秒**。

## Agent API

| 方法 | 路径 | 行为 |
|---|---|---|
| GET | /healthz | 存活、健康上游数量、活跃请求、配置版本；公开，不表示所有依赖就绪 |
| GET | /v1/models | 当前 Agent 有权访问且有启用上游的启用模型 |
| POST | /v1/chat/completions | 完整 JSON 或 SSE 转发 |
| GET | /metrics | 管理 key 认证；Prometheus text |

```bash
curl -H "Authorization: Bearer $AGENT_KEY" http://127.0.0.1:8080/v1/models
curl -H "Authorization: Bearer $AGENT_KEY" -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","messages":[{"role":"user","content":"你好"}],"max_tokens":64}' \
  http://127.0.0.1:8080/v1/chat/completions
curl -N -H "Authorization: Bearer $AGENT_KEY" -H 'Content-Type: application/json' \
  -d '{"model":"local-model-a","messages":[{"role":"user","content":"你好"}],"stream":true,"max_tokens":64}' \
  http://127.0.0.1:8080/v1/chat/completions
```

响应为上游 OpenAI JSON，或 OpenAI SSE。附 `X-Request-Id`，成功转发附 `X-ModelGate-Upstream`。SSE 使用 chunked 编码，并强制向上游请求 stream_options.include_usage。上游不兼容 include_usage 时可能拒绝请求，应选择兼容后端。服务不伪造 usage/DONE。

有 TPM 限制时，额外传 `"modelgate_token_budget":256`。此字段是准入预留，不是可信的实际 Token 数，转发前删除。必须大于等于请求中的 max_tokens/max_completion_tokens；模型实际 usage 仍可能高于预算，形成后续限流债务。详见架构文档的 TPM 限制。没有上游 usage 的记录是 NULL/unavailable。

校验 messages 数组、role、content/tool_calls 基本形状、model/stream 类型、max_tokens/max_completion_tokens 正整数、temperature [0,2]、top_p [0,1]、n [1,16] 和 tools 数组；其余模型专属参数交给上游。模型权限在路由前检查。非法 JSON、未知模型和未授权请求均不扣业务额度。

错误统一示例：

```json
{"error":{"code":"MODEL_FORBIDDEN","message":"MODEL_FORBIDDEN","type":"modelgate_error"}}
```

| 状态 | 典型 code | 说明 |
|---|---|---|
| 400 | BAD_JSON / INVALID_MESSAGES / INVALID_STREAM / TOKEN_BUDGET_REQUIRED | 参数/预算错误 |
| 401 | INVALID_API_KEY / ADMIN_AUTH_REQUIRED | 认证失败/禁用/过期 |
| 403 | MODEL_FORBIDDEN | Agent 没有模型权限 |
| 404 | NOT_FOUND / MODEL_NOT_FOUND | 接口/启用模型不存在 |
| 405 | METHOD_NOT_ALLOWED | 方法错误 |
| 409 | CONFIG_VERSION_CONFLICT / ALREADY_EXISTS | 并发配置更新/标识冲突 |
| 413 | REQUEST_TOO_LARGE | 请求体超限 |
| 428 | CONFIG_VERSION_REQUIRED | 管理变更缺 If-Match |
| 429 | RPM_LIMIT / TPM_LIMIT / CONCURRENCY_LIMIT | 全部维度原子拒绝，不部分扣款 |
| 500 | INTERNAL_ERROR | 内部处理异常 |
| 502 | UPSTREAM_RESPONSE_TOO_LARGE / UPSTREAM_CONNECT_ERROR / UPSTREAM_PROTOCOL_ERROR | 上游传输或协议失败 |
| 503 | REDIS_UNAVAILABLE / NO_HEALTHY_UPSTREAM / STREAM_QUEUE_FULL / QUEUE_TIMEOUT / PERSISTENCE_UNAVAILABLE | 依赖/容量/管理持久化不可用 |
| 504 | UPSTREAM_TIMEOUT | 连接后的整体请求超时不透明重试 |

上游 >=400 状态保留，但错误 body 替换为 UPSTREAM_HTTP_xxx，避免反射上游凭证和内部诊断。数字 Retry-After 原样传递；网关自己的 RPM/TPM/并发 429 返回 Retry-After: 60（保守提示，不是精确并发租约释放时间）。客户端取消在审计中用 499/CANCELLED，通常无法向已经断开的客户端返回 HTTP 499。

SSE 已输出后发生错误，HTTP 状态已是 200：

```text
event: error
data: {"error":{"code":"STREAM_ABORTED_AFTER_BYTES"},"request_id":"..."}

```

随后终止 chunked 流，不拼接另一次生成，不添加假的 `[DONE]`。客户端 FIN/慢读超时会停止上游，默认取消检测约一秒，慢读等待受 slow_client_timeout_ms 约束。

## 管理 API

所有变更必须携带 `If-Match: <当前版本整数>`，不是带双引号的 ETag。先 GET /admin/config 或 /admin/status 获取版本，每次成功写操作返回新 version。MySQL 模式下多个网关通过乐观锁防止覆盖；其他进程按健康周期观察新版本。并发调用者遇到 409 应重新读取配置再决定变更，不能盲重试。

| 方法 | 路径 | 参数/结果 |
|---|---|---|
| GET | /admin/status | version、运行配额、审计队列、上游健康与断路状态 |
| GET | /admin/metrics | 指标文本 |
| GET | /admin/config | version 和脱敏动态配置 |
| PUT | /admin/config | 动态字段 patch：agents/models/upstreams/agent_defaults/rpm_limit/tpm_limit/max_concurrency；未知或启动字段拒绝 |
| POST | /admin/config/rollback | `{"version":N}`，保留 64 版本，产生新版本 |
| GET / POST | /admin/agents | 分页查询 / 创建 Agent |
| PUT / PATCH / DELETE | /admin/agents/{agent_id} | 修改 / 禁用（DELETE 不是物理删除） |
| POST | /admin/agents/{agent_id}/keys | 创建 key，body `{ "expires_at": 0 }` |
| POST | /admin/agents/{agent_id}/keys/{key_id}/rotate | 禁用旧 key，创建随机新 key；明文仅响应一次 |
| PUT / PATCH / DELETE | /admin/agents/{agent_id}/keys/{key_id} | 修改 enabled/expires_at / 禁用 |
| GET / POST | /admin/models | 分页查询 / 创建逻辑模型 |
| PUT / PATCH / DELETE | /admin/models/{name} | 修改 / 禁用 |
| GET / POST | /admin/upstreams | 分页查询 / 创建上游 |
| PUT / PATCH / DELETE | /admin/upstreams/{name} | 修改 / 禁用 |
| GET | /admin/upstreams/health | 健康、连续失败、断路状态、half_open_active |
| GET | /admin/audits | 最终请求审计，不含 Prompt/输出/完整 key |
| GET | /admin/usage | 实际 tokens 或 NULL，usage_source |

集合查询 `?limit=50&offset=0`，limit 1..200，offset 0..100000。审计/usage 还支持 from/to（毫秒），默认最近一小时，最大 7 天。查询未启用 MySQL 时返回 503。管理元数据即使关闭 MySQL 也可用，但重启丢失，返回 persistent=false。

模型/上游标识建议只使用字母、数字、点、横线和下划线，便于路径操作。配置也允许斜线/冒号（例如模型原始名称），全量管理时可通过 PUT /admin/config 处理，路径不做 percent 解码。

创建 Agent 与配额覆盖：

```json
{
  "agent_id":"planner",
  "name":"Planning Agent",
  "enabled":true,
  "models":["local-model-a"],
  "limits":{"rpm":60,"tpm":0,"concurrency":2},
  "model_limits":{"local-model-a":{"rpm":30,"tpm":0,"concurrency":1}}
}
```

缺省 Agent 配额来自 traffic.agent_defaults；limits 某字段覆盖默认值，0 表示关闭该维度。model_limits 不存在表示不额外限制。全局并发、Agent 并发、Agent+Model 并发同时申请，失败不消耗 RPM/TPM。

```bash
# 从响应读取 version，以下 1/2 仅展示顺序；实际使用查询结果。
curl -H "Authorization: Bearer $MODELGATE_ADMIN_KEY" http://127.0.0.1:8080/admin/config
curl -H "Authorization: Bearer $MODELGATE_ADMIN_KEY" -H 'If-Match: 1' \
  -H 'Content-Type: application/json' -d '{"agent_id":"planner","models":["local-model-a"]}' \
  http://127.0.0.1:8080/admin/agents
curl -H "Authorization: Bearer $MODELGATE_ADMIN_KEY" -H 'If-Match: 2' \
  -H 'Content-Type: application/json' -d '{"expires_at":0}' \
  http://127.0.0.1:8080/admin/agents/planner/keys
```

Key 创建响应：

```json
{"api_key":"<one-time random key>","key_id":"<random id>","display_once":true,"version":3,"persistent":true}
```

Key 不允许在 Agent 创建/修改 body 内设置，请用专用 key API；受信管理员可以通过整体配置载入离线生成的摘要。agents 查询的 keys 包含 key_id/enabled/expires_at，但 digest 显示 `[redacted]`。

新增上游示例（无需修改业务源码）：

```json
{"name":"gpu-b","model":"local-model-a","base_url":"http://10.0.0.8:8000/v1","api_key_env":"MODEL_PROVIDER_KEY","timeout_ms":60000,"enabled":true}
```

api_key_env 引用的环境变量需已经存在于**所有**网关进程。模型新增和上游新增可在一次 PUT /admin/config 同时发布；无效配置不会替换旧快照。启动参数和基础凭证连接变更需要按部署流程重启。
