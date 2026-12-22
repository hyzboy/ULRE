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

## 迁移后的目标边界

| 目标 | 地址/职责 | 主要直接依赖 |
|---|---|---|
| `ULRE.Render.Contracts` | `inc/hgl/render/contracts`，namespace `hgl::render`；共享 `ViewportInfo` 等渲染数据契约；`EntityID` 归 `inc/hgl/core/EntityID.h`（`hgl::EntityID`），`AssetAdmissionGate` 归 `inc/hgl/core/AssetAdmissionGate.h`（`hgl::AssetAdmissionGate`）资源生命周期层 | 无（INTERFACE） |
| `ULRE.Render.Vulkan` | `inc/hgl/render/vulkan`、`src/Render/Vulkan`，namespace `hgl::render::vulkan`；纯 Vulkan 后端 | Vulkan、`ULRE.Debug`、`ULRE.Render.Contracts`、`ULRE.Render.Vulkan.UseEvidenceCore`、`ULRE.ShaderRuntimeContract` |
| `ULRE.Render.DebugBridge` | `inc/hgl/render/diagnostics`、`src/Render/DebugBridge`；面向 ECS 的可选诊断桥 | `ULRE.Render.Vulkan`、`ULRE.ECS.Core`、`ULRE.Debug`、`ULRE.ShaderMaterialData`、nlohmann_json、CMUtil |
| `ULRE.Scene.Core` | `inc/hgl/scene` 基础部分；不依赖渲染后端 | `ULRE.Render.Contracts`、`ULRE.ShaderMaterialData`、CMCore、CMMath、`ULRE.Debug`、`ULRE.MeshOptimizer` |
| `ULRE.Scene.Assets` | `inc/hgl/scene/assets`、`src/Scene/assets` 中后端无关的资产描述、挂载、包摘要与纹理文件布局 | `ULRE.Scene.Core`、`ULRE.Render.Contracts`、`ULRE.ShaderMaterialData` 等 |
| `ULRE.Scene.Vulkan` | Scene 资源与 GPU/渲染模块、Vulkan 适配 | `ULRE.Scene.Core`、`ULRE.Scene.Assets`、`ULRE.Render.Contracts`、`ULRE.Render.Vulkan`、`ULRE.ShaderMaterialData` |
| `ULRE.ECS.Core` | 无 scene/Vulkan 依赖的 ECS 内核（含实体、组件池、tick/物理、诊断数据结构） | Jolt、CMCore、CMMath、`ULRE.Debug`、`ULRE.Render.Contracts` |
| `ULRE.ECS.Render` | 依赖 Scene 非 Vulkan 语义的渲染准备与描述数据 | `ULRE.ECS.Core`、`ULRE.Scene.Core`、`ULRE.Scene.Assets`、`ULRE.Render.Contracts`、`ULRE.ShaderMaterialData` 等 |
| `ULRE.ECS.Render.Vulkan` | 依赖 Vulkan/Scene.Vulkan 的收集、批处理、管线与 GPU 表 | `ULRE.ECS.Render`、`ULRE.ECS.Core`、`ULRE.Scene.Vulkan`、`ULRE.Render.Vulkan`、`ULRE.ShaderMaterialData` |

依赖方向：

```text
Render.Contracts ──> Render.Vulkan ──> Scene.Vulkan ──> ECS.Render.Vulkan
        │                  ▲                                   ▲
        ├──> Scene.Core ───┴──> Scene.Assets                    │
        ├──> ECS.Core ──────> ECS.Render ────────────────────────┘
        └──(仅头文件共享契约，无实现反向依赖)
Render.Vulkan ──(可选)──> Render.DebugBridge ──> ECS.Core
```

原有聚合目标 `ULRE.GraphicsContracts`、`ULRE.Vulkan`、`ULRE.SceneGraph`、`ULRE.ECS` 已移除；消费方直接声明所需拆分目标。

### B5 路径归属校准

- `ULRE.Scene.Assets` 保持在后端无关位置：`inc/hgl/scene/assets/` 与 `src/Scene/assets/`（仅描述、注册、解析与加载计划）。
- `ULRE.Scene.Vulkan` 的 GPU/驻留资产与上下文迁到明确后端路径：`inc/hgl/scene/vulkan/assets/`、`src/Scene/vulkan/assets/`、`inc/hgl/scene/vulkan/GraphicsContext.h`、`src/Scene/vulkan/GraphicsContext.cpp`。公共头命名空间保持兼容，路径迁移不改变资产解析、资源所有权与关闭语义。
- `ULRE.ECS.Core` 的基础世界 `ECSCoreContext`/`GameplayContext` 保留在 `inc/hgl/ecs/core/`；依赖 Vulkan/Scene.Vulkan 的渲染 `ECSContext` 头与拆分实现迁到 `inc/hgl/ecs/render/vulkan/Context.h` 与 `src/ecs/render/vulkan/Context*.cpp`，并同步 ECS IDE 分组与清单归属。

### 边界守卫

- `cmake/module_manifests.cmake` 是 Scene/ECS 文件归属的唯一真源：仓库相对路径按 `ULRE.ECS.Core/Render/Render.Vulkan` 与 `ULRE.Scene.Core/Assets/Vulkan` 显式登记。CMake 配置与 `scripts/check_module_boundaries.py` 都读取同一份清单；清单中有失效路径、重复归属（同清单或跨清单）或磁盘上存在未登记源/头文件时直接失败，不再把未登记文件静默归入默认目标。功能开关（Profiling/DebugView）与平台（Win32/FreeType）只从完整归属派生启用的编译集合。
- `scripts/check_module_boundaries.py` 基于上述归属，按 include 闭包检查各目标禁止包含的层，报错输出完整包含链。材质/Shader 目标同样使用 `cmake/module_manifests.cmake` 的共享归属清单：`ULRE.ShaderRuntimeContract` 与 `ULRE.ShaderMaterialData` 禁止 Scene/ECS，Vulkan/诊断桥与 SDK include；`ULRE.ShaderCompiler` 禁止 Scene.Core/SSBO/Vulkan/ECS 及 Vulkan SDK，但允许它使用的 `Scene.Assets` ShaderLibrary source API；`ULRE.ShaderProgramBuild` 禁止 Vulkan/ECS/诊断桥，只保留它确实需要的 Scene.Core/Assets 依赖。声明规则同时对 include 闭包做传递 SDK 检查，避免中性头间接拉入 Vulkan SDK。`Render.Vulkan` 已启用传递检查：迁移前 `Render.Vulkan -> Scene` 的 21 个起点（含 8 个公共头）、10 个端点和 54 条路径边记录在 `cmake/module_boundaries_baseline.json`，只允许精确匹配并拒绝新增起点、新增端点、新增中间绕行及陈旧条目。B1 已剥离公共头后的直接配方依赖，公共头到 Scene 为 0，基线曾收窄为仅 `VKRenderPass.cpp` 的 1 个起点/10 个端点/23 条边；B2 将配方归一化与 `TryGetNormalizedRecipeRenderState` 上移到 ECS/材质调用边界，`RenderPass::CreatePipeline` 只接收 `ResolvedMaterialRenderState`，已清空该例外，Vulkan 全部头及实现到 Scene/ECS 为 0。其余非直接检查目标同样按闭包检查。
- `cmake/module_boundaries.cmake` 在配置期禁止旧聚合目标重新出现，并禁止各基础模块链接 `ULRE::Runtime`/`ULRE::Engine`、`ULRE.WorldAssembly`、`ULRE.Work` 等高层组装目标（反向回流）；`ULRE.WorldAssembly` 自身也不得向上链接 `ULRE::Runtime`/`ULRE::Engine`、`ULRE.Work`/`ULRE.Runtime`/`ULRE.Engine`/`ULRE.ModuleBoundaryCheck`；`cmake/module_link_checks.cmake` 检查直接与接口链接，递归遍历别名、`$<LINK_ONLY:...>`、`$<TARGET_NAME_IF_EXISTS:...>`、`$<BUILD_INTERFACE:...>`、`$<INSTALL_INTERFACE:...>`（含嵌套）和传递目标，报告违规链并正确处理合法依赖环。材质相关目标的反向链接同时受 `ulre_assert_no_link` 约束：数据面/契约不链 Scene、ECS、Vulkan、编译桥；编译桥不链 Vulkan/ECS/构建层；`Render.Vulkan`/`Render.DebugBridge` 不链完整材质数据、编译桥或构建层。无法解析但引用被禁目标的生成器表达式（例如条件表达式 `$<$<CONFIG:Debug>:...>`）会显式报“cannot verify generator expression”，不静默放过；无关外部库表达式不受影响。已注册 CMake 目标 `ULRE.ModuleBoundaryCheck`、CTest `module_boundary_check` 和 CI 脚本 `scripts/ci/check-module-boundaries.ps1`。CI 环境缺少 Python 时配置直接失败，本地保留明确警告。
- `ShaderCompiler` 不直接链接 `ShaderMaterialData`，但生成目标闭包仍经 `Scene.Assets` 到达它：资产层公开的 ShaderLibrary registry API 使用 `GlslModuleRegistry`。该传递边是源码/接口归属所需，不能误报为 Vulkan、ECS 或构建层回流。
- 回归测试：`scripts/tests/test_module_manifests.py`、`scripts/tests/test_module_boundaries.py`、`scripts/tests/test_module_links.py`；材质独立消费者 `TestMaterialDataBoundaryConsumer` 只链接 `ULRE.ShaderMaterialData`，覆盖公开材质头编译、领域契约、配方解析/继承与中立管线枚举。WorldAssembly 独立消费者（`TestSceneVulkanContextConsumer`、`TestWorldAssemblyOffscreenConsumer/LevelConsumer/GizmoConsumer`）只链接 `ULRE.Scene.Vulkan`/`ULRE.WorldAssembly`，以 `architecture` CTest 标签运行。
- WorldAssembly 公开头声明规则 `ULRE.WorldAssembly.PublicHeaders` 对 `inc/hgl/world/assembly/**/*.h` 做传递 include 检查，禁止重新引入 Scene/Assets、材质数据、WorldIncludes、ECS 后端上下文/系统实现头与诊断桥头；内部实现依赖只能留在实现侧。CI 入口触发路径覆盖所有受检清单/声明规则/WorldAssembly 与材质/Shader 目标目录。
- 声明/ SDK 规则能力：`scripts/check_module_boundaries.py` 可读取可选的 `cmake/module_declaration_rules.json`，按文件清单或 glob（含嵌套目录）扫描公共声明中的类型正则（忽略注释和字符串字面量）与禁止的 SDK include；规则留空时不改变现有门禁，责任包在清理对应层后启用，不提供文件级豁免。当前已对 `ULRE.ECS.Core` 的完整头/源清单启用：禁止 `hgl::render::vulkan`、`Vk*` 类型声明/使用、`vulkan/` SDK include，以及渲染相位/组策略符号（`ExecutionPhase`、`SystemGroupID`、组名/组件组映射等）和 `hgl/ecs/render/`、`hgl/ecs/support/render/`、渲染策略/缓存/系统头包含。PhaseGraph、组注册/策略表、渲染缓存/统计与系统头已按“纯策略归 `ECS.Render`、图形世界接口归 `ECS.Render.Vulkan`”迁移出 Core 清单；Core Tick 系统使用自身顺序号，不包含渲染相位头。
- 材质声明规则已对 `ULRE.ShaderRuntimeContract`、`ULRE.ShaderMaterialData`、`ULRE.MaterialPublicHeaders`、`ULRE.ShaderCompiler`、`ULRE.ShaderProgramBuild` 启用：禁止 SDK include、`Vk*`/`hgl::render::vulkan` 等后端类型以及跨层 Scene/ECS 类型；`GlobalSSBOType` 契约头归 `inc/hgl/render/contracts/GlobalSSBOType.h`，纯规约头 `MaterialRecipeSpec.h` 归 `inc/hgl/mtl/`，依赖纹理池的 `MaterialRecipeRegistry` 归 `inc/hgl/scene/vulkan/assets/`，Vulkan 枚举文本与设备 profile 适配器归 `inc/hgl/render/vulkan/`。
- 本地验证：

```text
python scripts/check_module_boundaries.py --repo-root .
python -B scripts/tests/test_module_manifests.py
python -B scripts/tests/test_module_boundaries.py
python -B scripts/tests/test_module_links.py
pwsh -File scripts/ci/check-module-boundaries.ps1
cmake -S . -B build
cmake --build build --config Debug --target ULRE.ModuleBoundaryCheck
```

### 已知遗留耦合（本轮不改变业务逻辑）

- B1/B2 已把 `ULRE.Render.Vulkan` 的 include 闭包升级为传递检查并清空 Vulkan→Scene 例外（`cmake/module_boundaries_baseline.json` 为空）。这证明静态可解析 include 不再反向到达 Scene/ECS，不等价于所有 API 语义已中立。
- 材质数据不依赖 Scene/ECS/Vulkan 的边界已由公开头清理、归属迁移与上述声明/链接规则钉住：`MaterialDomain`/`MaterialRecipe` 只使用 `hgl/render/contracts/GlobalSSBOType.h`，纯规约 `MaterialRecipeSpec.h` 位于 `inc/hgl/mtl/`，依赖纹理池的 `MaterialRecipeRegistry` 归 `Scene.Vulkan`，Vulkan 枚举文本与设备 profile 适配器归 `Render.Vulkan`，`SerializedVertexEntry` 只持有中立 `MaterialVertexFormat`。`ShaderCompiler` 只保留对 `Scene.Assets` 的来源路由依赖，不回连 Vulkan/Scene.Vulkan/ECS 或构建层。
- `inc/hgl/core/ObjectType.h`、`ResourceHandle.h`、`ResourceDomain.h`、`ResourceLifecycle.h` 中无实际 Vulkan 类型使用的 `VkFwd.h` 已移除，避免基础资源头和调试通道头向 ECS/Scene 层传递不需要的 Vulkan 依赖。
