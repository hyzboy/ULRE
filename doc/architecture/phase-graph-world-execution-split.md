# PhaseGraph 世界规划与 Vulkan 执行拆分（P12）

- `ULRE.ECS.Render` 拥有 world 侧阶段规划：`SceneStats`/`GatherSceneStats`、系统组元数据登记与按世界启用、`CreateAdaptivePhaseGraph` 以及 `AdaptivePhaseGraphCache`。该实现只依赖 `ECSCoreContext` 与 `Render.Planning::PassPlan`，不再包含 Vulkan 上下文、渲染目标、设备或命令缓冲头。
- `PhaseGraph` 的固定五段只从 `BuildFixedRenderPassPlan()` 读取 DrawSubmit→Debug→UI2D→Overlay→Stat；ECS 侧仅做 `ExecutionPhase` 适配并用 `static_assert` 锁定数值，不再自行生成或排序阶段。
- `ULRE.ECS.Render.Vulkan` 保留帧等待、场景预处理的托管帧入口、目标切换与命令录制：`ECSContext::Render` 和 `ExecutePhaseGraph` 位于 `ContextPhaseExecution.cpp`，仍通过 `FramePassScheduler` 与 `RecordPreparedRenderPhaseRange` 执行原路径。
- 场景统计、组启用状态和图缓存都属于单个世界上下文；不写入共享系统组注册表，也不跨世界共享缓存。世界结构变脏后下一次渲染才重新采集统计并按哈希重建。
- 回归：`TestSystemReplaceAndPoolLiveness` 验证空/多组得到同一固定五段且无重叠、组启用与缓存按世界隔离；`TestSyncFallback` 验证固定同步边台账和回退策略不变。
