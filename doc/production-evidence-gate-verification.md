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
3. **`TestLineGrowthGPU` 用离屏 `RenderTo` 而非主窗口 `Render`**：主窗口路径关闭时
   仍有一条未收敛线索（已缩窄，见 §5），结论落地前该用例保持离屏驱动。
4. 渲染目标 / 描述符 / Material / ModelAsset / Level / Environment 的迁移尚未完成
   （`c33`、`c23`、`c41`–`c45`、`c51`、`c52`），它们的证据门不在本记录范围内。

---

## 5. 遗留线索：主帧（交换链）驱动后关闭未收敛（`c06-bare-render-path`）

### 5.1 现象（可稳定复现）

以 `world->Render`（交换链主帧）在 `AppFramework` 世界里连续出帧（≥5 帧）后关闭：

```
GraphicsContext::Close：Buffer 生命周期未收敛，未销毁任何模块（可重试）：
  buffer lifecycle not converged: pending=27 shares=0 retire_pending=0 retire_waiting=0
  [ ... verdict=Pending covered closed=1 ... ]
[AppFramework] 关闭未达终态，保留依赖树与设备（leak_and_report，可重试）
→ 之后 GraphicsContext 析构判定「关闭未成功」并 abort
```

离屏 `RenderTo` 路径**不复现**（`TestOffscreenUsesGPU`、`TestLineGrowthGPU` 全绿）——
因为 `RenderTo` 每帧自带 `WaitFence`，用途集在下一帧 image/slot 复用时必然收敛。

### 5.2 已排除的假设（实测）

| 假设 | 验证方式 | 结果 |
|---|---|---|
| 世界自身关不掉 | 看 `ECSContext::Close` 报告 | **排除**：`status=Closed stage=DestroyDependents`，世界侧成功 |
| 主帧命令单元的用途集持有这些身份 | 实现 `IRenderTarget::ConvergeUseSetsForClose()`，在 `ECSContext::Close` 的 `RetireResources` 起点（设备已静默）对交换链**排空全槽 + 逐 image `TxConvergeUseSet` + 退休槽事务**，然后重跑复现 | **排除**：收敛入口返回成功、无任何未收敛日志，`GraphicsContext::Close` 仍报 `pending=27` ⇒ 持有者不是主帧命令单元 |

该尝试已回退（不留半成品接线）；复现用例随之删除，结论保留在此。

### 5.3 剩余可疑持有者（下一步的排查对象）

主帧命令单元之外，仍会「持有用途且在关闭前不 reset」的集合：

1. **剔除 compute 命令单元**（`GPUCullSystem`：主剔除 + HZB 归约，每帧录制并提交，
   用途集在下次 `Begin()` 才收敛）；
2. **阴影离屏目标**的命令单元（`MainLightShadowSystem` 的 pass）；
3. **上传队列**的 transfer/graphics 命令单元（`GpuUploadQueue`）。

### 5.4 下一步（精确到可执行）

1. 让阻塞诊断**说出持有者**：扩展 `DescribePendingLifecycleBlockers`，对每个
   `Pending` 身份打印其 `ResourceUseSet` 的 **label** 与状态（`held`/`recording`/
   `resubmittable`）。当前报告只有 `verdict=Pending covered closed=1`，无法归因。
2. 按 label 定位到上表某一项，在**该所有者**的关闭路径收敛（不是继续在 GC 门口兜底）。
3. 复现用例作为回归门：`Tick+Render×N + Close` 必须达终态成功；
   在此之前，新增用例不得以裸 `Render` 当帧驱动（`TestLineGrowthGPU` 用 `RenderTo`
   正是因此）。

