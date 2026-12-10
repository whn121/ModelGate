# 最终交付

> 以下保留第一轮交付记录。第二轮改变的并发、WAL、队列、配置同步和认证语义以 [第二轮文档](round2/README.md) 为准；第一轮原始验证输出继续保留。

基线提交：`63137ae`（main），实施开始时工作区干净。源码、测试、配置、迁移、部署资源及本次实测证据一起提交；不重写历史、不含生产密钥。

交付 ZIP：仓库 dist/ModelGate-final.zip，旁边提供 .zip.sha256。ZIP 根目录 ModelGate/，包含完整 Git 跟踪源码、配置、迁移、测试、文档，以及 bin/modelgate-linux-x86_64。二进制来自本次独立 clean Release 构建，动态库要求见 docs/validation/environment.txt；建议其他发行版自行 CMake 构建。

最终完整提交号、从基线起的提交记录、修改文件清单和每个归档文件 SHA-256 在包内 **DELIVERY_MANIFEST.json**。该 manifest 在提交后生成，因此准确包含归档自身对应的源码提交号，避免在同一个 Git 提交文件内自引用提交哈希。

复现归档：

```bash
python3 scripts/package.py --binary /tmp/modelgate-final-clean/modelgate \
  --output dist/ModelGate-final.zip
(cd dist && sha256sum -c ModelGate-final.zip.sha256)
unzip dist/ModelGate-final.zip -d /tmp/modelgate-delivery
```

脚本要求工作区干净，通过 git archive 排除 .git、旧 build、日志、缓存、临时测试库、模型权重、软件安装目录和 dist 自身；保留 docs/validation 的文本证据。没有删除原仓库旧 build 等用户本地资产，仅排除出交付包。

实现提交：`a605924`，后续提交仅补充交付验证/文档。完整最终提交记录由包内 manifest 给出。逐文件修改状态另见 [CHANGED_FILES.md](CHANGED_FILES.md)。

主要修改范围：

| 模块 | 交付变化 |
|---|---|
| ModelGateService | 统一 Process/Execute/Finalize、认证/ACL、管理 API、快照/version/rollback、SSE 独立执行、指标 |
| RequestContext | request_id、生命周期、取消、deadline、usage、原子唯一终态；随机 ID/摘要 |
| TrafficController | 原子多维本地/Redis 配额、Lua 租约、TTL/续租/幂等释放、故障拒绝、实际 usage 结算 |
| Persistence + migration | MySQL 控制配置/实体、异步有界事务审计/usage、参数化查询、重连/丢弃/排空 |
| UpstreamClient/Registry | 有界响应、超时/progress取消、SSE usage/DONE、脱敏错误、安全重试边界、断路器 |
| Connection/EventLoop/Server | 发送前预留与高低水位背压、响应结束关闭、取消、fd generation、停机先排空 SSE 再销毁 IO |
| Thread pools/Logger | 有界容量、SSE隔离、队列/worker指标、原子连接上限、日志路径和级别 |
| HTTP/config | 关键头/行结束符/413、类型/整数溢出校验、完整示例、认证默认开启 |
| tests | 保留既有用例、新增真实双实例 Redis/MySQL、故障/短负载、持久化幂等和失败、真实模型及 sanitizer |
| build/deploy/docs | CMake依赖/可选sanitizer、CI、Dockerfile/Compose、审查/架构/API/部署/测试/性能/交付文档 |

本次交付保留已知边界，见 TEST_REPORT 的“尚不能证明”部分：TPM为预算预留结算、审计内存队列可能丢失、配置最终一致、Compose未启动验收、生产容量/长稳/远程TLS/HA和TSan未验证。ZIP 和 Git 完整不表示这些限制已经消失。
