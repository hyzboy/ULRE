# 默认系统装配基线（I10）

`TestDefaultSystemAssembly` 固化本轮拆分前的启动行为：

- `RegisterDefaultEcsSystems` 一次安装 Primitive、Text、Line 三组；空世界不预先安装 Hierarchy2D。
- 默认管线为 Primitive、Text、Line、SimpleLine；空世界没有 Transform2DSystem。
- 重复调用返回同一个 InputSystem，不改变注册系统数量。
- 世界独立持有组安装状态；挂 Transform2DComponent 才懒装 Hierarchy2D。
- `ULRE_ECS_DEBUG_API` 打开时安装 LineStatsSystem/SimpleLineStatsSystem，关闭时不安装。

`AppFramework.cpp` 在设备与默认 ECS 世界创建后调用 `RegisterDefaultEcsSystems`，随后调用 `ECSContext::Initialize`；本条只冻结调用入口及装配快照，不改变它。
