# 分阶段诊断与本机复验

基线 `81d816b`。以下记录增量代码、测试和实验的观测边界。原有网关及 EchoNet 底座的历史贡献归属见[来源与贡献](ARCHITECTURE.md#来源与贡献)。

## 请求路径与观测边界

`src/main.cpp` 将接入的 `Connection`、`HttpProtocol`、`Task` 与业务处理器连接起来。I/O `EventLoop` 收发，`WorkThreadPool` 分离业务与控制任务，`ModelGateService::Process` 鉴权、解析、申请本地 permit 和 `TrafficController::Acquire`；异步 SSE 由 `AsyncUpstreamStreams` 的 curl multi 循环和完成线程交接，其余进入 `Execute` 或流/批处理池。`StartAttempt` 先调用 `Persistence::BeginUsageAttempt`，写成功后复查租约、连接和截止时间。`FinishAttempt` 只作本地观察，`Finalize` 争取一次收尾、释放配额、入审计队列。持久化经 `Spool`（可选 WAL）、`Writer`、`WriteBatch`；HTTP 成功不保证已落库。健康、租约续期、配置轮询及可选负载采样各有独立循环。

启动进程时设 `MODELGATE_STAGE_TRACE=1` 且日志级别为 `INFO` 才追加 `request_stage` JSON 到原有异步日志。默认关闭；首次读取后固定，切换需重新启动**测试进程**。只记录 `event,request_id,attempt,stage,offset_us,duration_us`，不记录正文、租户、地址、密钥或 token 内容。只导出选定的字段，不共享完整日志。日志队列过载时可能丢样，不替代账本。不会将请求 ID 添加到指标标签。

- 时钟为进程内 `steady_clock`；`offset_us` 相对 `Connection` 写入 `HttpRequest.received_at` 的请求首字节到达时间（流水线前缀可能早于上一响应排空），`duration_us` 为区间长度，区间可能嵌套，不相加。`attempt=0` 表示请求级；正数为单次尝试或预备写入的序号，不证明发出。无观测不填 0。
- `queue` 到建立上下文，含收包和调度开销，并非纯排队等待；进入上下文之前的过期用既有池指标，不能由跟踪覆盖。`redis_admission` 包含池借用、通信与执行，不是 Redis 服务端 CPU。
- 普通带幂等键请求另计一次认领/查询区间 `claim_owner`、`claim_conflict`、`claim_processing`、`claim_completed`、`claim_unknown` 或 `claim_unavailable`（含锁等待与 SQL）；ID 为本次查询 ID，不是返回给客户端的原持有者 ID。只有确证未扣未发时才计标记区间 `refusal_recorded` 或 `refusal_unconfirmed`，后者包括未命中、超时或丢回执；不能凭跟踪授权重试。缺失事件不推定成功。
- `intent_mutex` 为取得初始客户端互斥锁；`intent_pool` 为后续找空位/条件变量等待（含重获互斥锁）；`intent_sql` 为客户端 Execute 区间，可能含连接、准备、SQL 内锁等待、提交或失败后的关闭。只有另行取得同语句证据才能讨论具体锁或刷盘；全局 fsync 增量不能分摊给特定请求。
- `upstream` 为准备调用至返回，异步含提交与完成排队。`first_content` 自 curl 传输开始，复用已有 JSON 解析，SSE 取首次非空字符串 `choices[].delta.content`，普通 JSON 在完整解析时取 `message.content`。均非首字节、首个 SSE 帧或模型实际首 token。`send_enqueue`/`send_refused` 是每个 sink 首次调用耗时，不表示 TCP 对端已收。`settlement` 包含配额 Release，不是 SQL 提交。
- 客户端独立用 `scripts/bench_usage_mix.py::measure` 从**计划发送**计时，保存 `dispatch_ms`、`elapsed_ms` 和 SSE `ttft_ms`；JSON 比对完整正文和用量，SSE 还核验分块、六个内容事件、用量和 DONE。不要跨时钟直接相减。

## 验证入口

Linux、C++17、CMake、pthread、libcurl、OpenSSL、hiredis、mysqlclient 和 nlohmann-json；Python 3.11+、redis-server/cli、mysqld/mysql、flock。只用本机临时服务与合成数据；以普通用户在仓库根目录执行。完整回归不启用可选真模型。

```bash
export GIT_OPTIONAL_LOCKS=0 PYTHONDONTWRITEBYTECODE=1
B=$(mktemp -d /tmp/mg-verify.XXXXXXXX)
L=/tmp/modelgate-verify-heavy.lock
cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release
cmake --build "$B" -j2
export MODELGATE_BIN="$B/modelgate"
flock "$L" ctest --test-dir "$B" -V --output-on-failure >"$B/ctest.log" 2>&1
# 需要逻辑 CPU 0–3；新建的 /tmp/mgmix-run.* 在第一行打印。省略 --smoke 才是长窗口。
flock "$L" python3 scripts/bench_usage_mix.py --binary "$MODELGATE_BIN" --rate 125 --seed 421 --smoke
flock "$L" python3 scripts/bench_usage_mix.py --binary "$MODELGATE_BIN" --rate 125 --seed 421 --smoke --stage-trace
flock "$L" python3 tests/bench_reader_mix.py >"$B/readers.jsonl"
g++ -std=c++17 -O2 -Iinclude -Iinclude/ModelGate tests/bench_router_replay.cpp "$B/libmodelgate_core.a" -pthread -o "$B/replay"
flock "$L" "$B/replay" >"$B/replay.csv"
```

- `integration_stage_trace`：默认关闭对照、四个批次在 MySQL 命名锁上等待、第五个在线请求等待空位、Redis 停止、上游已接收但超时。按合成标签计数派发，借响应 ID 与日志、尝试及审计对核。未派发且无尝试行不同于已写尝试的 `not_sent`。
- `integration_final` 调用 `test_quota_redis`：仅测试可执行文件链接包装 hiredis 读取，在真实成功回执被池消费前模拟丢失，核对租约、重复 ID、过期、旧释放不删除继任者。`integration_lease_transition`：双进程最后一席、续租后杀进程、停止主节点、已观测到复制的从节点手动提升、重启并指向新端口。再以私有 MySQL 触发器使响应后 UPDATE 失败，核对 WAL 持久、无部分事务、重启只补账。未证明异步复制强一致、自动切换、恰好一次推理或断电耐久。
- `send_budget` 固定 I/O 回调未执行，先预占 8 KiB 再提交 16 KiB，配置上限 16 KiB。同步 `sendRaw` 原先只等半水位，能超额；修正为还须容纳整块。异步 `trySendRaw` 原本就检查整块。`bench_reader_mix.py` 每格十个大 SSE 连接，其中 0/1/3/5 个慢读或读完头后不读；另发 100 个普通探针，比例不含探针。`send_pending_peak_bytes` 是各连接队列的最大值而非全局和，不含内核、libcurl、其它应用缓冲；没有由此保证的进程总字节上限。`Connection::updateReadInterest` 的 8/2 MiB 读暂停/恢复与发送预算不同。`handleClose` 清理并唤醒，`finishClose` 关 fd，`EventLoop` 用代际过滤旧事件；重复 fd 统计不是对所有竞态的证明。
- 默认平滑加权轮询。`UpstreamRegistry::Pick` 开启 `llama_least_load` 后，全体可选节点样本新鲜才按 `(deferred+processing+picks_since_sample)/slots + context_fraction` 选最小，平分按加权优先级；缺失/过期回退，半开探针优先。`UpdateLoad` 重置采样后派发计数，完成不递减它。`bench_router_replay.cpp` 在两台单槽 FIFO 模型上调用真实 Pick 比较两种现有策略和仅模拟器内的 `(pending+1)×服务时长 EWMA`，后者只看完成记录，初值 40 ms、更新权重 0.2。每 500 模拟毫秒采样，时间戳压缩保持新鲜、上下文项置零。每个种子 1000 个请求，批处理约 25%，长请求概率在线 12%、批处理 70%，异构节点额外减速并有随机停顿；无拒绝、无重试、最终排空。比较两类 200 ms 内完成数和 P99，不是实际 GPU 或网关吞吐。

## 手工复验步骤

1. 先手算上界，再在临时构建目录执行 `ctest -R '^send_budget$' -V`，解释为何已有 8192 字节即使已到半水位仍不能再加 16384。可自行补一组 24 KiB 上限的恰好容纳/差 1 字节测试。
2. 从 `integration_stage_trace` 的每个 ID 画偏移时间线，说明哪个是槽等待、哪个是 SQL 内部等待，并核对 503 无派发、504 一次派发但不退款、正常确认用量。不能把 `unknown` 算成成功、零消耗或可安全重发。
3. 固定种子独立复跑路由回放，核对各策略到达序列相等；按在线与批处理分别给出分母、尾延迟、超时数。若只有模拟收益或一类用户退化，不能据此切换默认路由。
