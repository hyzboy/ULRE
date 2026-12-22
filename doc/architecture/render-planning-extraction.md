# Render.Planning 提取（R01）

新建接口目标 `ULRE.Render.Planning`（仅公开头文件与基础/契约依赖，不链接 ECS、Scene.Vulkan、Render.Vulkan、ShaderCompiler）。

## 已迁出的纯规划输入输出

- `BatchOrdering.h`、`BatchPlanning.h`：稳定排序与批次范围规划；批次行对齐从布局阶段移为规划常量，旧路径静态断言 ECS 布局常量一致。
- `MaterialSelectionFacts.h`、`MaterialSelectionPolicy.h`：材质选择事实与决策；事实只依赖核心 `EntityID` 与规划 Pass 槽位，不再包含 ECS 实体句柄或 RenderPassScopeState。
- `RenderPassSlot.h`：Pass 槽位常量。
- `RenderStrategyTable.h`：规则表以规划层自己的组件槽位位和已知槽位掩码求值，不再包含 ComponentTypeTable；旧头静态断言四个可见槽位与 ECS ComponentTypeBit 完全一致。

原 ECS 路径保留纯转发头并登记到 `cmake/architecture_transitions.json`，M02 在消费者迁移后删除。调用方仍使用同一名称空间与数据结构，不复制状态、不改变排序或规则表语义。

## 验证

`TestRenderStrategyTable`、`TestBatchPlanKeys`、`TestPassPrepareContract`、`TestPassCandidateExtraction`、`TestPassCacheContract`、`TestBatchLayoutStaging` 通过，覆盖旧策略参考实现与表对拍、批次键、准备契约与槽位布局；`module_boundary_check` 通过。RenderStrategyTable 自检改为仅接受规划层登记的槽位位，因此 ECS 若漂移会先在旧头静态断言失败。该包不迁 PhaseGraph 执行（R02）和 GPU 执行适配。
