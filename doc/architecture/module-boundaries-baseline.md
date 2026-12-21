# Render/Scene/ECS 模块边界基线

本基线记录结构迁移前的目标、目录和依赖关系，不代表最终的模块设计要求。

## 当前 CMake 目标与依赖

| 目标 | 源/公共头 | 直接依赖 |
|---|---|---|
| `ULRE.GraphicsContracts` | `src/Graph`（目标定义）、`inc/hgl/graph/contracts` | 无（INTERFACE，仅传播 include 路径） |
| `ULRE.Vulkan.UseEvidenceCore` | `src/Vulkan/VKFrameSubmission.cpp`、`VKResourceUseSet.cpp`、`ResourceUseIndex.cpp` | `ULRE.Debug` |
| `ULRE.Vulkan` | `src/Vulkan`、`inc/hgl/vk` | Vulkan、`ULRE.Debug`、`ULRE.GraphicsContracts`、`ULRE.Vulkan.UseEvidenceCore`、`ULRE.ShaderMaterialData`；Debug Bridge 开启时私有依赖 CMUtil、nlohmann_json、`ULRE.ECS.Core` |
| `ULRE.SceneGraph` | `src/Scene`、`inc/hgl/scene` | `ULRE.Vulkan`、`ULRE.GraphicsContracts`（PUBLIC）；CMAssetsManage、`ULRE.MeshOptimizer`、toml11（PRIVATE） |
| `ULRE.ECS.Core` | ECS 清单中的无图形闭包源码/头 | Jolt、CMCore、CMMath、`ULRE.Debug` |
| `ULRE.ECS.Render` | ECS 清单中的其余源码/头 | `ULRE.ECS.Core`、`ULRE.SceneGraph`、`ULRE.Vulkan`、`ULRE.ShaderMaterialData` |
| `ULRE.ECS` | INTERFACE 聚合目标 | `ULRE.ECS.Core`、`ULRE.ECS.Render` |
| `ULRE.WorldAssembly` | `src/WorldAssembly` | `ULRE.ECS`、`ULRE.SceneGraph`、`ULRE.Vulkan` |

当前依赖方向：

```text
GraphicsContracts ──> Vulkan ──> SceneGraph ──> ECS.Render ──> WorldAssembly
                            └──> ECS.Render
ECS.Core ──> ECS.Render ──> WorldAssembly
Vulkan ──(Debug Bridge 开启)──> ECS.Core
```

## 目录与文件规模（迁移前）

| 目录 | 文件数（含测试/实现） |
|---|---:|
| `inc/hgl/graph/contracts` | 9 |
| `src/Graph` | 1（仅 `CMakeLists.txt`） |
| `inc/hgl/vk` | 114 |
| `src/Vulkan` | 94 |
| `inc/hgl/scene` | 193 |
| `src/Scene` | 177 |
| `inc/hgl/ecs` | 205 |
| `src/ecs` | 492 |

## 主要 include 事实

- `inc/hgl/graph/contracts` 只包含基础库、数学类型和一个 Vulkan 前向声明，不含场景资源实现。
- `inc/hgl/vk` 被 Scene、ECS 和 Shader/材质相关目标直接包含；Vulkan 公共头也包含契约头。
- `inc/hgl/scene/asset` 包含 46 个头文件；`src/Scene/asset` 包含 35 个实现文件及一个内部头。资源类型位于 `HGL::Scene` 体系，并被 App、WorldAssembly、ECS 流送和材质/模块代码使用。
- 当前 `ULRE.SceneGraph` 是一个大目标，无法从目标名区分场景基础、场景资产与 Vulkan 适配职责。
- 当前 `ULRE.ECS.Render` 按 include 闭包与 `ULRE.ECS.Core` 分离，但渲染目标仍同时依赖 SceneGraph 和 Vulkan；后端无关渲染组织与 Vulkan 执行适配没有独立目标。
- `hgl/graph/CameraInfo.h` 实际位于 `CMMath/inc/hgl/graph/CameraInfo.h`，属于 CM 基础库，不随本次结构迁移改动。

## 迁移约束

1. 以文件 include 闭包和实际 CMake 依赖为依据划分目标。
2. 结构和依赖迁移不等同于调整实现逻辑；本轮不更改算法、资源所有权、执行顺序或诊断行为。
3. 不修改 `CM*` 子仓库；仓库内消费者随公共路径、namespace 和目标名同步迁移。
4. 移除旧聚合目标后，每个新目标应可独立声明依赖并接受边界检查。
