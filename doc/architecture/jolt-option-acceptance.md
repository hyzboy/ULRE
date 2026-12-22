# Jolt 选装构建验收（W16）

CMake 选项：`ULRE_ENABLE_JOLT` 默认 `ON`；`ULRE_REQUIRE_JOLT` 默认 `OFF`。应用的物理能力必须显式调用 `InstallJoltPhysics`；未选物理的世界、渲染、区域组装和工具不链接物理模块。默认开启只为保持现有物理示例可用，不表示任何世界在初始化时自动启用物理。

| 场景 | 配置与构建 | 运行证据 |
|---|---|---|
| 干净无物理 | 新构建树，`-DULRE_ENABLE_JOLT=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Jolt=TRUE`，配置成功；CMake 报告 `CMAKE_DISABLE_FIND_PACKAGE_Jolt` 未被使用，证明未调用 Jolt 包发现。跳过 `SplineMeshShowcase`、`Physics01`–`04`、`PhysicsCollisionExample`、`ChessboardStress`。 | 编译 `ULRE.ECS.Core`、`ULRE.World.Core`、`ULRE.ECS.Render`、`ULRE.ECS.Render.Vulkan`、`ULRE.Render.Vulkan`、`ULRE.Work`、`ULRE.WorldAssembly`、`TestHeadlessWorldTransforms`、`TestDefaultSystemAssembly`、`DrawTriangle`、`CascadeShadowMap` 均成功；`module_boundary_check`、`example_dependency_check`、`TestHeadlessWorldTransforms`、`TestDefaultSystemAssembly` 通过。 |
| 无物理交付面 | 同上。生成树不存在 `ULRE.World.Physics` 工程；相关工程文件无 `Jolt` / `World.Physics` 链接引用；输出目录无 Jolt 产物；无物理 CTest 条目中不存在 `TestHeadlessGameplayWorld`、`TestJoltPhysicsIntegration`、`TestPhysicsScenarios`。 | `dumpbin /dependents` 检查 `CascadeShadowMap.exe`、`DrawTriangle.exe`、`TestHeadlessWorldTransforms.exe`：均无 Jolt DLL。 |
| 显式需求失败 | 在 OFF 配置上以 `-DULRE_REQUIRE_JOLT=ON` 重新配置，返回非零，错误写明 `ULRE_REQUIRE_JOLT` 需要 Jolt physics，但 `ULRE_ENABLE_JOLT=OFF`。 | 预期失败，不作为通过测试计数。 |
| 显式开启 | 新构建树，`-DULRE_ENABLE_JOLT=ON`，配置成功。 | 构建 `ULRE.World.Physics`、两套无头世界、`TestJoltPhysicsIntegration`、`TestPhysicsScenarios`、`PhysicsCollisionExample` 与 `Physics01`–`04` 成功；部署 `Joltd.dll`。ON 树 7 个 CTest 全部通过：边界/示例检查、未选物理的 `TestHeadlessWorldTransforms` 与 `TestDefaultSystemAssembly`、显式安装的 `TestHeadlessGameplayWorld`、Jolt 集成及物理场景。`PhysicsCollisionExample` 退出码 0，日志确认创建 16 个刚体并从 `z=5.0000` 落到 `z=4.8501`。 |

## 边界说明

- `ULRE.World.Core` 不链接 `Jolt::Jolt` 或 `ULRE.World.Physics`；`ULRE.ECS.Render`、`ULRE.ECS.Render.Vulkan`、`ULRE.WorldAssembly`、`ULRE.Work` 也不传递依赖物理。
- 无物理世界可为变换、层级和销毁提供完整核心功能，见 `TestHeadlessWorldTransforms`；需要物理的测试和示例带 `JOLT` 能力声明或仅在 `ULRE_ENABLE_JOLT=ON` 时注册。
- 物理系统不会进入默认系统或渲染组枚举；重复安装和双世界隔离由 `TestJoltPhysicsIntegration` 覆盖。
- 本次验收只编译图形样例，不把 GPU 示例出画或既有 GPU 历史问题计入本任务。
