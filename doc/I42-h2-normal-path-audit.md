# I42-H2 正常路径回读与同步审计

本文件记录 `impostor-i42-h2-normal-path-audit` 的静态调用路径审计与运行时计数证据；结论限定于默认非诊断帧的 GPU 批次/Impostor 渲染路径。

## 静态调用路径

- 全量/逐槽批次输出读取接口 `GPUCullSystem::ReadbackModelBatchDecision`、`ReadbackModelBatchDecisionRange`、`ReadbackModelBatchObservation`、`ReadbackModelBatchRow`、`ReadbackModelBatchCustomColor`、`ReadbackModelBatchIndirectCommand`、`ReadbackModelBatchCounter`、`ReadbackModelBatchDemandPacket` 仅在 `inc/hgl/ecs/support/cull/GPUCullSystem.h` 声明、`src/ecs/support/cull/GPUCullSystem.cpp` 实现；引擎 `src/`、`inc/` 内非测试调用点不存在。诊断/回归测试 `TestImpostorGpuBatchGPU.cpp` 调用这些接口；I43 示例 `example/Impostor/ImpostorShowcase.cpp` 为保证森林统计真实，额外每 10 帧在示例诊断日志路径调用一次有界 `ReadbackModelBatchDecisionRange`（最多 64 个 32B decision，单次连续拷贝），它不属于引擎正常渲染/提交路径，也不改变核心 `OnBuild`/`RenderBatch` 的无回读约束。
- 正常路径的反馈读取入口是 `GPUCullSystem::PollModelBatchDemandRequests()`；唯一生产调用点是 `ModelBatchBuildSystem::OnBuild()`（`src/ecs/support/instance/ModelBatchSystem.cpp`），仅当 `pass_index == 0` 且 `IsImpostorDemandLiveEnabled()` 时调用。它循环读取 host-visible 需求反馈环，外层受 `kImpostorDemandFeedbackRingSlots` 限制，单槽包数受 `kImpostorDemandMaxPackets` 限制（16 packet，单帧 5120 B），并校验列车头、版本、位图及生产者/订阅绑定；不读取全量矩阵、decision、row、command 或 counter 表。
- `ModelBatchBuildSystem::OnBuild()` 的 GPU 权威外部批次（`device_source` 或 `device_matrices`）分支只登记外部矩阵 BDA 并调用 `setup_external_output()`（`ReserveModelBatchOutput`、`BindModelBatchGpuOutput`、`SetModelBatchClassifyParams`），随后 `continue`；不进入 `EvaluateObserverLod()` 的 `model_matrices` 构造，也不调用 `SetModelBatchMatrices()`。CPU 权威批次仍按既有设计在 CPU 构造/暂存矩阵，这是 CPU 权威输入语义，不是 GPU 权威批次路径。
- 审计的 GPU 批次/Impostor 正常提交链（`WorldRenderRunner::RenderTo`、`GPUCullSystem`、`ModelBatchBuildSystem`、`InstanceRenderPipeline`）没有新增 `Device::WaitIdle()`、`vkDeviceWaitIdle()`、fence 阻塞等待或回读同步调用；提交走既有队列/fence 非阻塞完成证据。`Device::WaitIdle`/`Queue::WaitQueue` 仅出现在关闭、诊断/读回或独立同步工具路径；`WorldRenderRunner` 中 `CollectCullDiagnostics()` 的完整计数回读另受 `ULRE_DEBUG_ON(DebugBridge)` 与 `HZBMode::TwoPhase` 运行时条件约束。
- `RenderBatchPipeline` 的 `TemplateFactCache` 以模板为单位记忆化模板/部件元数据，不按实例读取矩阵或输出行；在拓扑/池内容变更导致缓存未命中时，每次读取 `1 + part_count` 条模板相关行，并计入 `RenderFrameCache::vram_readback_count`（源见 `TemplateFactCache.cpp`）。

## 运行时计数（Windows x64 Release / AMD Radeon RX 6700 XT）

测试命令：`TestImpostorGpuBatchGPU`（Release，`CB_FRAMES=4`，外部超时 180 秒，退出码 0），日志文件 `I42-H2-NormalAudit.out.log`。`RunH2NormalPathAudit` 在 `ProfilePolicy::Off`、`GpuQueryProfiler::IsEnabled()==false` 下执行 2 帧暖机后在测量窗口内执行 4 帧；暖机排空和窗口后设备排空均在计时窗口之外。

实测行：

`I42-H2 normal-path-audit frames=4 warmup=2 profile_policy=0 gpu_queries=0 submit_delta=4 vram_readback_sum=16 vram_readback_max=4 readback_retire=0 demand_selected=0 full_row_readback_api_called=0`

解释：

- `submit_delta=4`：4 个测量帧均产生成功提交，正常路径未被全量回读或查询读取阻断。
- `full_row_readback_api_called=0`：测量窗口没有调用 `ReadbackModelBatch*` 全量/逐槽接口。
- `vram_readback_sum=16`（`max=4`/帧）：来自 `TemplateFactCache` 的模板/部件元数据读取（测试模板为 1 个模板行 + 3 个部件行），不是逐实例矩阵、decision、proxy row、indirect command 或 counter 表回读；这是既有模板事实缓存未命中路径，若拓扑与池内容不变则仅命中缓存。
- `readback_retire=0`：没有新增纹理读回退休项。
- `demand_selected=0`：外部测试批次没有额外 demand 选择；有界反馈环路径由 `PollModelBatchDemandRequests` 的 4 槽×16 包上限及既有 R6/R11/诊断 A/B 证据覆盖。
- 测量窗口不插入 `WaitIdle`/读回；窗口前暖机排空与窗口后排空均位于计时窗口之外。未在 `VkDevice` 增加全局 `WaitIdle` 调用计数器，因此“无新增全设备等待”的结论来自上述静态调用链审计与代码路径核对，而非每调用计数器；未将编译期 `ULRE_ENABLE_DEBUG_BRIDGE` 等同于运行时 `DebugBridge` 通道已开启。

## 结论与边界

- 正常非诊断 GPU 批次/Impostor 路径没有全量矩阵、逐槽 decision/row/command/counter 回读调用；诊断接口只在测试/诊断调用点出现。
- 正常反馈读取保持在 host-visible 反馈环的有界预算内，不读取完整批次输出。
- GPU 权威外部批次不构造 CPU 逐实例行；CPU 权威批次仍保留其既有 CPU 矩阵暂存语义。
- 本次审计不改变已有生产开关；完整 H2 证据汇总与未覆盖项由 `doc/I42-h2-capacity-sync-evidence.md` 统一收口。
