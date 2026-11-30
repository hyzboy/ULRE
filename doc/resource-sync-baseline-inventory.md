# 资源同步基线盘点（S0）

依据：`doc/resource-sync-debugbridge-migration-plan.md` §S0。
本文件只记录**实测事实**与**缺口**，不含建议改动，也不把未验证现象定性。
状态：静态清点已完成；S1 的开关等价证据见第 6 表（single / two_phase，各含开关两态）。

S2 补充（纯 CPU，生产路径零改动）：资源身份与范围模型已落地，契约见 `doc/resource-sync-range-model.md`，
可执行副本为 `src/ecs/tests/TestSyncPlan.cpp`（21 例）。本文件表 2–表 5 的缺口（无身份、无范围、无多读者前沿、
无初始状态来源、无拒绝接管语义）由该模型覆盖，但**尚未接入** `FramePassScheduler`——接入属于 S3。

---

## 表 1　环境基线

| 项 | 值 |
|---|---|
| 基线 HEAD（S0 时点） | `203fbad8698e2cd8e28660649c3a04237206fa80` |
| 分支（会话） | `feat/two-phase-hiz-pass-scheduler` |
| 生成器 / 平台 | `Visual Studio 18 2026` / `x64`（多配置，命令需带 `--config`） |
| Vulkan SDK | `C:/VulkanSDK/1.4.363.0` |
| Synchronization2 | 设备创建时强制要求 `vkCmdPipelineBarrier2` + `vkQueueSubmit2`（`VKDeviceCreater.cpp:736-746`） |
| 诊断通道 | `ULRE_DEBUG_ON(VkSync)` 运行时判定，对应 `channels.vksync`（`inc\hgl\common\DebugChannel.h:64`） |
| 现有诊断快照先例 | `FrameDebugger::RecordDispatchTrace/CopyDispatchTrace/GetDispatchTraceJSON`（`inc\hgl\vk\FrameDebugger.h:245-266`） |

子模块（关键项，`git submodule status` 头 10 行）：

```text
05b030116b8134731c1a449a93bbd25e32841627 CM2D              heads/master
c739348bb2fb1fe1eaa2a3abfe5bfc3592b42604 CMAssetsManage     heads/feature/asset-memory-index
8fea05fe23b15c83e716b9f6b5ac5e9e285044ab CMAudio             heads/master
31906852c74f85d1ff12740dcb8cc4705efe1946 CMCMakeModule       heads/feature/hgl-type-hardening
5e1ce7c696b3b39e67b5c4a16f5a666d15bb2d2c CMCore              heads/master
1173a0c1b68f31a59a267593af5c35c7f3a25c9d CMCoreType          heads/feature/cmhash-extract
4df0841c5672d094dc649ae9ddb4a99a748794c1 CMGUI               heads/main
c5be5c24198fbc5af87af005838c09bbcf6fd3f4 CMHash              heads/feature/cmhash-extract
03b6623df1ebb9a089913280865fd1372b48dc57 CMMath              heads/master
82c07206cd9e6846c300173bb4d59a81eb901ae4 CMQT                heads/main
```

### S0 时点的工作树状态（现已全部入库）

S0 冻结基线时工作树有 4 个已修改文件。它们**已全部提交**，不再是未提交改动：

| 文件 | 入库提交 |
|---|---|
| `inc/hgl/vk/VKCommandBuffer.h` | `eec92349b` |
| `src/Vulkan/VKCommandBufferRender.cpp` | `eec92349b` |
| `src/Vulkan/VKQueryProfiler.cpp` | `1e37c7b7f` |
| `src/ecs/support/render/FramePassScheduler.cpp` | `eec92349b`（present 时序）→ `90694c986`（S7 回退隔离） |

当前工作树只剩未跟踪产物（`res/`、`src/Tools/GLTFConvert`、`src/Tools/TexConv`，以及已由 `.gitignore` 忽略的 `.ulre-analysis/`、`caf_out.txt`、`cbdump_*.raw`）。这些**都不属于同步迁移**，重置它们不会影响 S0–S7 的任何结论。

---

## 表 2　屏障调用点（`src` + `inc`，排除 `src/Tools/**`）

**结论（静态，S0 时点）**：生产代码里同步2 屏障原有两处提交口 —— `VulkanCmdBuffer::PipelineBarrier2`（`VKCommandBuffer.cpp:85`）与 `VKBufferReadback.cpp:59` 的原生调用。S1 已把后者收敛进前者。
**结论（S0 时点 → S7 现状）**：S0 时生产代码里同步2 屏障原有两处提交口 —— `VulkanCmdBuffer::PipelineBarrier2`（`VKCommandBuffer.cpp:93`）与 `VKBufferReadback.cpp:59` 的原生调用；且三个便利 wrapper 各自直连 `dev_attr->cmd_pipeline_barrier2`，绕过 `PipelineBarrier2`，"单一提交点"当时**不成立**。

S1 已收敛：`VKBufferReadback.cpp` 改走 `cmd->PipelineBarrier2(&dependency)`，三个 wrapper 也改为构造 `Vk*Barrier2` 之后调用 `PipelineBarrier2`。现在唯一提交点是 `VKCommandBuffer.cpp:93`，由 `scripts/ci/sync-inventory.ps1 -CheckSingleSink` 守护（判据：除该行外不得出现 `cmd_pipeline_barrier2` 直调）。

### 2.1 提交口

| 位置 | 资源 | 说明 |
|---|---|---|
| `src\Vulkan\VKCommandBuffer.cpp:93` | 任意 `VkDependencyInfo` | **唯一**提交点；先 `SyncTrace::RecordDependency` 再提交 |
| `src\Vulkan\VKCommandBuffer.cpp`（`MemoryBarrier2` / `BufferMemoryBarrier2` / `ImageMemoryBarrier2`） | 单元素 wrapper | S1 起构造 `Vk*Barrier2` 后调用 `PipelineBarrier2`，不再直连 |
| `src\Vulkan\VKBufferReadback.cpp:59` | buffer（readback staging） | **已收敛**：改走 `cmd->PipelineBarrier2(&dependency)`（S1-4） |

### 2.2 主帧 / 引擎内自动路径

| 位置 | 资源 | src → dst | 所属 |
|---|---|---|---|
| `src\ecs\support\render\FramePassScheduler.cpp:398` | 每 pass 声明的 image/buffer | 由 `Build*Barrier` 决定 | `FramePassScheduler::ExecutePass`，**自动** |
| `src\Vulkan\VKCommandBufferRender.cpp:199` | 附件 color/depth | `COLOR/DEPTH_STENCIL_ATTACHMENT → 同名 ATTACHMENT`（layout 转换） | `BeginRendering`，`resources_prepared` 为假时 |
| `src\Vulkan\VKCommandBufferRender.cpp:391` | swapchain color | `COLOR_ATTACHMENT_WRITE → present`（`COLOR_ATTACHMENT_OUTPUT → BOTTOM_OF_PIPE`） | `TransitionSwapchainToPresent`，**未提交实验** |
| `src\Vulkan\VKCommandBufferRender.cpp:486` | 附件 color/depth | `COLOR/DEPTH_ATTACHMENT → SHADER_READ/ALL` | `EndRenderingPresent`，sampled 转换 |

### 2.3 主帧 cull 路径（手动，位于 pass 回调内部）

`RecordInlineMainCull`（`GPUCullSystem.cpp:1970`，被 `MainCull` / `MainEarlyCull` / `MainLateCull` 的 compute pass 调用）：

| 位置 | 资源 | src → dst |
|---|---|---|
| `:2051` | 全局 memory | `ALL_COMMANDS(MEMORY_RW)` → `ALL_TRANSFER|COMPUTE(TRANSFER_WRITE|SHADER_RW)` |
| `:2066` | `draw_count` `[offset,+4)` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2100` | `batch_counter` `[offset,+bytes)` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2112` | `indirect_commands` `[offset,+bytes)` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2130` | `work_item_count` `[offset,+8)` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2143` | `custom_data_out` `[0,+rows)` | `TRANSFER_WRITE → COMPUTE|ALL_GRAPHICS(SAMPLED_READ)` |
| `:2175` | `cull_diagnostic`（整 buffer） | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2186` | `cull_diagnostic`（整 buffer） | `COMPUTE(SHADER_RW) → COMPUTE(SHADER_RW)` |
| `:2202` | 全局 memory | `COMPUTE(SHADER_WRITE) → DRAW_INDIRECT|ALL_GRAPHICS(INDIRECT_READ|SHADER_RW)` |

同一思路的**非调度副本**位于 `GPUCullSystem::Update`（`:2259`）：

| 位置 | 资源 | src → dst |
|---|---|---|
| `:2474` | 全局 memory | `ALL_COMMANDS(MEMORY_RW) → ALL_TRANSFER|COMPUTE` |
| `:2494` | `draw_count` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2508` | `meshlet_work_item_count` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2521` | `late_meshlet_work_item_count` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2540` | `batch_counter` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2565` | `indirect_commands` | `TRANSFER_WRITE → COMPUTE(SHADER_RW)` |
| `:2585` | `custom_data_out` | `TRANSFER_WRITE → COMPUTE|ALL_GRAPHICS` |
| `:2605` | 全局 memory | `COMPUTE(SHADER_WRITE) → DRAW_INDIRECT|ALL_GRAPHICS` |

**注意**：`Update` 与 `RecordInlineMainCull` 是两条互斥路径；S1 只观测，不改任一方。

### 2.4 HZB 路径（手动，含逐 mip SSBO 依赖）

| 位置 | 资源 | src → dst | 备注 |
|---|---|---|---|
| `GPUCullSystem.cpp:810` | 主 depth image | `EARLY|LATE_FRAGMENT_TESTS(DEPTH_WRITE) → COMPUTE(SHADER_READ)`，layout → `SHADER_READ_ONLY` | HZB 采样前 |
| `:850` | HZB SSBO（整 buffer） | `ALL_COMMANDS(SHADER_RW) → COMPUTE(SHADER_WRITE)` | 首 mip 前置 |
| `:896` | HZB SSBO（整 buffer） | `COMPUTE(SHADER_WRITE) → COMPUTE(SHADER_READ)` | **逐 mip 循环内**，`VK_WHOLE_SIZE` |
| `:904` | HZB SSBO（整 buffer） | `COMPUTE(SHADER_WRITE) → ALL_COMMANDS(SHADER_READ)` | 收尾 |
| `:923` | 主 depth image | `COMPUTE(SHADER_READ) → ALL_COMMANDS(MEMORY_RW)`，layout 恢复 | 恢复调用前布局 |
| `GPUCullSystem.cpp:704`（setup） | depth 读 + HZB buffer 写 | 已声明：depth `COMPUTE/SAMPLED_READ/SHADER_READ_ONLY`；HZB buffer `COMPUTE/SHADER_WRITE` | 但内部 3 处 SSBO barrier 与逐 mip 顺序**未声明** |

### 2.5 其他手动路径

| 位置 | 资源 | src → dst | 所属 |
|---|---|---|---|
| `src\ecs\support\debug\DebugViewPass.cpp:346` | src/dst 两张 image（2 barrier 一批） | src `→TRANSFER_SRC`；dst `COLOR_ATTACHMENT_WRITE → BLIT(TRANSFER_WRITE)` | Debug View blit 前 |
| `DebugViewPass.cpp:385` | 同上两张 | src `BLIT→SAMPLED`；dst `BLIT(TRANSFER_WRITE) → BOTTOM_OF_PIPE`，layout→`PRESENT_SRC` | Debug View blit 后 |
| `src\ecs\support\cull\PartHistoryVisibilityBuffer.cpp:198` | part-history buffer `[kHeaderBytes,total)` | `TRANSFER_WRITE → ?`（`FillBuffer` 后） | 历史 buffer 清零后 |
| `src\ecs\systems\render\buffer\RenderBufferUploadSystem.cpp:83` | 全局 memory | `ALL_TRANSFER → ALL_GRAPHICS` | 上传后 |
| `src\Vulkan\VKTextureReadback.cpp:181` | 目标 image | `stage.src_* → TRANSFER(TRANSFER_READ)`，→`TRANSFER_SRC` | 读回 |
| `VKTextureReadback.cpp:194` | 目标 image | `TRANSFER → ?`，layout 恢复 | 读回 |
| `src\Vulkan\Texture\GenMipmaps.cpp:41,56,68` | mip 级 image | `ALL_TRANSFER(TRANSFER_WRITE) → BLIT(TRANSFER_READ)` | 逐 mip blit |
| `src\SceneGraph\module\texture\TextureManager2DArray.cpp:225` | array layer image | `ALL_TRANSFER → BLIT(TRANSFER_READ)` | 上传→blit |
| `src\SceneGraph\module\texture\TextureManagerTransfer.cpp:35,57` | image | `NONE → COPY(TRANSFER_WRITE)`，`UNDEFINED→TRANSFER_DST` | 上传入口 |
| `src\SceneGraph\module\GpuUploadQueue.cpp:692,750` | transfer image | `NONE→COPY`；`COPY(TRANSFER_WRITE)→ALL_COMMANDS` | transfer 队列 |
| `GpuUploadQueue.cpp:912,993` | graphics image | `NONE→COPY`；`COPY→ALL_COMMANDS(SAMPLED_READ)` | graphics 队列 |
| `GpuUploadQueue.cpp:1162,1179` | buffer（`WHOLE_SIZE`） | `NONE→COPY`；`COPY(TRANSFER_WRITE)→ALL_COMMANDS(TRANSFER_READ)` | buffer 上传 |

### 2.6 外部边界

`src\Tools\GLTFConvert\DGF-SDK\external\**`（imgui / vma / Vulkan-Headers）内的 `vkCmdPipelineBarrier*` 全部标 `external`，不纳入统计。

---

## 表 3　主帧资源契约（现状）

### 3.1 Single 路径（`WorldRenderRunner.cpp:723-735`）

| 顺序 | Pass | 类型 | setup | 声明 |
|---|---|---|---|---|
| 1 | `MainCull` | Compute | **null** | 无声明；内部手动 barrier |
| 2 | `<name>`（`ForwardPass` 等） | Graphics | `SetupScheduledTarget` | color `COLOR_ATTACHMENT_WRITE`(+`READ` if load)；depth `EARLY|LATE(DEPTH_STENCIL_READ/WRITE)` 或只读布局 |
| 3 | `HZBSingleBuild`（仅 `HZBMode::Single` 且 `ForwardPass` 且 swapchain） | Compute | `SetupScheduledHZBReduction` | depth `COMPUTE/SAMPLED_READ`；HZB buffer `COMPUTE/SHADER_WRITE` |

### 3.2 TwoPhase 路径（`WorldRenderRunner.cpp:886-911`）

| 顺序 | Pass | 类型 | setup | 声明 |
|---|---|---|---|---|
| 1 | `MainEarlyCull` | Compute | **null** | 无 |
| 2 | `EarlyDepthPrepass` | Graphics | `SetupScheduledTarget` | color+depth 写 |
| 3 | `HZBearlyBuild` | Compute | `SetupScheduledHZBReduction` | depth 读 + HZB 写 |
| 4 | `MainLateCull` | Compute | **null** | 无 |
| 5 | `LateDepthPrepass` | Graphics | `SetupScheduledTarget` | color+depth 读/写 |
| 6 | `HZBFinalBuild` | Compute | `SetupScheduledHZBReduction` | depth 读 + HZB 写 |
| 7 | `UnifiedOpaquePass` | Graphics | `SetupScheduledTarget` | color+depth |
| 8 | `TransparentAndOverlayPass` | Graphics | `SetupScheduledTarget` | color+depth（load） |

### 3.3 已声明 / 未声明的差集（S0 时点，S7 更新）

下表是 S0 的记录，末列补了 S4–S7 的现状。逐调用点的四态归属见表 9。

| 资源 | 谁写 | 谁读 | S0 现状 | S7 现状 |
|---|---|---|---|---|
| color / depth 附件 | 各 graphics pass | 各 graphics pass、HZB compute | 已声明，但只有**单个** `FramePassResourceState`：每次 use 直接覆盖前态 | **auto**（S4）：`SyncPlanBuilder` 按段模型接管，跨帧初态显式（§10） |
| HZB SSBO | HZB compute | HZB compute（下一 mip）、cull | buffer 级声明 + 内部手动；逐 mip 区间未表达 | **auto**（S5）：pass 间写/读边由计划接管；逐 mip 内层仍手动（U3） |
| `draw_count` / `batch_counter` / `indirect_commands` / `work_item_count` / `custom_data_out` / `cull_diagnostic` | `GPUCullSystem`（transfer `FillBuffer` 清零 + compute 写） | cull compute、graphics indirect / sampled | **完全未声明**，只有手动 barrier | **写侧已声明**（S5 `DeclareCullBufferRanges`，`discard`）；读侧仍手动（表 9） |
| `part_history` | `PartHistoryVisibilityBuffer` | 下游消费者 | 未声明 | 写侧仍走 ping-pong 自管（U8）；reads 经 BDA，未声明 |
| world/global address SSBO | 上传系统 | cull compute | 未声明 | 未声明；覆盖它的全局屏障标 `manual-unobserved`（U2） |
| swapchain image | present | acquire | 未纳入调度器；按 `IsSwapchain()` 走 `UNDEFINED` 初态 | **auto**（S4）：作为 color 附件纳入；present 转换仍手动（表 9） |

**多读者缺口**：`ApplyPassResources`（legacy 路径）只把 `record.state` 覆盖为当前 use，`RAR` 与"两个读者各自需要不同 mask"无法表达；现有 `BuildTextureBarrier` 在无写者时直接返回 false，符合预期，但一旦出现 `compute read → fragment read → transfer write`，前一个 reader 的 stage 已经被覆盖。这是 legacy 单状态模型的固有局限，**automatic 路径不受影响**（段模型保留每个读者，`TestSyncHZBDependency` 的"双读者各取 RAW"用例钉住了这一点）。

---

## 表 4　已提交但未验证的实验登记（`experimental/unverified`）

这三处改动**已经提交**（不是未提交的工作区改动），但仍**没有验证**其目标效果。放在这里是为了让后续读者不要误以为"已提交 = 已验证"。

| 改动 | 位置 | 目的 | 提交 | 允许的结论 |
|---|---|---|---|---|
| `TransitionSwapchainToPresent` | `VKCommandBuffer.h:306`、`VKCommandBufferRender.cpp:352` | 把 present 转换从 `EndRenderingPresent` 拆出，延后到所有 pass 之后 | `eec92349b` | 只能说"已改动"，不能说"修复了查询不 retire" |
| `finalize_target` / `defer_swapchain_present` | `FramePassScheduler.cpp`（`ExecutePass` / `Execute`） | 最后一个 graphics pass 若为 swapchain 则延后转换 | `eec92349b` | 同上 |
| `VKQueryProfiler` 可用性诊断 | `VKQueryProfiler.cpp` | 配合上述时序，报告查询可用性 | `1e37c7b7f` | 同上 |

三条改动都在 `feat/two-phase-hiz-pass-scheduler` 分支上，未合入 `main`。它们与同步迁移（S2–S5）是两条独立的线：同步迁移的 38 个提交**不依赖**这三处改动成立。

已知现象（**只记录，不定性**）：HZB 统计查询出现 `VK_NOT_READY`；Forward 之后仍有计算在录制。二者与 present 转换的因果关系**未证明**，禁止写成 AMD 驱动缺陷。

---

## 表 5　未知项与结论上限

> **W8 更新**：U1–U5 的证据推进（BDA 消费者枚举、HZB 逐 mip 布局查明、acquire index 日志、
> shadow Update 驱动阶段）见**表 5.2**。下表保留 S0–S7 的原始结论上限；凡表 5.2 标 UNKNOWN
> 者，本表上限不变。

| # | 未知项 | 缺什么证据 | 结论上限 |
|---|---|---|---|
| U1 | 全部 shader 实际访问的 stage/access | shader 反射或逐 shader 人工核对 | 只能报"已声明范围"，不能报"全引擎已同步"。S7：表 9 的覆盖率只按已盘点调用点统计，本项决定它与真实访问集合之间的差集**未知** |
| U2 | cull 的手动 `MemoryBarrier2` 边界。**已查明的部分**：`:2465`（`RecordInlineMainCull`）与 `:2868`（`Update`）是 `COMPUTE_SHADER WRITE → DRAW_INDIRECT\|ALL_GRAPHICS (INDIRECT_COMMAND_READ\|SHADER_READ\|SHADER_WRITE)`，对应 `PipelineMaterialRenderer.cpp:110` 的 `DrawMeshTasksIndirect` 读 `icb_mesh_tasks`（= `indirect_commands_buffer_`，`GPUCullSystem.cpp:3005`）；另有 `:2325`/`:2737` 两条粗 barrier。**未查明的部分**：`ALL_GRAPHICS` 那一侧具体覆盖了哪些 BDA 表读 | device-address 访问清单（逐 shader） | 不得替换为 buffer barrier，不得删除；`:2465`/`:2868` 的 indirect 部分标 `manual-observed`、BDA 部分标 `manual-unobserved`（表 9）；`:2325`/`:2737` 两条粗屏障同为 `manual-unobserved` |
| U3 | HZB SSBO 逐 mip 的区间语义（现为 `WHOLE_SIZE`） | 每 mip 的 offset/size 布局 | 不得当作 image mip 处理，内部 barrier 不可删。S7：`GenMipmaps` 的逐层 blit 链是同类结构，同一判断（§9.5） |
| U4 | swapchain image 与 frame slot 的对应 | acquire 返回的实际 index（日志已有但未结构化） | `resource_id` 不得用 frame slot 伪造 |
| U5 | `Update` 与 `RecordInlineMainCull` 两条 cull 路径的实际启用条件。**已查明**：两条路径是**不同视图**而非重复——`Update`（`:2522`）硬编码 `CullPhaseMode::TwoPhaseEarly` + `CullOutputStream::Shadow`（阴影视图），`RecordInlineMainCull`（`:2244`）接受调用方传入的 `phase_mode`（主视图 `MainEarly`/`MainLate`/`Single`）；屏障构成逐项对应（`:2465` 对 `:2868`、`:2339` 对 `:2757`、`:2376` 对 `:2828`），都带 `discard` 清零。**未查明**：`Update` 的调用时机（`DefaultSystems.cpp:124` 只做注册，`System::Update` 由哪个执行阶段驱动） | 运行时 phase 证据 | 不能只改一条就宣称覆盖；两条都要迁移才算"cull 全覆盖"。S7：shadow 路径标 `manual-observed`，不迁移（§9.2，它不经过 scheduler） |
| U6 | ~~第三方 `GLTFConvert` 的屏障~~ | S7 确认：`src/Tools/**` 不参与主帧 | 标 `external`，不统计（表 9 已归类） |
| U7 | ~~`VKBufferReadback.cpp:59` 的 barrier 是否与调度器同一 cmdbuffer~~ | 已解决：S1-4 改走 `cmd->PipelineBarrier2`，归入唯一提交点 | 可计入 wrapper 覆盖 |
| U8 | part_history 的 ping-pong（两块、`write = read ^ 1`）是否足以承担"帧 N 读 A → 帧 N+1 写 A"这条 1 帧间隔的 WAR，而计划对该写声明的是 `discard = true` | submit 与下一帧录制之间的实际等待点；同队列执行顺序是否覆盖该窗口 | **R4 已分析（range-model §7.5.4）**：现行等待链的 fence 距离＝image_count（≥3 帧在途），不覆盖 1 帧间隔；WAR 与 RAW 双向均无跨 submission 屏障 → **结论是"不足以承担"，显式拒绝接管**（非"未知"）。flip 以真实 queue submit 为准（R2/R3）但"已提交≠已退休"；不得据此删除 part_history 的清零屏障。修复菜单（环扩 image_count+1 / timeline lane 等待 / 读侧声明+等待点组合）见 §7.5.4 |
| U9 | GPU 查询为何"前三个 pass 就绪、后五个不就绪"（表 7.1）。与 `vksyncauto` 开关无关，已排除同步迁移 | 查询池重置时机与提交完成点的对应关系 | 只能报现象与分段；不得归因到 AMD 驱动，不得当成同步缺陷 |
| U10 | ~~HZB bench 的 `no_gpu_history` 成因~~ | 已解决：查询未就绪 ⇒ `VKQueryProfiler` 成帧在 `PushHistory` 之前 `return false`（`:295`/`:335`/`:346`）⇒ 历史恒空 ⇒ 基准读不到历史。**上游仍待查**（见 U9） | 只能报 `no_gpu_history` 的机制；HZB 性能收益仍记 UNKNOWN，不得写成"无收益"或"有收益" |
| U11 | D7 门禁的 `cull_identity` 目标（表 7.2）。**T4 已查明**：台架可构建、可运行、桥接正常、fixture 请求视图成功，但 `get_debug_view` 随后报 `requested_mode=off` / `target_id=0` ⇒ `run_d7.py` 全部 25 项 `no_cull_identity_target` | `RequestMode` 成功后是谁把 `requested` 复位成 `Off`（`ClearStatus(world,false)` 按设计不动它） | D7 只能记 UNKNOWN；不得当成同步修复的证据。**已从"台架不可用"精化为"请求丢失"**，是独立缺陷 |

---

## 表 5.1　W5 实机同步回归（R4-GPU / U8 收口）

**结论：U8 判"不足以承担"，全部手动/清零屏障保留，本步不删任何屏障。** 结构证明见
range-model §7.5.4（fence 距离＝image_count≥3，不覆盖 1 帧间隔 WAR；WAR/RAW 双向均无跨
submission 屏障；BDA 隐式读未声明）。本步补齐 CPU 回归与实机 SyncTrace 审计证据。

**CPU 回归（Release，均通过）**：`TestSyncPlan`（exit 0）、`TestPartHistoryVisibilityBuffer`
（layout/generation/ping-pong 契约 passed）。

**实机 SyncTrace 审计**：harness `tools/hzb-acceptance/run_r4.py`（需临时置
`ULRE_DEBUG.toml` 的 `channels.vksync=true`，跑完还原；该开关默认 off，不随本步提交）。
有限帧 two_phase 会话，E1 主视图（静态）与 E3 动态遮挡（含 shadow scope 同帧补画）各 600 帧。
shadow 与主路径同构、共享同一批 buffer（§7.5.4），同帧 trace 一并审计。单帧录得 74 事件
（25 declared use / 49 barrier），审计逐规则三态：

| 规则 | 状态 | 说明 |
|---|---|---|
| declared_use_present | PASS | 25 条声明读，R1 翻转后 WAR 可按声明归因 |
| capture_completeness | PASS | recorded，无丢事件/截断/不支持 pNext |
| generation_consistency | PASS | 资源代际唯一 |
| boundary_order | PASS | acquire→submit→present 有序 |
| submit_state | UNKNOWN | submitted≠GPU 退休，无 fence 证据（如实） |
| manual_barrier_reasons | UNKNOWN | 40 条手动屏障无因果数据——即保留的手动/清零屏障 |
| dependency_direction | UNKNOWN | 14 对 buffer hazard 仅 3 对可证覆盖；unknown_access_range=9＝U8 的 BDA 隐式读未声明 |
| **layout_continuity** | **FAIL** | **9 对同子资源图像布局转换不接续（开放发现，见下）** |

**开放发现（layout_continuity FAIL，W5 未决）**：depth 图像（aspect=6，mip0/layer0）上，
declared-use 声明的 layout 与相邻 automatic barrier 的 old/new 错位（如 barrier new=3 紧接
use layout=4，而其后的 barrier 才 3→4）。use 声明在规划期落事件、barrier 在录制期落事件，
两者 event_id 分属不同时序；审计按单一 event_id 链比对即报冲突。**究竟是引擎布局转换次序
缺陷，还是审计"use/barrier 单时序"假设的假象，尚未定性**——留待专项核查（对照
`TestSyncTrace` 合成数据与实机事件序）。本步**不据此改引擎、不删屏障、不冒充 PASS**。

**验证层覆盖缺口（如实标注）**：Release 构建不启用任何 Khronos validation layer
（`VKInstance.cpp:29–36` 仅 `_DEBUG` 启用；`synchronization2` 为硬设备要求恒开）。本回归走
引擎自有 SyncTrace 审计 + render_health，**非** validation layer 零错误证明；真正的
validation+sync2 回归需 Debug 构建，列为后续覆盖项，不在本步谎称已覆盖。

**门禁**：`run_r4.py` 因 layout_continuity FAIL 退 1（FAIL）；U8 处置＝`barriers_retained`。
修复菜单（环扩 image_count+1 / timeline lane 等待 / 读侧声明+等待点组合）仍待 GPU 验收择一验证。

---

## 表 5.2　W8 E1 全量盘点（U1–U5 证据推进）

本表用 W0–W7 的实机会话（SyncTrace schema 3）+ shader 静态扫描 + 描述符/布局源码核对，
推进表 5 的 U1–U5。**口径不变：能枚举/能定位 ≠ 能证明覆盖；无覆盖证据者仍记 UNKNOWN。**

| 项 | W8 新证据（来源） | 推进后结论 | 仍 UNKNOWN 的部分 |
|----|------------------|-----------|------------------|
| U1 shader 实际 stage/access | SyncTrace schema 3 `uses[]` 记录**已声明**访问（W5/W6 实机）；shader 静态扫描可枚举 `buffer_reference` 声明（48 个 glsl 文件） | 已声明范围可由 SyncTrace 结构化核对；声明集合可枚举 | **全引擎实际访问集合**仍 UNKNOWN：无逐 shader SPIR-V 反射，声明范围 ≠ 真实访问集合（差集未知，结论上限同表 5） |
| U2 BDA 消费者 | 静态扫描 `world_addresses`/`buffer_reference`：消费者含 `stage_common_head`/`stage_common`（顶点 l2w/model_expansion/顶点属性）、`scene_ubo_bindings`（片元 ambient/lights/shadow/camera）、`entity_gpu_cull`（cull compute：entity_render_ids/l2w/meshlet/hzb_depth/draw_count/indirect/batch）、`entity_gpu`、`hzb_cull`（HZBDepthBufferRef）、`cull_diagnostic_record`、`compute_transform_hierarchy`/`compute_indirect_count`/`compute_dispatch`、`material_source_*`、`render_item_resolve` | BDA 读**横跨 compute 与 graphics 两阶段**；cull 手动屏障 `ALL_GRAPHICS` 侧对应 graphics 阶段 BDA 读（消费者清单已枚举，`manual-unobserved` → 已列名） | `ALL_GRAPHICS` 的 access mask 是否逐 shader 覆盖每个 BDA 表读，**无逐 shader 访问证明 ⇒ UNKNOWN**；不得替换为 buffer barrier、不得删 |
| U3 HZB SSBO 逐 mip offset/size | `hzb_depth_buffer_` 是单块 BDA buffer（`GPUCullSystem.cpp:608/629`，`addr_hzb_depth` `WorldGPUResources.cpp:547`）；逐 mip 布局＝**紧凑 mip 链**：`CalcMipWidth/Height`＝逐级 ceil÷2（min 1），`CalcMipOffset(mip)=Σ_{m<mip}W(m)·H(m)`（`HZBDiagnosticOracle.cpp:35–75`）；归约循环逐 mip 带 src/dst offset 派发，mip 间 `BufferMemoryBarrier2(COMPUTE→COMPUTE, WRITE→READ)`（`GPUCullSystem.cpp:1124–1170`） | **逐 mip offset/size 布局已查明**，与 D4 oracle 同源；D4 位精确 PASS（W2）反证布局正确。屏障粒度仍为**整 buffer**（保守） | 无（布局已定）；但**内部 mip 屏障不可删**——每 mip 读上一 mip 写，整 buffer 屏障是保守覆盖，不得当作 image mip 处理 |
| U4 acquired image index/generation | `VKSwapchainRenderTarget.cpp` `vkAcquireNextImageKHR`(:137)→`acquired_image`(:143)，日志含 `slot`+`acquired_image`+`image_count`(:153/165/174/186/191/228/239/293)；`acquired_image>=image_count` 校验(:170)；`images_in_flight[acquired_image]` 按**真实 index** 记录队列归属(:180/198) | acquire 返回的**真实 index 已有结构化日志**，且与 frame slot 是不同变量（不得用 slot 伪造 resource_id 的依据已坐实）；generation 经 `images_in_flight` 跟踪 | SyncTrace 的 swapchain `resource_id` 是否取真实 index（而非 slot）的结构化映射仍待逐帧核对 ⇒ 该映射点 UNKNOWN |
| U5 shadow cull Update 时序 | `GPUCullSystem::SetExecutionPhase(ExecutionPhase::RenderFrameSync)`(:146)；`Update`(:2522) 由该阶段驱动（与 `RenderSceneUBOSystem` 同阶段）；`Update` 硬编码 `TwoPhaseEarly`+`Shadow`（阴影视图） | **Update 的驱动阶段已查明＝RenderFrameSync**（注册证据 :146）；shadow 路径不经过 scheduler（`manual-observed`，保留） | 该阶段每帧实际执行时序的 pass-metrics 级证据未单独采集；两条 cull 路径都要迁移才算全覆盖（结论上限同表 5） |

**盘点边界（如实）**：本表是**源码定位 + 静态扫描 + 已有实机会话**的盘点，不是逐 shader
SPIR-V 反射、也不是逐帧 swapchain resource_id 核对。U1 的全访问集合、U2 的逐 shader 覆盖、
U4 的 SyncTrace 映射点仍 UNKNOWN，**不得**因"消费者已枚举/布局已查明"推出"全引擎已同步"。
U3 布局虽查明，内部 mip 屏障与整 buffer 保守屏障仍按"未证明可删即保留"处置。

---

## 表 6　运行基线（S1–S5 实测）

执行（`scripts/ci/sync-baseline.ps1`；产物写入 `.ulre-analysis/`，该目录自 `ac49dfcad` 起由 `.gitignore` 忽略，仅本机证据）：

```powershell
pwsh -File scripts\ci\sync-baseline.ps1 -Mode two_phase -Frames 60 -OutDir .ulre-analysis\sync-s1-off
```

| 用例 | 退出码 | 追踪通道 | stdout 行数 | `SYNC-HAZARD-*` | `HZB_BENCH` | 产物目录 |
|---|---|---|---|---|---|---|
| two_phase（诊断关） | 0 | `vksync=false` | 767 | **20** | `unavailable reason=no_gpu_history` | `.ulre-analysis\sync-s1-off\20261130-190422-two_phase-60` |
| two_phase（诊断开） | 0 | `vksync=true` | 1260 | **20** | `unavailable reason=no_gpu_history` | `.ulre-analysis\sync-s1-on2\20261130-190514-two_phase-60` |
| single（诊断关） | 0 | `vksync=false` | 460 | **0** | `unavailable reason=no_gpu_history` | `.ulre-analysis\sync-s1-single-off\20261130-190547-single-60` |
| single（诊断开） | 0 | `vksync=true` | 948 | **0** | `unavailable reason=no_gpu_history` | `.ulre-analysis\sync-s1-single-on\20261130-190550-single-60` |
| two_phase（S2 模型落地后） | 0 | `vksync=false` | 767 | **20** | `unavailable reason=no_gpu_history` | `.ulre-analysis\sync-s2-twophase\20261130-192036-two_phase-60` |
| two_phase（S3 shadow 关） | 0 | `vksyncshadow=false` | 767 | **20** | 同上 | `.ulre-analysis\sync-s3f-off2\20261130-201008-two_phase-60` |
| two_phase（S3 shadow 开） | 0 | `vksyncshadow=true` | 1184 | **20** | 同上 | `.ulre-analysis\sync-s3f2\20261130-201001-two_phase-60` |
| two_phase（S4 automatic 关=legacy） | 0 | `vksyncauto=false` | 767 | **20** | 同上 | `.ulre-analysis\sync-s4d-off\20261130-204805-two_phase-60` |
| two_phase（S4 automatic 开） | 0 | `vksyncauto=true` | 575 | **0** | 同上 | `.ulre-analysis\sync-s4d-on\20261130-204808-two_phase-60` |
| two_phase（S5 automatic 关=legacy，shadow 开） | 0 | `vksyncauto=false` `vksyncshadow=true` | 1807 | **20** | 同上 | `.ulre-analysis\sync-s5e\off_two_phase\20261130-212110-two_phase-60` |
| single（S5 automatic 关=legacy，shadow 开） | 0 | `vksyncauto=false` `vksyncshadow=true` | 1128 | **0** | 同上 | `.ulre-analysis\sync-s5e\off_single\20261130-212140-single-60` |
| two_phase（S5 automatic 开，trace 开） | 0 | `vksyncauto=true` `vksync=true` | 1056 | **0** | 同上 | `.ulre-analysis\sync-s5e\on_two_phase\20261130-211843-two_phase-60` |
| single（S5 automatic 开，trace 开） | 0 | `vksyncauto=true` `vksync=true` | 951 | **0** | 同上 | `.ulre-analysis\sync-s5e\on_single\20261130-212120-single-60` |

S5 行说明：HZB buffer 的写/读被纳入计划后，`two_phase` 与 `single` 两条路径的 hazard 都是 0；关掉 `vksyncauto` 退回 legacy 时 `two_phase` 仍是 **20** 条（与 S4/S3/S1 完全相同），说明门禁没有静默改变旧路径。像素证据见下节。

`single` 的规避口径：S5 之前 `single` 就是 0 条 hazard，因此 `single` 上的"0"不能单独证明接管有效。S5 的可判据是三条：

1. **计划没有整帧回退**。`FramePassScheduler` 在自动计划失败时会打 `automatic plan failed status=…; falling back to legacy` 并退回旧路径——`two_phase` / `single` 各 60 帧、共 2 轮 automatic 运行里该告警出现 **0** 次。S5-B 的门控缺陷（用 `depth_rendered_frames_>=1` 提前一帧声明 HZB 读）正是被这一条捕获的：HZB 的写者还没出现，每帧计划都失败，日志里全是回退告警。
2. **没有新增 hazard**。`two_phase` 从 20 条降到 0 是 S4 附件接管的既有效果；S5 新增的是 buffer 边，若 HZB 边的 stage/access 写错，synchronization validation 会新增告警，实际为 0。
3. **边级形状由单元测试钉住**。`TestSyncHZBDependency` 断言 HZB 的首帧 discard（0 条 barrier）、同帧与跨帧 RAW、各读者各取一条 RAW、不重叠区间不序列化——这些是日志无法区分的细节。

同批门禁：`ctest -R "^(TestSyncHZBDependency|TestSyncPlan|TestSyncAutomatic|TestSyncShadowContrast|TestFramePassScheduler)$"` → 5/5 通过；`scripts/ci/sync-inventory.ps1 -CheckSingleSink` → `PASS single submission point`（唯一提交点仍是 `src\Vulkan\VKCommandBuffer.cpp:93`）。

`vksync` trace 的分帧摘要（`[SYNC-TRACE] enabled=1 events=… publish_skipped=0`）只用于确认屏障被完整捕获（无丢弃），不单独作为"接管生效"的证据：它统计的是全部屏障，含未迁移的手动项。

S5 实机等价性（`CB_STATIC=1 CB_FRAMES=10 CB_DUMP=<tag>`，two_phase）：

```text
legacy    (vksyncauto=false) dump SHA256 = 07457D7AC957D2A5F4F51876B92FC8924A372895D815A4698A0168682816D7C3
automatic (vksyncauto=true ) dump SHA256 = 07457D7AC957D2A5F4F51876B92FC8924A372895D815A4698A0168682816D7C3
```

两者都与 S0–S4 的规范值相同，即 HZB buffer 边改由规划器表达后画面逐字节不变。

S5 的 `two_phase` legacy 覆盖表（`vksyncshadow=true`、`vksyncauto=false`，稳态）：

```text
[SYNC-SHADOW] valid=1 plan_status=0 plan=16 matched=11 missing=5
              actual_auto=9 actual_extra=3 manual_compute=39 manual_graphics=1
              failures=0 dropped=0
```

与 S3 的 `plan=14 matched=12 missing=2` 相比：`plan` 与 `missing` 都变大了。增加的声明里既有 S4 引入的附件边（`vksyncauto=false` 时不接管，因此也计入"计划要求、legacy 未覆盖"），也有 S5 新增的 HZB buffer 写/读。所以这组数字**不能**单独用作"HZB 边已进计划"的隔离证据——隔离证据是单元测试的边级断言（见上）。它在这里的作用是记录 legacy 态的计划规模，并确认 `actual_auto=9 / actual_extra=3 / manual_compute=39 / manual_graphics=1` 与 S3 稳态逐字段相同：旧路径的屏障构成没有被 S5 改动。

S4 行说明：附件 color/depth 改由 `SyncPlanBuilder` 生成后，**20 条既有 hazard 全部消失**，且 1280×720 颜色靶逐字节相同：

```text
legacy   dump SHA256 = 07457D7AC957D2A5F4F51876B92FC8924A372895D815A4698A0168682816D7C3
automatic dump SHA256 = 07457D7AC957D2A5F4F51876B92FC8924A372895D815A4698A0168682816D7C3
```

（`CB_STATIC=1 CB_FRAMES=10 CB_DUMP=<tag>`，two_phase，单帧对比。）

结论口径：接管后 hazard 从 20 降到 0 是**改善**而非"数量不变"；等价性由像素一致 + `TestSyncAutomatic` 的边级断言共同保证。`single` 模式 legacy 与 automatic 均为 0。

S3 行说明：shadow 只对照、不发命令，因此实际屏障与 legacy 完全一致（hazard 数不变）；开态多出的日志是覆盖表。two_phase 稳态覆盖表：

```text
[SYNC-SHADOW] valid=1 plan_status=0 plan=14 matched=12 missing=2
              actual_auto=9 actual_extra=3 manual_compute=39 manual_graphics=1
              failures=0 dropped=0
```

- `plan_status=0`（Ok）：附件、HZB、cull buffer 的声明都被规划器接受。
- `missing=2`：计划要求、legacy 未覆盖的两条边——S4/S5 的迁移目标。
- `actual_extra=3`：legacy 比计划更粗或更多的自动屏障。
- `manual_compute=39` / `manual_graphics=1`：cull/HZB 内层依赖与附件转换被正确归类，未与计划混算。
- `failures=0`：cull 缓冲以 `discard=true` 声明（先 `FillBuffer` 清零），因此不需要初始状态，也不伪造历史。

S2 行说明：S2 只新增纯 CPU 模块（`SyncResourceRegistry` + `SyncPlanBuilder`），没有生产调用点；本行与 S1 关态逐项相同（767 行 / 20 hazard / 同一 bench 结论），即执行路径零行为变更。

诊断开态末行：

```text
two_phase: [SYNC-TRACE] enabled=1 frames=59 events=2890 publish_skipped=0 latest_capture=59
single   : [SYNC-TRACE] enabled=1 frames=59 events=1533 publish_skipped=0 latest_capture=59
```

结论口径：

- **两种模式下开关前后 `SYNC-HAZARD-*` 数量都相同**（two_phase 20 → 20，single 0 → 0），说明 S1 的观测层没有改变同步行为。
- 20 条 hazard **只出现在 two_phase**，是既有问题；本表不把它们改写成 PASS，也不归因到本次改动、present 实验或驱动。单帧 hazard 的具体资源留给 S2/S3 的依赖建模去解释。
- `no_gpu_history` 与文档 §6 一致：HZB bench 在该场景无 GPU 历史证据，保持 `unavailable`。
- `publish_skipped=0`：没有出现"读取租约冲突导致丢弃发布"。帧数（59）低于请求的 60，说明有一帧未经过 `BeginManagedRenderFrame`/`EndManagedRenderFrame` 收支，因此按 59 记录，不四舍五入。
- 该场景未触发 4096 事件上限；上限与丢弃计数由 `TestSyncTrace` 的纯 CPU 用例覆盖。



---

## 表 7　已查明现象登记（S0–S5 收尾）

这三项此前只有"已知现象"一句话，没有定位。本轮把能查清的查清，查不清的写明缺什么。**三项都不属于 S2–S5 同步迁移的产物**，也不构成迁移的证明。

### 7.1 GPU 查询 `VK_NOT_READY`：不是错误，是"还没好"

| 事实 | 位置 |
|---|---|
| 读取用 `VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` | `VKQueryProfiler.cpp:294`、`:307`、`:320` |
| 批量读按下标算 `pass_count*2`（timestamp）/ `pass_count`（stats） | `:291`、`:304` |
| 单 pass 回退读，日志打 `single_r` 与 `avail` | `:317`、`:321` |

在该标志下，`VK_NOT_READY` 是**合法返回**（表示范围内还有查询没完成），`availability == 0` 是它的伴生信号。但代码把 `!= VK_SUCCESS` 一律当错误，日志写成 `GpuQueryProfiler: ts_r=1` / `st_r=1`，看起来像故障。

实测形态（`two_phase` 60 帧，`vksyncauto` 开与关**完全相同**）：

```text
pass[0]=ShadowCull      single_r=0 avail=1
pass[1]=MainEarlyCull   single_r=0 avail=1
pass[2]=EarlyDepthPrepass single_r=0 avail=1
pass[3]=HZBearlyBuild   single_r=1 avail=0
pass[4]=MainLateCull    single_r=1 avail=0
pass[5]=LateDepthPrepass single_r=1 avail=0
pass[6]=HZBFinalBuild   single_r=1 avail=0
pass[7]=UnifiedOpaquePass single_r=1 avail=0
```

读法：**前三个 pass 已就绪、后五个没就绪**，而整批读返回 `VK_NOT_READY`（范围内有任一未就绪即如此）。日志里 `pass_count=9`，只打印了 8 条，因为打印被 `limit_str++ < 10` 限制在 10 次。

可下的结论：
- 查询池本身可用（前三个 pass 就绪）。
- 就绪状态**按 pass 分段**，不是全有或全无。
- 与 `vksyncauto` 开关**无关**（开关前后逐条相同），因此不是同步迁移引入。

不能下的结论：为什么后五个没就绪。一个与日志形态相容的假设是"查询槽在上一份结果被消费前就被重置重录"，但**没有证据**，记为 UNKNOWN（U9）。禁止据此归因到 AMD 驱动。

**日志归类已修正（T3）**：上面那句"读法"描述的是修正前的形态。带 `VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` 时 `VK_NOT_READY` 是**合法返回**，但代码把它当错误打 `LogError`，于是每帧刷出 `ts_r=1` / `st_r=1` 这类伪错误。现在 `VK_NOT_READY` 走 `LogDebug`（Release 下不输出），其余非 `VK_SUCCESS`（如 `VK_ERROR_DEVICE_LOST`）仍 `LogError`。

**帧采纳策略未改**：未就绪仍然不采纳本帧，`hzb_bench` 依旧 `no_gpu_history`。因此这一步只消除误导性日志，**不**解决 U9/U10。

### 7.2 D7 零误剔除门禁：台架能跑，但 cull_identity 目标从不出现

`tools/hzb-acceptance/run_d7.py` 的判定链第 1 步就要启动 `CullAcceptanceFixture`（`CAF_DEBUG_VIEW=cull_identity`）。

**T4 已把台架建起来并跑通**，结论比之前精确一层：

| 事实 | 证据 | 结论 |
|---|---|---|
| 目标可构建 | `cmake --build ... --target CullAcceptanceFixture` → `CullAcceptanceFixture.vcxproj -> ...exe` | 之前的"未构建"只是输出被清，不是不可用 |
| 台架可运行并开桥 | `CAF_FRAMES=3000000` 启动后 `\\.\pipe\ulre_render_debug` 存在，`get_debug_view` 返回 `valid:true` | 桥接链路正常 |
| fixture 确实请求了视图 | 日志 `[#41] [CAF] CAF_DEBUG_VIEW=cull_identity`（该行只在 `DebugViewController::RequestMode` 成功后打印，`CullAcceptanceFixture.cpp:407-412`） | 请求**成功**发出 |
| 但状态里没有它 | `get_debug_view` → `{"mode":"off","requested_mode":"off","target_id":0,"batches":0}` | **请求在应用到 pass 之前丢失**，因此没有离屏目标 |
| `run_d7.py` 结果 | 25 × `UNKNOWN` / `reason: no_cull_identity_target`，`gate: UNKNOWN`，退出码 2 | 证据不足，**不是** PASS，也不是 FAIL |

**这一层定位是本轮的真实收获**：D7 不是"台架不存在"，而是"fixture 请求了 `cull_identity`，但共享状态随后显示 `requested_mode=off`，于是 `DebugViewPass` 每帧走 `mode==Off` 分支 `DropWorld` + `ClearStatus`（`DebugViewPass.cpp:429-440`），永远不建离屏目标"。

**未定位的部分**：`RequestMode` 成功后是谁把 `requested` 复位成 `Off` 的。`ClearStatus(world,false)` 按设计**不**动 `requested`（`DebugViewState.cpp:116-122`），只有 `shutdown=true` 才复位；因此"请求丢失"发生在别处，原因未知。记为独立缺陷，不与同步迁移关联。

`run_d7.py` 退出码 2 = 证据不足（UNKNOWN），不得记成 PASS，也不得记成"同步有问题"。

### 7.3 HZB 性能 `no_gpu_history`

`tools/hzb-acceptance/bench.py` 在 `single` / `two_phase` 两模式持续报 `no_gpu_history`，自 S1 至 S5 从未变过：

```text
[HZB_BENCH] unavailable mode=two_phase reason=no_gpu_history
```

`bench.py` 的判定口径是"任一模式 unavailable ⇒ `valid=false`、`evidence_complete=false`"，退出码 2。退出码 2 在此**只表示证据不足**，不表示同步失败，也不表示性能回归。

与 7.1 的关系：**同一条链**，不是两条独立现象。`GpuQueryProfiler` 的成帧函数在写入历史之前就返回了：

| 步骤 | 位置 | 行为 |
|---|---|---|
| 批量时间戳读 | `VKQueryProfiler.cpp:291` | `ts_r`（实测 `VK_NOT_READY`） |
| 非 `VK_SUCCESS` | `:295`–`:298` | 打日志并 `return false` |
| 即便 `ts_r` 通过，逐 pass 可用性 | `:335`–`:344` | `ts_buf[i*4+1]==0` 或 `[i*4+3]==0` ⇒ `return false` |
| 统计可用性 | `:346`–`:352` | `avail==0` ⇒ `return false` |
| 写入历史 | `:386` `PushHistory(metric)` | **只有全部可用才到这一步** |
| 基准读历史 | `example/Instancing/GPUModelChessboard.cpp:190` | `GetHistorySnapshot` 返回 0 ⇒ 打 `no_gpu_history` |

所以 `no_gpu_history` 是"**查询未就绪 ⇒ 成帧被弃 ⇒ 历史恒空**"的直接后果，实测每帧都走 `return false`，历史一次都没写入。

这条链的**上游**（为什么 pass 3–7 未就绪）仍是 U9，没有证据。但下游不再是 UNKNOWN：`no_gpu_history` 的成因已确定。

结论上限：**HZB 双 phase 相对 single 的性能收益从未被验证**。这支分支的名字指向该收益，但收益本身没有证据。且由于 `HZBProductionEvidenceBaseline.generated.h` 的五项实测全 false，`SelectDefaultHZBMode` 保持 `Single` —— 也就是说 **two_phase 目前不是默认模式**。
---

## 表 8　S6 接入点（Open / Bridge / MCP）

S6 不改变任何同步决策：它只把已经在记录的数据读出来。因此下表记录的是**接口与边界**，不是新的运行基线。

| 层 | 位置 | 作用 | 边界 |
|---|---|---|---|
| 记录 | `SyncTrace::RecordUse`（`VKSyncTrace.cpp`） | 一条声明事件：身份/代际/range/stage/access/layout/read_write/source | 独立 `kMaxSyncUses=1024`，不挤占 4096 条 barrier；溢出只累计 `dropped_use_count` |
| 记录 | `FramePassScheduler::RecordPassUses` | 把本 pass 的 `Use*` / `DeclareShadow*` 声明写进 trace | 在 `SetPassIdentity` 之后、发 barrier 之前；关闭态为空操作 |
| 事务 | `EndFrame(SyncSubmitStatus)` | 四态落盘：`Submitted` / `Failed` / `NotSubmitted` / `Unknown` | 录制中止须先 `MarkRecordAborted()`，否则 `record_status` 会假报 `Recorded` |
| Open | `get_sync_trace`（`DebugBridgeServer.cpp`） | 分页读取一个已发布 capture | 一页 ≤256 KiB（按编码字节）、≤256 条；游标只对不可变 capture 有效 |
| MCP | `inspect_sync_trace` | 透传分页 | 不聚合、不跨页合并 |
| MCP | `audit_sync_trace` | 有界取全页后跑 8 条规则 | ≤32 页 / ≤4096 事件，超限 `UNKNOWN` |

### 8.1 schema 版本

`kSyncTraceSchemaVersion` 由 **1 升到 2**（新增 `uses[]` 与 `dropped_use_count`）。MCP 侧接受 `{1, 2}`，其余返回 `UNKNOWN: unsupported_schema`。

### 8.2 审计为什么正常捕获不报 PASS

`submit_state` 规则对 `submit_status=submitted` 一律返回 `UNKNOWN`：提交只证明命令缓冲进了队列，要证明 GPU 执行完必须等 fence，而这条路径**刻意不引入任何 fence / 读回**。于是任何正常捕获的整体结论都是 `UNKNOWN` 而不是 `PASS`。

这是有意的，与迁移计划 §4.3「不同步到 GPU 的已录制快照不能证明 GPU 已执行」一致。要读的是 `findings[]` 里的逐条状态，不是整体结论。`test_sync_trace_mcp.py::test_clean_capture_is_unknown_not_pass` 钉住了这一条，防止后人"顺手"把它改成 PASS。

### 8.3 单元测试

```powershell
# C++
ctest --test-dir build -C Release -R "^(TestSyncTrace|TestDebugBridgeLifecycle)$"
# Python
cd tools\ulre-mcp-server && python test_sync_trace_mcp.py
```

| 用例集 | 覆盖 |
|---|---|
| `TestSyncTrace`（+6） | use 字段保真/顺序、录制中止、`Unknown` 不被改写、64 位 world 选择、use 溢出 |
| `TestDebugBridgeLifecycle`（+20） | 关闭态、无帧、全部参数拒绝路径、十六进制 mask、`declaration_source`、`limit=1` 两页、末页 `null`、9 帧后 `capture_expired` |
| `test_sync_trace_mcp.py`（20） | 8 条规则三态、兼容映射、页数/事件数上限、两页拼接 |
---

## 表 9　四态覆盖分类（S7）

> W10 E3 统一收口台账见 `resource-sync-range-model.md` §11（四态：已提交 / 特定场景通过 / 未证明 / 不在范围），与本表互为索引。

表 2 回答"屏障在哪里"，本表回答"每一处归谁管"。四态口径：

| 态 | 含义 | 判据 |
|---|---|---|
| `auto` | 由 `SyncPlanBuilder` 按声明生成 barrier | 该边在计划里，`vksyncauto` 打开时由规划器发出 |
| `manual-observed` | 手动 barrier，消费点已查明 | 能指名谁读/写、在哪个阶段 |
| `manual-unobserved` | 手动 barrier，消费点未完全查明 | 只知道"覆盖了一片"，不知道具体有哪些 |
| `external` | 第三方或不参与主帧 | 不在主帧事务内 |

### 9.1 提交口（不是同步决策点，不参与四态）

`VKCommandBuffer.cpp` 的 4 个出口（`PipelineBarrier2` + 三个 wrapper）是**通道**，不是屏障的归属；它们把一切屏障收敛到一个可观测点。四态只标注"谁决定发这条屏障"。

### 9.2 分类

| 调用点 | 资源 / 边 | 四态 | 原因 |
|---|---|---|---|
| `FramePassScheduler.cpp:1406`（`ApplyAutomaticBarriers`） | 附件 image + HZB buffer | **auto** | S4/S5 接管；计划生成 |
| `FramePassScheduler.cpp:838`（`ApplyPassResources`） | 本 pass 其余声明的 image/buffer | **manual-observed** | legacy 单状态模型；`vksyncauto` 打开时附件/HZB 由上面那条接管，其余仍走这里 |
| `VKCommandBufferRender.cpp:199` | 附件 color/depth（`BeginRendering` 前） | **manual-observed** | `resources_prepared` 为假时的兜底转换 |
| `VKCommandBufferRender.cpp:391` | swapchain color → present | **manual-observed** | `TransitionSwapchainToPresent`；WSI 边界 |
| `VKCommandBufferRender.cpp:486` | 附件 → SHADER_READ / ALL | **manual-observed** | `EndRenderingPresent` 的 sampled 转换 |
| `GPUCullSystem.cpp:1078` / `:1197` | 主 depth image（HZB 采样前 / 恢复） | **manual-observed** | HZB 构建的外部边界（§7.3） |
| `GPUCullSystem.cpp:1118` | HZB SSBO 首 mip 前置 | **manual-observed** | pass 内前置，U3 |
| `GPUCullSystem.cpp:1164` | HZB SSBO 逐 mip | **manual-observed** | pass 内链，外层计划不得吞并（§7.3） |
| `GPUCullSystem.cpp:1178` | HZB SSBO 收尾 | **manual-observed** | 保留：诊断捕获走 transfer 读回（§7.6） |
| `GPUCullSystem.cpp:2325`（`RecordInlineMainCull`） | 全局 memory（`ALL_COMMANDS` → `ALL_TRANSFER\|COMPUTE`） | **manual-unobserved** | 粗屏障，覆盖的 device-address 访问未逐项枚举（U2） |
| `GPUCullSystem.cpp:2339` / `:2366` / `:2376` / `:2393` / `:2406` | draw_count / batch_counter / indirect / work_item / custom_data | **manual-observed** | 与 `DeclareCullBufferRanges` 声明对应；`FillBuffer` 清零后的 transfer→compute |
| `GPUCullSystem.cpp:2438` / `:2449` | cull_diagnostic（整 buffer） | **manual-observed** | 诊断捕获写/读 |
| `GPUCullSystem.cpp:2465` | `COMPUTE WRITE → DRAW_INDIRECT\|ALL_GRAPHICS` | **manual-observed**（indirect 部分）/ **manual-unobserved**（BDA 部分） | indirect 读已定位到 `PipelineMaterialRenderer.cpp:110`；`ALL_GRAPHICS` 侧的 BDA 读未枚举（U2） |
| `GPUCullSystem.cpp:2737`（`Update`） | 全局 memory（共享输出 arena） | **manual-unobserved** | 同 U2 |
| `GPUCullSystem.cpp:2757` / `:2771` / `:2784` / `:2803` / `:2828` / `:2848` | shadow 视图的 cull buffer | **manual-observed** | `Update` 路径，与主视图逐项对应（U5） |
| `GPUCullSystem.cpp:2868` | `COMPUTE WRITE → DRAW_INDIRECT\|ALL_GRAPHICS`（shadow 视图） | **manual-observed** / **manual-unobserved** | 同 `:2465` |
| `DebugViewPass.cpp:346` / `:385` | Debug View src/dst image | **manual-observed** | 一次性成对转换（§9.3） |
| `PartHistoryVisibilityBuffer.cpp:198` | part-history buffer 清零后 | **manual-observed** | ping-pong 自管（U8）；计划对该写声明 `discard` |
| `RenderBufferUploadSystem.cpp:83` | 全局 memory（上传后） | **manual-unobserved** | 覆盖所有图形阶段，消费点未逐项枚举 |
| `VKTextureReadback.cpp:181` / `:194` | 读回目标 image | **manual-observed** | 跨队列 staging（§9.6） |
| `VKBufferReadback.cpp:59` | buffer 读回 | **manual-observed** | S1-4 已收敛到唯一提交点（U7） |
| `GenMipmaps.cpp:41` / `:56` / `:68` | mip 级 image | **manual-observed** | 逐层 blit 链（§9.5） |
| `TextureManager2DArray.cpp:225` | array layer image | **manual-observed** | 上传→blit |
| `TextureManagerTransfer.cpp:35` / `:57` | 上传入口 image | **manual-observed** | 跨队列（§9.4） |
| `GpuUploadQueue.cpp:692` / `:750` | transfer queue image | **manual-observed** | 专用 transfer DMA |
| `GpuUploadQueue.cpp:912` / `:993` | graphics queue image | **manual-observed** | 回落后端 |
| `GpuUploadQueue.cpp:1162` / `:1179` | 上传 buffer（`WHOLE_SIZE`） | **manual-observed** | 两条后端各一套 |
| `src/Tools/GLTFConvert/**`、`src/Tools/TexConv/**` | — | **external** | 第三方，不参与主帧 |

### 9.3 覆盖率口径（重要）

本表的覆盖率**只按已盘点的调用点**统计，回答"这些调用点各有归属吗"，**不**回答"引擎里所有同步都合规吗"：

| 指标 | 值 | 含义 |
|---|---|---|
| `auto` 边数 | 附件 image + HZB buffer（S4/S5） | 计划生成 |
| 已分类调用点 | 上表全部行 | 每个都有四态与原因 |
| 未枚举消费点 | U1（shader 实际访问）、U2（BDA/间接读）、U3（HZB mip 区间） | **不在覆盖率内**，见下 |

**不得**从"所有调用点都有归属"推出"全仓零硬编码 barrier"或"同步已完整"。真正的上限仍是表 5：

- U1：不知道所有 shader 实际声明的 stage/access。
- U2：`ALL_GRAPHICS` / 全局 memory barrier 覆盖了哪些 BDA 读未枚举。
- U3：HZB 逐 mip 的区间语义仍是 `WHOLE_SIZE`。

这三项决定了"已声明范围"与"真实访问集合"之间的差集**是未知的**，因此本表只能证明"已盘点者有着落"，不能证明"无遗漏"。