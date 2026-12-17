# Billboard 视图 / 帧并发资源审计（2026-12-17）

## 观察到的当前边界

- `WorldRenderRunner::PrepareRenderPassSetup()` 在改写单版本世界数据前等待 GPU 空闲；`doc/multiframe-submission-baseline.md` 记录生产 `RenderTo` 为串行 `inflight_max=1`。同世界多视图的 `TestMultiviewIsolationGPU` 验证的是串行提交与目标隔离，不是世界数据同时在途。
- 实例命令与纹理绑定已按 `[frame_slot][pass_kind][batch]` 分区，draw 参数按 pass kind 有独立行；但尚无通用的观察 view/光级联身份维度。若干材料行/紧凑槽与状态仍不足以证明任意多视图、多帧并发安全。
- 本轮新增 AlphaBlend 排序缓冲按 `frame_slot` 隔离，排序在 CPU Build 阶段完成；若未来取消串行等待，它也需要纳入实际在途同步与完成证据，不能仅凭槽号断言无竞争。
- `SunFacingCard` 使用独立主光代理与双层 owner 目标，其现有测试证明既定调度路径，不等同于观察相机驱动阴影的每视图并发。

## 决定

本轮没有需要“真实多帧在途 + 多观察视图并行提交同一世界”的验收目标；现有示例与 AlphaBlend 演示保持串行生产路径。因此**不启动全面并发重构**，也不将 RT 多槽测试、双视图串行测试或按帧/通道分槽表述为实例世界并发能力。

## 后续触发条件

若未来要求同时提交多个世界版本、同世界多观察视图并行记录或阴影按每视图独立在途，需要：

1. 明确并发视图/帧数量与资源预算；
2. 为相机行、draw 参数、命令/绑定表、紧凑/透明排序缓冲、阴影层级与材质 owner 行建立完整 view/frame 身份；
3. 在取消或缩小 `WaitIdle` 后，用真实多帧同时在途的 Vulkan 测试、结果读回和 validation 证据验收；单帧图像或索引分槽不足以证明并发正确。

本任务到此闭合为审计与明确限制，不修改生产同步策略。
