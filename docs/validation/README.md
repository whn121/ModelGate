# 验收证据

- [本轮容量、账本与观测验收](../GATEWAY_VALIDATION.md)：固定负载协议、复跑命令及结果汇总。
- [早期流量隔离](../GATEWAY_TRAFFIC_EXPERIMENT.md)、[异步传输](../ASYNC_STREAM_TRANSPORT.md)、[租户与账本](../TENANT_PLATFORM.md)：各自标明当时的工作树与实验边界。
- [历史性能矩阵](../PERFORMANCE.md)、[历史验收](../FINAL_VALIDATION.md)：保留历史报告，不视为当前提交的性能结论。

## 本机历史附件

旧轮次 `engineering-20261212` 和 `performance-freeze` 的大型原始样本、源码差异和诊断包仅保留在原工作区 `build/local-evidence/`，不随源码发布。历史报告中这两类路径指向当时的运行产物；克隆仓库不包含它们。当前验收不依赖这些文件。

本轮原始数据、校验和与补丁位于同一归档目录下的 "final-gateway"；早期异步、流量和账本实验的原始样本也在该目录下各自的子目录。公开源码仓库不附新增的运行文件；报告中的命令可重新生成样本。
