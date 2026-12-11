# 架构与线程模型

## 定位

ModelGate 是模型服务前面的接入层，不是 Agent 运行时，也不是推理引擎。它保留原来的 epoll/Reactor 网络底座，新增模型路由、认证、配额、持久化和治理。

## 组件

```text
src/Net, Reactor, ThreadPool, Server   网络和线程底座
src/ModelGate/HttpProtocol             HTTP 解析
src/ModelGate/ModelGateService         路由、请求生命周期、健康检查、SSE
src/ModelGate/RequestContext           单请求状态、deadline、取消、usage
src/ModelGate/TrafficController        Redis/本地配额、租约和续租
src/ModelGate/UpstreamRegistry         模型到上游的选择和健康状态
src/ModelGate/UpstreamClient           libcurl 上游调用（JSON/SSE）
src/ModelGate/RedisPool                有界 Redis 连接池
src/ModelGate/Persistence              MySQL 配置、审计、usage、配置版本
src/ModelGate/AuditWal                 可选审计 WAL、fsync、崩溃恢复
```

## 线程

| 线程 | 职责 |
|---|---|
| main | 加载配置、启动 Server、运行主 EventLoop |
| IO EventLoop | accept、read、HTTP 解析、write、发送队列 |
| 普通 worker | 聊天请求、路由、curl、响应 |
| control worker | 管理 API 和 MySQL 控制面操作 |
| stream worker | SSE 请求，避免慢流占满普通请求 |
| health 线程 | 定时探测上游 `/v1/models` |
| Redis/MySQL/WAL 辅助线程 | 续租、批量写审计、WAL 刷盘 |

请求跨线程只通过任务队列、`runInLoop`、mutex/atomic 和 `shared_ptr/weak_ptr` 传递，不在错误线程直接操作 socket。

## 请求路径

非流式：

```text
Acceptor -> IoThreadPool -> Connection::read
-> HttpProtocol::parse
-> Task -> WorkThreadPool
-> ModelGateService::Handle
-> RequestContext
-> auth / model ACL
-> TrafficController::Acquire
-> UpstreamRegistry::Pick
-> UpstreamClient::Complete
-> HttpResponse::serialize
-> Connection::sendRaw
-> EventLoop::enqueueEncoded
-> outBuffer_ -> EPOLLOUT -> send
```

SSE：

```text
Connection -> HttpProtocol -> stream worker
-> ModelGateService::HandleStream
-> TrafficController::Acquire
-> UpstreamRegistry::Pick
-> UpstreamClient::Stream
-> chunked SSE -> Connection::sendRaw (多次)
-> 最终 0\r\n\r\n
```

已经向客户端发送 SSE header 后不再切换上游。流中失败只发送 `event: error` 并结束流，不伪造 `[DONE]`。

## 配额

`TrafficController` 先申请 Global、Agent、Agent+Model 三个维度的并发租约，再申请 RPM/TPM。任何一步失败都不会部分扣减。

Redis 启用时租约由 Redis Lua 原子维护；未启用时使用进程内配额。Redis 不可用时默认拒绝请求，不静默放行。

TPM 是请求声明的预算，最终按上游 usage 结算。没有 tokenizer，不能把它描述成真实 Token 硬上限。

## 持久化

MySQL 保存 Agent、key 摘要、模型、上游、动态配置版本、审计和 usage。配置更新使用版本号和 `If-Match` 乐观锁。

审计可以只写 MySQL，也可以先写本地 WAL。WAL 默认关闭；启用后由持久化线程刷盘，API 不等待 fsync。

## 上游治理

健康检查定时调用上游 `/v1/models`。选择上游时过滤 disabled、不健康、无权限和已经试过的实例，再做轮询。

断路状态为 CLOSED/OPEN/HALF_OPEN。默认只对安全请求做连接前重试；SSE 在提交响应后不做不透明重试。

## 关闭

Server 停止时先停止主循环，再关闭连接和 IO 线程，排空普通/控制/SSE 任务，最后停止持久化和 WAL 线程。关闭过程不允许在 EventLoop 已经销毁后继续写连接。
