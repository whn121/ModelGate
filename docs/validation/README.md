# 验收证据索引

## 当前查阅与复验入口

- [运行测试](../TESTING.md)、[演示](../DEMO.md)、[真实模型验收](../REAL_MODEL_ACCEPTANCE.md)：区分 Mock 回归与本机 llama.cpp 功能验证。
- [简历证据](../RESUME_EVIDENCE.md)、[来源与贡献](../ARCHITECTURE.md#来源与贡献)：以可复核的实现和实测为准，不把项目功能等同于个人独立贡献。
- [过载与账本复验](../GATEWAY_VALIDATION.md)、[2026-12-14 复验](../RELEASE_VALIDATION.md)：保留复跑入口、实验条件和未覆盖的风险。

## 历史报告与原始记录

[性能对照](../PERFORMANCE.md)和[验收报告](../FINAL_VALIDATION.md)保留原始结论与运行条件。检出中保留的 `docs/validation/final/` 文件仅用于支撑这些历史结论，不代表当前版本复测：环境与模型指纹；Mock 和真实模型矩阵的原始 JSON/stdout；Release3 真实双模型演示原始结果；Release、ASan/UBSan、默认失败与兼容运行的 TSan CTest 日志和元数据。源码发布 ZIP 只带报告和索引，不带原始附件。

| 历史材料 | 固定入口 |
| --- | --- |
| 修复前审计：原报告、探针、快照和日志 | [原目录](https://github.com/whn121/ModelGate/tree/39683c72d43bf373c253f19393c17047995b571c/docs/validation/final-audit-current) |
| Release2 / Release3：编译与阶段日志、诊断脚本、原始实测 | [Release2 报告](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/validation/final/RELEASE2_VALIDATION_REPORT.md)、[Release3 报告](../FINAL_VALIDATION.md#最终实际验收记录)、[归档前目录](https://github.com/whn121/ModelGate/tree/39683c72d43bf373c253f19393c17047995b571c/docs/validation/final) |
| 早期工程整理过程 | [审计](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/FINAL_AUDIT.md)、[逐项变更](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/FINAL_CHANGES.md)、[清理报告](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/CLEANUP.md) |

## 按旧路径复验

在完整 Git 克隆中可按原路径读取文件，或导出整批，无需切换分支。`39683c72…` 是精简前的已发布快照；其中 Release2 / Release3 已做过两份逐字节重复日志的去重。

```bash
git show 39683c72d43bf373c253f19393c17047995b571c:docs/validation/final-audit-current/PRE_REPAIR_VALIDATION.md
git archive --format=tar -o /tmp/modelgate-historical-validation.tar \
  39683c72d43bf373c253f19393c17047995b571c \
  docs/validation/final-audit-current docs/validation/final
```

若要按原始 SHA-256 清单核验（含去重前路径），从[封存提交 `45089439…`](https://github.com/whn121/ModelGate/tree/450894391f840e00b2344947691344d2eec6c49b/docs/validation/final)取回。清单保持原口径，不用于验证当前树；[Release2](https://github.com/whn121/ModelGate/blob/450894391f840e00b2344947691344d2eec6c49b/docs/validation/final/release2-source-sha256.json) 和[最终 Release3](https://github.com/whn121/ModelGate/blob/450894391f840e00b2344947691344d2eec6c49b/docs/validation/final/final-source-sha256.json) 的源码校验值也只是当时的快照。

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

## 日志去重索引

先前去重的两组路径、原 SHA-256 和各自批次见[精简前的日志去重索引](https://github.com/whn121/ModelGate/blob/39683c72d43bf373c253f19393c17047995b571c/docs/validation/README.md#日志去重索引)。字节相同不代表两次执行是同一次。

## 本机历史附件

`engineering-20261212`、`performance-freeze`、`final-gateway` 及早期异步、流量和账本实验的某些大型样本、补丁和诊断包，原报告指向当时运行工作区的 `build/local-evidence/`。它们不在公开 Git 或源码包中，也不作为当前复验的前置条件；可用各报告的命令另行生成新样本，不应视作取回原样本。
