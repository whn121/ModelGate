# ModelGate

C++17 多租户 LLM API 网关。它面向实时助手与离线评测共用模型服务的场景：离线任务不能占光共享并发，慢客户端不应卡住其他流，网关丢失最终用量时不能把它记成零。**ModelGate 接入推理服务，不执行模型推理。**

已运行的推理端点可通过版本化配置接入、禁用和恢复；同一逻辑模型内按健康可用端点加权轮询，可用 `served_model` 指定真正发送给上游的模型名。这里管理的是网关路由，不是模型部署。

## 两个工程问题

- **流量隔离。** 在线和离线按已认证租户分级；Redis Lua 管理跨副本并发租约和 Token 预算；可为离线流量单独设置 TPM 上限，离线 JSON 有独立工作池。异步 SSE 使用 libcurl multi，在发送预算不足时暂停受影响的流。同步仍是默认配置。
- **调用与账本。** 开启用量账本时，调用模型前先写 MySQL 意图；终态区分已确认、未知和未发送。可选 WAL 支持终态重放，本地结算幂等不等于上游调用恰好一次。

**本机双网关对照：** 同时有离线长流和慢读时，启用离线准入保护让短 JSON、SSE 完整数各从 0/189 到 189/189，代价是每轮拒绝 4/8 条背景流。另一组 12 秒对照中，修复异步暂停下的忙轮询，双网关合计从 24.33–24.71 CPU 秒降到 1.15 CPU 秒，在线短请求完整数未下降。

[本轮复验](docs/RELEASE_VALIDATION.md)记录控制台、真实模型与配额对照。
[容量、背压与账本验收](docs/GATEWAY_VALIDATION.md)给出复现命令、前后对照、失败样本和已知限制。[较早的隔离对照](docs/GATEWAY_TRAFFIC_EXPERIMENT.md)分别演示共享并发耗尽和一个慢读客户端卡住同步 SSE 工作线程，不是生产吞吐数据。

[项目讲解](docs/PROJECT_SHOWCASE.md)从两个故障场景串起源码和验证；[代码来源与贡献边界](PROVENANCE.md)区分复用底座、网关实现和工具辅助。

## 构建和试跑

Ubuntu 24.04 / WSL：

```bash
sudo apt-get install -y build-essential cmake python3 libcurl4-openssl-dev \
  nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
python3 -B scripts/demo_modelgate.py
```

演示使用本机 Mock，不下载权重。需要调用真实模型时，先启动独立上游，用 `config/modelgate.example.json` 配置其地址和模型 alias。示例开启认证但没有预置租户，通过管理接口创建租户和 Key：

```bash
export MODELGATE_ADMIN_KEY="$(openssl rand -hex 32)"
./build/modelgate --config=config/modelgate.example.json
```

启动后打开本机 `/console`，输入管理密钥查看实际运行指标和配置；可操作演示见[管理控制台](docs/CONSOLE.md)。

接口见 [API](docs/API.md)，环境变量、Redis/MySQL、数据库迁移和异步 SSE 配置见[部署](docs/DEPLOYMENT.md)。本地 llama.cpp 演示见[真实模型演示](docs/DEMO.md)。

## 复现

```bash
# 全套集成回归还需 redis-server、redis-cli、mysqld 和 mysql。
ctest --test-dir build --output-on-failure
# 组合容量测试只需 Redis；不启用 MySQL，不访问真实模型。
python3 -B tests/gateway_capacity.py --binary build/modelgate --output build/capacity.jsonl
```

集成测试使用临时数据目录，不修改系统数据库。详细测试入口见[测试说明](docs/TESTING.md)。线程模型见[架构](docs/ARCHITECTURE.md)，计量语义见[租户与用量账本](docs/TENANT_PLATFORM.md)，历史实验见[证据索引](docs/validation/README.md)。

## 使用边界

- 下游只支持 HTTP/1.x、`Content-Length` 请求和短连接；TLS 由部署层终止。
- 离线并发保留不等于端到端优先级。`traffic.batch_tpm_limit` 是离线额外上限（默认关闭），不隔离全局 RPM，也不是在线独占令牌池。Token 预留不是 tokenizer 硬上限。
- Redis 续租按单条回复确认；未确认的租约不继续使用。批次误取消已修复；[一次短租约失效与 Redis 墙钟跳变吻合](docs/GATEWAY_VALIDATION.md#混合故障与容量复核)，不据此概括所有历史失败。
- WAL 不让 HTTP 响应等待刷盘。崩溃可能丢失仍在内存队列里的终态；不能把本地用量汇总当成供应商账单。
- 管理接口面向可信管理员；租户授权、配额和准入不等于生产安全隔离。Redis/MySQL 客户端没有 TLS，Redis 不支持 Sentinel/Cluster 自动发现。
- 容量与故障数字来自受控实验，不代表生产 SLO，也不覆盖真实断电或跨机部署。
