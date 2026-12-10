# 第二轮Git与归档

基线第一轮最终提交26c7aff。实现提交`3a06bff`，非破坏性迁移提交`092e2c5`；其后仅汇总验证/交付记录。最终提交由包内DELIVERY_MANIFEST.json准确记录，含完整提交记录、相对基线的修改文件状态和逐文件SHA-256。第一轮源码基础与验证文件保留；没有推倒Reactor/HTTP或删除有意义测试。

交付包 `dist/ModelGate-round2.zip`，旁边 `ModelGate-round2.zip.sha256`。包根ModelGate/，包括源码、CMake、配置、001/002迁移、测试、所有本轮证据、部署示例、文档和验证过的Linux x86_64二进制。动态库依赖见validation/environment.txt。ZIP不含.git、历史build、运行数据库、WAL用户数据、临时安装工具、真实GGUF或秘密。

```bash
python3 scripts/package.py --base 26c7aff --binary /tmp/modelgate-r2-release/modelgate \
  --output dist/ModelGate-round2.zip
(cd dist && sha256sum -c ModelGate-round2.zip.sha256)
```

脚本要求工作区干净，从精确Git提交生成归档。修改文件列表另见CHANGED_FILES.md；manifest自身在提交后生成，避免Git hash自引用。第一轮ZIP保留本地但不嵌套进第二轮包。

本轮核心代码文件：

| 文件/模块 | 改变 |
|---|---|
| RedisPool | 固定独占槽、超时借用、重连销毁、pipeline/等待和操作计时 |
| TrafficController | 只用短全局状态锁，每租约续租/释放互斥，有界批次续租，原Lua原子语义 |
| Task/TaskQueue/WorkThreadPool | deadline、onExpire、10ms reaper、到期认领/完成、独立指标 |
| Server/main/Connection | 独立控制池、注入HTTP任务分类/期限、可信peer来源、队列错误响应与关闭 |
| AuditWal/Persistence | 分段CRC、同步、锁、扫描/截尾、事务后checkpoint、幂等重放、专属MySQL poll连接和串行库初始化 |
| ModelGateService/Config | 独立配置线程/传播指标、快照key索引、来源保护、模型输出/声明context策略 |
| migration002/部署 | 更新时间毫秒精度、WAL持久卷、nginx/Redis ACL/MySQL最小权限示例 |
| tests/证据 | 真Redis池/续租竞争、队列/控制隔离、WAL强杀/提交窗口、单B断库、矩阵性能、TSan和长稳 |

最终运行限制和未验证条件以TEST_REPORT/ARCHITECTURE为准；交付ZIP和Git完整不表示支持未经验证的生产功能。
