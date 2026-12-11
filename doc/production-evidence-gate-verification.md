# 生产证据门禁验证（C06 production-evidence）

> 本文件是 `c06-production-evidence` 的验收记录：**哪些用例构成生产链的证据**、
> **它们各自证明什么**、以及**哪些路径尚未被覆盖**（诚实边界）。
>
> 结论先行：真实上传 / 回读 / 渲染 / 多世界关闭 / 字体·纹理·Buffer·管线协同
> 六条链的证据用例全部通过；**未发现绕行路径**。仍未覆盖的部分见 §4。

---

## 1. 证据分组与结论

| 链路 | 用例 | 结论 |
|---|---|---|
| 上传 → 落位 | `TestGeometryStagingUploadGPU`、`TestBufferUploadUsesGPU`、`TestTextureUploadRetireGPU` | 通过 |
| 回读 | `TestReadbackTrackedGPU` | 通过 |
| 渲染用途登记 | `TestMainDrawUsesGPU`、`TestModelIndirectUsesGPU`、`TestShadowUsesGPU`、`TestOffscreenUsesGPU`、`TestComputeUsesGPU`、`TestLineUseGateGPU` | 通过 |
| 扩容 / 关闭收敛 | `TestLineGrowthGPU`、`TestTextBufferCoverageGPU`、`TestPipelinePassTeardownGPU` | 通过 |
| 退休证据 | `TestBufferRetireGPU`、`TestGeometryRetireGPU`、`TestTextureRetireGPU`、`TestPipelineRetireGPU`、`TestVDMPoolLifecycleGPU`、`TestGeometryPoolCloseGPU`、`TestDeferredRetirementGPU` | 通过 |
| 多世界关闭 | `TestMultiWorldCloseGPU` | 通过 |
| 字体 | `TestFontSourceRetirement`、`TestFontSourceOwnership` | 通过 |
| 边界 / 压力 | `TestProductionBoundaryGuardGPU`、`TestHotUnloadStressGPU`、`TestSubmissionEvidenceGPU`、`TestBufferTransferCapGPU`、`TestGeometryHoldsGPU`、`TestRowRangeAllocationGPU`、`TestWireContractGPU`、`TestResourceRetirePerfGPU` | 通过 |
| 模型装配 | `TestGPUModelComponents`、`TestGPUModelTemplate`、`TestGPUModelExpansionParity`、`TestGPUModelExpansionAggregation`、`TestGPUModelStress` | 通过 |

执行方式与结果：

```
ctest -C Debug -R 'GPU|World|Font|MultiWorld' --output-on-failure
→ 100% tests passed out of 36
```

全量基线见 §3。

---

## 2. 跨资源一致性（为什么「都通过」不等于「没有绕行」）

单点用例只能证明各自路径正确；「某条路径绕过了证据门」必须靠**跨资源契约**兜住。
本阶段落地的三份契约，任何一处退化都会立刻红灯：

| 契约用例 | 钉住的事实 |
|---|---|
| `TestPipelineUseRegistrationContract` | 每处 `BindPipeline(` 之前必须有同块的 `RecordPipelineReadUse(`；门本身四条拒绝路径；句柄必须在建管线处取得 |
| `TestC03CrossCategoryIdentityContract` | Buffer / Texture / Pipeline 三类共用同一套闭环：身份单点派生、覆盖声明 + 在飞查询 + 释放后遗忘、裁决显式 |
| `TestCrossResourceFaultInjection` | 槽表分配/释放失败不改变所有权、闭入容量耗尽不得假冒已闭入、多消费者份额、类间隔离 |

其中 `TestC03CrossCategoryIdentityContract` 在落地时**当场抓出**一个真实缺口：
纹理销毁从未 `Forget` 用途索引键（索引容量 1024 且跨类别共享，最终会把全类别退休
压回 `Unindexed`）。该缺口已修复（`TextureManager::ReleaseTextureIdentity`）。

---

## 3. 全量基线

```
Build  (cmake --build build --config Debug, 串行 /m:1)
       → 仅剩 1 处与本阶段无关的既有失败：WasmCScriptHost 缺 wasm_export.h
         （CMScript 不在本阶段范围）
ctest -C Debug  → 393/393 通过
```

无 `Not Run`、无 `Skip` 误判（环境缺失走 `SKIP_RETURN_CODE 77`，不计通过）。

> 构建提示：并行 `/m` 下曾出现大批 `LNK1235: corrupt or invalid COFF symbol table`，
> 是**多个链接器同时读同一 .lib** 的产物（此前残留的并发构建所致），串行 `/m:1`
> 重建后消失，不是代码问题。

---

## 4. 诚实边界（未被本记录覆盖）

1. **采样用途未逐次登记** ⇒ 纹理仍不声明「覆盖完整」，只做
   `Pending`/`Unknown` 拒绝与释放后遗忘（`Unindexed` 过渡放行）。补齐归 `c24-texture`。
2. **`shutdown_deferred_` 的两条置位路径**（无设备 / `WaitIdle` 未证明完成）在真机
   正常路径不会发生，`TestLineGrowthGPU` 断言的是「不得进入推迟态」，推迟分支本身
   由源码契约钉住，未做行为注入。
3. **`TestLineGrowthGPU` 用离屏 `RenderTo` 而非主窗口 `Render`**：主窗口路径依赖
   交换链取图/提交的成对节奏，单独驱动会留下永不 reset 的命令单元（关闭期如实报
   `Blocked`，属另一条待查线索，见 §5）。
4. 渲染目标 / 描述符 / Material / ModelAsset / Level / Environment 的迁移尚未完成
   （`c33`、`c23`、`c41`–`c45`、`c51`、`c52`），它们的证据门不在本记录范围内。

---

## 5. 遗留线索（未修，记录在案）

以 `world->Render`（主窗口路径）在裸 `AppFramework` 世界里连续出帧后直接关闭，
`GraphicsContext` 会报：

```
buffer lifecycle not converged: pending=27 ... verdict=Pending covered closed=1
```

即这些缓冲的用途集停在「已录制/已提交未 reset」，关闭期无法证明收敛。
真实应用走 `RunFramework` + 交换链节奏时不复现（多世界关闭用例通过）。
需要确认的是：**裸驱动路径是否应当被支持**，还是必须经交换链取图/提交配对。
在结论明确前，任何新增用例都不应以裸 `Render` 作为帧驱动。
