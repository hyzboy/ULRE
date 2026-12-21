# P0 审计：Pass 边界 Buffer 快照 —— 生命周期、资源能力与兼容基线

> 本文是 `doc/phase-buffer-snapshot-design-and-plan.md` 的 P0 阶段产出。
> 所有结论均基于当前分支代码的逐行核验（文件:行号锚点），供 P1–P5 实现直接引用。
> 审计日期以提交记录为准；基线提交 `80dfd6c39`。

## 1. 帧生命周期与身份映射

### 1.1 受管帧（Managed Frame）统一入口

`WorldRenderRunner::BeginManagedRenderFrame(delta, need_swapchain_acquire, options)`
（`src/ecs/support/render/WorldRenderRunner.cpp` L640）对**主帧**（acquire=true）与
**每个 RenderTo 离屏帧**（acquire=false，含 CSM 各级联）都会执行。顺序：

1. 若有未发布的 pending 状态 → `PublishCommittedState(false)`；
2. `FreezeFixedPathSnapshot`；
3. **仅主帧**：`ExecuteScenePrePassWorkflow(deltaTime)`（调用点 L660，定义 L597）。
   CSM 级联在此经 `RenderTo` → 嵌套 `BeginManagedRenderFrame`；
4. 仅主帧：AcquireSwapchainImage；
5. `RenderPreBeginFrame` → `render_core->BeginFrame()` → `SetCurrentRenderCmd`；
6. `PrepareRenderPassSetup`（L701；定义 L1809）：
   `SetFrameIndex` → `render_frame_cache.BeginFrame()`（**L1815 frame_serial++**）→
   TransformSystem::SubmitTransformUpdates → CameraSystem::PublishCameraRows →
   RenderCollect → SyncGPUResourceAddresses → RenderBatch → RenderBufferCommit →
   RenderBufferUpload → **RenderFrameSync**（L1856）；
7. `SyncTrace::BeginFrame(world, frame_serial)`；
8. `DebugCaptureQueue::SetFrameSource(world, frame_serial)`（**L708，在 prepass 之后**）。

`PrepareRenderPassSetup` 内 `ExecutionPhase::RenderFrameSync` 阶段执行
`GPUCullSystem::Update`（GPUCullSystem.cpp L2542）——即 **ShadowCull 在每个受管帧
（每个级联 RenderTo 与主帧）都会运行**，无 frame_serial 一次性守卫。

### 1.2 frame_serial 语义与 epoch 冻结点（关键结论）

- `frame_serial` **按受管帧递增**，嵌套 RenderTo 也各自递增；
- prepass（CSM）执行期间，全局 `SetFrameSource` 尚未更新（停留在上一帧/嵌套值）。

⇒ **不能**用全局 frame source 推断快照所属主帧。必须按设计文档引入
`capture_epoch_id`：在**最外层主帧开始、`ExecuteScenePrePassWorkflow`（L660）之前**冻结，
显式传播到 CSM RenderTo / ShadowCull / 主帧；嵌套离屏帧 save/restore。
本审计确认该冻结点存在且唯一，**Shadow/Main 父子关联可证明**（见 1.4），P0 无阻塞。

### 1.3 提交与完成证据（按 RenderTarget 类型）

**主帧（SwapchainRenderTarget，`src/Vulkan/VKSwapchainRenderTarget.cpp`）**
- `EndManagedRenderFrame`（L713）→ `render_core->EndFrame()`（RenderSystemCore.cpp L139：
  仅 `cb->End()`，**不提交**）→ `SubmitFrameToRenderTarget`（WorldRenderRunner.cpp L1868）。
- `Submit`（L217）：waits = slot.image_available + upload lane + extra waits；
  signals = slot.render_finished + main lane NextValue()；`slot.queue->Submit(...)`
  （**每 slot 独立 DeviceQueue，自带 fence 环**）。
- 成功后：`GpuQueryProfiler::FrameSubmitted(slot.queue->GetLastSubmittedFenceIndex())`、
  `DebugCaptureQueue::Process`、in_frame_readback_hook（已提交未呈现窗口）、Present。
- **完成证据 = 提交时在同一 slot.queue 上捕获 `GetLastSubmittedFenceIndex()`**；
  非阻塞轮询用 `WaitFenceAt(idx, 0)`（VKQueue.h L96，timeout=0 为正常轮询非失败）。
  `WaitFence()`（L363）是全量 drain，禁止用于快照完成检查。

**离屏帧（RenderTargetData，`src/Vulkan/VKRenderTargetData.cpp`）**
- `Submit`（L12）：GetQueue()/GetCmdBuffer()；signal = timeline lane NextLaneValue()。
- `BeginRender`（L36）：slot 轮转前 `queue->WaitLastSubmitFence()`（阻塞，默认 1s）。
- `EndRender`（L80）：仅 `cb->End()`。`Clear`（L113）：`device->WaitIdle()` 后销毁
  per-slot cmd/queue/lane（**每槽队列由 CreateOffscreenRT 独占创建**）。
- 完成证据 = 该 RT 自有 queue 的 fence + lane timeline 值。

**ShadowCull 独立提交（GPUCullSystem.cpp）**
- `WaitForCullSlot(slot)`（L2254）：`cull_queue_->WaitFenceAt(cull_cmd_fence_slots_[slot])`
  **默认 1s 阻塞**；submit_fence_slot 在 Submit 前取 `GetCurrentFenceIndex()`。
- HZB `ProcessBuffer`（L2954）与 `PublishDiagnosticCaptures()`（L2964）在此独立提交之后
  ——对该提交而言是合法的发布点。

### 1.4 RenderTo 嵌套与父子关联（可证明）

`RenderTo(req)`（WorldRenderRunner.cpp L1434）：保存当前 target → 等待 saved_target
main lane + `WaitFence()` → 设置 RT/相机覆盖/PassScope（BeginShadow）→
`BeginManagedRenderFrame(delta, false, options)` → … → `EndManagedRenderFrame` →
**`rt->WaitFence()`（CPU 等待）** → `AddFrameLaneWait(rt->GetLane(), rt->GetLaneValue())`
→ `SetSubmitWaitsFromFrameLanes`；RenderToStateGuard 退出时恢复全部状态。

⇒ Shadow→Main 的 GPU 顺序由 timeline lane + fence 双重保证；父子帧关联可由
显式 epoch 传播证明（不依赖全局 frame source 推断）。**P0 阻塞条件不成立。**

### 1.5 线程模型

- `DebugBridgeServer` 是 Thread 子类（ActiveBridge() 单例；Windows 命名管道；
  `ULRE_DEBUG_ON(DebugBridge)` 门控）。**请求在 bridge 线程到达**。
- `DebugCaptureQueue` 内部 MutexLock 保护状态；`RegisterBuffer`/`ProcessBuffer`/注册
  必须在**资源属主/渲染线程**执行（头文件注释约定）。
- 新 `DebugSnapshotQueue` 必须：bridge 线程入队（mutex），渲染线程 arm/record/complete。

### 1.6 SyncTrace 现状

`inc/hgl/vk/VKSyncTrace.h`：`SyncBarrierOrigin { Automatic=0, Manual=1, External=2 }`
（L24）——**尚无 Diagnostic/Capture origin，P2 需新增**（如 Capture=3）。
`SyncBoundaryKind { Acquire, Submit, Present, CommandReset, DeviceLost }`（L54）。
静态 API：BeginFrame/EndFrame/MarkRecordAborted/SetPassIdentity/SetOrigin/
RecordDependency/RecordUse/OnSubmit/OnBoundary/AcquireCapture 等（L288+）。

### 1.7 旧读回路径（必须避开）

`DebugCaptureQueue::ProcessBuffer`（DebugCaptureQueue.cpp L2210）校验后走
`ReadbackBuffer`（VKBufferReadback.cpp L11）：**vkQueueWaitIdle 全量 drain +
独立 staging/cmd/fence/submit + vkWaitForFences(UINT64_MAX) 阻塞**。
新快照路径不得复用该函数；旧 `capture_buffer` 语义保持不变。

### 1.8 P4 待修缺陷（已定位）

`RecordInlineMainCull`（GPUCullSystem.cpp L2270）末尾 **L2492 在主 cmd 录制期间调用
`PublishDiagnosticCaptures()`**（定义 L2497），把尚未提交的录制 stamped 为
submission_succeeded=true。P4 须移到真实提交之后。

## 2. 资源能力清单

### 2.1 创建路径的 usage 事实（决定 TRANSFER_SRC 能力）

| 创建 API | usage（无条件部分） | 位置 |
|---|---|---|
| `CreateSSBO`（宏 `CREATE_BUFFER_OBJECT(SSBO,STORAGE,…)`） | STORAGE \| SHADER_DEVICE_ADDRESS \| **TRANSFER_SRC** | inc/hgl/vk/VKDevice.h L338（宏展开）|
| `CreateArenaBuffer` | STORAGE \| SHADER_DEVICE_ADDRESS \| **TRANSFER_SRC**；HOST_VISIBLE\|HOST_COHERENT 持久映射，ReBAR 优先 DEVICE_LOCAL；**不可 realloc**（地址稳定性红线） | src/Vulkan/buffer/DeviceBufferFactory.cpp L228-238 |
| `CreateDrawCountBuffer` | INDIRECT \| STORAGE \| TRANSFER_DST \| BDA（**无 SRC**） | VKDevice.h L410-417 |

⇒ 经 `CreateSSBO`/`CreateArenaBuffer` 的表类资源**天然具备 TRANSFER_SRC**，
无需为快照秘密重建或全局加 usage（符合设计文档 L123-127 红线）。
P4 的「收敛既有 TRANSFER_SRC 扩展」指 GPUCullSystem 中按 DebugBridge 条件加 SRC 的
输出缓冲（见 2.2），以及评估 CreateSSBO 宏的全局 SRC 是否收敛——**不得破坏现有读回**。

### 2.2 GPUCullSystem 输出缓冲（每世界；EnsureInitialized→CreateOutputBuffers，L1233-1547）

`ULRE_MAX_VISIBLE_ENTITIES = 40960`（inc/hgl/common/RenderOptions.h L85，可 cmake 覆盖）；
`HGL_FRAME_SLOT_TOTAL=8`、`HGL_FRAME_SLOT_MAIN=4`（L40/L44）；kArenaPasses=2；streams=3。

| 缓冲 | usage | 尺寸要点 | 写者 |
|---|---|---|---|
| visible_indices | STORAGE\|BDA\|debug?SRC | 40960×4 | cull shader |
| indirect_commands | INDIRECT\|STORAGE\|BDA\|**SRC\|DST 恒有** | 3×kBatchBlockStride 条 | cull shader + FillBuffer |
| draw_count | STORAGE\|INDIRECT\|BDA\|DST\|debug?SRC | 16B | cull shader |
| l2w_out / cmds_out / mtl_out | STORAGE\|BDA\|debug?SRC | rows×4 / cmds×8 / rows×16 | gather shader |
| custom_data_out | gather\|DST | rows×16 | gather + CPU seed |
| meshlet_work_item(+count) | STORAGE\|BDA\|DST\|debug?SRC | 2×max×sizeof(Item)×8槽；count 16B/槽 | mesh shader |
| late 变体 | 同上 | max/槽 | mesh shader |
| cull_diagnostic | STORAGE\|BDA\|**SRC\|DST 恒有** | kCullDiagnosticSlotBytes×8 | cull shader |
| batch_tag / batch_info | STORAGE\|BDA\|debug?SRC | 8×2×max×4 / 8×2×stride×Row | CPU Map+clear（L2042-2057）+ shader |
| batch_counter | batch\|INDIRECT\|DST | 8×3×stride×4 | shader + FillBuffer |
| expansion_arena | STORAGE\|BDA\|debug?SRC | kExpansionSlotBytes×8 | CPU 每帧种子 + shader |
| hzb_depth | STORAGE\|BDA\|DST\|**SRC 恒有** | mip 链 float 总量 | HZB reduce |

- **重建/代际**：`Shutdown`（L195-225）释放全部缓冲并 `initialized_=false`，下次
  EnsureInitialized 重建；HZB 在 extent 变化（L465-481）与重建（L605-650）时
  **先 cull fence 等待 + device WaitIdle** 再销毁重建，旧 capture id UnregisterTarget。
  ⇒ 快照注册表必须跟踪 generation，销毁/重建时取消未录制的旧代请求。
- 注册现状：17 处 `DebugCaptureQueue::RegisterBuffer` 全在 GPUCullSystem.cpp
  （L297-339、L645、L1449、L2537）；**entity/地址表当前未注册**。

### 2.3 表类资源（CreateSSBO / CreateArenaBuffer ⇒ 具备 SRC）

| 资源 | 属主 | 容量/布局 | 写者 | 重建 |
|---|---|---|---|---|
| ECS.LocalToWorld（"ECS:LocalToWorld"） | 每世界 TransformAssignmentBuffer（ECSContext 私有，不在全局 SSBO 注册表） | 64B/行；ring 总行数 + 4×40960 扩展行/帧槽；Prev/Late/Shadow 段 = base+1/2/3×40960（头 L114-126，cpp L173-195）；AllocateBudgetBuffers L325-356 一次性预算，超设备 SSBO 行限拒绝 | **CPU 持久映射直写**（Write/Map 脏段，cpp L39-44/L243-270）+ GPU expansion/cull shader 写派生矩阵 | Clear() 释放；无运行期扩容 |
| EntityGPUTable GPU 行表 | 每世界 WorldGPUResources（cpp L320-336，BuildWorldRowTable L75-86） | 8 槽 × 40960 行 × 128B ≈ 40MiB/世界 | CPU 脏行上传（UploadEntityGPUDirtyRows L230-238/L345-349）；GPU cull 读 | Release；init 幂等（L129-155） |
| World 地址表 | 每世界 WorldGPUResources（L185-205） | 8×128B = 1KiB；槽 = base+(frame_slot%8)×128（L464-472） | CPU：ECSContext::SyncGPUResourceAddresses（ContextGPU.cpp L72-95）+ world-address sync（L474-530） | 同上 |
| Global 地址表 | 设备级 GlobalSSBOBufferRegistry（cpp L132-165） | 8×128B = 1KiB | CPU CommitSlot（L198-228） | Release（L85-98） |
| ModelTemplatePool | 设备级 ActiveRowPool（CreateArenaBuffer） | 4096 行 × sizeof(ModelTemplateRow)；行0哨兵 | CPU 持久映射（ModelTemplateManager.cpp Write L214） | Create 拒绝重复；不可 realloc |
| ModelPartPool | 同上 | 16384 行 × sizeof(ModelPartRow)；行0哨兵 | CPU | 同上 |
| GeometryAABB | 同上 | 16384 行 × sizeof(GeometryAABB)；与 MeshDrawParams 同 ID 平行表 | CPU 静态写 | 同上 |
| MeshDrawParams / InstanceCustomDataPool | 同上 | 16384 行（16B 行） | CPU | 同上 |
| Meshlet Descriptor/Bounds | 同上 | 65536 行/池 | CPU | 同上 |
| Meshlet Vertex/Triangle | 同上 | 1048576 行/池 | CPU | 同上 |

（池配置表：GlobalSSBOBufferRegistry.cpp L25-45；ActiveRowPool::Create：
src/Vulkan/buffer/ActiveRowPool.cpp L15-90。）

**结论**：上表资源全部具备 TRANSFER_SRC 与 vkCmdCopyBuffer 能力，可注册为快照支持；
`CreateDrawCountBuffer` 类（无 SRC）与任何未来不含 SRC 的资源必须报
`transfer_src_missing`，不得秘密重建。CPU 持久映射写者（HOST_COHERENT）意味着
「producer→TRANSFER_READ 依赖」对 CPU 写不构成 GPU 屏障问题，但 GPU 写段
（expansion/cull/gather/mesh/HZB）必须按设计 §5.2 插入依赖。

### 2.4 其他队列

TextureManager 拥有 GpuUploadQueue + 纹理 DeviceQueue（TextureManager.cpp L26/92/101）；
GpuUploadQueue 支持 buffer-to-buffer copy（GpuUploadQueue.cpp L308-334/L1056-1116），
但**无证据表明其写 2.2/2.3 所列缓冲**（仅纹理/几何上传）。跨队列写者若无法用既有
同步/所有权证明，按设计拒绝（`boundary_unsupported`/`transfer_src_missing` 语义）。

## 3. 兼容基线

### 3.1 构建

`cmake --build E:\ULRE\build --config Debug --target <7 个测试目标> --parallel` 成功
（TestCaptureGroup、TestDebugBridgeLifecycle、TestFramePassScheduler、TestSyncTrace、
TestCullOutputStreamContract、TestGPUModelTemplate、TestCSMIncrementalPass）。

### 3.2 测试结果

| 测试 | 结果 |
|---|---|
| TestCaptureGroup | PASS |
| TestDebugBridgeLifecycle | PASS |
| TestFramePassScheduler | PASS |
| TestSyncTrace | PASS |
| TestCullOutputStreamContract | PASS |
| TestGPUModelTemplate | PASS |
| TestCSMIncrementalPass | **FAIL（Test 27，预先存在，与本特性无关）** |

Test 27 扫描 `example/` 目录寻找 "CameraComponent"，命中
`example\Cull\CullAcceptanceFixture.cpp:42` 导致断言失败。已核验为基线提交前即存在，
**不在本特性范围内修复**；P5 验收以其余测试 + 新增测试为准。

### 3.3 调试通道

仓库根 `ULRE_DEBUG.toml`：`debugbridge = true`、`profui = true`，其余关闭。
`ULRE_DEBUG_ON(channel)` 唯一读取者 src/Debug/DebugChannel.cpp；文件缺失 ⇒ 全关。
快照功能不得要求修改该文件即可工作（无请求时零开销）。

## 4. 可复现有限帧场景（P5 验收用）

| 场景 | exe | 有限帧控制 | 用途 |
|---|---|---|---|
| CullAcceptanceFixture | example/Culling/CullAcceptanceFixture.cpp（已构建） | **CAF_FRAMES=N**（必需）；CAF_SCENARIO=E1..E5；CAF_FRAME_SLEEP_US（bridge 窗口）；CAF_STATIC=1 | 全内置几何（geo:builtin:*）+ ShaderLibrary，无 res/ 依赖；E1 静态多部件、E2 网格+遮挡墙、E3 动态遮挡、E4 相机 yaw 跳变、E5 alpha-test/blend；run_cull_acceptance MCP 判定 |
| GPUModelMultiMaterial | example/Instancing/GPUModelMultiMaterial.cpp（已构建） | **GMM_FRAMES=N**（默认 240，L899-904/L1017） | StandardLitCSM、1 级联（max_distance=30）；CSM/RenderTo 嵌套帧 + 几何/实例关联验收；有 GPUModelMultiMaterialIntegration ctest |

运行约束：外部超时守护 + 按 PID 精确终止；两 exe 均已随基线构建。

## 5. P0 结论

1. **无阻塞**：Shadow/Main 父子关联可证明（1.4）；epoch 冻结点唯一且明确（1.2）。
2. 完成证据按 RT 类型分化（1.3），统一用「提交时捕获 fence index + WaitFenceAt(idx,0)
   非阻塞轮询」，禁止 WaitFence/WaitIdle/ReadbackBuffer。
3. 表类资源天然具备 TRANSFER_SRC（2.1/2.3）；cull 输出按 DebugBridge 条件具备（2.2）；
   注册表需扩展 owner world/generation/usage/ranges/unavailable_reason。
4. SyncTrace 需新增 Capture origin（1.6）；P4 修复点已定位（1.8）。
5. 基线 6/7 测试通过，唯一失败为预先存在的无关缺陷（3.2）。