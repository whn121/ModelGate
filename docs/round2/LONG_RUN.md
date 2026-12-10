# 一小时实际长稳

要求时长3600秒，实际连续负载 **3600.197秒**，完成后继续等待业务/审计排空。运行环境与Redis前后矩阵一致的本机WSL2，但长稳不是容量压测：两独立网关进程、真实Redis7/MySQL8、明确的Python Mock推理、普通请求和SSE与慢读/主动断开并行，后台每60秒采样RSS/运行状态。

二进制SHA-256：`221f367aa733031fc46dda513110f8dd5a1057663681c19fa9456bfc20c5ad20`，与最终clean-first构建和交付二进制一致。过程中服务实现没有变化。

| 项目 | 实测 |
|---|---:|
| 普通请求200 | 70186 |
| SSE200且完整DONE | 27324 |
| 慢读/主动断开 | 6184 |
| Redis停机期间普通503 | 20 |
| Redis停机期间SSE503 | 10 |
| SSE丢DONE | 0 |
| 样本成功request_id最终在MySQL各一条 | 100 |
| A RSS开始/峰值/最后采样 KiB | 16064/17764/17764 |
| B RSS开始/峰值/最后采样 KiB | 15868/17560/17560 |

故障注入（实测单调时钟相对秒）：

- 1200.415s：Redis，stop 1s and restart; state intentionally not persisted。
- 2400.019s：MySQL，stop 2s and restart same datadir。

脚本中1s/2s指显式等待，不包括数据库/Redis自身停止与重新就绪的耗时，实际不可用窗口可能更长。

最终两实例状态：

| 实例 | active/leases | WAL durable/checkpoint | 审计写入 | dropped | wal_pending/内存queue | config stale |
|---|---|---|---:|---:|---|---|
| A | 0/0 | 54954/54954 | 54954 | 0 | 0/0 | False |
| B | 0/0 | 48770/48770 | 48770 | 0 | 0/0 | False |

Redis停止重启故意不持久化状态，故障期间503属于deny预期结果；这不证明Redis恢复后能够重建旧配额。MySQL停止后WAL持续追加，数据库恢复后checkpoint追赶并最终排空，审计丢弃为0；此处的“0丢弃”仅指本轮有限负载实际观察，不覆盖SIGKILL前尚未刷盘内存的理论丢失窗口。

原始完整报告[soak-3600.json](validation/soak-3600.json)，逐分钟实际输出[soak-3600.txt](validation/soak-3600.txt)。初版试跑约十分钟因发现MySQL并发首次初始化风险主动停止，不计入该3600秒，保留为soak-interrupted-before-mysql-init-fix.txt。最终实现修复后重新从0计时。

限制：真实模型本轮单独验收；一小时长稳使用Mock推理，未声称真实大模型或生产吞吐。没有真实磁盘断电、跨机器网络、HA切换或数千SSE容量证明。RSS一分钟采样不代表任意瞬时内存上界；发送链路容量另由慢客户端故障测试验证。
