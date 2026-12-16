# 多帧 RenderTarget 与全局帧槽移除（P4–P6 收口记录）

## 实现结果

1. **RT 私有在途帧**：`MultiFrameRenderTarget` 管理 RT 私有的提交槽、`FrameSubmission` 事务、复用等待、完成证明与关闭收敛；`SwapchainRenderTarget` 派生实现并保留 acquire/present、image 归属与 WSI 专属同步。
2. **离屏附件策略**：`RenderTargetDesc::attachment_mode` 支持 `Shared`（默认）与 `PerFrame`；`RenderTargetData` 按附件帧集合保存 fbo/color/depth，并提供 `GetFrameColorTexture/GetFrameDepthTexture` 显式结果访问。共享附件与逐帧附件分别管理句柄和释放。
3. **移除全局帧槽**：删除 `OffscreenSlotBands`、`HGL_FRAME_SLOT_TOTAL`、`HGL_FRAME_SLOT_MAIN`、`HGL_L2W_RING_FRAMES`、RT 的 `data_slot_base/frame_slot_total`、`GetCurrentFrameIndex/GetFrameCount` 以及交换链 image_count 上限检查；交换链只暴露 `GetSwapchainImageIndex()` 给 WSI 自身使用。
4. **世界数据与相机**：
   - `GlobalAddresses` 为设备稳定单份表；
   - `WorldAddresses`、`EntityGPUTable`、`EntityRenderIDTable`、`LightRowTable`、`ShadowInfo` 为单版本；CPU 在 `PrepareRenderPassSetup` 修改前通过可审计的 `RunRawQueueOp(...WaitIdleResult)` 证明旧提交完成，避免在途 GPU 读取被覆盖；
   - 相机行 = 世界相机槽（16 行），不再乘全局帧槽；
   - L2W/展开保留世界自己的 2 深版本环（current/previous），与 RT 数量无关。
5. **提交态消费点**：
   - 主帧身份由 `IsSwapchain()` + pass scope 判定；
   - GPU 剔除/工作项/cluster/history、实例批次、line buffer、批管线等改为各自私有提交切片或 2 深历史环，不再依赖全局帧槽；
   - `WorldRenderRunner::frame_index` 改为世界提交序号，由 `PrepareRenderPassSetup` 单调递增，`RenderTo` 保存/恢复外层序号。
6. **测试契约**：`TestCSMIncrementalPass` Test 43 改为检查全局帧槽/槽带已移除；Test 22/42/46 更新为单版本世界表、无全局 L2W 帧槽和单版本影子表契约；WSI/Buffer 生命周期源码契约锚点随基类迁移更新。

## 回归验证

在当前 Debug 配置运行并通过：

- `TestFrameSubmission`：1264 项
- `TestSubmissionTracker`
- `TestSubmissionEvidenceChain`：40 项
- `TestRetirementCredentialClock`
- `TestCSMIncrementalPass`（含 Test 43–50 契约）
- `TestClusterSelectionAbi`
- `TestMainDrawUsesGPU`：258 项
- `TestOffscreenUsesGPU`：197 项（新增 PerFrame 附件、超过旧 4 槽上限的 6 个并发 RT）
- `TestOffscreenColorOnlyGPU`
- `TestMultiWindowOffscreenGPU`：42 checks
- `TestLineGrowthGPU`：24 项
- `TestShadowUsesGPU`：77 项
- `TestInstanceShadowGPU`
- `TestCardShadowGPU`

`TestBufferHandleLifecycle` 仍有 3 个既有失败（BO-42 / BO-33 两条），均在本次未改动的 cull 初始化/用途登记契约中；BO-36 相关契约通过。

全量 `ALL_BUILD` 的失败均为既有非本改动目标：libsamplerate `termination_test` 的 vcpkg applocal 部署、MiniPack 的 MD/MT 运行库混链、WasmCScript 缺少 `wasm_export.h`；本改动涉及的 Vulkan/Scene/ECS/目标测试均成功构建。

## 残余设计边界

当前世界数据是**单版本 + CPU 更新前等待旧提交静默**的安全实现，不恢复多版本并发重叠；这是从废弃全局帧槽迈出的确定性一步。后续若需恢复跨帧 CPU/GPU 重叠，可在不改变 RT 私有提交语义的前提下，把 `WorldGPUResources` 的版本存储替换为基于现有 `SubmissionTracker` 凭据的预算化版本池。
