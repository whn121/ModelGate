# ModelGate 工程收口

日期：2026-12-11。起点 `8977cb1`，工作区、暂存区干净，无未跟踪项目文件或权限差异。`main` 跟踪 `origin/main`；fetch 后本地领先5个已有提交、落后0个，无分叉。保留已有历史，不重写提交。

## 修复

| 文件 | 修复前 | 修复后 |
|---|---|---|
| src/ModelGate/AuditWal.cpp | 只对新建目录设权限，已有目录未检查owner/mode | 逐组件openat/O_NOFOLLOW检查路径；新建目录0700；fstat验证最终目录为有效UID所有且精确0700；已有不安全目录拒绝启动，不自动chmod；失败显式报错 |
| src/ThreadPool/TaskQueue.cpp | move任务后从原对象读取onComplete，依赖被调用者的失败分支契约 | move之前保存完成回调；失败只调用保存的回调，成功由队列/worker持有并完成；不复制整个Task，不增加共享所有权 |
| include/ThreadPool/TaskQueue.h | 所有权契约隐含在实现 | 注明成功转交、拒绝保留调用者所有权，接口不变 |

WAL测试直接检查新建/已有目录实际owner和mode、正常append/checkpoint/reopen、0755/0770/02700/0500拒绝后权限与内容不变、非目录原文件不变、最终/中间/末尾斜线符号链接拒绝且目标不变。测试链接器包装fstat/fchmod注入EIO/EPERM，验证初始化失败且未进入WAL写入；生产二进制不带这些包装。原有CRC、截尾、ENOSPC、分段和崩溃重放测试保留。

TaskQueue测试覆盖成功push不提前完成、取出后完成一次、Full/Stopped拒绝回调一次、调用线程一致、tryPush拒绝仍保留任务、worker阻塞时主动过期及onComplete；未减少原断言。

## 风格与清理

本轮沿用现有ModelGate/ThreadPool主流风格：4空格、Allman大括号、成员下划线、独占fd/作用域锁、固定内部错误码。只对实际修改的C++文件应用已有.clang-format，未批量格式化、不重命名模块、不增加业务抽象。

- 5个无执行用途的文档/C++源文件由100755规范为100644：PROVENANCE.md、docs/PERFORMANCE.md、docs/REAL_MODEL_ACCEPTANCE.md、include/Common/TokenBucket.h、tests/test_config.cpp。初始工作区没有mode噪声；这些是Git历史中已有的无意义执行位，内容未改。
- .gitignore补充core dump和本机.cache；build、dist、日志与Python缓存保持忽略。Git跟踪文件中不存在build目录、二进制构建产物或运行日志。
- tests/real_model.py删除开发机绝对路径默认值，真实模型通过MODELGATE_LLAMA_SERVER/MODELGATE_GGUF显式提供；本轮验收实际设置了路径，没有跳过真实模型。
- README指向当前架构、配置与本轮测试，修正控制池/历史长稳描述。历史报告及原始证据保留在Git供核验，没有删除用户文件或历史文档。
- 正式包从Git快照生成，排除docs/validation与docs/round2/validation原始历史输出；保留源码、测试、配置、迁移、部署和必要报告。包内manifest明确记录排除项和逐文件SHA-256。本机已有build、旧ZIP和modelgate.log不删除、不入包。

## 本轮实际验证

Linux x86_64/WSL2，GCC13.3.0，Clang18.1.3，CMake3.28.3；真实Redis7.0.15/MySQL8.0.46。所有构建使用新临时目录，未复用旧build。以下均为本轮执行，历史一小时数据不作为本轮结果。

| 项目 | 状态 | 结果 |
|---|---|---|
| 干净Release构建 | PASS | CMake Release、完整编译，无编译warning |
| 完整Release CTest | PASS | 16/16，86.35秒，包含真实模型 |
| ASan/UBSan | PASS | 新Debug构建，完整15/15，91.28秒；含权限、所有权和真实服务故障，检测保持开启 |
| TSan | PASS | 新Clang18 Debug构建，完整15/15，89.05秒；无项目竞态报告 |
| Redis/MySQL | PASS | 实际隔离本地服务；认证/管理、配额、审计usage、数据库停止恢复 |
| 双Gateway | PASS | 两个独立进程，共享RPM/TPM/并发、配置与Key变更同步、TTL恢复 |
| 真实模型 | PASS | 两个真实llama.cpp/Qwen2.5-0.5B进程；列表、连续JSON、SSE/usage/DONE、故障切换与客户端断开 |
| SSE/背压/关闭 | PASS | 慢客户端、静默上游取消、部分输出失败、队列满/过期、优雅停机 |
| WAL恢复 | PASS | 实际MySQL停止后确认fdatasync，再SIGKILL/重启重放；COMMIT后checkpoint前退出也只保留一条audit/usage |
| 配置热更新 | PASS | 新请求使用新版，已开始SSE用旧快照完成；B单独失去数据库权限后保持旧配置，恢复收敛 |
| 静态检查 | PASS（项目源码） | clang-analyzer与bugprone-use-after-move检查两处修改；TaskQueue警告消除。展开系统头后剩余GCC13 bits/stl_vector.h:155的`__x` move警告，未隐藏、未修改标准库 |
| Python/补丁 | PASS | py_compile、git diff --check通过 |
| 新增长稳/生产容量测试 | NOT RUN | 本轮仅修复两项局部问题，未重复第二轮一小时测试，也不新增性能结论 |

复现命令（Release需先设置两个实际模型路径环境变量）：

```bash
cmake -S . -B /tmp/modelgate-closeout-release -DCMAKE_BUILD_TYPE=Release \
  -DMODELGATE_REAL_MODEL_TEST=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build /tmp/modelgate-closeout-release -j4
ctest --test-dir /tmp/modelgate-closeout-release -V
cmake -S . -B /tmp/modelgate-closeout-asan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON
cmake --build /tmp/modelgate-closeout-asan -j3
ctest --test-dir /tmp/modelgate-closeout-asan -V
cmake -S . -B /tmp/modelgate-closeout-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DMODELGATE_TSAN=ON -DCMAKE_CXX_COMPILER=clang++-18
cmake --build /tmp/modelgate-closeout-tsan -j3
ctest --test-dir /tmp/modelgate-closeout-tsan -V
clang-tidy-18 -p /tmp/modelgate-closeout-release \
  --checks='-*,clang-analyzer-*,bugprone-use-after-move' \
  src/ModelGate/AuditWal.cpp src/ThreadPool/TaskQueue.cpp
```

完整运行输出留在本次执行环境的 `/tmp/modelgate-closeout-evidence/`，不提交本机日志到源码或正式包。

## 发布与Git

正式包为 `dist/ModelGate-release.zip`，附同名.zip.sha256；包内DELIVERY_MANIFEST.json记录精确最终commit、本轮修改清单、提交记录、二进制及所有文件的SHA-256。它在提交后生成，避免提交号自引用。使用现有scripts/package.py，不压缩整个工作区。

push目标为 `origin` 的 `main`（git@github.com:whn121/ModelGate.git）。最终commit、push结果、本地HEAD/upstream HEAD和工作区状态以本次最终报告及包内manifest为准；只有实际push和再次fetch核验后才能报告两端一致。没有force push、reset、clean或历史改写。

## 保留的边界

WAL要求服务用户独占目录及受信父路径，拒绝符号链接和`..`；运维须自行检查并修正已有不安全权限。API不等待WAL刷盘，未刷盘内存仍可能丢失；完整坏帧拒绝启动。TPM仍是预算预留加实际usage结算，无可信tokenizer时非实际Token硬限额。配置跨实例最终一致。入站TLS/Redis/MySQL客户端TLS、生产容量和设备断电不属于本轮验收，历史文档中的未验证项保持原样。
