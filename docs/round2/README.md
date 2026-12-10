# ModelGate 第二轮交付

基线：第一轮最终提交 `26c7aff`，开始时工作区干净。先核验了问题，再沿原调用链实施，不替换Reactor/Connection/EventLoop、HTTP Parser、RequestContext或模型/SSE机制。第一轮测试与证据保留。

本轮增加：有界Redis连接池和批次续租；Task deadline、主动清理和控制池隔离；可选分段审计WAL、刷盘、检查点与崩溃重放；独立配置轮询和传播/落后指标；可信Socket来源的认证失败保护；动态模型输出与声明context预算策略。

| 内容 | 文档 |
|---|---|
| 基线审查与真实问题 | [REVIEW](REVIEW.md) |
| Redis并发、队列、线程/所有权、WAL格式/恢复/刷盘、配置与TPM | [ARCHITECTURE](ARCHITECTURE.md) |
| 新配置、实际作用、API和指标增量 | [API_AND_CONFIG](API_AND_CONFIG.md) |
| TLS终止/代理、网络、ACL、最小权限、秘密和WAL目录 | [SECURE_DEPLOYMENT](SECURE_DEPLOYMENT.md) |
| 实际测试与未验证边界 | [TEST_REPORT](TEST_REPORT.md) |
| 一小时负载与恢复 | [LONG_RUN](LONG_RUN.md) |
| 同条件前后对比、全部性能结果和方法 | [PERFORMANCE](PERFORMANCE.md) |
| Git/修改清单/ZIP | [DELIVERY](DELIVERY.md) |

构建/测试：

```bash
cmake -S . -B build-r2 -DCMAKE_BUILD_TYPE=Release
cmake --build build-r2 -j4
ctest --test-dir build-r2 --output-on-failure
cmake -S . -B build-r2-asan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_SANITIZE=ON
cmake --build build-r2-asan -j3
ctest --test-dir build-r2-asan --output-on-failure
cmake -S . -B build-r2-tsan -DCMAKE_BUILD_TYPE=Debug -DMODELGATE_TSAN=ON -DCMAKE_CXX_COMPILER=clang++-18
cmake --build build-r2-tsan -j3
ctest --test-dir build-r2-tsan --output-on-failure
```

ASan与TSan必须不同构建目录，不能同时开启。真实模型仍通过MODELGATE_REAL_MODEL_TEST=ON和现有llama/GGUF路径启用。真实服务测试使用独立临时datadir和本地Redis/MySQL，不连接生产库。

```bash
MODELGATE_BIN=$PWD/build-r2/modelgate python3 tests/soak.py --seconds 3600 \
  --output /tmp/modelgate-soak.json
```

WAL默认关闭，启用须MySQL可用且每实例独立持久目录。目录所在父路径应由部署事先创建并持久化，应用用户独占；本机SIGKILL验收不等同于断电/存储控制器故障验证。API成功不表示审计已经落盘；只有刷盘确认的WAL才有本地恢复保证。预算TPM仍不能包装成可信实际Token硬限额，配置仍最终一致，安全边界详见相关文档。
