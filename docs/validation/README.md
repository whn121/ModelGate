# 验收证据

## 从报告进入

- [本轮容量、账本与观测验收](../GATEWAY_VALIDATION.md)：固定负载协议、复跑命令及结果汇总。另见[真实模型验收](../REAL_MODEL_ACCEPTANCE.md)和[可复核的项目证据](../RESUME_EVIDENCE.md)。
- [早期流量隔离](../GATEWAY_TRAFFIC_EXPERIMENT.md)、[异步传输](../ASYNC_STREAM_TRANSPORT.md)、[租户与账本](../TENANT_PLATFORM.md)：各自标明当时的工作树与实验边界。
- [历史性能矩阵](../PERFORMANCE.md)、[历史验收](../FINAL_VALIDATION.md)：保留历史报告，不视为当前提交的性能结论。

## Git 中的原始记录

| 批次 | 报告与原始记录 |
| --- | --- |
| 修复前审计 | [验证报告](final-audit-current/PRE_REPAIR_VALIDATION.md)、[原始记录目录](final-audit-current/)：基线、源码指纹与排版差异、探针输出、Release/ASan/TSan 和真实模型日志。 |
| 2026-12-11 Release2 / Release3 | [Release2 报告](final/RELEASE2_VALIDATION_REPORT.md)、[Release3 报告](../FINAL_VALIDATION.md#最终实际验收记录)、[原始记录目录](final/)：环境、命令、结果、诊断脚本与校验值；包括 [Mock 矩阵](final/modelgate-matrix-mock.log)、[真实模型矩阵](final/modelgate-matrix-real.log)、[Release3 真实双模型](final/modelgate-real-demo-release3.log)、[TSan 默认失败](final/tsan2-ctest.log)和[兼容全量复跑](final/tsan-compatible-clock-ctest.log)。 |

`docs/validation/` 不随 `scripts/package.py` 生成的发布压缩包分发；请从 Git 查阅。历史报告和附件反映各自运行条件，不是本次文档整理中的新测试结果。

## 日志去重索引

路径均相对于本页目录。每行两份旧文件的原始字节相同，保留的正本未重新生成。相同输出不代表两次执行是同一次；批次和角色如下。

| 已移除的旧路径 | 保留的原始日志 | 原 SHA-256 | 批次／角色 |
| --- | --- | --- | --- |
| `final/modelgate-tsan-final-clock-build.log` | [`final/modelgate-asan-final-clock-build.log`](final/modelgate-asan-final-clock-build.log) | `2dbf59c0e5d6828dd720bc2f3348f5c7efe3c30015709a446aac08b3116305e4` | Release3/回拨修正后：旧路径是 TSan 增量重建，正本是 ASan/UBSan 增量重建。各自的 CTest 命令、结果和日志仍独立。 |
| `final/modelgate-final-configure-next.log` | [`final/modelgate-final-configure-more.log`](final/modelgate-final-configure-more.log) | `3f68025add6272889512b84adee0b05a729e6026b180df3c6fb7d554c798327e` | Release2 之前的 `modelgate-final-work` 配置阶段：分别是 `next` 与 `more` 标记下的 CMake 输出；各阶段构建和测试日志不合并。 |

## 按旧路径复验

[历史证据清单](final/evidence-inventory.json)按当时的路径记录 SHA-256，未做改写，不是当前树的文件清单。它与全部 95 项原始附件（含去重前的路径）可从封存提交 [`450894391f840e00b2344947691344d2eec6c49b`](https://github.com/whn121/ModelGate/tree/450894391f840e00b2344947691344d2eec6c49b/docs/validation/final) 取回。完整克隆中从仓库根目录执行以下命令，无需切换工作区：

```bash
(
  set -eu -o pipefail
  archive=$(mktemp -d)
  git archive 450894391f840e00b2344947691344d2eec6c49b docs/validation/final | tar -x -C "$archive"
  cd "$archive"
  python3 -c '
import hashlib, json
from pathlib import Path
manifest = json.loads(Path("docs/validation/final/evidence-inventory.json").read_text())
for path, sha256 in manifest.items():
    if hashlib.sha256(Path(path).read_bytes()).hexdigest() != sha256:
        raise SystemExit(f"SHA-256 mismatch: {path}")
print(f"Verified {len(manifest)} archived files")
'
  printf 'Archive: %s\n' "$archive"
)
```

源码校验值也是各批次的快照：[Release2](final/release2-source-sha256.json) 对应 `6ea3b693834d5fa0d6b2d94d96f9a9616017e1a3`，[最终 Release3](final/final-source-sha256.json) 对应上述封存提交；它们不用于校验当前 `main` 的源码。

## 本机历史附件

旧轮次 `engineering-20261212` 和 `performance-freeze` 的大型原始样本、源码差异和诊断包仅保留在原工作区 `build/local-evidence/`，不随源码发布。历史报告中这两类路径指向当时的运行产物；克隆仓库不包含它们。当前验收不依赖这些文件。

本轮原始数据、校验和与补丁位于同一归档目录下的 `final-gateway`；早期异步、流量和账本实验的原始样本也在该目录下各自的子目录。这些本机归档不在公开源码仓库中；报告中的命令可重新生成样本。
