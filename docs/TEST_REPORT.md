# 本次验收报告

> 以下保留第一轮测试记录。第二轮改变的并发、WAL、队列、配置同步和认证语义以 [第二轮文档](round2/README.md) 为准；第一轮原始验证输出继续保留。

日期：2026-12-10；审查基线 main/63137ae，开始时工作区干净。未覆盖用户已有未提交修改。真实测试、模拟推理及未验证内容按下表分开。

| 项目 | 实际结果与证据 |
|---|---|
| 基线干净构建 | /tmp/modelgate-baseline 重新 CMake/编译，8/8 原有测试通过；沙箱首次禁止 Socket，获准后执行实际本机网络测试 |
| 最终干净构建 | 独立 /tmp/modelgate-final-clean，Release，clean-first 全量编译；[configure](validation/clean-configure.txt)、[build](validation/clean-build.txt)，无编译警告 |
| 最终完整回归 | **13/13 通过**，48.96 秒，含真实模型；[完整逐项输出](validation/release-tests.txt) |
| 单元/组件 | HTTP parser、router、config、traffic、persistence_queue 5 项通过；含非法/重复头、半包、413、配置类型/溢出、原子扣款、重复释放、TTL/旧 ID、断路器和 CAS 终态 |
| HTTP/转发集成 | stream/quota/failover/bind/CLI 5 项既有测试保留并通过，按新认证/usage/重试语义调整，未删除有意义测试 |
| 故障/短负载 | integration_faults 通过；响应超限、整体超时、429/5xx、Retry-After、不安全 POST 不重试、FIN 取消、慢读、SSE 无 DONE、中途错误、有界队列、停机 |
| Redis 真实服务 | Redis 7.0.15 本机进程；真实 Lua 多维准入/结算/释放/续租/过期/故障拒绝/恢复，通过 |
| 多实例 | **两个独立 ModelGate OS 进程**，共用真实 Redis/MySQL；共享 RPM/TPM/并发、竞争、客户端断开、SIGKILL/TTL、旧 ID/重复释放，通过；不是单实例模拟 |
| MySQL 真实服务 | MySQL 8.0.46，在临时 datadir 初始化，Unix socket/skip-networking；身份/摘要、配置/回滚、审计/usage、查询/分页、事务批次、幂等、故障恢复、队列满/丢弃/关闭排空通过 |
| 热更新 | If-Match 冲突与无效更新拒绝；新请求被禁用模型拒绝，已开始 SSE 用旧快照完成；多实例传播与重启恢复通过 |
| 真实模型 | 本机两个真实 llama.cpp + Qwen2.5-0.5B GGUF；模型列表、连续非流式、真实 SSE/usage/DONE、上游进程故障、客户端断开通过；[模型报告](REAL_MODEL_ACCEPTANCE.md) |
| ASan/UBSan | Debug + address,undefined；**12/12 通过**，49.11 秒，含真实 Redis/MySQL/双实例/故障；[构建](validation/sanitizer-build.txt)、[输出](validation/sanitizer-tests.txt)，无 sanitizer 诊断。该套未再运行真实模型测试 |
| 静态检查 | clang-tidy-18 对 ModelGateService/Persistence/TrafficController/Connection 执行 clang-analyzer 和 use-after-move 检查；无项目源码诊断，6 条非用户头文件警告被工具过滤；[输出](validation/static-analysis.txt) |
| 归档独立运行 | 从源码提交 a605924 的 ZIP 解压后独立 CMake/Release 编译；解压源码组件回归 5/5 通过，归档内二进制完成 Mock 模型列表、JSON/SSE、指标演示；逐文件 SHA-256 验证通过。后续仅文档提交，源码/二进制不变。见 validation/archive-*.txt |
| Python/补丁 | py_compile 与 git diff --check 通过 |
| 压力测量 | 短测实际 QPS/P50/P95/P99、SSE 8 并发、慢客户端 RSS/发送峰值、Redis 12 请求竞争、启用持久化的延迟比较；[性能报告](PERFORMANCE.md)，不声称生产容量 |
| Compose | 提供配置/Dockerfile；本机 docker 缺少 compose 子命令，**容器镜像构建和 Compose 启动未验收**；原生服务验收不冒充容器验收 |

## 关键证据

- 双实例共享并发上限 2：12 同时请求，2 成功准入、10 返回 429。
- 共享 RPM：第一个网关放行后，第二个网关受到同一窗口配额约束。
- 共享 TPM：拒绝超预算不部分扣 RPM/其他 scope；上游返回 7 actual tokens 后按真实 usage 结算。
- 进程异常退出：另一个实例先返回 429，等待 lease TTL 后放行。
- Redis 停止：新请求 503；重启后自动重连。没有声称 Redis 数据丢失后保留原额度。
- MySQL 停止：模型请求继续，管理写 503；恢复后审计和管理写正常；关闭后重新启动仍读取持久化 Key 禁用/过期与配置版本。
- 主键幂等：同 request_id 重复投递只产生一条审计；事务错误批次整体失败、有限重试后计入 dropped；恢复新批次写入成功。
- 客户端 FIN 且上游无数据：取消约 1.028 秒；服务关闭取消约 1.017 秒。
- 慢客户端上游尝试 64 MB：发送上限 32768 B，峰值 31941 B，正常构建 RSS 增量 152 KiB；不是把 sendRaw 成功当成已发送。ASan RSS 因分配隔离单独列出，未用其替代正常构建内存验收。

## 修复与回归过程

实施中真实验收发现并修复：MySQL 事务控制语句不能走 prepared-statement 路径（1295）；跨实例测试错误使用旧版本号；审计幂等测试未限定时间范围而被分页截断；ASan RSS 与正常 allocator 的统计口径不同。首次失败没有被改写成通过，最终报告引用修复后重新执行的完整结果。

源码复查另外修复了：停机需在销毁 IO 前 join SSE worker、发送前容量预留、HTTP Connection: close 实际关闭、关键头与行结束符、epoll fd generation、连接上限并发竞态、配置整数窄化、健康探测不覆盖断路和断路旧结果隔离。所有最终功能改动进入最后全量编译/回归。

## 尚不能证明的结论与补齐条件

1. **严格实际 Token 硬限额**：当前为显式预算预留 + 上游实际 usage 结算，没有可信模型 tokenizer。低报预算可能造成当前请求超额；需模型对应 tokenizer/上游预检和可强制执行的 token 上界才能证明硬限制。已证明真实共享预留与结算，未把预算或请求字符数写成实际 usage。
2. **审计零丢失**：内存队列在 SIGKILL、队列满、重试耗尽时可丢失；已验证限界与计数。需磁盘 WAL/恢复机制及故障注入才能补齐更强持久性，本任务没有宣称零丢失。
3. **跨实例瞬时权限撤销**：配置周期传播，属于最终一致。需发布广播/强一致认证读取或部署层立即切断才能实现更强语义。
4. **生产容量与长期稳定性**：仅本机短测；需要指定真实部署硬件/Redis/MySQL拓扑、独立流量发生器和数小时长稳窗口。当前 Release/Sanitizer 最后测试并行执行，短测延迟受共享资源干扰。
5. **容器验收**：需安装 Compose v2、可用 Docker daemon 和拉取基础镜像的网络；运行 deploy/compose.yaml 验证健康依赖、迁移和持久卷。当前只提供未实际启动验收的部署资源。
6. **生产服务安全/故障域**：没有生产账号/环境验收、入站 TLS、MySQL/Redis TLS 参数、HA/Cluster自动发现、跨主机丢包/重启测试。需目标网络与证书/运维方案；本次未访问生产系统。
7. **TSan**：未执行 ThreadSanitizer；ASan/UBSan、并发竞争测试和静态检查不等价于全体竞态证明。长期队列饱和、数千 SSE 连接、时间窗口边界突发和复杂 tool/multimodal 上游行为仍需专项覆盖。

因此本次可交付已实现并通过上述本机验收的项目，**不能宣称任务书所有生产级完成标准均已无条件满足**。这些限制同时写在 README/架构/API/部署说明中，没有用 Mock 或单实例结果替代真实服务、多实例和模型验收。
