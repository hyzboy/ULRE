# 固定执行序列清单（A2）

批次 A 第 2 项。目的：把**现在真实存在的**执行序列与提交点写清楚，
作为批次 B「新增受控路径」的插入点依据，以及批次 C/D「谁拥有 barrier / 谁拥有完成态」的判定基线。
所有条目都带 `文件:行`，可跳读验证。行号基线 `6c25ceac8`。

---

## 1. 主帧（swapchain，单阶段 `ForwardPass`）

入口链：`ECSContext::Render` → `WorldRenderRunner::Render` → `RenderDrawOnly`。

| # | 步骤 | 位置 | 是否触碰 GPU | 备注 |
|---|---|---|---|---|
| 1 | 上一帧未发布状态安全网 | `WorldRenderRunner.cpp:459-460` | 否 | `PublishCommittedState(false)` |
| 2 | prepass 计时帧边界 | `:462-463` | 否 | 仅 swapchain 帧 |
| 3 | `ExecuteScenePrePassWorkflow` | `:465-469` / 实现 `:419-453` | **是（子帧）** | `StandardLitCSM` 才动作，见 §3 |
| 4 | `EnsureRenderCoreInitialized` | `:471-473` | 否 | |
| 5 | `AcquireSwapchainImage` | `:475-485` | 是 | 真实同步点（semaphore） |
| 6 | `RenderPreBeginFrame` + viewport 同步 | `:487-500` | 是 | 含 `WaitFence`、纹理上传队列更新 |
| 7 | `render_core->BeginFrame()` | `:502-509` | 是 | 命令缓冲进入 recording |
| 8 | `SetCurrentRenderCmd` / `PrepareRenderPassSetup` / `frame_render_options` | `:511-514` | 否 | **帧作用域起点** |
| 9 | `SyncTrace::BeginFrame` + `DebugCaptureQueue::SetFrameSource` | `:517-521` | 否 | 帧身份在此确定；**source 是进程全局**（批次 D 要改） |
| 10 | `ExecuteScheduledMainFrame("ForwardPass",…)` | `:789-791` → `:893-907` | 否 | 选择单/双阶段 |
| 11 | `EndManagedRenderFrame` | `:525+` | 是 | 见 §2 |

第 10 步内部（`ExecuteScheduledGraphicsPass`，`:794-887`）：

```text
ResetFrame()
 ├─ AddScheduledCull("MainCull", SinglePhase)            计算 pass（GPUCullSystem）
 ├─ AddGraphicsPass("ForwardPass", target, options,
 │      SetupScheduledTarget, RecordScheduledTarget)      图形 pass
 ├─ AddScheduledHZBReduction(...)                        仅 HZBMode::Single / 附件为 swapchain 深度
 └─ Execute(cmd)
      ├─ auto_enabled = ULRE_DEBUG_ON(VkSyncAuto)         FramePassScheduler.cpp:1704
      ├─ shadow_enabled = !auto && ULRE_DEBUG_ON(VkSyncShadow)  :1705
      ├─ BuildAutomaticPlan()  失败 ⇒ 整帧 auto_enabled=false（:1707-1714）
      ├─ for each pass: ExecutePass → ApplyPassResources（legacy barrier）→ BeginRenderPass/EndRenderPass
      └─ 最后一个图形 pass：TransitionSwapchainToPresent + 布局回写（:1716+）
```

`SetupScheduledTarget`（`WorldRenderRunner.cpp:58-115`）是**附件 use 声明的唯一来源**：
逐个颜色附件 `TrackTexture(texture, initial_layout)` + `UseTexture(COLOR_ATTACHMENT_WRITE[+READ])`；
深度按 `depth_read_only` 选 `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` 或 `READ_ONLY_OPTIMAL`。
非 swapchain 目标的 `initial_layout` 直接取 `texture->GetImageLayout()`（**读对象当前状态**，这是批次 C 布局归属要收敛的点）。

---

## 2. 主帧收口与真实提交

`EndManagedRenderFrame`（`:525+`）：

| 步骤 | 位置 | 说明 |
|---|---|---|
| `render_core->EndFrame()` | `:531-534` | **主提交点**：结束 recording 并提交命令缓冲 |
| 失败分支 | `:538-551` | `MarkRecordAborted()` + `EndFrame(NotSubmitted)` + `PublishCommittedState(false)` |
| `SubmitFrameToRenderTarget` | `:556+` | 呈现；`queue_submit` 真实结果由 `SwapchainSubmitSystem::LastQueueSubmit()`（`WorldRenderRunner.cpp:1470`）给出 |
| `PublishCommittedState(submitted)` | 收口处 | pending → committed 只在提交成功时合并 |
| 诊断收口 | `:565-700` | `FrameDebugger::CommitHeldPipelineInspection` / timings / cull diagnostics |

底层提交：`VKQueue.cpp:335` `vkQueueSubmit2(queue,1,&submit_info2,fence)`；失败日志 `:351`。
设备创建强制 synchronization2（`VKDeviceCreater.cpp:738-746`）。

---

## 3. Two-phase 主帧（当前分支主线）

`ExecuteScheduledTwoPhaseMainFrame`（`:909-1012`）一次 `ResetFrame` 后串 8 个 pass，再单次 `Execute`：

```text
MainEarlyCull(compute)
EarlyDepthPrepass      early_depth_options  (bind_color=false, load_color=false, bind_depth=true, load_depth=false, depth_read_only=false)
HZBearlyBuild          ← target->GetDepthTexture()
MainLateCull(compute)  ← 读 Early HZB
LateDepthPrepass       load_depth=true
HZBFinalBuild
UnifiedOpaquePass      depth_read_only=true, load_color=false
TransparentAndOverlayPass depth_read_only=false, load_color=true
Execute(cmd) → CompleteScheduledRenderPass(&transparent_options)
```

前置校验（`:925-931`）：要求 swapchain + 有深度 + `GPUCullSystem` + `PrimitiveRenderSystem`，否则报错返回 false。
`HZBMode::TwoPhase` 下若直接跑单 `ForwardPass` 会被拒绝（`:869-872`）。
跨帧依赖：`HZBFinal` 写 → 下一帧 `MainLateCull` 读，由 S5 buffer 跨帧状态承载（`FramePassScheduler.h` `BufferFrameState`）。

---

## 4. 离屏 / 子 pass：`RenderTo(TargetPassRequest)`

`WorldRenderRunner::RenderTo`（`:1017+`）——**所有多目标 pass（含 CSM 级联、测试 pass）的一等入口**：

1. 取 `req.target`（空则报错，`:1029-1033`）。
2. 保存 `saved_target`；若主帧在途，用 `GetMainLane()/GetMainLaneValue()` 挂 `SetSubmitWaits`（`:1037-1062`）——**车道是本帧第一个真实同步边**。
3. `saved_target->WaitFence()`（`:1065-1067`）——CPU 等待，不是 GPU 依赖。
4. 切换 `Environment().SetRenderTarget(rt)` + `RenderTargetSystem::SetRenderTarget(rt)`（`:1073-1080`）。
5. `BeginManagedRenderFrame(…, need_swapchain_acquire=false, &options)` → `RenderDrawOnly` → `EndManagedRenderFrame`。
6. `RenderToStateGuard`（`:1082-1145`）析构统一还原 target / clear / camera / PassScope（含 `ClearShadow()`）。

> 结论：**固定路径的每个受控步骤应当就是一个 `RenderTo(req)` 子帧**，
> 因为目标切换、pass 作用域、还原逻辑都已经在 guard 里收口，不需要新造机制。

---

## 5. CSM 阴影预 pass（既有的"帧前多目标"实例）

`ExecuteScenePrePassWorkflow` → `MainLightShadowSystem::RenderMainLightShadowPass`（`MainLightShadowSystem.cpp:328,360` 调 `context->RenderTo(req)`，带 `is_shadow_pass`）。
它证明了：帧前可以安全插入若干独立目标 pass，且 `PassScope().IsShadowPass()` 会抑制 cull/HZB 调度（`WorldRenderRunner.cpp:820-822,913-916`）。

---

## 6. 捕获调用点（批次 D 的改造面）

| 调用 | 位置 | 语义 |
|---|---|---|
| `DebugCaptureQueue::BeginFrame/RecordDepthClear/Process` | `VKOffscreenRenderTarget.h:145-147` | 在 `Submit()` 内**同步内联**，一次一图 |
| `DebugCaptureQueue::BeginFrame` / `Process` | `VKRenderTargetSwapchain.cpp:204` / `:315` | swapchain 路径，同样在 Submit 内 |
| `DebugCaptureQueue::RecordDepthClear` | `VKCommandBufferRender.cpp:297` | 录制期记深度 clear 事实 |
| `DebugCaptureQueue::ProcessBuffer` | `GPUCullSystem.cpp:1862,2499,2934,2945` | HZB / draw-count buffer 捕获 |
| `DebugCaptureQueue::BeginFrame/Process` | `DebugViewPass.cpp:526,587` | 调试视图模式 |
| 帧身份注入 | `WorldRenderRunner.cpp:520` → `DebugCaptureQueue.cpp:568` | `SetFrameSource` 进程全局，跨世界共享 |
| 提交后门控 | `DebugCaptureQueue.cpp:1103+` | submitted ∧ opt-in ∧ managed_pass ∧ 同图形队列 ∧ 布局==SHADER_READ_ONLY ∧ frame≠UINT64_MAX |

多附件的三处硬阻塞：
1. `VKOffscreenRenderTarget.h:58` `GetColorCount()<=1` 才允许注册；
2. `:52-76` 只有单个 `debug_capture_target` 身份，无附件序号、无代际；
3. `Submit()` 内联 `Process()` ⇒ N 个附件 = N 次同步读回，帧时间线性放大。

---

## 7. 尚未接管 / 必须保持 legacy 的部分（继承 `resource-sync-range-model.md` §7.5、§10）

| 边 | 现状 | 本任务处置 |
|---|---|---|
| transfer 读回（`VKTextureReadback` / `VKBufferReadback`） | 独立 `vkQueueSubmit` + `vkQueueWaitIdle`（`VKTextureReadback.cpp:154,224`）；`MakeBarrierStage` 由布局反推前态（`:29,149`） | 批次 D 改为「组批 + 有界等待」，**不**沿用布局反推 |
| 采样器隐式读（shader 内 texture） | 计划不覆盖，靠 legacy/布局约定 | 保持 legacy，登记为 `legacy` |
| 跨队列（transfer queue） | 无 owning queue 概念 | 保持同队列；越界即拒绝 |
| swapchain present 边 | `TransitionSwapchainToPresent` 固定路径尾部 | 不改语义，只补登记 |

---

## 8. 给批次 B/C/D 的插入点结论

1. **配置冻结点**：`BeginManagedRenderFrame` 第 8–9 步之间（`:511-521`）。此处已有 `frame_serial`、`frame_render_options`、PassScope，且尚未录制任何命令。
2. **路径选择点**：`ExecuteScheduledMainFrame`（`:893-907`）——在此按冻结快照分流到受控 MRT 序列，与 two-phase 完全同构。
3. **同步事务点**：`FramePassScheduler::Execute`（`:1688+`）——整帧回退已在计划阶段成立；
   **缺的是 `ExecutePass` 中途失败的补偿**（`ExecutePass` 在 `:993`，失败仅 `return false`），批次 C 补。
4. **捕获身份点**：`VKOffscreenRenderTarget::Submit()` 内联处 + `DebugCaptureQueue::Process`——批次 D 改成「组登记 → 批提交 → 有界完成 → 单一 manifest」。
