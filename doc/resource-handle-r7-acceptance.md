# R7 全链路验收（r7-scale-atomicity / r7-retirement / r7-visual-recovery / r7-performance / r7-full-acceptance）

状态：**R7 必测组（含 `dynamic_mesh`）与 `known_debt` 于 2026-12-21 复跑全部通过；全量 CTest 复基线为 517 项中 25 项失败（均为既有失败，已不复现的 2 项见 §9），不宣称全绿**。当前实测与结论见 §8/§9；测量与逐项字段见
`doc/r7-acceptance-results.json`，复跑入口为 `scripts/ci/run-r7-acceptance.ps1`。

环境：Windows x64、`build` + Release、真实 Vulkan 设备 **AMD Radeon RX 6700 XT**。

## 1. 新增验收载体

- `src/ecs/tests/TestResourceAcceptanceR7.cpp`（链接完整引擎，纯 CPU）：
  - 单 CB 128 / 129 / 4096 / 16384 用途登记、查询、索引发布/回收与峰值；
  - 3 CB × 400 共享同一 `ResourceUseIndex`（1200 条目）；
  - 33 个集合同一资源身份（闭入后新用途拒绝且不留状态）；
  - 跨 1024 次覆盖 / 闭入 / 换代循环，2 个查询线程实际并发查询；
  - 4096 规模数组/身份表分配失败回滚与重试；登记前闭入竞态整体回滚；
  - 退休反例：CB1/CB2 持有 A → 关闭 A → CB1 提交并证明完成 / CB2 丢弃确认 →
    可重提交完成仍 Pending、泵动与带凭据退休都不退休 → CB1 Reset 后恰好退休一次、
    重复泵动不二次销毁；同槽新代际（slot 0 gen 1 → slot 0 gen 2）不受影响。
- `src/ecs/tests/TestResourceAcceptancePerf.cpp`（`ULRE.Vulkan.UseEvidenceCore`，纯 CPU）：
  输出固定字段 `ulre.r7-cpu/1`、`ulre.r7-lock/1`、`ulre.r7-alloc/1`。
- `src/ecs/tests/TestResourceAcceptanceGpuR7.cpp`（完整引擎，真机）：
  生产 `IndexBuffer`（GPUDeviceLocal, 4 MiB）+ `Queue::SubmitDetailed` +
  `WaitSubmissionComplete` + `VkQueryPool` 64 位时间戳，输出 `ulre.r7-gpu-timing/1`；
  标准验证层错误计数断言为 0。
- `scripts/ci/run-r7-acceptance.ps1`：构建 R7 目标并按组有界运行，写
  `build/r7-evidence/summary.json` 与各组日志；`known_debt` 组失败独立记录。

## 2. r7-scale-atomicity

命令：

```powershell
cmake --build .\build --config Release --target TestResourceAcceptanceR7 -- /m:4 /nr:false /v:minimal
ctest --test-dir .\build -C Release -R "^TestResourceAcceptanceR7$" --timeout 180 --no-tests=error --output-on-failure -V
```

结果：**通过（6674 项检查）**。关键输出：

```
[R7-SCALE] single_cb n=128 add_us=225 slots=128 peak=128
[R7-SCALE] single_cb n=129 add_us=199 slots=129 peak=129
[R7-SCALE] single_cb n=4096 add_us=74098 slots=4096 peak=4096
[R7-SCALE] single_cb n=16384 add_us=2769659 slots=16384 peak=16384
[R7-SCALE] three_cb_400 total_uses=1200
[R7-SCALE] same_resource_sets=33
[R7-SCALE] cross1024 cycles=1024 generation_changes=2048 queries=37
[R7-ATOMIC] rollback_4096=ok barrier_close=ok
```

同时重跑既有核心回归 9 项全部通过：`TestFrameSubmission`（6296）、
`TestProductionTokenContract`（200）、`TestResourceLifecycleCoreDynamic`（448）、
`TestResourceUseEvidence`（60）、`TestBufferC03Evidence`（2469）、
`TestBufferLifecycleAdmission`（381）、`TestUseEvidenceCore`（119800）、
`TestResourceVersionGroup`（133）、`TestCrossResourceFaultInjection`。

## 3. r7-retirement

由 `TestResourceAcceptanceR7` 的 `TestRetirementCounterexample` 覆盖并通过：

```
[R7-RETIRE] cb1_cb2_hold=ok close=ok submit_discard=ok resubmit_hold=ok
             reset_retire_once=ok new_generation=ok a_slot=0 a_gen=1 b_slot=0 b_gen=2
```

- 关闭 A 后 `ReleaseIBO` 返回 `Accepted`，身份仍存活；
- CB1 完成证明后因可重提交仍保活，CB2 丢弃并确认；
- 泵动与 `RetireIBO` 带凭据重试均不得退休；
- CB1 `BeginClosing` + `ConfirmReset` 后泵动恰好退休一次，记录计数 +1、pending=0；
- 再泵动不二次销毁；A 回收槽位复用时 B 得到同槽更高代际且独立退休一次。

支撑既有回归：`TestBufferC03Evidence`、`TestBufferLifecycleAdmission`、
`TestResourceLifecycleCoreDynamic`、`TestResourceUseEvidence` 全部通过。

## 4. r7-visual-recovery

有界（`--timeout 180`、`RUN_SERIAL`）真机复跑，设备 AMD Radeon RX 6700 XT：

| 场景 | 测试 | 结果 | 证据 |
| :-- | :-- | :-- | :-- |
| 视觉 | `TestOffscreenColorOnlyGPU` | Passed | 真实像素读回 |
| 视觉 | `TestMultiviewIsolationGPU` | Passed | `=== TestMultiviewIsolationGPU passed ===` |
| 视觉 | `TestMultiframeOffscreenGPU` | Passed | `=== TestMultiframeOffscreenGPU passed ===` |
| 恢复 | `TestSubmissionEvidenceGPU` | Passed | 59 项；真实 token；`No live objects at device destruction` |
| 恢复 | `TestBufferRetireGPU` | Passed | 226 项；真实设备退休收敛 |
| 恢复 | `TestOffscreenUsesGPU` | Passed | 197 项；槽复用/丢弃/幂等/未知凭据/关闭全部通过 |

没有伪造截图或把跳过计为通过；以上均为真实提交/读回结果。

## 5. r7-performance（历史基线；最新复测见 §8）

`TestResourceAcceptancePerf`（exit 0）实测：

- **CPU 分位**：n=128（128 轮）p50=120.00 µs / p95=170.00 µs / p99=199.00 µs；
  n=4096（64 轮）p50=44480.00 µs / p95=52622.00 µs / p99=55702.00 µs。
- **锁等待**：1024 键、3 个竞争查询线程（23336 次查询），无竞争 p50=0.140 µs，
  竞争下 p50=3.110 µs / p95=7.370 µs，延迟差代理 = **2.970 µs**。
  限制：生产 `ResourceUseIndex` 未暴露内部锁等待计数器，该值是“竞争下操作延迟 −
  无竞争延迟”的代理，不伪称内核锁等待时间。
- **分配峰值**：n=16384，活跃/存储容量/槽数/峰值均 16384；进程 PrivateUsage
  8,581,120 → 14,823,424 字节（+6,242,304），PeakWorkingSet=23,293,952 字节。
- **逻辑清零量**：16384 个 Use 槽 × 128 B = **2,097,152 字节**（`ResetUseStorageLocked`
  对全部槽执行 `uses[i]=Use{}`），回收后活跃数与索引条目归零。
- **独立 GPU 计时**：`TestResourceAcceptanceGpuR7` 通过（187 项检查），32 个计分样本、
  4 MiB 填充、timestampPeriod=10 ns：p50=**12.200 µs** / p95=**15.680 µs** /
  max=**19.120 µs**；验证层错误 0。

额外观察（不计为绿）：既有 `TestResourceRetirePerfGPU` 本次运行失败，断言
`设备跟踪对象数必须回到建立基准（无逐轮残留）`（tracked_base=71, tracked_final=72），
其 `p50_ms=0.6990 / p95_ms=1.1880` 数据仅记录，不作为通过证据。
> 该观察已在 §8 关闭：命名快照证明 71→80→72 的额外对象是内存池按 `kFreeChunkKeep=1`
> 保留的空闲 chunk；测试已改用首次池化预热后的 72 为基线，当前通过。

## 6. r7-full-acceptance（修复前首轮记录；后续处置见 §7/§8）

`scripts/ci/run-r7-acceptance.ps1 -SkipBuild` 结果：

```
core       PASS         exit=0 tests=10
cpu_perf   PASS         exit=0 tests=1
gpu_timing PASS         exit=0 tests=1
visual     PASS         exit=0 tests=3
recovery   PASS         exit=0 tests=3
known_debt KNOWN-FAIL   exit=8 tests=4
```

必测组全部通过，但**明确记录独立债务，不把既有失败或未运行算成全绿**：

| 独立债务 | 本次结果 | 说明 |
| :-- | :-- | :-- |
| `TestRetirementCredentialClock` | Failed（4 项失败） | `Clear()` 非静默拒绝、退休/回收调用点口径、主车道引用头寸、R4-pre-c buffer 覆盖增量接线契约 |
| `TestSubmissionEvidenceChain` | Failed（1/40 项失败） | `VK_ERROR_DEVICE_LOST` 必须给出 `DeviceLost` |
| `TestTextureUseCoverageAudit` | Failed（1/92 项失败） | TUC-2 新增 bindless 采样站点未在清单声明证据来源 |
| `TestRenderPassOwnership` | Failed（exit code 11） | 既有独立债务，未放宽断言 |
| `LogECSCore` 链接 | 历史 Debug 链接债务 | `build/f_build.log` 记录历史 Debug 未解析符号；当前 Release `TestUseEvidenceCore` 与 `TestResourceAcceptancePerf` 链接并运行通过，未重跑 Debug 全矩阵 |
| `TestResourceRetirePerfGPU` | Failed（1/16 项） | 跟踪对象 71→72；如实记录，不作为绿色证据 |

未运行范围：完整引擎示例/全部 GPU 测试矩阵未跑；未修改 SQL；未提交 git。

## 7. 独立债务关闭与全量验证（debt-* 复核，2026-12-21）

状态：六项独立债务已按「先复现、区分源码断言漂移与生产违约」处理；`known_debt` 组现已通过。
全量 CTest 仍有非本债务范围的既有失败，**不宣称全绿**。

### 7.1 逐项结论

| 债务 | 原因 | 处理 |
| :-- | :-- | :-- |
| `debt-lifecycle-diag-link` | `TestResourceLifecycleSnapshot` / `TestResourceTelemetryLedger` 的 inline 代码引用 `hgl::logger::LogECSCore`，`add_ulre_unit_test` 只链 `CMCore` | 两个目标补最小依赖 `LIBS ULRE.Debug`（该库只依赖 CMCore，不引入设备） |
| `debt-render-pass-ownership` | 阶段 9/11 断言仍找 `GLogError(` / `GLogWarning(`，生产日志已迁移到模块日志宏 | 测试断言更新为 `MLogErrorF(` / `MLogWarningF(`，仍要求失败/未证明退役可见；未放宽条件 |
| `debt-retirement-credential-clock` | `ModelTemplateMaterialTable::Clear()` 的日志宏同为 `GLogError`→`MLogErrorF` 漂移；其余三处旧失败已随主线改动收敛 | 断言随日志口径更新，仍钉住非静默拒绝 |
| `debt-submission-evidence-chain` | `QueryToken` 的 `VK_ERROR_DEVICE_LOST` 分支日志已迁到 `MLogErrorF(Vulkan, ...)` | 断言随日志口径更新；DeviceLost 分支与整环标记逻辑保持 fail-closed |
| `debt-texture-use-coverage-audit` | 12-16/17 新增的实例/卡片阴影 bindless 站点未入清单（清单漂移） | 补 4 条清单：`CardShadowLayerTargets.h`=`non-asset`，`InstanceRenderPipeline.cpp`=`share`，两个 CardShadow PCF 用例=`test-bench`；同步 §8.2 文档表 |
| `debt-broad-validation` | — | 见 7.2/7.3 |

### 7.2 实际验证结果

- R7 复跑（该轮）：`scripts/ci/run-r7-acceptance.ps1 -SkipBuild` →
  `core/cpu_perf/gpu_timing/visual/recovery/known_debt` 全部 PASS（exit=0），
  证据更新于 `build/r7-evidence/summary.json`；设备 **AMD Radeon RX 6700 XT**。
  当前含 `dynamic_mesh` 的复跑全部 PASS，见 §8。
- 全量 CTest：
  `ctest --test-dir build -C Release --timeout 90 --no-tests=error --output-on-failure -j 1`
  → **94% tests passed, 30 tests failed out of 491**，总耗时 307.35 s；
  日志 `build/debt-broad-ctest.log`。本债务修复的 6 项均 Passed。
- 独立有界长跑：`TestHotUnloadStressGPU`、`TestGPUModelStress`（`--timeout 120`）→ 2/2 Passed，
  日志 `build/debt-broad-longrun.log`。
- GPU 探针：`TestResourceAcceptanceGpuR7` + visual/recovery 共 7 项（`--timeout 180`）→ 7/7 Passed，
  日志 `build/debt-broad-gpu-probe.log`，真实设备 AMD Radeon RX 6700 XT。

### 7.3 既有失败与未覆盖范围

- 全量 ALL 构建仍有非本债务的既有错误：`MiniPack`（RuntimeLibrary 不一致）、
  `TestBufferSnapshotQueue`（`Buffer` 二义）、`TestFramePassScheduler` / `TestSyncFallback`
  （缺少 `scene` 常量）、`WasmCScriptHost`（缺 `wasm_export.h`）；对应 3 项 CTest 为 Not Run。
- 全量 CTest 其余既有失败（27 项）：`TestCSMIncrementalPass`、`TestGeometryRetireGPU`、
  `TestLineGrowthGPU`、`TestLineShapeGenerator`、`TestDynamicMeshGPU`、
  `TestCardShadowProductionGpuGate`、`TestCardShadowCsmCacheLifeGPU`、
  `TestCardShadowCsmRetirementGPU`、`TestCardShadowPublicExclusionGPU`、
  `TestGeometryIBOWindow`、`TestResourceRetirePerfGPU`、`TestMaterialDataBlockAsset`、
  `TestMaterialAsyncCompiler`、`TestEnvironmentAssetURI`、`TestGeometryRetirement`、
  `TestMaterialRecipeHandleLifecycle`、`TestShaderProgramOwnership`、
  `TestImageViewLifecycle`、`TestBindlessDescriptorLifecycle`、`TestEnvironmentRefs`、
  `TestModelLoadPlan`、`TestGPUModelExpansionAggregation`、
  `shader_resource_schema_regression_gate`（含 `.glsl`/`.interface`/`.pipeline`）、
  `GPUModelChessboardStress`。以上均未计入绿色，也未在本债务范围内修改。
- 未修改 SQL；该轮记录时未提交 git；未触碰 `src/Tools/TexConv`。
生产代码未作改动（未发现需在 R7 验收内修复的新实现缺陷）。
- 注：上述全量 CTest 为历史基线（30 项失败），本次后续复验未重跑完整 491 项矩阵，
  也未把历史失败算作本次通过；当前 R7 验收与针对性回归见 §8。

## 8. 资源登记扩容、撤销日志复用与退休基线复验（2026-12-21）

状态：`scripts/ci/run-r7-acceptance.ps1`（含全量目标构建）最终复跑 exit=0，
`core(10) / cpu_perf(1) / gpu_timing(1) / visual(3) / recovery(3) / dynamic_mesh(2) / known_debt(4)`
全部 PASS；`build/r7-evidence/summary.json` 时间 `2026-12-21T18:46:29`。
提交：`3a0761c12`（槽复用 + 几何扩容 + 探针/退休基线）、
`82e29a3bc`（模板载体阴影配方时序修复）、`fe887be14`（撤销日志缓冲复用 + 16K 探针）。
设备 AMD Radeon RX 6700 XT；Release；Windows x64。

### 8.1 根因与改动

1. **用途槽按精确值扩容**：旧 `ReserveOperationLocked` 在每次登记时把
   `uses/slot_epoch/closure_marks` 等 `ValueArray` 精确 `Reserve(slot_count + new_count)`，
   且没有先扣除空闲槽；4096 项登记触发 4094 次扩容、估算用途槽搬移 1,140,572,024 B。
   `3a0761c12` 先统计 free-list 中可复用槽，仅对新增槽计入边界，并将持久数组改为几何预留；
   保留原有容量预检与失败前不改状态的语义（`src/Vulkan/VKResourceUseSet.cpp`）。
2. **每次登记重建撤销日志缓冲**：`AddUseInternalImpl` / `ExecuteSecondary` 原先在栈上创建
   `UseUndoJournal`，每次登记都由空向量 `Reserve(active_after)` 分配 `closure`/`roots`；
   即使无依赖边，每次新增仍构造并释放这些临时缓冲。按 16384 项无依赖登记估算，
   每项至少 3 次临时分配（新增 `added`、`closure`、`roots`），其中 `closure`(8 B)+`roots`(4 B)
   按 1..16384 累加约为 1.50 GiB 的临时分配/释放量。`fe887be14` 改为在 `state_lock` 内复用
   成员 `scratch_journal` 并保留容量，几何增长日志数组；仅在“可能新增依赖边/更新闭包”时
   预留 `closure`/`roots`，`Open`/重置时清空逻辑内容。无依赖路径不再分配空的闭包日志。
3. **退休基线误把池化预热算入**：命名对象快照显示跟踪对象为
   基线 71 → 首轮上传后 80 → 首轮退休后 72 → 预热后 72 → 结束 72；
   多出的 1 项是 `MemoryPool.Chunk:ResPerfTex_0`，即 `DeviceMemoryPool` 按
   `kFreeChunkKeep=1` 保留的一个空闲 chunk（`DeviceMemoryPool.h:69`、`DeviceMemoryPool.cpp:387`）。
   `TestResourceRetirePerfGPU` 改为在首轮池化内存初始化后建立稳态基线（72），
   仍是 48+6 轮、每轮 4 资产的完整生命周期链，且以首轮后直到结束不再增长作为无逐轮残留判据。

### 8.2 登记探针（`TestResourceAcceptancePerf`，最终一次运行）

每个分位是 128 次 `AddUse` 的批耗时（批计时内包含每次调用后的 `GetUseStorageCapacity()`
观测；本次实测容量 getter 为 **11.17–13.61 ns/次**，128 项约 1.4–1.7 µs，未从批耗时中扣除）。
`estimated_use_relocation_bytes` 仅估算 `ResourceUseSet::Use` 字节搬移，不是全进程分配量。

| 用途数 | 场景（cycle 0，除复用行为 cycle 1） | batch p50 µs | batch p95 µs | 容量增长次数 | 最终容量 | 估算用途搬移字节 |
| --: | -- | --: | --: | --: | --: | --: |
| 4096 | fresh-indexed-dynamic | 168 | 300 | 11 | 4096 | 556,784 |
| 4096 | fresh-unindexed-dynamic | 149 | 218 | 11 | 4096 | 556,784 |
| 4096 | fresh-indexed-prereserved | 48 | 136 | 0 | 4096 | 0 |
| 4096 | same-set-indexed-reuse (cycle 1) | 38 | 121 | 0 | 4096 | 0 |
| 16384 | fresh-indexed-dynamic | 465 | 795 | 13 | 16384 | 2,227,952 |
| 16384 | fresh-unindexed-dynamic | 416 | 737 | 13 | 16384 | 2,227,952 |
| 16384 | fresh-indexed-prereserved | 39 | 123 | 0 | 16384 | 0 |
| 16384 | same-set-indexed-reuse (cycle 1) | 36 | 52 | 0 | 16384 | 0 |

- 绝对耗时随机器/运行漂移；结构性断言为动态增长 ≤16 次、可用槽复用/预分配场景增长为 0。
  复用场景在 `fe887be14` 前同一探针的 16K p50 约 161–169 µs，之后为 35–36 µs；
  4096 项整链路 `ulre.r7-cpu/1`（Open→登记→丢弃）p50 从旧记录 44,480 µs 降到本次
  4,744 µs（p95 5,438 / p99 9,434 / max 10,000；绝对值仅作同机量级参考）。
- `ulre.r7-cpu/1`：n=128 p50=45 / p95=58 / p99=87 / max=113 µs；
  n=4096 p50=4,744 / p95=5,438 / p99=9,434 / max=10,000 µs。
- `ulre.r7-lock/1`：1024 键、3 竞争线程、17,423 次查询；无竞争 p50 0.140 / p95 0.140 µs，
  竞争下 p50 2.670 / p95 3.190 µs，延迟差代理 2.530 µs（仍为代理值，非内核锁等待计数）。
- `ulre.r7-alloc/1`：n=16384，峰值活跃/容量/槽数均 16384；PrivateUsage
  5,627,904 → 11,436,032 B（+5,808,128），PeakWorkingSet=19,128,320 B；
  `Use` 大小 136 B，逻辑清零 16384×136 = **2,228,224 B**。
- `TestResourceAcceptanceR7`：6674 项通过；单 CB n=128/129/4096/16384 登记分别
  126/103/6,920/123,942 µs；退休反例、1024 次换代并发查询与 4096 原子回滚均通过。

### 8.3 真机计时与附加回归

- `TestResourceAcceptanceGpuR7`：187 项通过，32 个计分样本、4 MiB、timestampPeriod=10 ns；
  p50=12.200 / p95=12.520 / max=12.760 µs；验证层错误 0，`No live objects at device destruction`。
  诚实边界：另一次复跑出现过 max=1,262.620 µs 的单点离群（p50=11.880 µs），随后三次独立复跑
  max 分别为 7.880 / 16.000 / 17.560 µs；该用例不设绝对时间阈值，以上单次值不作为性能保证。
- 单独复跑（`ULRE_RETIRE_TRACK_SNAPSHOT=1`，最新构建）`TestResourceRetirePerfGPU` 通过：
  48 个计分轮、6 预热轮、每轮 4 资产；p50=0.890 / p95=1.443 / max=1.691 ms，
  pending_max=4，`total_enqueued=total_released=216`，
  `tracked_cold=71 / tracked_base_after_first_round=72 / tracked_final=72`；
  快照阶段计数 71→80→72→72→72。
- `TestComputeUsesGPU`：541 项通过（真实设备，含 Indirect 用途路径）；
  `TestMultiMaterialModelTemplate`：通过（模板载体修复回归契约）。

### 8.4 未覆盖与门禁

- 本次未重跑完整 491 项 CTest 矩阵（§7.3 历史 30 项失败仍单独记录，未计入绿色），
  未修改 SQL，未触碰 `src/Tools/TexConv` 子模块；未运行 F7 正式 15-block ABBA /
  72,000 样本实验，生产默认保持 `PerItem`，不开放 Composite。
- 未跟踪的 `build-off/` 是离线构建产物，未纳入提交；工作树其余代码改动已按
  `3a0761c12`、`82e29a3bc`、`fe887be14` 分组提交，本报告与 `r7-acceptance-results.json` 单独提交。

## 9. 全量构建与 CTest 复基线（2026-12-21 19:10–19:15）

在 `cd22fd1f3` 之上执行全量 Release 构建与单并发全量 CTest，刷新 §7.3 的历史基线：

```powershell
cmake --build .\build --config Release -- /m:4 /nr:false /v:minimal
ctest --test-dir .\build -C Release --timeout 90 --no-tests=error --output-on-failure -j 1
```

- 全量构建仍有 **2 个既有失败目标**：`MiniPack`（`LNK2038` RuntimeLibrary
  MD/MT 不一致及 `LNK2005` 重复符号）与 `WasmCScriptHost`（缺 `wasm_export.h`）；
  日志 `build/full-build-2026-12-21.log`。其余项目与测试目标完成构建。
- 全量 CTest：**95% tests passed，25 tests failed out of 517**，总耗时 279.89 s；
  日志 `build/full-ctest-2026-12-21.log`。旧 §7.3 的 `TestDynamicMeshGPU` 与
  `TestResourceRetirePerfGPU` 本次均 Passed；当前 25 项失败全部仍在历史失败集合内
  （含 `shader_resource_schema_regression_gate` 的 `.glsl/.interface/.pipeline` 子项），
  无新增失败来自 §8 的资源用途集合/模板载体改动。
- 当前 25 项失败按可观测形态分组（均未在本轮修改，不计入绿色）：
  - 进程异常退出（7 项 `0xc0000409` + 1 项 `SEGFAULT`）：`TestLineGrowthGPU`、
    `TestCardShadowCsmCacheLifeGPU`、`TestCardShadowCsmRetirementGPU`(SEGFAULT)、
    `TestMaterialDataBlockAsset`、`TestMaterialAsyncCompiler`、`TestEnvironmentAssetURI`、
    `TestMaterialRecipeHandleLifecycle`、`TestModelLoadPlan`。
  - 断言失败（17 项）：`TestCSMIncrementalPass`、`TestGeometryRetireGPU`、
    `TestLineShapeGenerator`、`TestCardShadowProductionGpuGate`、
    `TestCardShadowPublicExclusionGPU`、`TestGeometryIBOWindow`、`TestGeometryRetirement`、
    `TestShaderProgramOwnership`、`TestImageViewLifecycle`、
    `TestBindlessDescriptorLifecycle`、`TestEnvironmentRefs`、
    `TestGPUModelExpansionAggregation`、`shader_resource_schema_regression_gate`
    及 `.glsl/.interface/.pipeline`、`GPUModelChessboardStress`。
- 典型原因仅作归类线索：`TestCSMIncrementalPass` 为源码日志文本断言漂移；
  `TestGeometryIBOWindow` 报告 `DynamicMeshRenderPipeline.cpp/.h` 有未登记的 IBO
  裸指针站点；`TestImageViewLifecycle`/`TestBindlessDescriptorLifecycle` 为所有者
  登记契约断言；`shader_resource_schema_regression_gate` 为 golden/注册表数量差异
  （`.glsl` 期望目录注册数不一致）；`GPUModelChessboardStress` 的 CMake 校验报错。
  以上仍需各自归属的后续任务处理，本轮未放宽断言、未掩盖异常退出。
- F7 正式对照（该次复基线时尚未取得原始证据；后续 §10 已补齐驱动与带遥测的四负载
  15-block ABBA 原始证据，但四负载全部 Fail，门禁仍未满足）：生产默认继续保持
  `PerItem`，不开放 Composite，也不把 §8 的局部计时或夹具冒烟当作 F7/F8 结论。

## 10. F7 DynamicMesh ABBA 驱动与逐帧遥测（2026-12-21；含审批后 v2 结果）

**审批后 v2 正式结论（`f7-approved-v2`）：**用户批准双通道协议后，主性能通道在
AMD Radeon RX 6700 XT / Vulkan 8388961、Release、1920x1080、帧率上限 0、
seed 20261221 下执行 `--channel main --blocks 15 --warmup 30 --samples 300`，
Profile Off、遥测关闭、validation 关闭、采样帧无人工 GPU wait（含 flight 去除
`target->WaitFence()` 并改为新鲜网格 ID 非阻塞替换）。四负载均 exit=0、15 个
完整 ABBA block、每负载 18,000 条 v2 raw（9,000/mode）独立复算通过；结果全部
**Fail**（中位/P95 改善均 <2%、CI 全部重叠）：stable 0.982/0.564%，
rebuild 0.122/-0.391%，reuse 0.758/0.238%，flight 0.548/0.546%；P99 回退
分别为 -0.451/+0.347/-0.450/-0.061%（均 ≤1%）。同分辨率 15-block 等价/
验证通道（`--channel equivalence`，Benchmark+telemetry+validation）四负载
exit=0、每负载 60 段、`match=true`，逐块 A/A、B/B、A/B 的采样 draw records/
draw groups/shared use 请求与颜色/深度 FNV1a64 哈希及尺寸一致；flight 非阻塞
替换包含 pending retirement 在飞证据（`max_pending_retirement=1`）。validation
日志 0 VUID、0 错误，故障注入探针仍能被计数并使段失败且不发布报告。主通道
teardown 日志仍有每负载 120 条重复错误级 `Shutdown 推迟`（有界泵动后
`cleanup_failed=false`），作为运行证据保留而不宣称日志无错误。本地 raw/报告/
等价 JSON 位于 `build/f7-formal-v2/`，未提交；生产继续默认 `PerItem`，Composite
保持关闭。以下保留早期驱动接入与历史 v1 记录作为实现背景。

### 早期驱动接入（历史记录）

新增独立 Release 测量程序 `TestProfileF7Measure`（`src/ecs/tests/TestProfileF7Measure.cpp`，
`add_ecs_test` 目标，不加入 CTest 超时门禁）。修复真实离屏世界关闭顺序为
`PrepareClose -> host->DestroyDependents -> Close`，并按 ABBA 段驱动同一
`OffscreenWorld/DynamicMeshRenderPipeline`；每段结束后流水线关闭先推迟，经有界
泵动重试收敛。`BenchmarkRawTextSink` 增加显式 `Close()`；`BenchmarkReportFileSink`
写入报告；同时修复报告 JSON `protocol` 块多闭合一个大括号导致 JSON 不可解析的缺陷
（回归测试检查协议结束边界）。

在 **AMD Radeon RX 6700 XT / Vulkan 8388961**、Release、1920×1080、帧率上限 0、
seed 20261221、`ProfileLevel::Benchmark` 下，对 stable/rebuild/reuse/flight 分别执行
`--blocks 15 --warmup 30 --samples 300`：四负载均 exit=0，各 60 段（15 ABBA block）、
18,000 条 `S` 原始样本（每模式 9,000），四负载合计 72,000 条；每行含 7 个基本 token
+ 14 个遥测 token。`VerifyBenchmarkReport` 独立复算四份 raw 的墙钟汇总与遥测汇总
（每模式 frames=9,000）全部通过；四份报告均为可解析 JSON。**review 修正：**该轮
为修复前历史诊断，日志无 VUID 匹配但每负载有 120 条重复输出的错误级“Shutdown
推迟”，经有界泵动后 `cleanup_failed=false`；验证层仅被枚举，尚不能证明已启用。
旧 v1 raw 不记录环境、段开始/结束或全局 ABBA 顺序，且当时计时含主动 GPU 等待；
当前代码已改为工作流失败传播、v2 原始证据和默认关闭的诊断遥测，尚未据此重测。

| 负载 | 基线中位/P95/P99 (ns) | 候选中位/P95/P99 (ns) | 中位改善 | P95 改善 | P99 回退 | CI 不重叠 | 结论 |
| -- | --: | --: | --: | --: | --: | -- | -- |
| stable | 4,194,000 / 5,066,000 / 5,541,010 | 4,155,000 / 5,031,000 / 5,532,010 | 0.930% | 0.691% | -0.162% | false | Fail |
| rebuild | 4,321,000 / 5,351,100 / 6,942,410 | 4,317,000 / 5,409,050 / 6,852,590 | 0.093% | -1.083% | -1.294% | false | Fail |
| reuse | 4,420,000 / 5,563,050 / 8,543,300 | 4,391,000 / 5,343,000 / 6,809,030 | 0.656% | 3.956% | -20.300% | false | Fail |
| flight | 4,303,000 / 8,077,050 / 8,755,050 | 4,261,500 / 8,032,000 / 8,676,020 | 0.964% | 0.558% | -0.868% | false | Fail |

遥测采集接入：
- `DynamicMeshRenderPipeline` 增加 `DynamicMeshFrameTelemetry` 只读帧快照与
  `ElementRetire`/`ElementRegisterUse`/`ElementRecord` 剖析 scope；构建版本、
  覆盖声明、回池命中、退休泵动/回收/阻塞、用途登记、事务报告、共享缓冲使用计数
  被逐帧观测，不改变回收条件。
- `ResourceUseIndex::Stats` 增加 `register_calls`/`forget_calls`/`forgotten` 计数器。
- 原始 `S` 行扩展 14 个遥测字段：CPU/GPU 时间、进程私有内存/进程历史 working set
  峰值、build/register-use/record/retire 分项、事务引用、用途槽时点快照、索引
  register/query/forget、共享资源 use 请求。历史 v1 格式缺环境/段终结/全局顺序
  证据；review 后当前 v2 格式增加元数据、`B`/`E`、样本 telemetry_state/flags/count，
  并要求逐帧状态有效（合法零值不再被误判为缺失）。`require_telemetry` 拒绝缺失/
  采集错误与 legacy v1，报告独立复算并比对遥测汇总。当前遥测默认关闭，由诊断
  测量在流水线初始化前显式开启。

分项结果（详见 `doc/profiling-f7-measure.md`）：历史诊断记录中 Composite 将采样时点
实际用途槽从 84 降到 20、每帧索引 register 从 129 降到 65、`register_use_ns` 中位
下降约 40–45%，但 `build_ns` 上升（rebuild 41→48 µs、reuse 43→50 µs）、`record_ns`
略升、GPU 中位基本持平；共享资源请求单列且两模式相同（正常帧 48，flight 过渡帧
45）。**review 修正：**reuse 的 P95 改善为 3.956%，并非全部不足 2%；但其中位仅
0.656%、P99 回退 20.300%，四负载 CI 均重叠，性能门禁仍不通过。该轮因主动 GPU
等待、无条件遥测、v1 原始流缺环境/段终结/顺序证据及日志中 120 条重复错误级
Shutdown 推迟，只能作为历史诊断而非正式验收；每负载 18,000×14 共 1,008,000 个
遥测字段，不是 2,160 万。
- 证据工件仅保存在本机 `build/f7-evidence/f7_<load>_raw.txt` / `_report.json`，未提交
  巨型 raw；详细说明见 `doc/profiling-f7-measure.md`。
- **门禁仍未全部满足**：历史比较全部未通过，且 F8 仍需共享缓冲关闭/终态证明独立
  复核、获批协议后的正式复测与两模式逐段负载/输出等价断言（当前驱动仍只校验
  遥测有效性和非零绘制/共享使用，不做逐像素等价）；生产继续保持 `PerItem`，
  不开放 Composite，不宣称 F8 结论。
