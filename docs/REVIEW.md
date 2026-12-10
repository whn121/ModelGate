# 源码基线审查与实施记录

基线：main / 63137ae，开始时工作区干净。未发现适用的 AGENTS.md。

真实调用链：main -> Server::start -> Acceptor::listen/accept 回调 -> IoThreadPool::submit -> EventLoop::runInLoop 创建 Connection -> Channel::handleEvent -> Connection::read/readv -> drainFrames -> HttpProtocol::parse -> enqueueTask -> WorkThreadPool::submit/worker -> main 业务 lambda -> WantsStream -> Handle/Chat 或 HandleStream -> UpstreamRegistry::Pick -> curl_easy_perform。

HTTP 解析在连接所属 IO 线程；JSON 校验和 curl 同步调用在工作线程；curl 响应头/数据回调也在该工作线程。流式 sink 调用 sendRaw，把捕获数据的回调投递到 EventLoop，之后 enqueueEncoded -> flushSendQueue -> outBuffer -> write/send。

缺陷：

- WantsStream、Chat、HandleStream 重复解析；准入早于 JSON/模型校验。
- RPM、TPM 非原子，TPM 用 bytes/4，不能作为真实 usage。
- sendRaw 投递前没有容量预留，事件循环回调队列不受发送水位约束；暂停客户端读取不会暂停上游。
- curl 无 progress 取消；无数据期间客户端断开不能及时终止传输。
- 同步 SSE 长期占用公共 worker；停机先排空 worker 再关闭连接，可能等待整个上游超时。
- 服务响应声明 Connection: close，但没有在响应排空后主动关闭，仍接受同连接后续请求。
- 没有入站认证、管理 API、Redis/MySQL、配置快照、审计、断路器。
- 健康探测直接覆盖运行时失败状态；POST 收到 5xx 后自动重试可能重复计费。
- HTTP 头冒号前空白和重复 Authorization 未拒绝。

实施顺序：生命周期和配置模型；有界发送/取消/停机；认证和管理快照；原子多维配额与 Redis 租约；MySQL 迁移、参数化控制面和异步审计；上游断路和重试边界；故障/真实服务/压力/Sanitizer 回归；文档与归档。

保留 Reactor/Connection/EventLoop/HTTP 实现，按真实数据路径修改。历史真实模型验收和性能记录仅代表旧提交，最终结果单独记录。
