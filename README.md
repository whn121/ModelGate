# ModelGate

ModelGate 是一个 C++17 模型接入和流量治理网关。业务服务通过 OpenAI-compatible HTTP API 使用逻辑模型，上游地址和凭证由网关管理。

它负责 Agent 鉴权与 API Key、模型 ACL、逻辑模型路由、多上游 JSON/SSE 转发、RPM/TPM 和并发租约、熔断与健康检查、MySQL 配置持久化、WAL 审计和指标。模型推理由独立 llama.cpp 等上游提供，网关不下载权重、不启动推理服务。

## 架构

```text
Client / Agent
      |
      v
ModelGate
  HTTP parser -> RequestContext -> auth -> quota -> router
      |                                   |
      |                                   +-- Redis: shared RPM/TPM/concurrency leases
      +-- libcurl -> model service
      |
      +-- MySQL: identities/config/audit/usage
```

网络层以 epoll/Reactor、EventLoop、Connection、Buffer 和 IoThreadPool 处理收发；普通请求、管理请求与 SSE 分别使用独立的 WorkThreadPool 实例。ModelGateService 负责请求生命周期，TrafficController 管理配额和租约，Persistence 负责配置与审计。详细关系见 [架构说明](docs/ARCHITECTURE.md)。

## 功能

- OpenAI-compatible `/v1/chat/completions`，支持非流式和 SSE。
- 入站 Agent key 与上游 key 分离；SHA-256 摘要、模型 ACL、轮换、禁用和过期。
- 多模型、多上游轮询；健康检查、摘除、恢复和断路状态。
- 非流式完整响应；SSE 逐块转发，客户端断开时取消上游。
- 启动配置和动态配置快照；配置版本、乐观锁和回滚。
- Redis Lua 三维令牌桶（RPM/TPM）与并发租约、非阻塞连接池和续租。
- MySQL 身份、配置、审计和 usage 持久化；可选本地审计 WAL。
- 绝对接收/请求截止、SSE 有界背压、Prometheus 指标、请求 ID 终态日志和审计关联。

## 构建

Ubuntu 24.04 依赖：

```bash
sudo apt-get install -y build-essential cmake libcurl4-openssl-dev \
  nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev \
  redis-server mysql-server
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

如果只跑基础单元测试，Redis 和 MySQL 可以不启动；完整集成测试需要本地 Redis 7 和 MySQL 8。

## 运行

默认示例开启了 Agent 认证：

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
./build/modelgate --config=config/modelgate.example.json
```

示例配置里的 `agents` 为空。第一次使用要通过管理 API 创建 Agent 和 key，然后才能调用 `/v1/chat/completions`。接口和示例见 [docs/API.md](docs/API.md)。

在上述网关运行后，另开终端并传入同一个 `MODELGATE_ADMIN_KEY`。以下示例使用已配置的 `local-model-a`，要求对应上游已启动且模型 alias 一致；重复运行会创建新的演示 Agent，密钥仅留在 Python 进程内：

```bash
python3 - <<'PY'
import json, os, uuid, urllib.request
base = os.environ.get('MODELGATE_URL', 'http://127.0.0.1:8080')
admin_key = os.environ['MODELGATE_ADMIN_KEY']
def call(path, method='GET', body=None, key=admin_key, headers=None):
    h = {'Authorization': 'Bearer ' + key, 'Content-Type': 'application/json'}
    h.update(headers or {})
    data = None if body is None else json.dumps(body).encode()
    return urllib.request.urlopen(urllib.request.Request(base + path, data, h, method=method), timeout=70)
def read(path):
    with call(path) as response:
        return json.load(response)
def write(path, body):
    version = read('/admin/status')['version']
    with call(path, 'POST', body, headers={'If-Match': str(version)}) as response:
        return json.load(response)
print('status:', read('/admin/status')['version'])
agent = 'demo-' + uuid.uuid4().hex[:8]
write('/admin/agents', {'agent_id': agent, 'models': ['local-model-a'],
                      'limits': {'rpm': 0, 'tpm': 0, 'concurrency': 2}})
key = write('/admin/agents/' + agent + '/keys', {})['api_key']
body = {'model': 'local-model-a', 'messages': [{'role': 'user', 'content': '你好'}], 'max_tokens': 64}
with call('/v1/chat/completions', 'POST', body, key) as response:
    print('request:', response.headers.get('X-Request-Id'), 'upstream:', response.headers.get('X-ModelGate-Upstream'))
    print(response.read().decode())
with call('/v1/chat/completions', 'POST', dict(body, stream=True), key) as response:
    for line in response:
        print(line.decode().rstrip(), flush=True)
with call('/metrics') as response:
    print(response.read().decode())
PY
```

动态注册双上游、熔断恢复、TPM/并发和审计演示统一使用下面的真实模型脚本，完整手工接口见 [API.md](docs/API.md)。

快速查看 Mock 转发、SSE 和指标，可以直接运行：

```bash
python3 scripts/demo_modelgate.py
```

这个脚本使用临时的匿名配置和三个 test double，不代表真实模型。

## 配置

- `config/modelgate.example.json`：默认示例，认证开启，Redis/MySQL 关闭。
- `config/modelgate.demo.json`：本地匿名 Mock 演示。
- `config/modelgate.compose.json`：Compose 全栈配置。

上游需要兼容 chat/completions JSON/SSE 及 models 健康探测接口（HTTP 子集见 [API](docs/API.md)）。逻辑模型名称不会被改写，上游模型 ID/alias 必须与之匹配：

```json
{
  "name": "local-a-1",
  "model": "local-model-a",
  "base_url": "http://127.0.0.1:18081/v1",
  "timeout_ms": 30000,
  "enabled": true
}
```

Redis、MySQL、WAL 和动态配置字段见 [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md)。

## 测试

```bash
ctest --test-dir build --output-on-failure
```

默认包含 HTTP parser、路由、配置、配额、WAL、deadline、MySQL 持久化和 Redis/治理集成测试。测试列表和手动测试命令见 [docs/TESTING.md](docs/TESTING.md)。

## 真实模型面试演示

```bash
export MODELGATE_LLAMA_SERVER="/your/llama.cpp/build/bin/llama-server"
export MODELGATE_GGUF="/your/models/qwen2.5-0.5b-instruct-q4_k_m.gguf"
export MODELGATE_BIN="$PWD/build/modelgate"
python3 -B scripts/demo_real_model.py --with-databases --output /tmp/modelgate-demo.json
```

脚本展示真实回答、逐字 SSE、动态模型/Agent/Key、双上游轮询、RPM/TPM/并发限制、OPEN 熔断/切换/重启恢复、MySQL 审计和 Key 禁用。密钥不打印；全部子进程和临时数据库退出后清理。细节见 [DEMO.md](docs/DEMO.md)。ModelGate 本身不下载权重或启动推理服务。

## 验收记录

功能收口阶段的 Release、ASan/UBSan、TSan 兼容运行与真实模型记录见 [FINAL_VALIDATION](docs/FINAL_VALIDATION.md)，默认 TSan 内存映射失败也保留。当前工程清理后的构建、完整回归、真实模型重跑和发布说明见 [CLEANUP](docs/CLEANUP.md)。性能数据是本机短样本端到端测量，不代表生产容量。

## 文档

- [架构与线程模型](docs/ARCHITECTURE.md)
- [HTTP API](docs/API.md)
- [部署和依赖](docs/DEPLOYMENT.md)
- [测试](docs/TESTING.md)
- [最终工程清理与发布](docs/CLEANUP.md)
- [最终审计与设计边界](docs/FINAL_AUDIT.md)
- [最终修改清单](docs/FINAL_CHANGES.md)
- [最终实际验收与失败记录](docs/FINAL_VALIDATION.md)
- [同机修复前后性能矩阵](docs/PERFORMANCE.md)
- [一页项目展示](docs/PROJECT_SHOWCASE.md)
- [源码面试深挖题库](docs/INTERVIEW_DEEP_DIVE.md)
- [历史真实模型验收](docs/REAL_MODEL_ACCEPTANCE.md)

## 边界

- 只支持 HTTP/1.0、HTTP/1.1 和 `Content-Length` 上传；每连接一个请求，响应 `Connection: close`。
- 不提供内置 TLS，部署时由 Nginx/负载均衡器终止 TLS。
- RPM/TPM 采用连续令牌桶；RPM 默认突发容量 1，可用 `traffic.rpm_burst` 调整，0 限额表示关闭。桶是平均速率+显式突发，不是严格滑动 60 秒上限。
- TPM 是准入预留，不是 tokenizer 计算出的硬上限；实际 usage 可形成欠账，没有 usage 不退款。
- `receive_timeout_ms` 默认 10000；`request_timeout_ms` 从首字节计算，整个响应发送截止仅额外固定 100ms 收尾宽限。同步 MySQL/fsync 与远端取消不是硬实时中断。
- 配置 JSON 是权威，实体表为同事务投影；配置总量最多 2MiB。撤权跨实例依赖 Poll，失联节点继续旧快照。
- 老固定窗口版本与当前桶版本应停机统一升级；不支持混跑共享配额。
- Redis/MySQL 客户端没有内置 TLS、Sentinel/Cluster 自动发现。
- 审计 WAL 默认关闭；开启后 API 不等待 fsync，进程崩溃仍可能丢失未刷盘队列。
- 真实模型验收只覆盖本机 0.5B 模型，生产容量、多机网络和计费边界未验证。
