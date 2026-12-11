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
python3 scripts/demo_modelgate.py
```

不要把 `config/modelgate.demo.json` 暴露到公网。

## Redis

启用 `redis.enabled`，多实例使用相同 host/port/db/prefix。Redis 建议只监听内网并启用 ACL/认证。

客户端目前是明文 TCP，不内置 TLS。Redis 不可用时请求默认失败，不自动退化为无限制本地配额。

固定 Lua 脚本在 `TrafficController.cpp` 内嵌，不需要手工加载；ACL 需要 EVAL、TIME、GET/SET/DEL、PEXPIRE、HGET/HDEL/HINCRBY、ZADD/ZREM/ZCARD/ZSCORE/ZREMRANGEBYSCORE 和 SELECT。

## MySQL

创建数据库和应用用户后执行迁移：

```bash
mysql -u <migration-user> -p modelgate < migrations/001_modelgate.sql
mysql -u <migration-user> -p modelgate < migrations/002_config_sync_precision.sql
```

迁移不包含 DROP，也不会在请求路径自动执行。启用 `mysql.enabled` 并配置连接信息；应用启动时会检查表，数据库不可用时拒绝启动。

MySQL 客户端目前没有 TLS 参数，远程连接应走受信专网或安全隧道。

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
