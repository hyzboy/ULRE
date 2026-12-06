# R6/R7 验证基建核查（会话前置 B0.5）

状态：**已核查**（2026-12-06）。范围：只回答「R6 录制/提交与 R7 退休的验收能不能真正跑起来」，
不修既有构建缺口。

## 1. 结论摘要

| 项 | 结论 |
|---|---|
| 真实 GPU 设备是否可用 | **可用**：`TestRowRangeAllocationGPU`（Debug，直接运行）exit=0 |
| CTest 规模 | `build` 329 项；`build-bridge` 338 项 |
| 按标签选择测试 | **不可用**：`ctest -L resource_handle -N` 返回 0 项，`-V` 也不打印 Labels。R6/R7 必须用 `-R` 名称锚定选择 |
| `TestCaptureGroup` | **既有链接失败**：`DebugCaptureQueue::RegisterTarget / SupportsFormat / FormatPixelSize / SetAttachments / GetTargetGeneration / GetAttachmentInfo / UnregisterTarget / GetTargetsJSON` 全部未解析 |
| `sndfile.lib` | **缺失**（全仓搜索无该文件），来源是 `CMAudio/src/libsamplerate` 的可选依赖；影响音频示例，不影响资源链测试 |
| `WasmCScriptHost_codegen` | 目标存在（`target-WasmCScriptHost_codegen-*`），未在本次重建验证 |

## 2. 可直接用于 R6/R7 的用例

以下均在 `build` 的 Debug 配置下已跑过并通过（本次或本会话前序），可作验收基线：

| 测试 | 覆盖 | 设备 |
|---|---|---|
| `TestRowRangeAllocationGPU` | 行池区间分配/归还/预留行 | 需要，本次本地 exit=0 |
| `TestBufferRetireGPU` | 缓冲退休与在飞证明 | 需要 |
| `TestBufferTransferCapGPU` | 传输容量上限 | 需要 |
| `TestBufferUploadUsesGPU` | 上传用途集合 | 需要 |
| `TestSubmissionEvidenceGPU` | 提交证据三态 | 需要 |
| `TestDeferredRetirementGPU` | 延迟退休队列 | 需要 |
| `TestHotUnloadStressGPU` | 热卸载压力（有界） | 需要 |
| `TestDeferredDrainWiring` | 借用归还后推迟载荷收割与接线（纯 CPU） | 不需要 |
| `TestResourceBorrow` / `TestRenderPassOwnership` / `TestFontSourceOwnership` | 关闭准入、身份、借用推迟（纯 CPU） | 不需要 |
| `TestTextureHandleLifecycle` / `TestBufferHandleLifecycle` / `TestPipelineHandleLifecycle` | 句柄生命周期 | 不需要 |
| `TestCSMIncrementalPass` / `TestDebugViewLifecycle` | 目标消费者（离屏/调试视图） | 不需要 |

## 3. 明确不可用或需先修

1. **`TestCaptureGroup`（阻塞级）**：`DebugCaptureQueue` 的 8 个符号未解析，说明该类的
   实现未参与当前库的编译单元。`rh6-coverage-gate` 若要求捕获矩阵，必须先修这条链接
   （属既有问题，不属 resource-handle 改造引入）。**处置**：R6 不使用 `TestCaptureGroup`
   作为覆盖矩阵来源；改用上表的 GPU 测试 + `rh6-*` 各路径自己的有界用例。
2. **标签过滤（方法级）**：`add_test` 之后 `set_tests_properties(... LABELS "a;b;c")`
   在当前构建里没有体现为可过滤标签。**处置**：所有门禁/证据命令统一用
   `-R ^TestName$` 锚定，禁止依赖 `-L`。
3. **全量构建不可作为门禁**：`sndfile.lib` 缺失会让音频示例链接失败；
   `WasmCScriptHost_codegen` 未验证。**处置**：证据只记录「本任务直接受影响的目标」构建，
   不声明「全量构建通过」。

## 4. GPU 用例的记录要求（冻结）

每条 GPU 测试证据必须包含：

- `command`：`ctest --test-dir build -C <Debug|Release> -R ^<Name>$ --timeout <N>`，`N` 有界；
- `notes` 或顶层字段记录**实际设备名**（`vulkaninfo` 或引擎日志里的 device name）；
- 有界性：测试自身必须有限帧数或超时退出，不得依赖人工中断；
- 跳过（SKIP）**不算通过**。

## 5. 对 R6/R7 的影响

- R6 的 7 个路径节点（main-draw / model-indirect / shadow / compute / upload / offscreen / readback）
  可以各自用上述 GPU/CPU 用例组合证明，不需要 `TestCaptureGroup`。
- `rh6-coverage-gate` 的「覆盖矩阵」必须由**各路径自己的用例名**汇总，且明确写出
  「哪些路径只有源码契约、哪些有真实提交证据」，不能用一次全量 ctest 的绿来代表。
- R7 的 16 项退休节点依赖 §2 的 GPU 用例 + `TestDeferredDrainWiring` 的收割语义；
  在飞证明来自 `TestSubmissionEvidenceGPU` / `TestDeferredRetirementGPU`，
  不是 `WaitIdle` 后仍活着的对象。

## 6. 不做

- 不修 `TestCaptureGroup` 的链接缺口（除 R6 明确需要时再单独立项）。
- 不补齐 `sndfile.lib` / `WasmCScriptHost_codegen`（与资源链无关）。
- 不改 CTest 标签机制（用 `-R` 规避即可）。
