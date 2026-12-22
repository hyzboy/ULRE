# World.Core 与 World.Physics 归属拆分（W12）

- `ULRE.ECS.Core` 只保留实体、组件池、系统注册与调度及通用内核数据；不再包含 Gameplay 上下文、空间/变换、输入或 Jolt。
- `ULRE.World.Core` 拥有 `ECSGameplayContext`、`WorldSpatialState`、`TransformAccessor`、`TransformDataStorage`、`TransformSlotTable`、`VisibilityDataStorage`、`SpatialTransformSystem` 与 `InputSystem`，公开依赖 `ULRE.ECS.Core` 和共享的 `ULRE.Render.Contracts`。
- `ULRE.World.Physics` 拥有 `JoltPhysicsSystem` 和 `RigidBodyComponent`，公开依赖 `ULRE.World.Core` 与 `Jolt::Jolt`。
- 无头变换、无头物理、ECS 内核边界、物理示例及代表性渲染示例已重建验证。
- `SplineCollisionSystem` 通过 `ICollisionProxySink` 通知物理侧重建，不包含 Jolt 头或类型；`JoltPhysicsSystem` 实现该可选钩子。`ECS.Render`/`ECS.Render.Vulkan`、`WorldAssembly` 与 `Work` 不再传递链接 `World.Physics` 或 `Jolt::Jolt`，仅显式选装物理的消费者链接。
