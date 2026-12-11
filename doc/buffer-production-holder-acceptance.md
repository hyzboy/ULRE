# 最小生产持有权聚合验收（2026-12-12）

本记录对应任务 `c02-production-holder`，验收「最小生产持有权」：
字体缓存/消费者份额 + Buffer 最小权威（几何 IBO 份额与 Primitive 托管句柄）。
不覆盖完整 C11/C13 迁移，也不代表份额可以代替完成证据。

## 1. 组成

| 成分 | 实现 | 状态 |
|---|---|---|
| Buffer 托管权威与份额 | `BufferLifecycleBook`、`ResourceHolderRegistry<BufferTag>`、`ResourceUseIndex` 租约、`BufferManager` 统一准入 | 另一会话已在一分支落地；本会话复核 |
| Buffer 跨线程责任 | `ResourceOrphanLedger` + 注册表拥有者线程守卫 | 同上 |
| 几何 IBO 份额与借用 | `GeometryDataPrivateBufferBM` 持 `ibo_handle` / `ibo_borrow` / `ibo_share`，析构先还借用与份额再请求释放 | 同上 |
| 字体缓存 keeper 与消费者份额 | `FontSourceCache` keeper + `FontSource` 默认/映射源份额 | **本会话修复后**（`d9852d574`） |
| 字体份额发行权威 | `AcquireFontSourceShare` 校验域、存活、退休状态 | 本会话（`d9852d574`） |
| 字体关闭阻塞与自动推进 | 只读普查 + 聚合体析构主动推进 | 本会话（`d9852d574`） |

## 2. 已执行验证

构建：Visual Studio 18 2026 / x64 / Debug，增量目标构建。
运行：`ctest --test-dir build -C Debug --timeout 300`，10 项全部通过。

```
TestBufferHandleLifecycle        Passed
TestBufferLifecycleRepair        Passed
TestBufferLifecycleAdmission     Passed
TestBufferC03Evidence            Passed
TestBufferCloseGate              Passed
TestGeometryRetirement           Passed
TestResourceHolderRights         Passed
TestManagedResource              Passed
TestFontSourceOwnership          Passed（105 项断言，含 F7-F11 行为用例）
TestFontSourceRetirement         Passed
```

## 3. 本会话对字体侧的收口

- 份额表由固定 16 项改为 `ManagedArray`，容量随实际映射源增长。
- 映射份额先去重再分配，移除后不再残留。
- `Add` 改为「先备新份额、再提交替换、后结算旧源」。
- 份额发行校验权威域 / 存活 / 退休状态。
- 聚合体析构归还借用与全部份额后主动推进退休（不再依赖外部手动泵）。
- 关闭先做只读普查（借用 / 推迟 / 未结算 / 消费者份额 / 依赖），
  阻塞时不进入破坏性失效阶段。

## 4. 证据边界

- 未运行 GPU 真机份额路径（`TestBufferRetireGPU` 等）作为本验收的一部分。
- 字体 F7–F11 使用真实 `微软雅黑`，依赖本机字体可用；不可用时退出码 77（SKIP）。
- 份额只回答「谁还在用」，不是 GPU 完成证明，也不能单独授权物理销毁。
- 纹理、Pipeline 等非 Buffer 资源的用途证据门仍由 `c03-nonbuffer-evidence-gate` 承接。

## 5. 复现

```powershell
ctest --test-dir build -C Debug --output-on-failure --timeout 300 `
  -R "^(TestFontSourceOwnership|TestFontSourceRetirement|TestBufferHandleLifecycle|TestBufferLifecycleRepair|TestBufferLifecycleAdmission|TestBufferC03Evidence|TestBufferCloseGate|TestGeometryRetirement|TestManagedResource|TestResourceHolderRights)$"
```
