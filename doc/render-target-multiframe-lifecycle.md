# 多帧 RenderTarget 与帧槽生命周期基线（P0）

本表是「废弃全局 frame slot」改造的现状锚点。它区分两类此前共用名称的对象：

- **RT 私有的在途帧**：一个目标自己的命令缓冲、队列/围栏、同步对象和提交事务；数量由该目标决定。
- **全局帧槽**：`HGL_FRAME_SLOT_TOTAL` 索引空间，曾同时承担 RT 槽带、世界数据副本、相机行和剔除输出编号。

两者不是同一概念；迁移目标是补齐前者并在消费者迁移后删除后者。

## 1. 目标与同步现状

| 对象 | 命令/附件 | 在途同步 | 事务与完成证据 | 当前问题 |
| --- | --- | --- | --- | --- |
| `IRenderTarget` | 虚接口只给出当前附件和命令 | 无 | 无 | 用 `GetCurrentFrameIndex/GetFrameCount` 暴露全局槽索引，无法表达附件与提交分离 |
| `SwapchainRenderTarget` | `SwapchainImage` 按 image 持有 color/depth/fbo/cmd；`acquired_image` 选择当前 image | `SwapchainFrameSync` 按 `current_slot` 持有 queue、image_available、render_finished；`images_in_flight` 按 image 记录队列 | 自有 `txs[]`（按提交槽）、`current_slot` 与 `acquired_image` 独立推进；present 不得改写已提交事实 | 事务/收敛与离屏重复；需作为多帧基类首个迁移对象 |
| `RenderTargetData` / `OffscreenRenderTarget` | 共享 color/depth 附件；`cmd_bufs[]` 按 RT 私有提交槽 | `queues[]` 每槽一个队列/围栏；轮转前等下一槽自己的 fence | 自有 `txs[]`；本轮 `TxOpen` 为附件取得 Write 引用，按槽完成/丢弃 | 附件只有共享策略；槽带 `[MAIN,TOTAL)` 仅 4 条；与多帧基类重复 |
| `RenderTargetManager` | 创建/持有离屏 RT、附件和纹理；按 desc 重建 | 分配 `OffscreenSlotBands` 带 | 归还带；持有延期退休入口 | RT 数量被全局槽带限制；RAII/销毁仍归管理器 |
| `SwapchainModule` | 创建/销毁交换链和 RT | 构造 `sync_slots` | 仅设上传车道与继承参数 | `image_count > HGL_FRAME_SLOT_MAIN` 硬拒绝 |

`Queue` 的 fence 由 `SubmissionTracker` 管理；`FrameSubmission` 是设备无关的事务/引用账本，`ResourceUseSet` 记录命令用途，关闭审计是设备级共享计数。迁移不能建立另一套完成计数。

## 2. 全局帧槽的真实消费者

| 类别 | 代表文件/接口 | 当前 indexing | 目标所有权 |
| --- | --- | --- | --- |
| 地址表 | `GlobalAddresses.h`、`WorldAddresses.h`、`WorldGPUResources.cpp`、`GlobalSSBOBufferRegistry.cpp` | 表按 `HGL_FRAME_SLOT_TOTAL` 复制；`camera_row % slot_count` 反推槽 | 稳定地址共享；视图/提交字段按显式快照或地址下发，不再按全局槽同步覆盖 |
| 相机与视图 | `CameraInfoStorage.h`、`CameraSystem`、shaders `scene_ubo_bindings.glsl`、`entity_gpu_cull.glsl` | `camera_slot * TOTAL + frame_slot` | 世界拥有相机槽；视图/提交拥有所属相机行或切片，push constant 显式指向 |
| 实体/光照/阴影 | `WorldGPUResources.cpp`、`EntityGPUTable`、`EntityRenderIDTable`、`LightRowTable`、`ShadowInfo` | 每表复制 `kWorldAddressesSlotCount` 份；脏行写全部副本 | 世界数据按版本管理；跨提交共享需真实读写排序/完成凭据 |
| 变换与展开 | `TransformAssignmentBuffer.*`、`RingLayout.h`、`TransformSystem.cpp` | `ring_frames` 取 `HGL_L2W_RING_FRAMES`/RT frame count；展开区按 slot 分片 | current/previous 由世界提交版本定义；模型展开输出归 pass/submission |
| 剔除/工作项 | `GPUCullSystem.cpp`、`ClusterWorkItemGen.*`、`ClusterLodSelection.*`、`HistoryVisibilityBuffer.*`、`ContextGPU.cpp` | 槽位 `% HGL_FRAME_SLOT_TOTAL`；`frame_slot < HGL_FRAME_SLOT_MAIN` 推断主帧；历史按 ring 槽 | 剔除输出按 pass/submission 分配；主帧由目标/pass 身份判定；历史由世界版本链关联 |
| 实例/线/管线 | `InstanceRenderPipeline.cpp`、`LineRenderPipeline.cpp`、`SimpleLineRenderPipeline.cpp`、`RenderBatchPipeline.cpp` | `frame_slot * 2 + pass_kind`、`line_buffers_[slot]`、命令/绑定映射 | 每视图/提交冻结命令、绑定、暂存和 push 数据；按完成凭据回收 |
| RT/交换链 | `RenderOptions.h`、`OffscreenSlotBands.h`、`RenderTargetManager.cpp`、`SwapchainModule.cpp`、`VK*RenderTarget*.h/.cpp` | `data_slot_base + slot_index`、槽带 first-fit、`< MAIN` 检查 | 保留 RT 私有帧上下文；删除全局槽/槽带与旧接口 |
| 测试/诊断 | `TestCSMIncrementalPass.cpp`、GPU 回归、DebugSnapshot/DebugCapture 的 frame_slot 参数 | 源码契约大量钉住旧宏和槽带；诊断帧标识复用槽号 | 改写为生命周期/行为契约；诊断标识不再等同于全局 GPU 数据槽 |

## 3. 已核实的安全边界

1. 共享附件在多提交同时在途时，仅等待“下一槽自己的 fence”不足以证明其他槽对该附件的读写结束；必须建立真实读写/提交依赖。逐帧独立附件可独立复用，但仍需对旧结果的最后读取者负责。
2. `WorldGPUResources.cpp` 的脏行上传把所有副本一起写；分槽不等于同步证据。`StructView::Commit` 的 host-visible/staging 语义需在版本资源设计中显式覆盖。
3. `FrameSubmission` 当前固定上限为单事务 48 个引用、每资源 4 个依赖/消费者；它适合 RT 事务账本，不应直接充当通用世界资源池。
4. 交换链 `current_slot`（提交槽）与 `acquired_image`（附件/image）独立，命令缓冲归 image；抽取基类时必须保留这两个键的分离。
5. 多视图不仅共享 GPU 地址，也共享 `InstanceRenderPipeline`/line 管线等 CPU 侧批次与暂存状态；必须冻结每次提交的数据，不能依赖“当前 RT”。

## 4. 验证基线（实施前）

- `cmake --build build --config Debug --target TestFrameSubmission -- /m` 成功。
- `build/out/Windows_64_Debug/TestFrameSubmission.exe` 退出码 0（既有状态机/审计用例通过）。
- 后续每个包需保持 `TestSubmissionTracker`、`TestSubmissionEvidenceChain`、`TestMainDrawUsesGPU`、离屏 GPU 用例和 `TestCSMIncrementalPass` 的相关语义；旧槽带测试在 P5 按新契约替换。

## 5. 2026-12-17 Review 补强

- PerFrame 多槽验证必须显式配置 `slot_count >= 2`，并验证不等待前槽完成即录制/提交后一槽、逐槽等待真实 token 后读回对应 `GetFrameColorTexture(slot)` / `GetFrameDepthTexture(slot)`；默认 `slot_count=1` 不能代表多槽在途。
- `TestMultiframeOffscreenGPU` 已覆盖 PerFrame 颜色+深度/纯颜色/纯深度及 Shared 多槽、槽复用与另一槽保留；`TestMultiviewIsolationGPU` 已覆盖反序视图、批次启停、相机矩阵更新/宿主重建、单视图 RT resize。
- Debug Bridge 的 PerFrame 捕获在槽轮转时必须更新当前槽附件身份但不把槽切换误判为目标重建（`DebugCaptureQueue::UpdateFrameAttachments`）；`TestCaptureGroup` 覆盖该契约。
- `WorldRenderRunner` 现在暴露 `PrepareRenderPassSetup` 的 WaitIdle 调用次数/耗时观测供基准使用；等待策略结论见 `doc/world-data-wait-optimization.md`，不改变当前默认路径。
