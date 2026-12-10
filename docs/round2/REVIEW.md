# 第二轮基线审查

起点 main/26c7affa5bc8683dd09d8e51504b4abd7864f69e，工作区干净，与第一轮源码交付一致。未发现适用 AGENTS.md。保留第一轮完整源码、测试、迁移和证据，基线另解压到 /tmp 做相同条件比较。

已验证的问题：

1. TrafficController 的 Acquire/Release/Renew 均以 mutex_ 包围同步 hiredis Command；一个 redisContext，Renew 对活动 map 串行发命令，状态锁跨网络 RTT。
2. Task 没有 deadline/expired callback；TaskQueue::pop 仅 FIFO，过期只在 Process/Execute 执行后检查，满 worker 时等待任务占槽。
3. Server 只有一个普通 workpool，HTTP admin 与 chat 共用，MySQL admin 在该 worker 中阻塞。
4. Persistence 的 Enqueue 只写内存，writer 重试耗尽丢弃，未提供 WAL。
5. HealthLoop 同时 Probe 和 Load 配置，配置传播受上游数量/探测超时影响，只有 config_version 没有同步时间/落后指标。
6. Authenticate 的全进程每分钟120次失败计数可阻断其他有效 Agent；HttpRequest 没有可信 socket 来源。
7. TPM 为调用者预算预留、真实 usage 结算；无可信 tokenizer，输出限制没有模型级策略。

真实调用链保持：Acceptor -> IoThreadPool/EventLoop -> Connection::read/drainFrames -> HttpProtocol::parse -> Connection::enqueueTask -> Server 工作池 -> main handler -> ModelGateService::Process -> TrafficController -> Execute/UpstreamClient；SSE 独立池和有界 Connection::sendRaw；Finalize -> Persistence writer。优化在这些路径内接入，不替换 Reactor/HTTP。

实施：有界 Redis 槽池/短状态锁/租约独占操作与批量续期；TaskQueue 定时清理与轻量过期完成回调、Server 独立控制池；分段CRC WAL及checkpoint/replay；独立配置线程和同步指标；socket来源认证保护/模型输出策略；新增真实故障、同条件对比、TSan及一小时长稳。
