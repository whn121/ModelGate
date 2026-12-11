# 本次真实模型验收

2026-12-10，Linux WSL2 本机回环。实际启动两个 llama.cpp 进程，读取真实 GGUF，非 Mock：

- llama-server：`/home/whn/src/llama.cpp/build/bin/llama-server`
- GGUF：`/home/whn/models/qwen2.5-0.5b-instruct-q4_k_m.gguf`
- 别名 m，CPU 2 线程/进程，context 2048，parallel 1；网关入站开启 Agent 认证。
- 工具版本与链接环境见 [environment.txt](validation/environment.txt)。

最终 Release 验收 real_model 通过，实际输出见 [release-tests.txt](validation/release-tests.txt)：

| 检查 | 实际结果 |
|---|---|
| 授权模型列表 | 200，含 m |
| 连续 3 次非流式 | 200，up-a/up-b/up-a，返回真实 content |
| usage | prompt_tokens=30；completion_tokens=16/10/10；total_tokens=46/40/40 |
| SSE | 真实 delta、final usage、上游 [DONE] 均观察到 |
| 故障切换 | 停止第一个 llama 进程，健康摘除后由 up-b 返回 200 |
| 客户端断开 | 读取开头 64 字节后关闭，active_requests 回到 0 |

脚本位于 [real_model.py](../tests/real_model.py)，会独立启动和清理子进程，缺少真实模型即失败。默认 ctest 不启用，需 MODELGATE_REAL_MODEL_TEST=ON。

这不是生产模型服务验收，也不证明大模型吞吐/质量、真实 429/5xx 或计费边界。429/5xx、长流中断和不安全重试测试来自明确的测试替身。真实模型与真实 Redis/MySQL 分别验收，没有将三者合在同一长稳生产拓扑中运行；补齐需指定真实服务/负载与长期运行环境。

历史 2026-12-09 的旧提交验收可通过 Git 历史查阅，不据此证明本次实现。
