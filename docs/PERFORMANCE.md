# ModelGate Performance — Local Test Double

## 口径

这是 **ModelGate + 本地 OpenAI 兼容 test double** 的工程基准，不是真实模型吞吐。

- 环境：WSL2 Ubuntu 24.04，本机回环；
- 上游：`scripts/echo_upstream.py`，固定 JSON，不做模型推理；
- 请求：`POST /v1/chat/completions`，非流式；
- 并发：100 请求 / 8 并发；
- 目标模型：`local-model-a`。

## 结果

```json
{
  "tasks": 100,
  "concurrency": 8,
  "wall_sec": 0.042,
  "qps": 2368.94,
  "success": 100,
  "failed": 0,
  "p50_ms": 2.8,
  "p95_ms": 4.3,
  "p99_ms": 6.9,
  "mean_ms": 3.0,
  "upstream": "local test double, not a real model"
}
```

## 解释

这组数据主要证明：

- HTTP 解析、路由、libcurl 转发、指标路径没有明显阻塞；
- 8 并发下 100 个请求全部成功；
- 不是模型延迟，也不是生产 QPS。

不能把 `2368 QPS` 写进简历当作模型网关吞吐。真实模型服务的延迟由上游模型决定。

## 复现

```bash
# 终端 1
python3 scripts/echo_upstream.py --port=18081

# 终端 2
./build/modelgate --config=config/modelgate.example.json --port=18090

# 终端 3
python3 scripts/bench_modelgate.py --port=18090 --model=local-model-a \
  --tasks=100 --concurrency=8
```

## 未测试

- 真实模型 QPS/TTFT；
- 长时间稳定性；
- CPU/内存曲线；
- 多机/生产网络；
- 流式并发基准。
