# 安全部署与信任边界

第二轮没有替换 Reactor，也没有新增未经证书验证测试的 Redis/MySQL TLS 声明。服务仍需部署在受信边界内。

## TLS终止与网络

提供 [nginx-tls.conf](../../deploy/nginx-tls.conf) 示例。ModelGate仅监听127.0.0.1:8080，nginx在同一主机443终止TLS，使用TLS1.2/1.3。SSE关闭proxy_buffering/cache，读超时与请求deadline协调；代理请求体上限与网关1MiB上限一致。没有理由把网关HTTP端口暴露到公网。

证书链路径 `/etc/nginx/certs/modelgate-chain.pem`，私钥路径 `/etc/nginx/certs/modelgate-key.pem`。占位域名/管理网段必须替换，私钥600、目录700/750并授予nginx主进程所需访问，证书链可644。不要把私钥或生产环境变量文件提交Git。示例没有真实证书，未宣称真实TLS握手已验收；上线前应执行 `nginx -t` 和带真实CA/域名的curl验证，包括证书失效/主机名不匹配拒绝。

管理 `/admin/` 与 `/metrics` 仅允许实际管理网段/本机来源，再执行独立管理Bearer认证；应尽量用单独VPN/堡垒机接入。示例10.0.0.0/24只是占位，部署时按最小范围替换。模型Agent Key不能调用管理功能，上游凭证也不能作为管理凭证。

## 来源限流

外部请求按nginx的 `$binary_remote_addr` 进行有界来源速率限制（模型30r/s、管理5r/s只是示例值，按容量调整）。示例清除入站X-Forwarded-For，ModelGate不解释这个头。若部署另一个LB，只有明确配置并限制可信LB网络后，代理的real_ip模块才能使用经认证的前跳地址；不能信任任意客户端头。

ModelGate直接连接时从getpeername获取IP，并对无效认证按来源计数。代理部署下网关看到代理IP，边缘逐客户端限流由代理承担。有效key总是继续检查，不会因为同IP其他请求的错误key计数被锁死。此策略防止全局锁号，但不等价于抵御分布式流量攻击；连接/线程/队列/RPM/并发保护仍需保留。

## Redis

只允许网关主机/容器网络访问Redis；禁用公网6379，不要默认绑定0.0.0.0且无密码。原子Lua需TIME、GET/SET/DEL、PEXPIRE、hash/zset操作、EVAL/SELECT。示例 [redis-acl.example](../../deploy/redis-acl.example) 限制 `~modelgate:*` key域和必要命令，使用default ACL user（当前客户端AUTH password）；密码占位需离线生成替换，ACL文件600。不要把integration测试使用的BLPOP、CONFIG、FLUSHDB权限授予生产网关。

`redis.password_env`引用由服务管理器注入的秘密。设置每环境不同prefix，所有同一网关部署实例共用相同prefix；Redis使用AOF/备份及专用运维账户。当前客户端没有Redis TLS/Sentinel/Cluster自动发现，跨不可信网络需可信加密隧道或后续接入并验收TLS，不能声称本轮已有TLS证书验收。

Redis故障继续deny；丢失Redis运行状态后重启无法重建此前分钟额度。WAL用于审计，不是Redis配额备份。

## MySQL

使用专属schema和应用账号，示例 [mysql-grants.example.sql](../../deploy/mysql-grants.example.sql) 仅SELECT/INSERT/UPDATE/DELETE。迁移用户单独拥有DDL，运行时无FILE/SUPER/GRANT OPTION。主机范围也必须替换为实际最小地址范围；不要把例子的测试root/unix-socket方法照搬生产。

执行001后再执行非破坏性的002更新时间精度迁移；既有数据库升级只执行002，不删除数据。MySQL只允许网关网络，优先同机受限Unix socket或专网。当前未提供MySQL TLS配置，远程不可信链路必须通过经验证的安全隧道或后续TLS实现。密码通过MODELGATE_MYSQL_PASSWORD或配置引用的变量注入。

## WAL和运行凭证

启用WAL时，先由部署创建并确保父目录路径已持久化（例如安装/挂载时完成并同步目录），每实例独立持久目录，不共用同一个文件目录，网关用户独占。新建目录0700；已有WAL目录必须由服务有效UID拥有且精确为0700，否则拒绝启动，由运维检查并修正；禁止路径符号链接与`..`组件。文件0600，包含Agent ID/请求元数据和用量，依旧属于敏感运行数据；只允许运维备份/审计授权访问。限制磁盘占用并监控 wal_full_total/wal_errors_total/audit_dropped_total。WAL达到max_bytes或真实磁盘写失败采用drop-new-batch，业务继续，不能理解为“永不丢审计”。

ModelGate应以非root用户运行，配置/EnvironmentFile 600，避免shell历史/ps命令参数携带真实key。管理key至少24字符，推荐32随机字节以上；Agent key只在生成响应中展示一次，日志不打印Bearer/Prompt/输出。环境变量不等于外部密钥库，仍需主机权限隔离、轮换和备份策略。

Compose示例增加独立WAL持久卷，镜像内 `/var/lib/modelgate` 归UID10001拥有。只能对新部署或已有卷备份后应用迁移。不要执行`down -v`清除用户数据。

## 本次实际验证范围

真实Redis/MySQL、Socket来源隔离、伪造XFF不生效、Agent/管理权限和WAL目录/锁均由本地测试覆盖。nginx示例只提供配置设计；本机未安装nginx、没有真实证书，未完成TLS终止验收。Docker Compose v2也不可用时，不把原生服务验收记成容器验收；最终状态见第二轮测试报告。
