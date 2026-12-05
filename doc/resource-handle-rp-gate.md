# Buffer 真实闭环门禁与生产旁路复核（`rhp-gate`）

本文件是 `rhp-gate` 的验收交付物。它做三件事：把 R3 试点（Buffer 真实闭环）的证据链
逐环落到源码与实测输出上；对「Clear／析构能否绕过退休路径」做一次完整的生产源码旁路审计；
给出当前 HEAD 上的全量实测矩阵。结构门禁（`scripts/ci/check-resource-task-evidence.ps1`）
只证明证据结构齐全，**不证明验收语义**；语义结论以本文件的锚点与实测输出为准。

## 1. 验收判据

权威任务图对 `rhp-gate` 的原文要求：

> 创建→依赖/借用→录制→提交→退休→读回→回收→关闭证据成链；任何 Clear/析构不能绕过；
> 有限 watchdog、Validation、最终引用/分配对账；SKIP 不能解锁 R4/R5，其他类型热卸载仍禁用。

拆成 7 条可判定条件：

1. 八个环节全部有真实证据且指向同一份生产实现（§4、§6.6）；
2. 每一环的证据在当前 HEAD 的实测中仍可复现（§6）；
3. 任何 `Clear` 或析构路径都不能绕过退休与完成证明（§5 源码审计 + §7.2 反证）；
4. 存在有界 watchdog，挂死与跳过可区分（§6.4）；
5. Validation 消息逐条归因，受测路径零未归因错误（§6.5）；
6. 关闭时最终引用数与分配数对账一致（§6.7）；
7. SKIP 不能解锁后续阶段，且其他资源类型热卸载仍禁用（§7）。

## 2. 核验环境

| 项 | 值 |
| --- | --- |
| 仓库 | `E:\ULRE` |
| 分支 | `feat/resource-handle-infrastructure` |
| 受审代码提交 | `1d214a3d6c0f4fc402f09c8f7d4cf74d656de3bf` |
| 配置 | `build`、`build-bridge`（均 Windows_64_Debug） |
| 真实设备 | AMD Radeon RX 6700 XT，Vulkan API 1.4 |
| Validation | lunarg + khronos 标准层，全部 GPU 运行开启 |
| CPU 运行方式 | 直接运行可执行文件并落盘全文输出，不经 ctest |
| GPU 运行方式 | 门禁 `:222` 强制以 ctest `--timeout` 记录证据并加 `-V` 落盘全文（§6.4）；另保留直接运行 exe 作交叉验证（§6.3） |

「受审代码提交」取 `git log -1 --format=%H -- src inc`。本文件的提交只改动本文件，不改变受审代码，
故该值在文档提交前后一致；本轮全部构建与运行都在该代码状态下执行。

## 3. 前置链复核

任务图中 `rhp-gate` 的前置恰为 `rh0-evidence-gate`、`rhp-buffer-retire`。本轮对这两项及其递归前置共 10 份证据重新运行结构门禁，全部 exit=0：

| 任务 | 声明提交 | 验收条目 | 测试记录 | 门禁结果 |
| --- | --- | --- | --- | --- |
| `rh0-evidence-gate` | `d450c3242` | 11/11 met | 2 | exit=0，PASS |
| `rh3-recording-uses` | `24ebfe63c` | 5/5 met | 58 | exit=0，PASS |
| `rh3-evidence-reserve` | `75988015d` | 5/5 met | 60 | exit=0，PASS |
| `rh3-completion-query` | `d8a3c6652` | 7/7 met | 60 | exit=0，PASS |
| `rh3-multi-queue` | `d939af281` | 7/7 met | 60 | exit=0，PASS |
| `rh3-close-protocol` | `bb7cb0e38` | 7/7 met | 60 | exit=0，PASS |
| `rhp-buffer-owner` | `6d53f40bb` | 7/7 met | 64 | exit=0，PASS |
| `rhp-buffer-transfer-cap` | `5526cc63c` | 6/6 met | 66 | exit=0，PASS |
| `rhp-buffer-uses` | `30a47c891` | 7/7 met | 68 | exit=0，PASS |
| `rhp-buffer-retire` | `1d214a3d6` | 8/8 met | 70 | exit=0，PASS |

R3 试点四步（`rhp-buffer-owner`、`rhp-buffer-transfer-cap`、`rhp-buffer-uses`、`rhp-buffer-retire`）
共 28 条验收条件全部 `met`；其依赖的 R3 核心底座五步共 31 条同样全部 `met`。

## 4. 试点前置的逐条条件审计

下表覆盖 R3 试点四步与其依赖的 R3 底座五步共 59 条原始验收条件。「锚点」列给出该条证据
指向的主要源码位置与测试目标，完整逐条论证（含断言行号与反例记录）见 `scripts/ci/evidence/` 
下的同名证据 JSON。所有条目在本轮当前 HEAD 上重新构建并运行后仍全绿，判定维持 `met`。

### 4.1 `rhp-buffer-owner`

- 声明提交：`6d53f40bbe1fcb5a44b02a53175eb87186236372`；结构门禁 exit=0，验收 7/7 met，测试记录 64 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 唯一所有权：IBO 只由 BufferManager 经槽表登记与释放 | met | `inc/hgl/graph/module/BufferManager.h；src/SceneGraph/module/BufferManager.cpp；inc/hgl/graph/geo/VKGeometryData.h；BufferManager::CreateIBO；GeometryData::InitIBO` |
| 2 | 失败不留半登记：任一可失败步骤回滚后计数与身份不变 | met | `inc/hgl/type/ObjectManager.h:356；src/SceneGraph/module/BufferManager.cpp；AutoIdObjectManager::Add；CreateIBO；ObjectManager` |
| 3 | 借用可用：ResourceBorrow 拿到带租约载荷，归还前不销毁 | met | `inc/hgl/vk/VertexBufferAllocator.h；inc/hgl/graph/geo/VertexDataManager.h；BufferManager::BorrowIBO；BufferKind::Index；VertexBufferAllocator` |
| 4 | 独立目录可用：Buffer 域独立于 Primitive 域，ResourceDomainRegistry 可查 | met | `src/SceneGraph/render/GraphicsContext.cpp；inc/hgl/graph/core/GraphicsContext.h；ResourceDomainDesc::Device；ResourceKind::Buffer；AutoIdObjectManager` |
| 5 | 旧接口同提交删除：裸指针 CreateIBO 家族与 CreateAllocatorNamedIBO 不复存在 | met | `inc/hgl/graph/module/BufferManager.h；inc/hgl/vk/VertexBufferAllocator.h；inc/hgl/vk/VKDevice.h:347；IndexType::U8；VulkanDevice::IsSupport` |
| 6 | 范围声明：仅 IndexBuffer；其余 Buffer/BDA 仍由 R4 迁移 | met | `VulkanDevice::CreateIBO；IndexBuffer；CreateUBO；TestGlobalSSBORowRange；TestClusterSelectionAbi` |
| 7 | 准入关闭接入：ContributorCloseDomains 覆盖 Buffer 域，breach 兜底不再触及 IBO | met | `inc/hgl/graph/module/BufferManager.h；src/SceneGraph/render/GraphicsContext.cpp；BufferManager::Release；BufferManager；Release` |

### 4.2 `rhp-buffer-transfer-cap`

- 声明提交：`5526cc63c7098364b9bf50a71d3e753d480500ca`；结构门禁 exit=0，验收 6/6 met，测试记录 66 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 能力位补齐：四条 policy 下 IBO 的 usage 同时含 TRANSFER_SRC 与 TRANSFER_DST | met | `inc/hgl/vk/buffer/IndexBuffer.h；src/Vulkan/buffer/IndexBuffer.cpp；VulkanDevice::CreateIBO；VulkanDevice；CreateIBO` |
| 2 | 口径唯一且记录准确：三条分支共用同一掩码，staged 分支的 buf.usage 不再为 0 | met | `src/Vulkan/buffer/DeviceBufferFactory.cpp:75；src/Vulkan/buffer/IndexBuffer.cpp；inc/hgl/vk/buffer/IndexBuffer.h；VulkanDevice::CreateBuffer；StagedUpload` |
| 3 | 真实 copy 可用：以 IBO 为源的 vkCmdCopyBuffer 经生产提交、证明完成、内容读回正确 | met | `src/ecs/tests/TestBufferTransferCapGPU.cpp；DeviceQueue::SubmitDetailed；SubmitResult::IsSubmitted；TestBufferTransferCapGPU；StagedUpload` |
| 4 | 不使用旁路：读回不经 VKBufferReadback 的自持 fence 与 vkQueueWaitIdle | met | `src/Vulkan/buffer/VKBufferReadback.cpp；src/ecs/tests/TestBufferTransferCapGPU.cpp；src/SceneGraph/loader/GeometryLoader.cpp:1742；DeviceQueue::IsSubmissionComplete；GpuUploadKind::BufferToBuffer` |
| 5 | 范围声明：仅 IndexBuffer 的 usage 组装，其余 Buffer 子类与 BDA 迁移仍由 R4 完成 | met | `inc/hgl/vk/buffer/IndexBuffer.h；src/Vulkan/buffer/IndexBuffer.cpp；src/ecs/tests/TestBufferHandleLifecycle.cpp；IndexBuffer；TestBufferHandleLifecycle` |
| 6 | 同提交编译全部受影响消费者，代码与证据独立提交 | met | `inc/hgl/vk/buffer/IndexBuffer.h；IndexBuffer；WorldAssembly；TestGeometryRetirement；TestBufferHandleLifecycle` |

### 4.3 `rhp-buffer-uses`

- 声明提交：`30a47c8916963134415bce450d0e26f16e85d14d`；结构门禁 exit=0，验收 7/7 met，测试记录 68 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 命令实际读写目标 Buffer | met | `GpuUploadQueue::DispatchBufferToBuffer；GpuUploadQueue；DispatchBufferToBuffer；TestBufferUploadUsesGPU` |
| 2 | 源/目标及必要依赖齐全 | met | `BufferOwner::GetResourceKey；ResourceUsage::Read；BufferOwner；GetResourceKey` |
| 3 | 未提交 discard、提交失败与成功三种证据交接准确 | met | `SubmitDetailed；IsSubmitted` |
| 4 | 重用命令缓冲前确认完成或 reset | met | `GpuUploadQueue::ReportBufferTaskCompletion；DependencyCompletion::Complete；GpuUploadQueue；ReportBufferTaskCompletion` |
| 5 | 无试点专用假 token | met | `SubmitResult::token；DeviceQueue::IsSubmissionComplete；SubmitResult；DispatchBufferToBuffer` |
| 6 | 断言增量与既有基线逐字对账 | met | `TestBufferHandleLifecycle；TestGeometryRetirement` |
| 7 | 同提交编译全部受影响消费者，代码与证据独立提交 | met | `inc/hgl/vk/buffer/BufferOwner.h；inc/hgl/graph/module/GpuUploadTask.h；inc/hgl/graph/module/GpuUploadQueue.h；BufferOwner；GpuUploadTask` |

### 4.4 `rhp-buffer-retire`

- 声明提交：`1d214a3d6c0f4fc402f09c8f7d4cf74d656de3bf`；结构门禁 exit=0，验收 8/8 met，测试记录 70 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 先证实GPU Pending且资源仍存活，再请求退休 | met | `TestBufferRetireGPU；InFlight；TestDeferredRetirementQueue` |
| 2 | CPU归还与GPU完成两种次序均不提前销毁/复用 | met | `RetireDetailed；RetiredPendingUses` |
| 3 | 解除等待后读回内容正确、恰好销毁 | met | `Complete；Completed` |
| 4 | 失败可重试 | met | `DeferredRetirementQueue::SetReserveFailureForTesting；RetireQuiesced；RejectedNoToken；Testing` |
| 5 | 关闭Blocked后收敛 | met | `GraphicsContext::Close；RetiredPendingUses；TryClose；TestGeometryRetirement` |
| 6 | 此类Buffer生产退休路径接通且不留旧接口 | met | `BufferManager；SetBufferRetireRing` |
| 7 | 断言增量与既有基线逐字对账 | met | `TestBufferHandleLifecycle；TestGeometryRetirement` |
| 8 | 同提交编译全部受影响消费者，代码与证据独立提交 | met | `inc/hgl/vk/ResourceRetirementRing.h；inc/hgl/graph/module/GpuUploadQueue.h；inc/hgl/graph/module/BufferManager.h；ResourceRetirementRing；GpuUploadQueue` |

### 4.5 `rh3-recording-uses`

- 声明提交：`24ebfe63c9f569fda4b1839a2e6370f0d7048fb6`；结构门禁 exit=0，验收 5/5 met，测试记录 58 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 去重与依赖闭包准确 | met | `src/Vulkan/VKResourceUseSet.cpp；PrecheckUseLocked；AddUseWithDeps；TestFrameSubmission` |
| 2 | 未提交与可重提交命令单元保活直到 owner 确认 reset/discard | met | `src/Vulkan/VKResourceUseSet.cpp；src/Vulkan/VKCommandBuffer.cpp；VulkanCmdBuffer::Begin；RequestDiscard；ConfirmDiscard` |
| 3 | 重复提交与 secondary/primary 关联各自准确 | met | `src/Vulkan/VKResourceUseSet.cpp；PrepareSubmit；CommitSubmit` |
| 4 | Closing 拒绝新重提交 | met | `src/Vulkan/VKResourceUseSet.cpp；src/Vulkan/VKQueue.cpp；SubmitResult::NotSubmitted；BeginClosing；PrepareSubmit` |
| 5 | 容量超限在驱动前拒绝，不塞爆 48 项附件数组 | met | `inc/hgl/vk/VKResourceUseSet.h；src/Vulkan/VKQueue.cpp；PrecheckUseLocked；ActiveUseCount` |

### 4.6 `rh3-evidence-reserve`

- 声明提交：`75988015dea05e191857691d3f69b90e723a46de`；结构门禁 exit=0，验收 5/5 met，测试记录 60 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 每个可失败步骤均发生在驱动前 | met | `src/Vulkan/VKQueue.cpp；src/Vulkan/VKResourceUseSet.cpp；UseSetSubmitGroup::Prepare；SubmitResult::NotSubmitted；SubmitDetailed` |
| 2 | 成功提交后零分配、无失败窗口 | met | `inc/hgl/vk/VKResourceUseSet.h；src/Vulkan/VKResourceUseSet.cpp；UseSetSubmitGroup::Commit；UseSetSubmitGroup；ResourceUseSet` |
| 3 | 一个提交共享证据 | met | `src/Vulkan/VKResourceUseSet.cpp；src/Vulkan/VKFrameSubmission.cpp；UseSetSubmitGroup::Prepare；FrameSubmission::PrepareSubmit；PrepareSubmitShared` |
| 4 | Reserved/Submitted/Abandoned 都正确释放或保留 | met | `src/Vulkan/VKResourceUseSet.cpp；src/Vulkan/VKQueue.cpp；UseSetSubmitGroup::RollbackLocked；UseSetSubmitGroup；RollbackLocked` |
| 5 | 多命令单元提交不再绕过使用集合门禁 | met | `src/SceneGraph/module/texture/TextureManagerTransfer.cpp:97；inc/hgl/vk/VKQueue.h；src/Vulkan/VKQueue.cpp；SubmitDetailed；VulkanCmdBuffer` |

### 4.7 `rh3-completion-query`

- 声明提交：`d8a3c66524b0aaed51a34a2cbbd7cf951e2362bb`；结构门禁 exit=0，验收 7/7 met，测试记录 60 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 伪造低 serial/fence 不得被放行 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；src/Vulkan/VKSubmissionTracker.cpp；SubmissionTracker::ValidateTokenStructure；DeviceQueueCompletionOracle；GetProvenCompletedSerial` |
| 2 | 跨队列与设备失配不得被放行 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；inc/hgl/vk/VKSubmissionTracker.h；inc/hgl/vk/VKQueue.h；DeviceQueueCompletionOracle；GetInstanceId` |
| 3 | wrapper 注销后 fail-closed | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；SubmissionTracker::UnregisterRing；DeviceQueueCompletionOracle；IsRingRegistered；TestOracleStructuredVerdicts` |
| 4 | 记录回收后真实凭据仍可判定，不得永不回收 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；RecycleRingHead；QueryToken；TestOracleRecycledRecordUsesProvenWatermark；TestOracleRecycledWithoutProofKeeps` |
| 5 | 设备丢失与被放弃记录不得声称完成 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；SubmissionTracker::GetProvenCompletedSerial；DeviceQueueCompletionOracle；Complete；TestOracleDeviceLostAndAbandoned` |
| 6 | 只有合法 Complete 释放 | met | `inc/hgl/vk/DeferredRetirementQueue.h；inc/hgl/vk/DeviceQueueCompletionOracle.h；SubmissionCompletion::Complete；DeferredRetirementQueue；SubmissionCompletion` |
| 7 | 无裸水位绕过校验 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；DeviceQueueCompletionOracle；GetProvenCompletedSerial；TestOracleStructuredVerdicts；TestOracleOnlyLegitimateCompleteReleases` |

### 4.8 `rh3-multi-queue`

- 声明提交：`d939af281c4cded5bf6432f682f125050917afa3`；结构门禁 exit=0，验收 7/7 met，测试记录 60 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | graphics/compute/upload 各自 Pending 到 Complete | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；ResourceRetirementRing::Pump；DeviceQueueCompletionOracle；DeferredRetirementQueue；TestMultiQueuePerIdentityConvergence` |
| 2 | 同物理队列多 wrapper 按真实身份 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；DeviceQueueCompletionOracle；GetInstanceId；TestMultiQueueSamePhysicalQueueWrappers；TestDeferredRetirementGPU` |
| 3 | 完成一条不释放其余在飞 | met | `inc/hgl/vk/DeferredRetirementQueue.h；SubmissionCompletion::Complete；DeferredRetirementQueue；SubmissionCompletion；TestMultiQueuePerIdentityConvergence` |
| 4 | 不跨队列比较 submit_serial | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；BenchProbe::Judge；DeviceQueueCompletionOracle；GetInstanceId；TestMultiQueuePerIdentityConvergence` |
| 5 | 未登记身份与登记纪律 fail-closed | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；DeviceQueueCompletionOracle；Unknown；TestMultiQueueRegistrationDiscipline；TestMultiQueueOnlyLegitimateCompleteReleases` |
| 6 | 多队列层不放宽任何单队列闸门 | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；DeviceQueueCompletionOracle；TestMultiQueueDoesNotWeakenSingleQueueGates；TestMultiQueueOnlyLegitimateCompleteReleases` |
| 7 | 共享退役队列只释放合法 Complete | met | `TestMultiQueueOnlyLegitimateCompleteReleases；DeferredRetirementQueue；TestDeferredRetirementGPU` |

### 4.9 `rh3-close-protocol`

- 声明提交：`bb7cb0e3808ae3726d12420cf4c2adda903b779f`；结构门禁 exit=0，验收 7/7 met，测试记录 60 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | outstanding borrow / recording / 依赖租约在静默点前阻塞关闭 | met | `inc/hgl/vk/VKDeviceClose.h；src/Vulkan/VKDeviceClose.cpp；src/Vulkan/VKDevice.cpp；ShutdownBlockage；BlocksClose` |
| 2 | 阶段序包含清域，且清域严格晚于回收、早于设备关闭 | met | `inc/hgl/vk/VKDeviceClose.h；src/Vulkan/VKDeviceClose.cpp；src/Vulkan/VKDevice.cpp；DeviceCloseStage；TryClose` |
| 3 | 在途释放任务不构成静默点前的租约循环 | met | `BlocksBeforeQuiesce；BlocksClose；TestSubmissionTracker` |
| 4 | device lost 走终态、不清域、不伪造完成 | met | `src/Vulkan/VKDeviceClose.cpp；EvaluateDomainClose；DeviceLostFinalized；TestSubmissionTracker` |
| 5 | 生产侧至少一个资源域由 TryClose 准入关闭，ClosedViaAdmission 为真 | met | `inc/hgl/graph/asset/PrimitiveAssetRegistry.h；inc/hgl/graph/core/GraphicsContext.h；src/SceneGraph/render/GraphicsContext.cpp；GraphicsContext::Close；TryClose` |
| 6 | 共享事务下非首录制者无 reset/discard 授权 | met | `src/Vulkan/VKFrameSubmission.cpp；FrameSubmission::MarkRecorded；ResourceUseSet::BeginRecording；FrameSubmission；MarkRecorded` |
| 7 | 多队列 oracle 可被贡献者一次性清空来源，清空后一律 Unknown | met | `inc/hgl/vk/DeviceQueueCompletionOracle.h；MultiQueueCompletionOracle；DeviceQueueCompletionOracle；TestDeferredRetirementQueue；TestMultiQueueClearDropsAllSources` |

## 5. 生产旁路复核（源码审计）

审计问题：**有没有任何一条 `Clear`、析构或错误处理路径，能绕过「完成证明 → 退休 → 回收」
而直接销毁或丢弃真实 Buffer？** 下列 20 条结论全部为只读源码证据，行号取当前 HEAD。

| # | 被审路径 | 位置 | 结论 |
| --- | --- | --- | --- |
| 1 | `BufferManager::ReleaseIBO` | `src/SceneGraph/module/BufferManager.cpp:156-181` | 无槽位或无环即返回 `Failed`；`quiesce_proven = device && device->IsQuiesceProven()`，未证明时打印 `refused: device quiesce not proven; handle kept for retry`（`:168`）并原样返回 `Failed`；证明后才转 `RetireQuiesced(..., "ibo-quiesced-release")`。函数体内没有任何 `delete` |
| 2 | `BufferManager::CreateIBO` | `src/SceneGraph/module/BufferManager.cpp:71-110` 与 ANSI 名重载 `:112` | 在分配 GPU 资源之前先 `ReserveSlotCapacityForRegistration()`；`CommitRegistration` 失败时 `CancelRegistration()` + `delete buf`，不留半登记条目 |
| 3 | `BufferManager::BorrowIBO` / `ResolveIBO` | `src/SceneGraph/module/BufferManager.cpp:117` / `:135` | 两者都校验 `BufferKind::Index`，kind 不符即拒绝，杜绝把顶点缓冲载荷 `static_cast` 成索引缓冲的旁路；`HandleOfIBO` 在 `:148` |
| 4 | `BufferManager::Release` | `inc/hgl/graph/module/BufferManager.h:98-147` | 先 `PumpIBORetirement(nullptr)`，随后只上报 `ibo_alive` / `pending` / `waiting_borrow` 计数，不清空 IBO 槽位表，因此关闭不能吞掉未完成的退休 |
| 5 | `BufferManager::ClearAllBuffers` | `inc/hgl/graph/module/BufferManager.h:93` | 仅 `rm_buffers.Clear()`（顶点/统一/存储缓冲的遗留聚合），不触及 IBO 槽位与退休环 |
| 6 | `ReleaseAllocatedBuffer(BufferOwner*)` | `inc/hgl/graph/module/BufferManager.h:86` | 转 `rm_buffers.Release(buf,true)`；调用方仅 `src/SceneGraph/module/VertexDataManager.cpp:55/134/172`，只涉及顶点缓冲聚合，与索引缓冲生命周期无关 |
| 7 | `~BufferManager` | `inc/hgl/graph/module/BufferManager.h`（`= default`、私有、`friend class GraphModuleManager`） | 槽位表与退休环是指向 `GraphicsContext` 值成员的非拥有指针，析构函数不释放任何载荷 |
| 8 | `GraphicsContext` 成员顺序 | `inc/hgl/graph/core/GraphicsContext.h:160-171`，构造 `:49` | 声明序 `buffer_slots_` → `buffer_retirement_` → `buffer_retire_ring_`，构造时把前两者交给环；销毁序为环先于槽位表，不存在「槽位先没了、环还在」的旁路 |
| 9 | `~GenerationalSlotMap` | `inc/hgl/core/GenerationalSlotMap.h:207-222` | 只做泄漏计数、`UnregisterAuthority()`、`CloseDomain()`，从不 `delete` 载荷 |
| 10 | `~ResourceRetirementRing` | `inc/hgl/vk/ResourceRetirementRing.h:178-184` | 仅 `AbandonByOwner(source_identity, true)`：注销登记，不销毁 |
| 11 | `ResourceRetirementRing::DiscardAll` | `inc/hgl/vk/ResourceRetirementRing.h:574-586` | **生产零调用**；仅 `src/ecs/tests/TestRetirementTransaction.cpp:152/206/279` 与 `src/ecs/tests/TestManagedResource.cpp:819/901/958/997/1015` 用于测试自身收尾 |
| 12 | `GraphicsContext::PumpBufferRetirement` | `src/SceneGraph/render/GraphicsContext.cpp:78-96` | 栈上 `MultiQueueCompletionOracle` 绑定上传转移队列与图形队列后 `buffer_retire_ring_.Pump(&oracle)`，判定完全走真实完成预言机 |
| 13 | `GraphicsContext::Close` 的退休收口 | `src/SceneGraph/render/GraphicsContext.cpp:836-858` | `constexpr int kBufferRetireClosePumpLimit = 1024;` 有界循环；不收敛则 `GLogError` 输出 「GraphicsContext::Close：IBO 退休未收敛（待完成 %u，待借用 %u）」；位置在注册表清理之后、`DestroyDependents` 与 `SAFE_CLEAR(module_manager)`（`:865`）之前，保证上传队列此刻仍存活 |
| 14 | `~GeometryData` | `src/SceneGraph/render/VKGeometryData.cpp:22-25`（空体） | 基类头文件明令禁止 `delete ibo` |
| 15 | `GeometryData::InitIBO` | `src/SceneGraph/render/VKGeometryData.cpp:149-168` | 先 `DestroyIBO()`，若指针仍在则 `return nullptr`，失败即关闭，不留可误用的旧指针 |
| 16 | `BufferManager::DestroyIBO` | `src/SceneGraph/module/BufferManager.cpp:296-308` | `ibo_borrow.Reset()` 后 `ReleaseIBO(...) != Released` 即 `return`（`:303`），句柄与观察者一律保留（fail-closed） |
| 17 | `~VertexDataManager` | `src/SceneGraph/module/VertexDataManager.cpp:46-78` | 有分配器分支：顶点缓冲走 `ReleaseAllocatedBuffer`，`ibo_borrow.Reset()`（`:57`）先于 `ReleaseAllocatorIBO(ibo_handle)`（`:62`）；无分配器分支（`:75`）`SAFE_CLEAR(ibo)` 属设备直建路径 |
| 18 | 设备直建路径的 `delete ibo` | `src/SceneGraph/render/VKGeometryData.cpp:220-226`（`delete` 在 `:223`）、`src/SceneGraph/module/VertexDataManager.cpp:75` | 生产环境仅剩这两处，且都在「设备直接创建、未登记进 BufferManager」的自有裸指针模型内，属 R4 迁移范围，不构成对试点退休链的旁路 |
| 19 | 测试与探针中的 `delete ibo` | `src/ecs/tests/TestBufferUploadUsesGPU.cpp:401/422/448`、`src/ecs/tests/TestBufferTransferCapGPU.cpp:207/222/286`、`src/ecs/tests/TestBufferRetireGPU.cpp:402/454/464/479`、`src/ecs/tests/TestGeometryRetirement.cpp:1676` | 分别是 GPU 测试自身的暂存缓冲与源码契约断言的字面量探针，不在生产路径 |
| 20 | `GeometryAssetRegistry::SingleAssetUnloadAllowed` | `src/SceneGraph/asset/GeometryAssetRegistry.cpp:404-421` | 仅当 `geometry_unload_gate_open` 为真才放行；否则 `++refuse_single_unload` 并一次性告警「S1 起本门禁没有任何自动解除路径（绑定队列 ≠ GPU 静默证明），只有 owner 在凭据（S3）落地后显式调用 `OpenGeometryUnloadGate` 才会放行」；`OpenGeometryUnloadGate` 在 `423-436`，`Clear()` 自 `438` 起在 `RetireAllowed(...)` 不通过时提前返回（O1 泄漏并上报） |

另有两处 `TODO: Route VAB/IBO creation through BufferManager` 声明在
`src/SceneGraph/render/VKGeometryData.cpp:397` 与 `:407`，是显式的**范围边界声明**：
非 Buffer 类型与几何装配路径仍走遗留创建，属 R4 迁移对象，不是本试点的旁路。

结论：**未发现任何生产旁路**。两处已声明的设计内残留（不属于旁路，记入 §8）：设备关机时仍存活的
索引缓冲载荷按「泄漏并告警」处理（R4 提供真实 token 后消失）；`BufferManager::DestroyIBO` 在
`DeferredUses` 分支留下失效句柄，重试得到 `RejectedStale`，但载荷仍由退休环销毁，不产生泄漏。

## 6. 本轮实测矩阵（当前 HEAD）

### 6.1 构建

- CPU 矩阵：**68 次构建全部 exit=0** = 2 配置 ×（6 个生产库 + 28 个测试目标）。
  测试目标构建逐条落盘于会话产物；12 次生产库构建（`ULRE.ECS.Core`、`ULRE.ECS.Render`、
  `ULRE.Work`、`ULRE.WorldAssembly`、`ULRE.SceneGraph`、`ULRE.Vulkan`）退出码由驱动脚本逐次校验，任一非 0 立即中止。
- GPU 目标：**12 次构建全部 exit=0**（6 个 GPU 目标 × 2 配置）。GPU 目标不在 CPU 矩阵的测试目标内，
  必须显式重建，否则会链接到旧的 `ULRE.Vulkan`。每次重建前先删除两配置下这 6 个目标与 `TestGeometryRetirement` 的陈旧 `.ilk`（增量链接元数据失效会触发 LNK1235）。
- `TestGeometryRetirement` 因体量单独构建并运行（§6.2），不占 CPU 矩阵槽位。

### 6.2 CPU 直接运行

- `build`：28/28 目标 exit=0 且 passed，断言合计 **8214** 项，失败 0 项。
- `build-bridge`：28/28 目标 exit=0 且 passed，断言合计 **8214** 项，失败 0 项。
- `build` 另单独运行 `TestGeometryRetirement`：[#181][ObjectLogger:14] === TestGeometryRetirement: 426 项全部通过 ===（`[FAIL]` 行 0，致命失败标记 0，日志 16142 字节）。
- `build-bridge` 另单独运行 `TestGeometryRetirement`：[#181][ObjectLogger:14] === TestGeometryRetirement: 426 项全部通过 ===（`[FAIL]` 行 0，致命失败标记 0，日志 16149 字节）。

两配置断言数逐字一致（每配置 8214 项，共 56 次运行），且与 `rhp-buffer-retire` 收口时的基线相同，
说明本步（纯审计与文档）未改变任何既有契约。

### 6.3 真实设备 GPU 直接运行（交叉验证）

| 配置 | 目标 | exit | SKIP | watchdog 击杀 | 耗时(s) | 输出字节 |
| --- | --- | --- | --- | --- | --- | --- |
| `build` | `TestSubmissionEvidenceGPU` | 0 | False | False | 0.4 | 56467 |
| `build` | `TestDeferredRetirementGPU` | 0 | False | False | 0.3 | 65521 |
| `build` | `TestHotUnloadStressGPU` | 0 | False | False | 0.6 | 49110 |
| `build` | `TestBufferTransferCapGPU` | 0 | False | False | 0.3 | 50698 |
| `build` | `TestBufferUploadUsesGPU` | 0 | False | False | 0.4 | 54135 |
| `build` | `TestBufferRetireGPU` | 0 | False | False | 0.4 | 52574 |
| `build-bridge` | `TestSubmissionEvidenceGPU` | 0 | False | False | 0.4 | 56927 |
| `build-bridge` | `TestDeferredRetirementGPU` | 0 | False | False | 0.4 | 65982 |
| `build-bridge` | `TestHotUnloadStressGPU` | 0 | False | False | 0.7 | 49570 |
| `build-bridge` | `TestBufferTransferCapGPU` | 0 | False | False | 0.3 | 51159 |
| `build-bridge` | `TestBufferUploadUsesGPU` | 0 | False | False | 0.4 | 54601 |
| `build-bridge` | `TestBufferRetireGPU` | 0 | False | False | 0.4 | 53037 |

12 次直接运行全部真实创建设备、退出码 0、**无一 SKIP**、未被外部 watchdog 击杀。

### 6.4 GPU 证据的有界超时记录（有限 watchdog）

`scripts/ci/check-resource-task-evidence.ps1:222` 明确拒绝把 GPU 测试记为直接运行 exe：
「直接运行时无法加 `--timeout`，须改用 ctest `--timeout` 记录」；`:189` 进一步要求命令中的测试名含
`GPU` 时必须带 `--timeout <n>`，否则「挂死与跳过无法区分」。下表 `ctest --timeout` 取自
`src/ecs/CMakeLists.txt` 的 `TIMEOUT` 属性（均配 `RUN_SERIAL TRUE`），即引擎侧有界 watchdog 的上限：

| 目标 | CMake TIMEOUT(s) | ctest --timeout(s) | 直接运行侧外部 watchdog |
| --- | --- | --- | --- |
| `TestBufferRetireGPU` | 180 | 180 | 同值 + 裕量（> 180 s） |
| `TestBufferTransferCapGPU` | 180 | 180 | 同值 + 裕量（> 180 s） |
| `TestBufferUploadUsesGPU` | 180 | 180 | 同值 + 裕量（> 180 s） |
| `TestDeferredRetirementGPU` | 300 | 300 | 同值 + 裕量（> 300 s） |
| `TestHotUnloadStressGPU` | 600 | 600 | 同值 + 裕量（> 600 s） |
| `TestSubmissionEvidenceGPU` | 180 | 180 | 同值 + 裕量（> 180 s） |

| 配置 | 目标 | ctest 命令 | exit | device | SKIP | 超时击杀 | 耗时(s) | 输出字节 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `build` | `TestSubmissionEvidenceGPU` | `ctest --test-dir build -C Debug -R ^TestSubmissionEvidenceGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.7 | 59863 |
| `build` | `TestDeferredRetirementGPU` | `ctest --test-dir build -C Debug -R ^TestDeferredRetirementGPU$ --timeout 300 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 69143 |
| `build` | `TestHotUnloadStressGPU` | `ctest --test-dir build -C Debug -R ^TestHotUnloadStressGPU$ --timeout 600 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.8 | 52398 |
| `build` | `TestBufferTransferCapGPU` | `ctest --test-dir build -C Debug -R ^TestBufferTransferCapGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 54027 |
| `build` | `TestBufferUploadUsesGPU` | `ctest --test-dir build -C Debug -R ^TestBufferUploadUsesGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 57601 |
| `build` | `TestBufferRetireGPU` | `ctest --test-dir build -C Debug -R ^TestBufferRetireGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.8 | 55958 |
| `build-bridge` | `TestSubmissionEvidenceGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestSubmissionEvidenceGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.7 | 60376 |
| `build-bridge` | `TestDeferredRetirementGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestDeferredRetirementGPU$ --timeout 300 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 69657 |
| `build-bridge` | `TestHotUnloadStressGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestHotUnloadStressGPU$ --timeout 600 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.7 | 52911 |
| `build-bridge` | `TestBufferTransferCapGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestBufferTransferCapGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 54541 |
| `build-bridge` | `TestBufferUploadUsesGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestBufferUploadUsesGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 58120 |
| `build-bridge` | `TestBufferRetireGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestBufferRetireGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 56474 |

12 次 ctest 运行全部 exit=0、非 SKIP、未触发 `--timeout`；`device` 逐次从输出中的 
`PhysicalDevice[...]` 行提取，均为 `AMD Radeon RX 6700 XT`。ctest 与直接运行两条路径的退出码、
归因行与告警计数一致，互为交叉验证。

结构门禁要求 `build.verified_at` 不早于 sources 的最后提交时间（`:576`），而本任务的 sources 就是本文件，
故本文件提交后会在同一受审代码状态下再跑一轮确认运行，证据 JSON 取该轮时间。上表记录的是提交前那一轮：
GPU 日志字节数在两轮间可能相差若干字节（日志内时间戳文本长度变化），退出码、归因行与告警计数逐字一致。

### 6.5 Validation 逐条归因

对 24 份 GPU 全文日志（12 份直接运行 + 12 份 ctest `-V`）扫描 `VUID-` 错误与生命周期告警：
`DESTROY-WARNING` **0** 条，「仍有 N 个提交环未注销」**0** 条。

| 目标 | VUID 错误总数 | 构成 | 归因 |
| --- | --- | --- | --- |
| `TestBufferRetireGPU` | 0 | `—` | 试点主测试，零 Validation 错误 |
| `TestBufferTransferCapGPU` | 0 | `—` | 零 Validation 错误 |
| `TestBufferUploadUsesGPU` | 0 | `—` | 零 Validation 错误 |
| `TestDeferredRetirementGPU` | 28 | `vkBeginCommandBuffer-commandBuffer-00049 ×14, vkQueueSubmit2-commandBuffer-03875 ×14` | 该步 negative 用例故意以非法命令缓冲触发 `vkBeginCommandBuffer-commandBuffer-00049` 与 `vkQueueSubmit2-commandBuffer-03875`，属已在 `rhp-buffer-uses` 证据中逐条记录的设计内反例 |
| `TestHotUnloadStressGPU` | 0 | `—` | 零 Validation 错误 |
| `TestSubmissionEvidenceGPU` | 12 | `vkBeginCommandBuffer-commandBuffer-00049 ×6, vkQueueSubmit2-commandBuffer-03875 ×6` | 同上，故意提交非法命令缓冲的反例，已在 `rh3-recording-uses` 证据中逐条记录 |

两配置各 **40** 条且逐字相同，全部落在两个刻意构造的反例测试中，与对应步骤证据里的数字（28 + 12）一致；
**R3 试点链相关的 4 个真机 Buffer 测试零 Validation 错误**（含 `TestBufferRetireGPU` 全部 5 轮）。
两配置逐目标字节数差异仅来自日志内时间戳文本，VUID 集合与计数完全相同。

### 6.6 闭环证据链逐环锚点（条件 1、2、3）

八个环节的证据不是一次性文档，而是**同一份生产实现**在当前 HEAD 上再次跑出来的结果。
试点的表、域、借用、退休环、完成队列、授权表、上传队列、完成预言机全部是生产实现
（`src/ecs/tests/TestBufferRetireGPU.cpp:3-20` 的头部说明与此一致）。

| 环节 | 生产实现锚点 | 本轮实测证据 |
| --- | --- | --- |
| 创建 | `BufferManager::CreateIBO`，`src/SceneGraph/module/BufferManager.cpp:71-110`；`BufferSlotMap::ReserveSlotCapacityForRegistration`，`inc/hgl/core/GenerationalSlotMap.h:875` | `TestBufferHandleLifecycle` BO-1~BO-9 与 `TestBufferRetireGPU` 第 1-3 轮真机创建后读回一致 |
| 依赖 / 借用 | `GraphicsContext::OpenBufferDomain` 与 `BufferRetirement::OpenDomain`，`src/SceneGraph/render/GraphicsContext.cpp:248-265`、`inc/hgl/core/ResourceDependencyGraph.h:400`、`inc/hgl/vk/DeferredRetirementQueue.h:282`；`BufferManager::BorrowIBO`（`:117`） | `TestBufferHandleLifecycle` BO-9 与 BO-12 借用/依赖计数；`TestBufferRetireGPU` 第 1 轮借用期禁止销毁 |
| 录制 | `inc/hgl/vk/VKSubmissionToken.h:154-157`（`queue_seq`/`served_seq`/`admitted_seq` 三序列） | `TestBufferRetireGPU` 第 1-5 轮录制期不销毁载荷；`TestSubmissionEvidenceGPU` 41 项断言全绿 |
| 提交 | `BufferRetireRing::RetireDetailed`，`inc/hgl/vk/ResourceRetirementRing.h:273-395`（`TicketForQueue` 在 `:294`）；`GpuUploadQueue::EnqueueBufferCopy`，`inc/hgl/vk/GpuUploadQueue.h:243`；`RecordedSubmissionRegistry::SubmitDetailed`，`inc/hgl/vk/RecordedSubmissionRegistry.h:607` | 第 3 轮 `Round 3 RetiredPendingUses=%d` 行，真机提交后载荷暂存等待队列 |
| 退休 | `BufferRetireRing::RetireQuiesced`（`:447-495`）与 `BufferManager::RetireIBO`（`:187-222`）；`PayloadLedger::Destroy`（`inc/hgl/core/ManagedResource.h:633`）是唯一真实释放点 | 第 4 轮 `Round 4 pending_kept=%d waiting=%d` 与第 1 轮 `Round 1 complete-destroyed=%d` |
| 读回 | `VKBufferReadback` 与 `TestBufferRetireGPU.cpp` 的 `ReadbackSmall`（`:274`）、`ReadbackBigSample`（`:316`） | 第 4 轮 `Round 4 big-words=%d sampled-mismatch=%d`、第 5 轮 `Round 5 small-after-close=%d`，全部为真机读回比对 |
| 回收 | `BufferRetireRing::Pump` 经 `MultiQueueCompletionOracle` 判定真实完成，`GraphicsContext.cpp:78-96`；`DeferredRetirementQueue::Pump`，`inc/hgl/vk/DeferredRetirementQueue.h:437-489`（仅 `Complete` 可释放） | `TestBufferRetireGPU` 第 1 轮完成即销毁；`TestDeferredRetirementGPU` 128 项多帧 fence 环复用全绿 |
| 关闭 | `BufferRetireRing::TryClose`，`inc/hgl/vk/ResourceRetirementRing.h:361-406`；`BufferManager::Release`（`inc/hgl/graph/module/BufferManager.h:98-147`）；`GraphicsContext::Close` 收口 `src/SceneGraph/render/GraphicsContext.cpp:836-858` | 第 5 轮 `Round 5 first-close=%d live_after_blocked=%d second-close=%d`；逐设备 `[CLOSE] status=Closed stage=DestroyDevice` 行（§6.7） |
| 生产接线 | `BufferManager::ReleaseIBO` 的 quiesce 门 `src/SceneGraph/module/BufferManager.cpp:156-181`；`GeometryData::DestroyIBO` 转接 `src/SceneGraph/render/VKGeometryData.cpp:227-295` | `TestBufferHandleLifecycle` BO-13（`:808-966`）：`src/inc` 段内唯一命中 `delete ibo` 的函数是未迁移的 `CreateIBO(BufferOwner*)` 族（`:361-434`），`ReleaseIBO` 段内只有 `RetireIBO` 调用 |

BO-13 用 `SegmentContains` 在函数体内**搜索**字面量 `delete ibo`（`TestBufferHandleLifecycle.cpp:568/583`），故第 808 行「生产此前在 `BufferManager::ReleaseIBO` 里就地 delete，等于…」这句说明位于 `HandleOfIBO` 段内，不会污染搜索结果。

反证（负向对照，已在各步证据 JSON 记录，此处引用以支撑条件 3）：
把 `DeferredRetirementQueue::Pump` 的预言机强制判 `Complete` 后，真机 `TestBufferRetireGPU` 崩溃于 `0xC0000005`、5 条 `[FAIL]`，日志出现 `VUID-vkFreeMemory-memory-00677` 与 Invalid VkBuffer；把 `RetireQuiesced` 的 `quiesce_proven` 门改为恒真后，真机同样崩溃并出现 `VUID-VkBufferMemoryBarrier2-buffer-parameter`，CPU 侧 `TestBufferHandleLifecycle` exit=1（229 通过 / 6 失败）。两处改动均已逐字节还原。这说明「绕过完成证明即销毁」确实会被真机与断言双双抓到，不是纸面约束。

### 6.7 最终引用 / 分配对账（条件 6）

每个真机运行结束时打印两类对账行：`[CLOSE]` 逐设备关闭对账与 `Validation Summary` 记录数。
下表取自本轮 ctest 全文日志（两配置逐字一致）：

| 目标 | 关闭对账 | `records` | 无存活对象行 | `WaitIdle OK` |
| --- | --- | --- | --- | --- |
| `TestBufferRetireGPU` | `[CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0 attempts=1 rings=0 domains=2 records=8 leases=0 untracked=1 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 …` | build `records=8` / bridge `records=8` | 1 / 1 | 2 / 2 |
| `TestBufferTransferCapGPU` | `[CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0 attempts=1 rings=0 domains=1 records=4 leases=0 untracked=1 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 …` | build `records=4` / bridge `records=4` | 1 / 1 | 1 / 1 |
| `TestBufferUploadUsesGPU` | `[CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0 attempts=1 rings=0 domains=2 records=11 leases=0 untracked=1 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 …` | build `records=11` / bridge `records=11` | 1 / 1 | 2 / 2 |
| `TestDeferredRetirementGPU` | `[CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0 attempts=1 rings=0 domains=2 records=12 leases=0 untracked=1 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 …` | build `records=12` / bridge `records=12` | 1 / 1 | 1 / 1 |
| `TestHotUnloadStressGPU` | `[CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0 attempts=1 rings=0 domains=1 records=26 leases=0 untracked=1 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 …` | build `records=26` / bridge `records=26` | 1 / 1 | 1 / 1 |
| `TestSubmissionEvidenceGPU` | `[CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0 attempts=1 rings=0 domains=1 records=8 leases=0 untracked=1 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 …` | build `records=8` / bridge `records=8` | 1 / 1 | 1 / 1 |

| 目标 | `Validation Summary` 记录构成 | 对账结论 |
| --- | --- | --- |
| `TestBufferRetireGPU` | records=8 | 全部完成销毁，无遗留 |
| `TestBufferTransferCapGPU` | records=4 | 全部完成销毁，无遗留 |
| `TestBufferUploadUsesGPU` | records=11 | 10 条完成 + 1 条按设计放弃（Abandoned） |
| `TestDeferredRetirementGPU` | records=12 | 8 条完成 + 4 条来自故意反例的登记 |
| `TestHotUnloadStressGPU` | records=26 | 全部完成销毁，无遗留 |
| `TestSubmissionEvidenceGPU` | records=8 | 5 完成 + 1 拒绝 + 2 反例登记 |

`[CLOSE]` 行的 `lost=0 leases=0 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 res_blockage=0/0/0/0 vk=0 reason=closed` 表明：注册表已注销、借用已归还、退休环无残留引用、完成队列无残留、依赖域计数归零、VkBuffer/VkDeviceMemory 追踪计数回到基线。`untracked=1` 是设计内的 `Teardown()` 单次 `WaitIdle` （不走提交路径、用 guard 立即析构），与「生产路径零裸队列提交」一致。`records` 计数与退休环侧账本 （`ledger` 与 `records`）成对出现，未出现「记录数与销毁数不等」。

两处需归因的非零计数（均非泄漏）：`TestBufferRetireGPU` 日志中一条 `ResourceUseSet` 状态行显示 `label=cmd owner=1 state=Submitted ... live=0`，`TestBufferUploadUsesGPU` 显示同类行的 `Quarantined` 变体；两者都对应测试自身故意制造的未收敛观察样本，且 `[CLOSE]` 行 `res_blockage=0/0/0/0` 已确认域计数归零。

## 7. SKIP 不能解锁后续阶段（条件 7）

### 7.1 门禁侧：SKIP 一律不能作为通过证据

`scripts/ci/check-resource-task-evidence.ps1`：

- `:19` 声明「至少一条测试，exit_code 0、passed、未 skip（GPU SKIP 不算通过）」；
- `:619-620` 实现该规则：`if ((Has $t "skipped") -and $t.skipped -eq $true) { Fail "tests[$i] 被 SKIP，不能作为通过证据" }`；
- `:17` 要求 GPU 测试同时给出有界 `--timeout` 与真实 `device`；`GPU 测试必须给出真实 device`（`:626`）  使「无设备静默跳过」在结构上也无法过关；
- `:189-190` 使含 `GPU` 的命令缺少 `--timeout` 时失败，`:222-223` 使 GPU 记为直接 exe 时失败：  挂死与跳过必须可区分；
- `:406` 递归重跑每一条前置的证据，任何一环证据被削弱即整体失败。

本轮 12 次 GPU ctest 运行与 12 次直接运行中 `skipped` 均为 `False`（§6.3/§6.4），
即本门禁的证据不是靠跳过换来的。

### 7.2 测试侧：无设备时的 SKIP 与「通过」在日志上可区分

`src/ecs/tests/TestBufferRetireGPU.cpp:824-843` 的 `main()`：无设备或初始化失败时只打印
`GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收")` 并 `return 0`——这是被刻意设计成不阻塞 CI 的。
判定通过的**唯一**形式是 `=== TestBufferRetireGPU: %d 项全部通过（真实设备） ===`（`:841`）。
本轮日志中该跳过文本出现 **0** 次；两配置 6 个目标全部打印了真实设备通过行。

### 7.3 图侧：后续阶段被显式挂在 `rhp-gate` 上

权威任务图 `doc/resource-handle-task-graph.json`（`115` 个节点 / `442` 条前置边，无环）中，
以 `rhp-gate` 为前置的节点共 `33` 个：R4/R5 的 `32` 个节点全部声明（实测 `32` 个），另加收尾推送节点。
由于 `rhp-gate` 的证据必须是「非 SKIP 的真机运行」，只要真机被跳过，该步就无法过关，
其递归重验（`:406`）也随之失败，R4/R5 全部节点保持被阻塞状态。SKIP 无法解锁。

### 7.4 其他资源类型热卸载仍禁用

`src/SceneGraph/asset/GeometryAssetRegistry.cpp:404-421`：`SingleAssetUnloadAllowed` 仅在
`geometry_unload_gate_open` 为真时放行，否则计入 `refuse_single_unload` 并告警；注释明确
「S1 起本门禁没有任何自动解除路径（绑定队列 ≠ GPU 静默证明）」。本步未打开该门：
打开函数 `OpenGeometryUnloadGate`（`:423-436`）在生产代码中无调用点，热卸载对 Geometry 及
其他类型（Texture / Material / Model / Pipeline）依旧是禁用状态。`retire_deferred` / `retire_now` /
`refuse_single_unload` / `unload_epoch` 四项计数器在 `TestHotUnloadStressGPU` 真机压测中递增并被断言。

## 8. 本门禁未证明的事项（明确边界）

- **未证明**其他资源类型（Texture / Material / Model / Pipeline）已接入真实闭环：R3 试点只覆盖 Buffer，
  R4 的 24 个节点才做全类型迁移，且必须复用同一实现而非新建第二套注册表/提交器。
- **未实现**「设备关机时仍存活的索引缓冲载荷」的真实销毁：`~VertexDataManager` 无分配器分支
  （`src/SceneGraph/module/VertexDataManager.cpp:75` 的 `SAFE_CLEAR(ibo)`）与设备直建路径
  （`VKGeometryData.cpp:223` 的 `delete ibo`）仍在，属已声明的范围边界，R4 由真实 token 取代。
- **未证明** `BufferManager::DestroyIBO` 在 `DeferredUses` 分支后的可重试性：该分支留下失效句柄，
  重试得 `RejectedStale`（载荷仍由退休环销毁，不泄漏），R4 需一并处理。
- **未覆盖**热卸载门开放后的行为：`OpenGeometryUnloadGate` 无生产调用点，本步不解锁。
- **不解锁** R3 的 5 个 `blocked` 节点（`rh3-view-adapter`、`rh3-dag`、`rh3-transaction`、
  `rh3-validator`、`rh3-integration`）。
- 本文件第 3 节的前置链复核只**重跑结构门禁**（exit=0），不重新审计前置步的语义；
  语义以各步文档与证据 JSON 为准。
- 与 `rh2-core-gate` 一样，本门禁的 `PASS` 只说明证据结构齐全，最终结论仍依赖 §4–§7 的锚点与实测。

披露的判定假设：`(a)` quiesce 门使 `GeometryData::InitIBO` 的重建在未完成退休前 fail-closed；
`(b)` `RetireQuiesced` 与 `Waiting::quiesced` 位于 R3 共享头文件内，属本试点范围；本步 `build-bridge` 配置的
28 条测试记录即覆盖该头文件；`(c)` 大缓冲轮仅抽样比对 3×1024 字（共 32M 字）；
`(d)` 读回观察通道每次新建/销毁命令缓冲以避开 4 次提交上限，且位于被测路径之外。

## 9. 结论

- 前置链：10 份证据重跑结构门禁全绿（§3）；试点九步共 59 条验收条件全部 `met`（§4）；
- 生产旁路：20 条只读源码审计结论，未发现任何 `Clear`/析构可绕过退休与完成证明（§5）；
  两处负向对照证明该性质会被真机与断言双双抓到（§6.6）。
- 实测矩阵：全部构建 exit=0；两配置各 28 次 CPU 运行、各 8214 断言（合计 16428）、0 失败；`TestGeometryRetirement` 
  两配置各 426/426；24 次 GPU 真机运行（12 次直接 + 12 次 ctest）全 exit=0、非 SKIP、无超时击杀（§6）。
- 有限 watchdog：CMake `TIMEOUT` 上界 180–600 秒，`GraphicsContext::Close` 内 
  `kBufferRetireClosePumpLimit = 1024` 有界；本轮无击杀。
- Validation：`DESTROY-WARNING` 0、未注销提交环 0；VUID 全部归因于两个故意反例，
  试点链 4 个真机测试零错误（§6.5）。
- 引用/分配对账：逐设备 `[CLOSE] status=Closed stage=DestroyDevice` 且计数归零（§6.7）。
- SKIP：门禁侧、测试侧、图侧三重保证使其无法解锁 R4/R5（§7）；其他类型热卸载仍禁用（§7.4）。

七条验收条件全部成立，**`rhp-gate` 判定通过，允许进入 R4。**

