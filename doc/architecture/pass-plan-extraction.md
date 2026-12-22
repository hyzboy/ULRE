# PassPlan 提取（R02 第一阶段）

`inc/hgl/render/planning/PassPlan.h` 定义固定五段 Pass 计划（DrawSubmit/Debug/UI2D/Overlay/Stat）及纯整数相位契约；PhaseGraph 执行侧只负责把计划转换为 `ExecutionPhase` 切片并交给 ECS 执行。ECS 侧以 static_assert 守住相位数值一致。

本阶段只迁出固定 Pass 分段与相位契约，不包含 PhaseGraph 执行、系统组注册、场景统计、设备等待/命令录制或可见性逻辑；这些仍是 R02 待办。TestSyncFallback 与 module_boundary_check 通过；TestCSMIncrementalPass 在已有的 `SamplerPreset.cpp` 源码契约检查处失败，与本次 PassPlan 改动无关且未在本包处理。

后续 P12 已完成世界规划与 Vulkan 执行拆分，见 `doc/architecture/phase-graph-world-execution-split.md`。
