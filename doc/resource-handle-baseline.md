# ResourceHandle 整改基线（R0-2 实测）

本文件记录整改**起点**的真实测试状态，供后续每一步对比。任何「通过」都必须是
本次显式执行的结果，不引用历史报告。

- 起点提交：`54af7e5613364e4959c1243428e932863599403e`
- 执行环境：Windows，`Visual Studio 18 2026` 生成器
- 构建目录：`build`（`ULRE_ENABLE_DEBUG_BRIDGE=OFF`、`ULRE_ENABLE_PROFILING=OFF`），
  `build-bridge`（两者均 `ON`）
- 测试总数：`build` 注册 302 项

## 1. `build`（DebugBridge OFF / Profiling OFF）CPU 相关子集

命令：

```
ctest --test-dir build -C Debug -R "^(TestResourceHandleCore|TestTextureHandleLifecycle|TestPrimitiveHandleLifecycle|TestModelTemplateHandleLifecycle|TestMaterialRecipeHandleLifecycle|TestPipelineHandleLifecycle|TestDeferredRetirementQueue|TestResourceTelemetryLedger|TestSubmissionTracker|TestFrameSubmission|TestGeometryRetirement|TestTextureArraySpec)$" --output-on-failure --timeout 120
```

结果：**12 项中 10 通过、2 失败**，总耗时 1.34 s。

| 测试 | 结果 |
| :--- | :--- |
| `TestResourceHandleCore` | Passed |
| `TestTextureHandleLifecycle` | Passed |
| `TestPrimitiveHandleLifecycle` | Passed |
| `TestModelTemplateHandleLifecycle` | Passed |
| `TestMaterialRecipeHandleLifecycle` | Passed |
| `TestPipelineHandleLifecycle` | Passed |
| `TestDeferredRetirementQueue` | Passed |
| `TestResourceTelemetryLedger` | Passed |
| `TestSubmissionTracker` | Passed |
| `TestFrameSubmission` | Passed |
| `TestGeometryRetirement` | **Failed（既有）** |
| `TestTextureArraySpec` | **Failed（既有）** |

## 2. `build-bridge`（DebugBridge ON / Profiling ON）

命令：

```
ctest --test-dir build-bridge -C Debug -R "^(TestResourceTelemetryJson|TestResourceTelemetryLedger|TestDebugBridgeLifecycle|TestSyncTrace)$" --output-on-failure --timeout 120
```

结果：**4 项全部通过**，总耗时 1.47 s。

| 测试 | 结果 |
| :--- | :--- |
| `TestDebugBridgeLifecycle` | Passed |
| `TestSyncTrace` | Passed |
| `TestResourceTelemetryLedger` | Passed |
| `TestResourceTelemetryJson` | Passed |

## 3. 两项既有失败的具体原因

### 3.1 `TestTextureArraySpec`

```
打开文件: example/Material/PBRSpheres.cpp ... 失败
TestTextureArraySpec 失败: 示例不再手工装配数组
TestTextureArraySpec: 1 项失败
```

测试对已删除的示例源码做**文本契约**断言。`example/Material/PBRSpheres.cpp`
在本仓库历史中已不存在，属于测试未同步，与资源句柄化无关。

### 3.2 `TestGeometryRetirement`

```
=== TestGeometryRetirement: 350 项通过，3 项失败 ===
必须先绑定时钟再解除门禁（反了会在没有凭据的世界里放开卸载）
解除门禁必须以「队列非空」为前提（没有队列就没有有界阈值）
水印必须每轮取一次并在循环外取（同轮所有记录看到同一个视图）
```

3 项失败全部是 `SegmentContains` 形式的**源码文本契约**断言，对
`GeometryAssetRegistry.cpp` 的段落做字面匹配；行为断言 350 项全部通过。

## 4. 归属确认

```
git log --oneline b2558778c~1..HEAD -- src/ecs/tests/TestGeometryRetirement.cpp \
    src/Scene/vulkan/assets/GeometryAssetRegistry.cpp src/ecs/tests/TestTextureArraySpec.cpp \
    example/Material/PBRSpheres.cpp
（无输出）
```

- 上述文件在本分支的资源句柄化提交（`b2558778c..HEAD`）中**均未被修改**。
- `GeometryAssetRegistry.cpp` 的最后修改来自更早的提交
  `dc8ac518f`（S1 fail-closed）与 `f59745b90`（R5-d2），二者都是本分支的祖先。
- `example/Material/PBRSpheres.cpp` 在本仓库历史中已无记录。

结论：两项失败**先于**本轮整改存在，不属于本次重构引入。整改期间不修改它们；
若后续需要修复，单独成步、单独提交。

## 5. 后续步骤的基线口径

- 本文件列出的 10 + 4 项通过与 2 项既有失败，是后续每一步的对照基线。
- 后续步骤新增的测试必须全绿；不得以「基线本来就有失败」为由放过新失败。

---

## 6. 修订后基线（2026-12-04，显式重建）

§1–§5 只运行了既有 `ctest`，没有重建步骤，不满足 R0-2 的原始验收。本节是补做
的重建基线，命令、退出码与失败原文均来自本次实际执行。

- 起点：`e53496c341458576a45e56f4ba2cd2b72a3ea152`
- 环境变量：`MSBUILDDISABLENODEREUSE=1`，且向 MSBuild 传 `/nodeReuse:false`
  （依据 `doc\backlog.md:366-376`：常驻 worker node 争抢 `.tlog`/`.lib` 会产生假链接错误）

### 6.1 构建命令与结果

```
cmake --build build --config Debug --parallel 2 --target <20 个资源测试目标> -- /nodeReuse:false
→ EXIT 0，34 s（2026-12-04T19:37:28）
```

`build-bridge`：

```
cmake --build build-bridge --config Debug --parallel 2 --target TestResourceTelemetryJson TestResourceTelemetryLedger TestDebugBridgeLifecycle TestSyncTrace -- /nodeReuse:false
→ EXIT 1：ULRE.ECS.Render.lib : fatal error LNK1235: corrupt or invalid COFF symbol table（TestDebugBridgeLifecycle 链接时）
```

**已复现的构建竞态**（本次三次命中，非目标自身缺陷）：

| 范围 | 并行度 | 共享库状态 | 结果 |
| :--- | :--- | :--- | :--- |
| build，20 目标 | `--parallel 2` | `ULRE.ECS.Render.lib` 需重链 | 第 1 次 `TestPrimitiveHandleLifecycle` LNK1235，第 2 次 `TestModelTemplateHandleLifecycle` LNK1235（命中目标不同） |
| build，`ULRE.ECS.Render` 单目标 | `--parallel 1` | 重链 | EXIT 0 |
| build，20 目标 | `--parallel 2`（库已最新） | 不需重链 | EXIT 0 |
| build-bridge，4 目标 | `--parallel 2` | 需重链 148 MB 库 | `TestDebugBridgeLifecycle` LNK1235 |
| build-bridge，4 目标 | `--parallel 1` | 重链 | EXIT 0 |

结论：**当同一次调用既要重链 `ULRE.ECS.Render.lib` 又要并行链接依赖它的测试时，
会读到写了一半的库**。正确做法是先把共享大库单独构建、再并行构建测试；无法预知时
用 `--parallel 1`。这不是测试失败，也不得记成测试失败。

### 6.2 测试结果

`build`（20 项，`--timeout 120`，2026-12-04T19:37:32）：

```
ctest --test-dir build -C Debug -R "^(...20 项...)$" --output-on-failure --timeout 120
→ 19/20 通过，CTEST_EXIT=8
```

唯一失败：

| 测试 | 原文 |
| :--- | :--- |
| `TestTextureArraySpec` | `打开文件: example/Material/PBRSpheres.cpp ... 失败` → `读不到示例源码（需在仓库根目录运行）` → `示例不再手工装配数组` → `1 项失败`（`TestTextureArraySpec.cpp:506,38,613`） |

`example\Material\PBRSpheres.cpp` 当前不存在，属**夹具缺失**，与资源句柄整改无关；
`TestTextureArraySpec` 因此只能保持失败，不得为了全绿删断言。

**与 §3.2 的差异**：`TestGeometryRetirement` 本次**通过**，此前记录的 3 项源码文本
契约失败不再复现。原因尚未查清（该文件不在 `54af7e5..HEAD` 的改动范围内），因此
本基线**不**声称它已修复，也不把它算作本次整改的成果；后续若再次复现，按新失败处理。

`build-bridge`（4 项，2026-12-04T19:39:16）：

```
ctest --test-dir build-bridge -C Debug -R "^(TestResourceTelemetryJson|TestResourceTelemetryLedger|TestDebugBridgeLifecycle|TestSyncTrace)$" --output-on-failure --timeout 120
→ 4/4 通过，CTEST_EXIT=0
```

### 6.3 本基线的效力与缺口

- 有效：20 + 4 项均在**本次重建**的产物上运行；失败原文与退出码可复核。
- 未覆盖：GPU 用例（`TestHotUnloadStressGPU`、`TestDeferredRetirementGPU`、
  `TestSubmissionEvidenceGPU`）本次未运行，不能引用为通过；R7/R11 另行有界执行。
- 未覆盖：Profile 相关的非桥接配置组合；由 `rh9-build-matrix` 负责。
- 后续每一步的对照基线以**本节**为准；§1–§5 仅作历史记录。
- `build` 与 `build-bridge` 的结果不可互相替代：桥接/剖析增量只有在
  `build-bridge` 中编译并通过才算被验证。
- 全量 302 项不在每一步执行，按计划在阶段门与最终交接时有界执行。

## 7. 当前 HEAD 重建基线（2026-12-04T20:3x，rh0-baseline 复跑）

起点 `6e80903f62d667bb5130efb7065db60f9fe3efde`（含 `TestResourceHandleCore` 的
G5 断言修正：仓库当时把「封存槽阻断本次分配」写进了测试，与本步实现
`6e80903f6`「封存后继续查可用槽」矛盾，属测试未同步，已改为断言「换新槽且不回绕」）。

命令（两者均未加管道，退出码直接来自 cmake/ctest）：

```
set MSBUILDDISABLENODEREUSE=1
cmake --build build        --config Debug --target <16 项资源测试> --parallel 1   → EXIT 0，97 s
cmake --build build-bridge --config Debug --target <同上 16 项>   --parallel 1   → EXIT 0，42 s

ctest --test-dir build        -C Debug -R "^(...16 项...)$" --timeout 120 → 16/16 通过
ctest --test-dir build-bridge -C Debug -R "^(...16 项...)$" --timeout 120 → 16/16 通过
```

16 项：`TestResourceHandleCore` `TestResourceDomain` `TestResourceDomainResolve`
`TestSlotMapCapacity` `TestResourceHandleCodec` `TestResourceLifecycle`
`TestResourceBorrow` `TestResourceDependencyGraph` `TestRetirementTransaction`
`TestRetirementQueueSource` `TestDeferredRetirementQueue`
`TestTextureHandleLifecycle` `TestPrimitiveHandleLifecycle`
`TestModelTemplateHandleLifecycle` `TestMaterialRecipeHandleLifecycle`
`TestPipelineHandleLifecycle`。

- 本次未命中 LNK1235（重链 `ULRE.ECS.Render.lib` 时用 `--parallel 1`，与 §6.1 结论一致）。
- 这只是**这些目标**在本次重建上的结果，不外推为「全部消费者均已重建」。
- `TestTextureArraySpec` 的夹具缺失失败（§6.2）与 GPU 用例仍未在本节覆盖。

## 8. R0–R1 安全链整改后的双配置验证（2026-12-04T21:0x）

本次整改共 14 个提交（`6e80903f6..6055607b9`），核心改动：独立控制存储、活目录解析、
预留-提交退役事务、完整设备代际比较。验证命令与结果：

```
set MSBUILDDISABLENODEREUSE=1
（逐目标单独调用，循环 16 项）
cmake --build build        --config Debug --target <t> --parallel 1 → 全部 EXIT 0
cmake --build build-bridge --config Debug --target <t> --parallel 1 → 全部 EXIT 0

ctest --test-dir build        -C Debug -R "^(16 项)$" --timeout 120 → 16/16 通过
ctest --test-dir build-bridge -C Debug -R "^(16 项)$" --timeout 120 → 16/16 通过
```

### 8.1 LNK1235 的新观察（与 §6.1 结论不完全一致）

本次在 `--parallel 1` 的同一次多目标调用里仍两次命中
`ULRE.ECS.Render.lib : fatal error LNK1235`（命中 `TestPrimitiveHandleLifecycle`、
`TestModelTemplateHandleLifecycle`），而把每个目标拆成**独立 cmake 调用**后
从未复现。因此 §6.1「只要 `--parallel 1` 就安全」不成立：更准确的表述是
「同一 MSBuild 调用内共享大库的重链与依赖测试的链接并发仍可能读到写了一半的库；
逐目标单独构建是本机可复现的规避方式」。根因仍未定位，不归因为代码缺陷。
**订正**：后续复跑在逐目标串行下仍两次命中同一库（见 §9.1），该「规避方式」只降低概率。

### 8.2 语义变更（与旧基线不同，不是回归）

- `TestResourceHandleCore` G6：设备换代后旧表**拒绝新分配**（设备重建必须新域），
  原「换代后旧表继续分配」的断言已按契约改掉。
- `TestResourceHandleCore` G5：封存槽不阻断本次分配，改为断言换新槽且不回绕。
- `TestResourceDomainResolve` R3：改为真实析构 owner + 同址重建，不再调用活表关闭。

## 9. R1 证据真实化复跑（2026-12-04T23:13，rh0-baseline 重验）

起点 `HEAD c36e1f91a`（R0–R1 整改链末端）。为把 `scripts/ci/evidence/rh0-baseline.json`
从批量补录时间戳改为可复现实测，重跑 §7 的 16 项清单，命令未加管道，退出码直接来自
cmake/ctest：

```
set MSBUILDDISABLENODEREUSE=1
（16 项目标 × build / build-bridge，逐目标单独调用 --parallel 1，共 32 次，全部 EXIT 0）
ctest --test-dir build        -C Debug -R "^(16 项)$" --timeout 120 → 16/16，23:14:28，Total Test time 1.35 s
ctest --test-dir build-bridge -C Debug -R "^(16 项)$" --timeout 120 → 16/16，23:15:08，Total Test time 1.34 s
```

逐项结果（含各自实测时刻与 ctest 汇总行）写入 `scripts/ci/evidence/rh0-baseline.json`
的 `tests[]`（32 条，每个配置 16 条）。构建时刻范围 23:13:55–23:15:04。

### 9.1 LNK1235：§8.1 的「逐目标构建可规避」结论被推翻

本次前两轮尝试仍在 `build-bridge` 命中 `LNK1235`，且**都是逐目标单独调用**：
23:11:29 的 `TestPrimitiveHandleLifecycle`、23:12:55 的 `TestModelTemplateHandleLifecycle`，
报错对象都是同一个 `build-bridge\out\Windows_64_Debug\ULRE.ECS.Render.lib`。因此 §8.1
「逐目标单独构建是本机可复现的规避方式」降级为「降低概率」，不是可靠规避。

定位实验（同一 153 MB 静态库）：

- 报错后删除该库并用 `--target ULRE.ECS.Render` 重建，随后连续两个消费者链接均成功；
  链接前后该库 SHA256 与长度不变，说明**消费者链接不会改写**它，损坏来自它自身的一次写入。
- 重建后同一轮 32 次构建全部一次通过，未再命中。
- 仍未确认的点：单目标串行下为何会出现「写了一半的库」；未排查杀软实时扫描与
  `lib.exe` 对该尺寸库的行为。本节只记录现象与可复现的处置（删库重建），不据此改代码。

### 9.2 范围重申

这只是上述 16 个目标在本轮重建后的结果，不外推为「全部消费者均已重建」；
`TestTextureArraySpec` 的夹具缺失失败（§6.2）与 GPU 用例仍不在本节覆盖范围。
