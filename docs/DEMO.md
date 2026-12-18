# 真实模型演示

主演示会启动独立 llama.cpp 服务和独立 ModelGate，再通过管理 API 完成注册、模型绑定、Agent/Key 创建及调用。ModelGate 进程本身不会启动推理服务、下载权重或管理 GPU。脚本只是本地演示编排器，没有 Web 控制台。

## 准备

按 README 构建。准备已有的 llama.cpp `llama-server` 和真实 GGUF（推荐 CPU 可运行的 Qwen2.5-0.5B Q4_K_M）；不把权重放进发布包。全栈演示还需 redis-server、redis-cli、mysqld、mysql，脚本使用独立临时目录/随机端口/私有 Unix socket，不连接系统 MySQL。

```bash
export MODELGATE_BIN="$PWD/build/local-main-release/modelgate"
export MODELGATE_LLAMA_SERVER="/your/llama.cpp/build/bin/llama-server"
export MODELGATE_GGUF="/your/models/qwen2.5-0.5b-instruct-q4_k_m.gguf"
python3 -B scripts/demo_real_model.py --with-databases --output /tmp/modelgate-demo.json
```

无环境变量或文件缺失会明确报错，绝不自动切换 Mock。默认两个真实模型进程；内存不足可加 `--instances 1`，该模式不演示双上游切换。去掉 `--with-databases` 可先看单进程本地配额和真实生成，脚本会明确提示 MySQL 审计 NOT RUN，不把该模式当全栈验收。

## 现场顺序与可见结果

| 顺序 | 操作与预期输出 | 讲解重点 |
|---|---|---|
| 1 | 独立 llama.cpp services ready；ModelGate started，版本 1 | 推理服务与网关职责分离 |
| 2 | 管理接口动态注册 real-0/real-1，创建逻辑模型 m、Agent interview、生成 key | 写配置有 If-Match，输出仅 key_id，不显示密钥 |
| 3 | Agent Key 调用 JSON；打印真实回答、X-Request-Id、upstream、usage | 原文来自模型，不是 echo；管理员 key 不可当 Agent key |
| 4 | `REAL SSE answer:` 后逐字出现内容；最终 usage 和 DONE | 生成期间转发，收集 usage；HTTP 200 后失败语义不同 |
| 5 | routes 显示 real-0/real-1 | 逻辑模型到多上游的轮询 |
| 6 | RPM=1/burst=1：首次成功、下一次 429 | 额度按连续补充，不在整分钟归零 |
| 7 | TPM=128：预算 129 拒绝；预留 128 后按真实 usage 结算；下一次预留 128 被拒绝 | 预算不是 tokenizer；低报可能欠账，没有 usage 保留预算 |
| 8 | 并发=1：持有真实 SSE 时第二请求 429；中途断开后 active=0 | lease 与取消传播，非只测函数返回值 |
| 9 | 停 real-0，更新路由快照后真实连接拒绝；OPEN、tried=2、real-1 完成 | 连接前安全重试；不是输出后重新生成 |
| 10 | 重启 real-0，等健康探测/半开恢复，routes 再包含两者 | 主动健康与断路状态分离 |
| 11 | MySQL audit 与首个请求 ID/usage 对应，WAL 状态和限流指标可见 | 异步落库，有明确的查询等待与丢失边界 |
| 12 | 禁用 Key；下一调用 401；脚本清理全部子进程 | 单实例新请求立即失效，多实例需等待传播 |

脚本成功退出前断言关键业务结果；`--output` 保存不含 key/env/config 的 JSON 证据。stdout 也会打印真实回答，适合现场展示；不是只有 PASS。退出/异常时逆序 terminate/wait，超时 kill/wait，TemporaryDirectory 删除私有临时资源。

功能收口阶段记录见 [FINAL_VALIDATION.md](FINAL_VALIDATION.md)，清理后的重跑见 [CLEANUP.md](CLEANUP.md)。0.5B CPU 模型的回答质量和缓存/延迟不能外推生产容量。

## 端点禁用与配置回滚验收

`real_model` 会启动两个本机 llama.cpp 进程，验证版本化禁用后的 JSON/SSE 只走剩余端点，回滚后两个端点恢复可选；另验证进程退出后的健康摘除。这个用例用同一份 GGUF 的两个进程，不是双引擎兼容或灰度发布测试：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DMODELGATE_REAL_MODEL_TEST=ON
cmake --build build -j
ctest --test-dir build --output-on-failure -R '^real_model$'
```

沿用上方 `MODELGATE_LLAMA_SERVER` 和 `MODELGATE_GGUF`。动态注册演示仍用 `demo_real_model.py`，不要把它与该回归的初始双端点配置混为一谈。

## 失败恢复

- 启动失败：确认二进制和 GGUF 路径、系统运行库、`llama-server --help`；脚本错误时输出模型日志末尾，不输出密钥。
- 内存不足：`--instances 1`，并明确双上游演示未执行；不要将 Mock 伪装成第二个真实模型。
- MySQL 初始化失败：检查 mysqld/mysql 可执行文件与磁盘空间；使用普通用户运行，不修改或删除系统数据目录。
- 端口冲突：脚本重新运行会重新分配随机端口；启动竞态会明确报错，不残留后台进程。
- 首次模型加载慢：给 `/v1/models` 最多 90 秒；恢复也等真实 readiness。模型不支持 OpenAI-compatible chat 时换兼容上游，不能假造 usage。
- 需要人工检查：先按 [API.md](API.md) 启动持久实例，使用自己的 `MODELGATE_ADMIN_KEY`。脚本资源是一次性演示，成功结束后不会留下可继续 curl 的服务。

## Mock 并发演示

按 README 构建后，在项目根目录运行：

```bash
python3 -B scripts/demo_modelgate.py
```

**一分钟讲解**：“离线评测和用户聊天用的是同一个模型入口。我们给网关开两个并发槽位，离线评测最多占一个。先让第一条评测在上游等着，这时再提交一条评测，网关返回 `429 BATCH_SHARED_LIMIT`。紧接着发一条在线聊天，它用剩下的槽位，拿到 `200`。聊天收到响应后，我们才放行首条评测，并看到槽位归还。”

**读这一条用例**：从 [show_isolation](../scripts/demo_modelgate.py#L40) 开始。Mock 用事件暂停首条离线请求，脚本读取网关 `/metrics` 的 `modelgate_active_leases` 和 `modelgate_batch_admission_inflight`，确认它已经到上游并占用了并发。脚本从实际 HTTP 响应读取状态码、拒绝原因和在线响应体，确认在线完成时离线仍在运行。放行离线请求后再检查两项指标归零。任一关键检查失败都会以非零状态退出。

演示验证单实例本地并发准入。真实模型的接入和生成见上文，多副本共用 Redis 配额见 `integration_tenant_platform`，Token 额度保护见 `integration_batch_tpm`。完整回归入口见 [测试指南](TESTING.md)。

### 路由、SSE 与故障回归

```bash
python3 -B scripts/demo_modelgate.py --smoke
ctest --test-dir build/local-main-release -R 'integration_(faults|failover|round2|final)' -V
```

`--smoke` 查看健康检查、两种模型的普通路由、一条完整 SSE 和 `/metrics` 样本。下方 CTest 用可控 fixture 验证异常 HTTP、慢读大流、Redis/MySQL 故障和 WAL 崩溃恢复。`integration_final` 可能等待接近一分钟以跨过 Redis TIME 的自然分钟边界。
