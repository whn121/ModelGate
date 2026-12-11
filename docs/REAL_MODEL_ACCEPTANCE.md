# 真实模型验收

日期：2026-12-10  
环境：WSL2 Ubuntu 24.04，本机回环

## 运行对象

```text
llama-server: /home/whn/src/llama.cpp/build/bin/llama-server
模型: /home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf
别名: qwen2.5-0.5b-instruct
上游: 127.0.0.1:19081, 127.0.0.1:19082
网关: 127.0.0.1:19090
```

网关使用 Agent 认证，模型来自真实 llama.cpp 进程，不是 echo test double。

## 结果

非流式：

```text
POST /v1/chat/completions -> 200
upstream: qwen-real-1 或 qwen-real-2
content: "你好"
```

SSE：

```text
200 text/event-stream; charset=utf-8
Transfer-Encoding: chunked
delta.content 逐块返回
[DONE] 存在
```

真实进程故障：

```text
kill 19081 -> healthy=1，请求走 19082
kill 19082 -> healthy=0，503 NO_HEALTHY_UPSTREAM
重启 19082 -> healthy=1，请求恢复 200
```

客户端断开：

```text
读到第一块 SSE 后关闭客户端
网关 health 仍为 200，active 归零
```

## 不能声称的内容

- 0.5B CPU 模型的延迟不是生产模型 TTFT/QPS。
- 没有做真实上游 429/500/502/503/504 注入；这些路径由 test double 覆盖。
- 没有做多机网络、生产容量和计费边界验证。
- 真实模型只验证了本机单机；生产部署仍需单独验收。
