# 第二轮配置和API增量

第一轮Agent/管理路径、Bearer、If-Match、分页、错误结构保持。新增启动配置和模型策略实际进入调用链；监听/线程/连接池/WAL/同步轮询参数仍为启动配置，修改后重启。模型策略属于动态models快照，可热更新。

```json
{
  "listen": {
    "control_threads": 2,
    "control_queue": 32,
    "control_timeout_ms": 1000,
    "queue_timeout_ms": 2000
  },
  "redis": {
    "pool_size": 4,
    "pool_wait_ms": 100,
    "renew_batch": 32
  },
  "config_sync": {"poll_ms": 500, "stale_ms": 5000},
  "auth": {"failures_per_minute": 120, "source_capacity": 4096},
  "audit": {
    "wal": {
      "enabled": false,
      "directory": "data/audit-wal",
      "sync_ms": 50,
      "segment_bytes": 4194304,
      "max_bytes": 268435456
    }
  },
  "models": [{"name":"m","enabled":true,"max_completion_tokens":256,"context_tokens":4096}]
}
```

这是增量片段；完整可加载示例在config/modelgate.example.json，保留listen.host/port、upstreams等必需字段。WAL enabled要求mysql.enabled；每个网关使用独立directory，目录不能共享。

| 字段 | 范围/实际作用 |
|---|---|
| control_threads | 1..16，Server独立控制线程数 |
| control_queue | 1..4096，控制队列容量 |
| control_timeout_ms | 10..60000，控制请求在初次入队确定deadline |
| queue_timeout_ms | 普通/SSE等待期限，过期任务由reaper主动移除 |
| redis.pool_size | 1..32，每进程最多这么多个hiredis context |
| redis.pool_wait_ms | 1..2000，借槽超时503，不无限等 |
| redis.renew_batch | 1..128，一个借槽一次pipeline续租的最多租约数 |
| config_sync.poll_ms | 50..60000，独立配置轮询，不再复用health_interval_ms |
| config_sync.stale_ms | 不小于poll_ms、最多3600000，最近成功读取过旧则stale=true |
| auth.failures_per_minute | 1..100000，可信Socket来源的无效认证窗口阈值 |
| auth.source_capacity | 16..65536，最多保留来源桶；满时保守拒绝新的无效来源 |
| audit.wal.sync_ms | 0..1000，spooler名义组批等待；不是刷盘硬实时期限 |
| audit.wal.segment_bytes | 1KiB..64MiB，轮转目标，单帧最多1MiB |
| audit.wal.max_bytes | 不小于segment、最多1GiB，段帧总字节上限 |
| models[].max_completion_tokens | 1..1e9，超限请求400，缺输出上限则注入；仍以具体上游支持为准 |
| models[].context_tokens | 1..1e9，声明budget/输出策略上界，不是tokenizer计算的实际context |

新错误：

- 503 REDIS_POOL_EXHAUSTED：连接池获取超时；仍为deny。
- 503 WORK_QUEUE_FULL：初始普通/控制工作队列满；503 QUEUE_TIMEOUT：主动到期完成，不访问上游。
- 429 AUTH_SOURCE_LIMIT：该Socket来源无效认证达到阈值或来源表满；有效key仍可用，不消耗正常业务配额。
- 400 MODEL_OUTPUT_LIMIT / MODEL_CONTEXT_BUDGET_LIMIT：违反真实生效的模型输出/声明预算策略。

/admin/status增加 `config_sync`，示例：

```json
{
  "config_version":12,
  "config_authoritative_version":12,
  "config_sync_last_attempt_ms":1796911000000,
  "config_sync_last_success_ms":1796911000001,
  "config_sync_errors_total":0,
  "config_sync_stale":false,
  "config_versions_behind":0,
  "config_propagation_delay_ms":85,
  "config_propagation_p50_ms":79,
  "config_propagation_p95_ms":110,
  "config_propagation_p99_ms":110
}
```

上面是格式示例，实际测量见报告。MySQL失联时authoritative_version只是最后观察值，versions_behind=0配合stale=true表示**未知是否落后**，不能误报已同步。

/admin/status.traffic新增Redis池容量/使用数/超时、操作时间/等待时间/重连和续租错误；persistence新增wal_enabled、wal_faulted、bytes、pending_records、durable_sequence、checkpoint_sequence、appended/recovered/truncated/error/full/sync计数。/metrics使用modelgate_前缀输出数值和布尔0/1，来源均为实际事件/计时；request_id/Agent/IP不成为Prometheus label。

TPM `modelgate_token_budget`仍是非可信预留，不写入实际usage。输出最大值被模型策略校验，n个completion的声明输出总量也不能大于预算；没有tokenizer就不能保证真实输入长度或实际TPM。context_tokens不允许包装成“已验证完整上下文”。没有上游usage就NULL/unavailable，预留不退款；真实usage超过预算结算债务并限制后续请求。

迁移：已部署v1库只执行 `migrations/002_config_sync_precision.sql`，不会删除审计/配置。它把配置更新时间改为TIMESTAMP(3)便于传播测量，schema_migrations登记2。测试新库按文件序执行001/002。代码即使读到未升级v1表仍可工作，但传播延迟只有秒级时间精度。
