# 部署

## 依赖

Linux、C++17、CMake >= 3.18、pthread、libcurl >= 7.85、nlohmann/json、OpenSSL、hiredis、MySQL 8 客户端库。完整集成测试还需要 Python 3、redis-server 和 mysqld。

Ubuntu 24.04：

```bash
sudo apt-get install -y build-essential cmake libcurl4-openssl-dev \
  nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev \
  redis-server mysql-server
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

## 启动

默认配置启用 Agent 认证，`agents` 为空，必须先创建 Agent 和 key：

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
./build/modelgate --config=config/modelgate.example.json
```

Redis 和 MySQL 默认关闭，适合先验证单进程路径；这不代表分布式部署。

本地匿名 Mock 演示：

```bash
python3 -B scripts/demo_modelgate.py --smoke
```

不要把 `config/modelgate.demo.json` 暴露到公网。

## Redis

启用 `redis.enabled`，多实例使用相同 host/port/db/prefix。Redis 建议只监听内网并启用 ACL/认证。

客户端目前是明文 TCP，不内置 TLS。Redis hostname 在构造时解析一次，运行中重连复用数字地址，DNS 改变需重启。Redis 不可用时请求默认失败，不自动退化为无限制本地配额。

Lua 脚本在 `TrafficController.cpp` 内嵌，不需要手工加载；ACL 需要 AUTH、SELECT、EVAL、TIME、GET/SET/DEL、EXISTS、PEXPIRE、HMGET/HSET、ZADD/ZREM/ZSCORE/ZREMRANGEBYSCORE/ZCOUNT、TYPE、PERSIST；准确 ACL 见 `deploy/redis-acl.example`。

ACL 示例只包含 Redis 可解析的规则行；Redis 7 的 ACL 文件不接受 `#` 注释。部署前离线替换占位密码和 key prefix、设为 `chmod 600`，在独立 Redis 的 `aclfile` 配置中加载，并用 `redis.password_env` 引用同一密码。当前客户端发送 `AUTH password`，因此示例使用 default 用户；不应覆盖已有共享 Redis 的 ACL。

## MySQL

创建数据库和应用用户后，设置 `MIGRATION_USER` 为有迁移权限的用户。新库按序执行，旧卷同时核对 `schema_migrations` 和实际表结构、索引后只补缺失版本；不要把健康检查成功当作已应用 004/005/006 的证明：

```bash
mysql -u "$MIGRATION_USER" -p modelgate < migrations/001_modelgate.sql
mysql -u "$MIGRATION_USER" -p modelgate < migrations/002_config_sync_precision.sql
# 使用量账本需 003；任务关联 v1 还需 004
mysql -u "$MIGRATION_USER" -p modelgate < migrations/003_usage_attempts.sql
mysql -u "$MIGRATION_USER" -p modelgate < migrations/004_task_claims.sql
# 普通 POST 幂等键需 005、006（独立于任务声明）
mysql -u "$MIGRATION_USER" -p modelgate < migrations/005_client_request_claims.sql
mysql -u "$MIGRATION_USER" -p modelgate < migrations/006_client_claim_lifecycle.sql
```

迁移不包含 DROP，也不会在请求路径自动执行。启用 `mysql.enabled` 并配置连接信息；启动需能读取 `control_state`，不会逐表检查。DDL 可逐条提交，001 在建完全部表之前已登记版本。若中断，先核对已建对象与脚本一致，再重跑未完成脚本并复核；`IF NOT EXISTS` 不能修复错误结构。

MySQL 客户端目前没有 TLS 参数，远程连接应走受信专网或安全隧道。

### 配置投影停写

- 投影停写本身不新增迁移或回填。按 001–006 初始化仍有 **12 张物理表**：7 张应用表（含可选功能）、`schema_migrations` 和 4 张旧投影。新版不再读写 `agents`、`agent_api_keys`、`models`、`upstreams`，新库这四表为空，旧库原行保留但可能过时。全局 Key ID 与摘要唯一由配置校验保证，不靠投影表的唯一键。禁止直接写权威 JSON。
- 切换前备份并验证恢复；查清报表、巡检、触发器、外部 SQL 和授权依赖，改用脱敏管理 API 或受控快照查询。未确认则不要切换。冻结管理写，排空请求并保留各实例 WAL，统一升级；复核各节点版本、鉴权、审计/用量及声明后再开放。不能混用新旧配置写入方：旧版仍写投影，新版不会同步。
- 回退到支持 005 的原版前同样冻结写入，确认旧表及权限齐备；先核对当前快照兼容，再通过原控制面保存有效完整配置生成新版本并逐项核验投影。不要把脱敏响应当配置写回，不要回退业务库或删除声明。归档、物理删除是独立变更，不在常规升级内；依赖与回退窗口未关闭时保留原表，缺表会使旧版保存失败。

### 客户端幂等

[Idempotency-Key 协议](API.md#普通-post-幂等与状态查询可选)要求 `auth.enabled`、`mysql.enabled` 和 [005](../migrations/005_client_request_claims.sql)、[006](../migrations/006_client_claim_lifecycle.sql)。当前 Compose 清单只挂载到 005；无论新旧卷，先核对并手动补齐 006。先停带键流量、排空并备份；在 MySQL 8/InnoDB 由迁移用户串行执行 006，预留建索引空间和元数据锁窗口。一次原子 ALTER 增加两列及 `(claim_state,retain_until)` 索引，版本登记中断可原样重跑；结构冲突先核查，不强行记版本。005 旧行及旧程序插入行默认为 `legacy`，不反推其是否扣款，不重开、不自动清理。

应用对 `client_request_claims` 需 SELECT、INSERT、UPDATE；只有启用清理的实例还需该表 DELETE。另需正常审计写权限和 `request_audits`、`usage_records`、`usage_attempts` 的 SELECT（含未开账本时的结案校验）。不要授予审计或账本 DELETE。无键请求不访问新表。建议启用 `audit.usage_ledger` 和每实例独立 WAL 便于对账，二者都不能替代认领。

先升级全部副本和代理，再开放带键流量；旧版本可能忽略该头，不能混跑或回滚后继续接收重发。代理应保留单值头、拒绝歧义并关闭自动重放。所有副本必须使用同一可靠、唯一可写的 InnoDB 数据库，同一鉴权域且不得回收 Agent ID。不要切到丢提交的副本、回滚库快照或在分区时双写；无法保证权威数据连续性时封停带键入口。保证仅限保留期内网关侧至多一次准入与派发，不覆盖上游内部执行、外部代理重发或供应商计费。

- 每进程一条串行认领连接。先认领，再调度和申请额度；明确拒绝可按[判定条件](ARCHITECTURE.md)原位轮换，其余重复只查询。认领等待受排队和请求截止约束，拒绝标记等待至多一个排队超时；阻塞 SQL 另受数据库超时限制。`processing_until` 按数据库 UTC 认领时间加 `traffic.request_timeout_ms`，只控制查询显示。用各次 `request_id` 联查声明、审计、用量、可选账本及上游收据。声明只保留当前持有者 ID；前代拒绝的审计仍按旧 ID 保存。
- 静态 `audit.idempotency_retention_hours` 默认 0 永久，或整数 24–8760，认领或轮换时固定，不追溯。起点是审计/用量事务提交后数据库执行结案标记的 UTC 时间，非接收或租约到期时间。仅已确认结案者写截止时间，0 对应 NULL。各副本统一设置，覆盖最长断网重试与恢复窗口，监控数据库时钟。**到期但未删除仍防重；物理删除后同键视为新请求**。
- 静态 `audit.idempotency_cleanup_batch` 缺省 0 关闭；整数 1–500 才启用。启用 MySQL 时每个启用实例增加一个线程和独立连接，启动后等一秒，每轮结束再等一秒，单条条件 DELETE 按截止时间最多删除配置行数，仅 `completed`、保留小时在 24–8760 且 `retain_until <= UTC_TIMESTAMP(3)`。不碰旧行、未决、未知、可再竞争行、永久行或任何审计账本。关闭通知唤醒并等待线程退出；进行中的 SQL 仍可能等待超时。多副本上限相加，建议单实例先小批启用，观察锁等待、数据库错误与 `client_claim_cleanup_failed` / `client_claim_completion_unconfirmed`。删除权限不足、断连或证据缺失可能导致积压，不能据年龄强删。
- 粗估容量：每秒成功新键数 × 保留秒数（10/s 一天 864,000 行），另计永久、历史、拒绝、未确认及积压，按 `information_schema.tables` 实测数据与索引大小校准；关闭清理时持续增长。限流新键，容量不足保持拒绝，不降级到本地。开清理前确认可接受窗口外再次扣款；退回永久策略先在**所有实例**关闭清理，单改保留小时不改变旧截止。回退应用先关闭入口、停清理并排空，保留新表结构、声明和 WAL，移除旧版不支持的配置后统一重启；回退不能恢复已删除的绑定，不在旧版继续接收重发。

复验：仓外完整 Release 构建后运行 `ctest --test-dir "$BUILD" -V -R 'integration_(idempotency|reclaim)'`，使用临时 MySQL、Redis、回环上游及仅测试二进制的提交故障注入，不依赖实际模型。

## 环境变量

| 变量 | 用途 |
|---|---|
| `MODELGATE_ADMIN_KEY` | 管理 Bearer key，24+ 字符 |
| `MODELGATE_MYSQL_PASSWORD` | MySQL 密码，可用 `mysql.password_env` 改名 |
| 自定义 `redis.password_env` | Redis AUTH 密码 |
| 自定义 `upstream.api_key_env` | 上游凭证，与 Agent key 无关 |
| `MODELGATE_BIN` | 测试/脚本指定当前构建产物 |
| `MODELGATE_LLAMA_SERVER` / `MODELGATE_GGUF` | 可选真实模型测试路径 |

不要提交真实 key、密码或证书。

## Docker Compose

仓库提供 `Dockerfile` 和 `deploy/compose.yaml`。Compose 中 Redis/MySQL 是真实服务，`model` 容器是明确的 Mock 推理服务，不是生产模型。

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
export MODELGATE_MYSQL_PASSWORD="$(openssl rand -hex 32)"
export MODELGATE_MYSQL_ROOT_PASSWORD="$(openssl rand -hex 32)"
docker compose -f deploy/compose.yaml up --build -d
```

已有 MySQL 数据卷升级时要手动执行新增迁移；不要随意执行 `down -v`，它会删除数据卷。

## 停机

发送 SIGTERM/Ctrl-C 后停止接收新连接，取消上游，排空工作队列、发送回调和审计，再关闭 IO 线程。SIGKILL 无法排空审计；Redis 租约会由 TTL 回收。

多实例使用相同 Redis prefix 和 MySQL database。配置撤销按周期传播，不是所有实例瞬时生效。

## 安全边界

- 服务默认只监听 127.0.0.1；公网入口应由 Nginx/负载均衡器终止 TLS。
- `deploy/nginx-tls.conf`、`mysql-grants.example.sql`、`redis-acl.example` 都是示例，需要替换域名、网段和路径。
- 管理接口和 `/metrics` 应限制在管理网段。
- 日志和配置中的密钥只通过环境变量引用，不写入仓库。

## 测试

```bash
ctest --test-dir build --output-on-failure
```

需要 Redis/MySQL 的测试会启动真实本地服务；具体见 [TESTING.md](TESTING.md)。

## 配额、截止与升级配置

| 字段 | 默认值 / 范围 | 语义 |
|---|---|---|
| traffic.rpm_burst | 1 / 1..1000000 | 每个启用 RPM scope 的桶容量=min(rpm,rpm_burst)，连续 refill rpm/60 秒 |
| traffic.receive_timeout_ms | 10000 / 100..3600000ms | 从 accept 起接收一个完整请求的总时限，滴流不刷新 |
| traffic.request_timeout_ms | 60000 / 1..3600000ms | 从首字节起计算，贯穿排队/Redis/curl；整个响应发送截止仅额外固定 100ms 收尾宽限 |
| listen.control_timeout_ms | 1000 / 10..60000ms | 控制面排队时限，不是 MySQL 事务执行时限 |

TPM 桶容量=tpm、refill=tpm/60秒；单位固定为每 token=60000 credit，避免浮点累计。退款先 refill 再 capped，超额允许负债，TTL 至少覆盖恢复到满的时间和时钟回拨冻结区间；极端超出安全整数范围置 fault 且不自动清空。默认不启用 TPM；启用后必须声明 modelgate_token_budget。

此版本使用 `:bucket`，旧版本使用 `:counts`。需要所有共享同 prefix 的实例停机统一升级并等旧租约过期（最长 60s），确认旧进程不再运行后启新版本；不混跑，也不自动删除用户 Redis 数据。新桶首用为满，新算法不是旧窗口额度的无缝迁移。可选择新 prefix 明确开启新配额周期，不能在生产以改 prefix 绕过预算。

配置按完整 Dynamic JSON 限制 2MiB，验证阶段额外留约 4KiB envelope 余量；超限写返回 400、版本不推进。已有超大快照须在升级前通过原控制面缩小/回滚，不能静默裁剪。JSON 快照为权威，旧投影不再更新。

Redis Cluster hash tag 仅保证脚本 key 同 slot；当前不支持 MOVED/ASK、Sentinel 自动发现或 Redis/MySQL TLS。Redis 数据丢失/主从切换可能重置桶或丢租约，不提供强一致计费与远端 fencing。

## 审计运维

默认 audit.queue/batch/shutdown_ms、WAL配置及MySQL持久性设置未放宽。普通Writer最多合并5ms并复用至多8个连接所属prepared INSERT；WAL路径仍先fdatasync后写DB、DB提交后checkpoint。多网关必须分别使用独立WAL目录，数据库可共享。

同时监控 `modelgate_audit_generated_total/enqueued_total/queue_full_total`、`audit_write_success_total`、`audit_retry_dropped_total`、`audit_shutdown_dropped_total`、`audit_wal_append_dropped_total` 和WAL pending/sequence。HTTP QPS正常而审计queue持续上涨仍是过载。停止时若发生丢弃，日志输出 `audit_shutdown` 汇总，需与实际数据库request_id集合核对。不要把这些可解释计数当无损计费保证，也不要仅扩大队列来掩盖消费不足。

本机临时MySQL测试使用32MiB buffer pool；表数据量、binlog/redo fsync和主机磁盘调度会影响吞吐。实际部署应按数据工作集和磁盘能力配容量，不能直接照抄Mock QPS或关闭数据库刷盘来达标。测量方法见 [BENCHMARK](BENCHMARK.md)。

控制台在本机网关 `/console`，支持反向代理后的同源访问；部署层通过 HTTPS 和可信管理网限制访问。启用 `traffic.batch_tpm_limit` 前统一配置所有共享 Redis 前缀的实例；这个字段作为启动策略管理，不由控制台热更新。[容器验收记录](RELEASE_VALIDATION.md)不涵盖完整 Docker Compose 或跨机部署。

## 在线 / 离线分级与用量账本

以下是在现有配置上**增加**的字段，不是完整配置。共享同一 Redis 前缀的所有副本必须使用一致的 `traffic.batch_concurrency`、`traffic.batch_tpm_limit` 和全局上限，所有副本都更新后再启用离线租户。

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

在对应的 `agents[]` 项里设置 `"traffic_class": "batch"`。离线共享上限必须小于总共享并发，实例离线上限必须小于实例 SSE 准入上限。超过实例离线上限返回 `503 BATCH_ADMISSION_LIMIT`，超过 Redis 离线共享上限返回 `429 BATCH_SHARED_LIMIT`。

启用 `audit.usage_ledger` 前，需要先在专用数据库上应用 [迁移 003](../migrations/003_usage_attempts.sql)。[任务关联 v1](FIVE.md) 还需 [迁移 004](../migrations/004_task_claims.sql)，旧数据卷需手动应用。该选项要求开启 `mysql.enabled`，不能和 `traffic.retry_http_errors` 同时开启。

### 用量对账

`GET /admin/usage/reconciliation?upstream=up-a&from=<UTC毫秒>&to=<UTC毫秒>` 返回按尝试开始时间统计的 `[from,to)` 窗口汇总，窗口最长七天。把结果保存为 `summary.json`，再和供应商在同一窗口的 Token 总数对比：

```bash
python3 scripts/reconcile_usage.py summary.json --upstream up-a \
  --from-ms "$FROM_MS" --to-ms "$TO_MS" --provider-tokens "$PROVIDER_TOKENS"
```

退出码 `0` 表示一致，`1` 表示不一致，`2` 表示有未决或未知尝试、无数据或输入无效。只有在独占上游账户、时间归属一致的前提下，这个差额才有参考意义。
