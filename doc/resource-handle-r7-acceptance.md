# R7 全链路验收（r7-scale-atomicity / r7-retirement / r7-visual-recovery / r7-performance / r7-full-acceptance）

状态：**必测四项通过；独立债务如实记录，不宣称全绿**。工作树证据，未提交 git。测量与逐项字段见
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

## 5. r7-performance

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

## 6. r7-full-acceptance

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

- R7 复跑：`scripts/ci/run-r7-acceptance.ps1 -SkipBuild` →
  `core/cpu_perf/gpu_timing/visual/recovery/known_debt` 全部 PASS（exit=0），
  证据更新于 `build/r7-evidence/summary.json`；设备 **AMD Radeon RX 6700 XT**。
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
- 未修改 SQL；未提交 git；未触碰 `src/Tools/TexConv`。
生产代码未作改动（未发现需在 R7 验收内修复的新实现缺陷）。
