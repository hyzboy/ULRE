# 日志模块清单与约定

## 约定

- 模块 logger 对象命名固定为 `hgl::logger::Log<ModuleName>`，由
  `DEFINE_LOGGER_MODULE(<ModuleName>)` 在**唯一一个 .cpp** 中定义；
- 共享声明统一放在 `inc/hgl/log/LogModules.h`（`EXTERN_LOGGER_MODULE`），业务 TU 只需
  `#include <hgl/log/LogModules.h>` 后调用 `MLogInfo(Module, ...)` / `MLogWarningF(Module, ...)`；
- 自由函数可继续使用 `USE_MODULE_LOGGER(Module)` + `FLog*`；
- 原有 Scene 资产模块（`AssetBake`/`LoadGeometry`/`ModelAsset` 等 17 个）保持原定义位置，
  新模块集中定义在 `src/Debug/LogModules.cpp`（`ULRE.Debug`），避免重复符号与跨库强依赖。

## 模块映射

| 目录/子系统 | 模块名 |
|---|---|
| `src/Vulkan/` 设备、队列、缓冲、Pipeline、Debug/Capture | `Vulkan` |
| `src/Scene/module/` | `SceneModule` |
| `src/Scene/render/` | `SceneRender` |
| `src/Scene/texture/` | `SceneTexture` |
| `src/Scene/font/` | `SceneFont` |
| `src/Scene/particle/` | `SceneParticle` |
| `src/Scene/assets/` | `SceneAsset`（既有 17 个细粒度资产模块保留兼容） |
| `src/Scene/geo/`、`src/Scene/mesh/`（新增迁移） | `SceneGeo` / `SceneMesh` |
| `src/Scene/geo/`、`src/Scene/mesh/` | `LoadGeometry`/`GeometryBufferPool`/`StaticMeshModel`/`LoadStaticMesh` 等既有模块 |
| `src/ecs/support/cull/` | `ECSCull` |
| `src/ecs/support/render/`、`pipeline/` | `ECSRender` |
| `src/ecs/support/material/` | `ECSMaterial` |
| `src/ecs/support/instance/`、`transform/`、`spatial/` 等 | `ECSInstance` / `ECSSupport` |
| `src/ecs/support/line/`、`text/`、`storage/`、`debug/` | `ECSLine` / `ECSText` / `ECSStorage` / `ECSDebug` |
| `src/ecs/systems/render/` | `ECSRenderSystems` |
| `src/ecs/core/` | `ECSCore` |
| 其他 `src/ecs/systems/`、`tick/` | `ECSSystems` / `ECSTick` |
| `src/MtlData/`、`src/MtlShaderBuild/`、`src/ShaderCompiler/` | `MtlData` / `MtlShaderBuild` / `ShaderCompiler` |
| `src/App/`、`src/WorldAssembly/`、`src/Debug/` | `App` / `WorldAssembly` / `DebugChannel`（DebugChannel 基础设施本身保留例外） |

## 迁移规则

1. `GLog*` → `MLog*(Mod, ...)`（同一模块内自由函数也可用 `FLog*`）；
2. 不改日志级别、不删 `ULRE_DEBUG_ON` 热路径门控；
3. 先 P3 迁模块归属，再由对应 P2 批次把 `%` printf 改为 C++20 `{}` 格式；
4. 验收：目标目录 `GLog*` 清零 + 对应 CMake 目标 Debug 构建通过。
