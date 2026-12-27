# 把 SSE 等待从 worker 移到异步传输

> 原始运行附件仅保留在[本机归档](validation/README.md#本机历史附件)，不随源码发布。

## 实现与适用边界

历史受控实验表明，`StreamPermit` 可以让慢 SSE 不占满共享配额，但一条活跃流仍占一个 Stream worker，快 SSE 会在慢流后面排队。这次保留同步基线，新增 opt-in 传输：

- `listen.stream_async` 默认为 `false`。启用需要 `listen.stream_admission_limit > 0`、`traffic.send_high_bytes >= 32768`，以及带异步 DNS 的 libcurl。没有更改普通 JSON 请求执行路径。使用同步 embedding 接口且不提供非阻塞 sink 时仍走旧路径。
- `ModelGateService::AsyncStream` 持有实例许可和共享租约；每次只允许一个在途上游尝试。同步 Stream pool 仍保留作兼容路径，`stream_threads` / `stream_queue` 不控制异步首轮容量；[当前增量](FIVE.md) 将异步重试的阻塞意图提交移入此池。异步路径的活跃、提交等待和业务收尾一起受实例许可约束。
- `AsyncUpstreamStreams::Impl::Run` 在一个线程管理 curl multi；`Connection::trySendRaw` 整块预留发送预算，失败不排入半个 HTTP chunk。发送饱和返回 `CURL_WRITEFUNC_PAUSE`，恢复时不重复解释同一段 SSE 字节。暂停时约每 20 ms 检查重试，其他状态约每 50 ms 从轮询检查断连、截止与租约；不是按 socket 低水位即时通知。异步上游使用 HTTP/1.1，不声称 HTTP/2 多路复用或零拷贝。
- `AsyncUpstreamStreams::Impl::Finish` 把可能阻塞的最终写入、共享租约归还和审计入队放在独立收尾线程，不堵传输 owner。收尾线程仍可能成为瓶颈，保留许可直到终态处理完成，不能在高延迟存储下假设吞吐线性扩展。
- 已提交 SSE 不能换上游。慢读超时会取消该流；过载拒绝、客户端取消和正常结束仍有不同语义。`modelgate_stream_async_active` 统计已挂入 multi 的传输；`modelgate_stream_async_pauses_total` 统计进入暂停的次数；`modelgate_stream_admission_inflight` 包括正在回收的这类请求。不要拿三者相减直接估算排队时间。

## 同二进制三组实验

WSL 单机回环、Mock 上游、本地共享配额模式、无 Redis/MySQL。每组 3 次重复、每次普通请求 100 个（50/s，目标 100 ms）；两组开启准入时均为同样的本地上限 4，两个 Stream worker，实例共享并发 6。没有给 P99 做专用隔离环境对照，仅把完成结果用来定位机制。每格为三次累计。

| 负载 | 同步无流准入 | 同步 + 准入 | 异步 + 相同准入 |
|---|---:|---:|---:|
| 无流，JSON 按时完成 | 300/300 | 300/300 | 300/300 |
| 6 条上游停顿，JSON 按时完成 | 0/300 | 300/300 | 300/300 |
| 6 条上游停顿，SSE 完整交付 | 6/18 | 6/18 | 12/18 |
| 6 条极慢读，JSON 按时完成 | 0/300 | 300/300 | 300/300 |
| 6 条极慢读，SSE 完整交付 | 0/18 | 0/18 | 0/18 |

结论分两层：**准入保护 JSON；异步化让同样配额下已接纳的非慢读流不再等待两个同步 worker**。开启准入时三轮共提前拒绝 6 条 SSE；极慢客户端没有恢复到可完整交付。不是整机吞吐翻倍、用户侧首包普遍改善、生产容量或供应商兼容认证。

另有一个独立的双进程、临时真实 Redis 实验：A 持有两个跨实例流后达到配置的租户上限，B 此时可完成请求；共享并发满时 B 仍被拒；断连释放后 B 可继续；停掉 Redis 后新请求不绕过共享配额，旧流到最后确认的租约期限停止。这说明**配置的租户上限在特定双实例条件下生效，不证明普遍租户公平**。

## 复现

```bash
cmake -S . -B build-async -DCMAKE_BUILD_TYPE=Release
cmake --build build-async -j4
ctest --test-dir build-async -R 'integration_stream' --output-on-failure
python3 -B scripts/bench_mixed_traffic.py --bin build-async/modelgate --output /tmp/sync-unprotected.json --seconds 2 --repeat 3 --streams 2 6
python3 -B scripts/bench_mixed_traffic.py --bin build-async/modelgate --output /tmp/sync-admitted.json --seconds 2 --repeat 3 --streams 2 6 --stream-admission-limit 4
python3 -B scripts/bench_mixed_traffic.py --bin build-async/modelgate --output /tmp/async-admitted.json --seconds 2 --repeat 3 --streams 2 6 --stream-admission-limit 4 --stream-async
```

`tests/integration_stream_async.py` 覆盖单同步 worker 持有时快流排队 vs 异步快流完成、三条活跃流、真实 socket 背压后的逐字节比对、永久慢读、断连和关停；`tests/integration_stream.py` 在新旧模式运行同一协议测试；`tests/integration_stream_async_shared.py` 需要临时 Redis。

原始样本：同步无遮拦 · 同步准入 · 异步准入 · 版本及 SHA256。未跑跨主机压测、持续长稳容量或真实外部供应商验收。

本次候选工作区：全量 Release CTest **26/26**；独立 ASan/UBSan 构建的流式及故障定向回归 **6/6**。仅为本机验收，未执行 TSan。
