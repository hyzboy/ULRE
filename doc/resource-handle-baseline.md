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
    src/SceneGraph/asset/GeometryAssetRegistry.cpp src/ecs/tests/TestTextureArraySpec.cpp \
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
- `build` 与 `build-bridge` 的结果不可互相替代：桥接/剖析增量只有在
  `build-bridge` 中编译并通过才算被验证。
- 全量 302 项不在每一步执行，按计划在阶段门与最终交接时有界执行。
