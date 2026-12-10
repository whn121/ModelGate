# 本地运行和部署

> 以下保留第一轮部署记录。第二轮改变的并发、WAL、队列、配置同步和认证语义以 [第二轮文档](round2/README.md) 为准；第一轮原始验证输出继续保留。

## 原生依赖

Linux，C++17，CMake >=3.18，pthread，libcurl >=7.85，nlohmann/json，OpenSSL，hiredis，MySQL 8 C 客户端库。完整测试还需要 Python 3、redis-server/redis-cli、mysqld/mysql。不需要 Python 第三方依赖。格式化工具只在开发时使用，不属于运行依赖。

Ubuntu 24.04：

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake libcurl4-openssl-dev nlohmann-json3-dev \
  libssl-dev libhiredis-dev default-libmysqlclient-dev redis-server mysql-server
cmake -S . -B build-local -DCMAKE_BUILD_TYPE=Release
cmake --build build-local -j4
```

默认配置启用入站认证，空 Agent 列表表示必须先创建 Agent/Key：

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
./build-local/modelgate --config=config/modelgate.example.json
```

此配置仅使用本地内存配额，MySQL/Redis 默认 disabled，方便先启动；它不代表分布式部署。上游默认 18081/18082/18083，需要单独启动真实模型或明确的 mock：

```bash
python3 scripts/echo_upstream.py --port=18081
```

按 [API 文档](API.md) 查询版本、创建 Agent、生成 Key。只做无认证演示时显式使用 `config/modelgate.demo.json`，勿暴露到公网。

CLI 支持 --config=PATH（或 --config PATH）、--port=N、--bind-host=HOST、--io=N、--work=N；覆盖后完整校验。host 无法解析立即启动失败，不静默改为 0.0.0.0。

## Redis

启用 redis.enabled，多实例使用相同 host/port/db/prefix。Redis 配置建议绑定内网、启用 ACL/认证、持久化和备份；设置 password_env 为凭证环境变量名。客户端目前使用明文 TCP，没有 Redis TLS；跨不可信网络需补充安全通道。不要把密码写进配置。

固定 Lua 脚本内嵌在 TrafficController.cpp，使用 EVAL，无需手工加载；生产 ACL 需准许 EVAL/TIME、GET/SET/DEL/PEXPIRE、HGET/HDEL/HINCRBY、ZADD/ZREM/ZCARD/ZSCORE/ZREMRANGEBYSCORE 和 SELECT。前缀隔离，脚本使用共同 hash tag。Redis 不可用时新请求返回 503，不能切换为本地不限流。

## MySQL

为 ModelGate 创建专属数据库和用户，然后用管理员账户执行迁移：

```bash
mysql -u <migration-user> -p modelgate < migrations/001_modelgate.sql
```

迁移不含 DROP，不自动运行在业务请求路径。请先创建数据库（例如 CREATE DATABASE modelgate CHARACTER SET utf8mb4），并将应用账户权限限制为该库 SELECT/INSERT/UPDATE/DELETE；DDL 用独立 migration 用户。启用 mysql.enabled，配置 host/port/user/database 或 Unix socket。password_env 默认 MODELGATE_MYSQL_PASSWORD。应用启动会检查表并加载持久化配置；不可用时拒绝启动。现有专属库应备份后迁移，不能把本项目迁移直接套用到同名的其他业务表。

MySQL schema_migrations 记录迁移版本。此版本是新增 schema v1，没有对外部旧 schema 的破坏性自动迁移。初次启动从文件引导 Agent/Model/Upstream，之后由数据库控制面为准。修改文件中 metadata 不能覆盖已有数据库状态；使用管理接口提交新版本或 rollback。

审计默认有界队列+后台批次。推荐监控 audit_dropped_total、audit_write_failed_total 和 audit_queue_size。队列溢出/重试耗尽会丢审计而不阻断模型请求；要满足更强持久性需新增磁盘 WAL，此版本没有该保证。数据库密码引用不会进入审计记录。

客户端目前没有提供 MySQL TLS 参数。生产远程连接应使用受信专网/安全隧道，后续需按部署安全要求补全 TLS 验证参数。

## 环境变量

| 变量 | 用途 |
|---|---|
| MODELGATE_ADMIN_KEY | 独立管理 Bearer key，24+ 字符；仅启用 auth 时强制启动检查 |
| MODELGATE_MYSQL_PASSWORD | MySQL 应用密码，名称可通过 mysql.password_env 覆盖 |
| 自定义 redis.password_env | Redis AUTH 凭证 |
| 自定义 upstream.api_key_env | 上游 Authorization；与 Agent key 无关 |
| MODELGATE_BIN | 测试/脚本指定当前构建产物 |
| MODELGATE_LLAMA_SERVER / MODELGATE_GGUF | 可选真实模型测试路径 |

不需要把 Agent key 配置到环境：管理员创建后由调用方保管，网关只持有摘要。配置及服务环境文件 chmod 600，日志目录限制访问；通过日志轮转控制磁盘占用。logger 本身队列有界，path/level（INFO/WARN/ERROR）可配置，不记录请求体。日志轮转应选择 copytruncate 或安排服务重启；当前 logger 不处理 SIGHUP 重新打开。

## Docker Compose

提供 Dockerfile 和 deploy/compose.yaml：真实 Redis/MySQL，`model` 容器是**明确的 mock 推理服务**。这是本地演示，不是生产推理部署。

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
export MODELGATE_MYSQL_PASSWORD="$(openssl rand -hex 32)"
export MODELGATE_MYSQL_ROOT_PASSWORD="$(openssl rand -hex 32)"
docker compose -f deploy/compose.yaml up --build -d
```

第一次 MySQL 数据卷初始化会自动执行迁移；已有卷升级时需手动迁移。网关非 root、文件系统只读、/tmp 有限 tmpfs；仅绑定宿主 127.0.0.1:8080，Redis/MySQL 不对宿主暴露端口。真实模型可通过管理 API 替换上游 URL 和凭证引用；所有实例需预先注入对应环境变量。

停止保留数据：`docker compose -f deploy/compose.yaml down`。不要随意加 `-v`，它会删除 Redis/MySQL 数据卷。本次验收使用原生隔离进程；本机缺 Compose v2，未验证镜像构建/容器启动，详见 TEST_REPORT。

## 停机与重启

发送 SIGTERM 或 Ctrl-C；停止接收新连接，取消上游，排空工作任务、发送回调和审计，然后关闭 IO 线程。默认 MySQL socket timeout 2 秒、审计排空预算 5 秒；部署停机期限应留余量，默认 Compose 20 秒。SIGKILL 无法排空审计，Redis 并发租约靠 TTL 回收。

多实例使用同一 Redis prefix 和同一 MySQL database。不同部署环境必须独立 prefix/database。配置变更在其他进程最终一致传播（健康周期），撤销权限不是全实例瞬时生效；需要立即切断的事件应结合部署层断开连接/停止实例。

## 测试与复现

```bash
ctest --test-dir build-local --output-on-failure
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON
cmake --build build-san -j3
ctest --test-dir build-san --output-on-failure
```

integration_governance 自己在临时目录初始化 MySQL（--initialize-insecure、Unix socket、skip-networking）和仅回环 Redis；不接触系统数据库，不需要生产密钥。以普通用户运行；root 用户需先切换普通用户或自行准备兼容测试环境。测试结束关闭子进程并清理目录。不要用它连接生产库。

真实模型测试单独打开：

```bash
export MODELGATE_LLAMA_SERVER=/path/to/llama-server
export MODELGATE_GGUF=/path/to/model.gguf
cmake -S . -B build-local -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build-local -j4
ctest --test-dir build-local -R real_model -V
```

脚本会启动两个真实 llama.cpp 模型进程，模型别名 m。测试缺少模型时明确失败，不能用 Mock 代替。普通 ctest 默认不运行此可选项。

仅安装客户端依赖而没有 mysqld/redis-server 时，仍可运行 `ctest -E integration_governance`，但不能据此声称完整真实服务验收。网络受沙箱限制时需允许本地 Socket；模拟或离线单测不证明真实服务可用。
