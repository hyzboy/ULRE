# ULRE ECS 层架构与帧流程详解（技术文档）

> 基线：**2026-09-24，分支 `CSM`**——描述符机制退役后的 BDA 终态：执行相位表、系统/系统组模型、4-ID 图元描述符与全局 SSBO 行池。trace 载体 = `example/GettingStarted/SimpleSphere.cpp`（单球体 + `Lit` 材质，一个 Primitive 实体 + 一个 Camera 实体）。
> 范围：`inc/hgl/ecs/` + `src/ecs/` 全部分层（core / components / systems(tick,render) / support），以及 ECS 与渲染层（Graph/Vulkan）的接口面。
> 与 `doc/simple-sphere-ecs-render-chain.md` 的分工：那篇讲「数据怎么从作者 API 走到 vkCmd」；本篇讲「ECS 层内部由谁、在什么阶段、按什么顺序驱动这些数据」。
> 全部 path:line 在本基线核实；**符号名是稳定锚点，行号随重构漂移**。本文只描述现状。
>
> ⚠ **订正（2026-10-14）**：世界表里的 **4-ID 渲染项表地址**与 **DrawItemID 表地址**已随「CPU/GPU 双剔除遗留」**整族删除**
> （两级存储 + 压缩器 + 绘制期解析 GLSL；世界表 **9 → 7 字段**）。4-ID 元组的唯一真源 = **实体 4-ID 表**（`EntityRenderIDTable`，见下方「GPU 数据」表）。
> 另：本文涉及 `PrimitiveComponent` 的段落（如「画什么」那一行）描述的是**该类已删除之前**的形态 —— 现行调用面是 `PrimitiveState` 自由函数 + 行表族，
> 读到 `PrimitiveComponent::*`，以及 `render_item_handle` / `Set4ID` 一类槽位句柄，一律按历史口径处理（`render_item_handle` 字段本身已于 2026-10-14 删除）。
>
> ⑧ **可见性口径订正（2026-10-14）**：组件级副本 `VisibilityComponent` 与其系统 `VisibilitySystem` **均已删除**（A5a）；
> 权威 = **世界拥有**的 `VisibilityDataStorage`（**负向缺席集 + 含祖先继承**），实体行位 `EntityGPUFlags::Visible` 是
> **扁平派生位**（不继承 ⇒ 不得仅凭它判定「该画」）——权威链 / 两种极性 / 传播规则 / 已知失步见新增契约档
> `doc/visibility-authority-chain.md`。本节 §5 组件表里 `PrimitiveComponent` / `MaterialComponent` / `BoundingBoxComponent` /
> `RenderableComponent` 各行同属 A5 之前的形态（已删），按历史口径读。
>
> **订正（2026-09-28）**：相机 / 环境 / 地址表断言已按权威文档 `doc/world-addresses-and-camera-model-plan.md`（§1–§4、§7）就地修订，本文改动项：
> ① 描述符集**只剩 Bindless(0)**（Scene 集与 `SceneBinding` 已整体退场，「6 个场景 UBO 绑定」作废）；
> ② `GlobalAddresses` 是 **SSBO**（`HGL_FRAME_SLOT_TOTAL` 帧槽 × 128B 步长、无绑定无集、基址经 `pc_root.addr_global_addresses` 下发），不是 Set0/binding4 的 56B UBO；
> ③ `RootAddresses` push constant = **80B**（首字段 `addr_global_addresses`，末位 `camera_row` + `_pad_camera`），不是 72B / 首字段 `addr_mesh_draw_params`；
> ④ 相机是**世界级数据**：世界私有 **16 槽 × 8 帧槽**、0 号槽恒为本世界默认相机；「全局 CameraInfo 行池 64 行 + 全局相机号位图 + 全局 8 相机上限」作废，`CameraComponent::camera_id` 已是世界内槽号；
> ⑤ sky / shadow（及 env）地址**随世界**（世界表 `WorldAddresses`，批次 C1/C2），**viewport 保持全局**；
> ⑥ 阴影光源相机是 `EnvironmentSystem` 用 `make_shared` 建的**系统内建相机**（不经 Entity/AddComponent 注册 ⇒ `CollectCameras()` 看不到它）；「光源相机属另一个世界」是错误归因，CSM 始终是一个世界 + 多个渲染过滤程；
> ⑦ `scene_ubo.glsl` 的 `camera` 宏在 **`:149`**、字段名为 **`camera_row`**。
>
> **订正（2026-10-11，§4 连带文档回扫）**——下列符号/口径在本文基线之后已变，命中处请读作历史：
> · `Component` / `Component.h` / `Component::version` / `change_mask`（`:71`、`:332`、`:582`、`:586`）：**组件基类整删**
>   （T2-c：实体槽 = 按类型行号、组件住世界类型化池）⇒ 那几段描述的是旧组件模型。
> · `TransformAccessor::MarkDirty`（`:519` 一带）：**已删**（ECS §3-①）——它只写 `matrixDirty`、不 bump 版本 ⇒
>   对静态行永不上传；"连带标脏整棵子树"的行为一直由 `MarkLocalChanged` 承担。
> · `PrimitiveSortSystem` / `RunSorting`（`:358`、`:394`、`:425`）：**保留**（§1.4 拍板；`RunSorting()` 仍是空体 = 占位无操作）；
>   其帧前准备自 §2-#11 起是**每帧一次的真守卫**（`PrimitiveBatchPipeline::PrepareFrame`）。
> · `BoundingBoxAccessor` 24 B（`:575` 一带）：**现值 16 B**（批 1.2 A4 删冗余 `context`，与 `TransformAccessor` 同范式）。
>（以上行号为 **2026-10-11** 校对值。）

---

## 1. 分层与两个循环

```
inc/hgl/ecs/
├ core/        Context / ContextGPU / ContextRender / ContextSystems
│              System / SystemGroup / DefaultSystems
│ ├ entity/    Object / ComponentRow / Entity / EntityHandle / EntityGPU
│ │             EntityManager
│ └ render/    PhaseGraph / RenderFrameCache / TargetPassRequest / RenderItem
│              PrimitiveRenderItem / MaterialBatch / ScenePipelineMode
│              ShaderProgramPipelineKey
├ components/  CameraComponent / CameraControlMode / GeometryData / LinesComponent
│              Visibility / BoundingBox / Lines / Text / Renderable
├ systems/
│  ├ tick/     InputSystem / TransformSystem / CameraSystem (+ CameraInputMapping)
│  │           LineBoundsUpdateSystem（VisibilitySystem 已删；可见性存储归世界）
│  └ render/   按执行阶段分组（子目录即 phase 归属）：
│     ├ frame/        RenderSystemCore / SwapchainNextImageSystem / RenderTargetSystem
│     │               SwapchainSubmitSystem
│     ├ collect/      RenderPrimitiveCollectSystem / LineStatsSystem
│     ├ buffer/       ViewUBOCommitSystem / RenderBufferUploadSystem / RenderSceneUBOSystem
│     ├ light_shadow/ MainLightShadowSystem / LightSystem / ColorPaletteSystem
│     │               EnvironmentSystem / SkyEnvironmentConfig
│     └ streaming/    GeometryStreamingSystem / TextureStreamingSystem
├ support/     按职能分为 8 个子目录（头文件与实现同目录镜像）：
│ ├ cull/       GPUCullSystem / CPUCullReferenceSystem / BoundingVolumeCull
│ │             BoundingBoxDataStorage / BoundingBoxAccessor / VisibilityDataStorage
│ ├ transform/  TransformDataStorage / TransformAccessor / TransformAssignmentBuffer
│ │             TransformID
│ ├ storage/    ComponentPool / ComponentTypeTable / DirtyRowSet / EntityGPUTable
│ │             EntityRenderIDTable / LightRowTable / CameraInfoStorage / CameraSlotGuard
│ │             PerfTimer
│ ├ material/   MaterialRuntimeTable / MaterialVariantTable / MaterialAuthoringSideTable
│ │             MaterialRuntimePipelineTable
│ ├ pipeline/   RenderPipelineBase / RenderPipelineSystem / PrimitiveBatchPipeline
│ │             PipelineMaterialRenderer / PrimitiveState / RenderableBuilder
│ │             RenderResource / RenderPassSlot / RenderStrategyTable / RenderStrategyParity
│ ├ line/       LineRenderPipeline / LineBuildSystem / LineCollectSystem / LineRenderSystem
│ ├ primitive/  PrimitiveRenderPipeline / PrimitiveBuildSystem / PrimitiveCullSystem
│ │             PrimitiveSortSystem / PrimitiveRenderSystem / PrimitiveOverlayRenderSystem
│ └ text/       TextRenderPipeline / TextBuildSystem / TextCollectSystem
│               TextSyncSystem / TextRenderSystem
└ tests/      Test*/Probe*（判据与探针源；2026-10-14 由 support/ 迁出）
```

**目录即架构层，也是 IDE 分组**（2026-11-02 重组）：`inc/hgl/ecs/` 与 `src/ecs/` 完全镜像，同名 `.h` / `.cpp` 落在同一目录、进同一个 `source_group`，查找实现不需要跨两棵树。新增文件的落位规则：

| 层 | 目录 | 放什么 |
|---|---|---|
| 组件 | `components/` | 只有数据的行式组件（继承 `ComponentRow`，无虚函数） |
| 核心 | `core/` | 世界与调度：`Context*` / `System` / `SystemGroup` / `DefaultSystems` |
| | `core/entity/` | `Object` / `ComponentRow` / `Entity` / `EntityHandle` / `EntityGPU` / `EntityManager` |
| | `core/render/` | 图与帧描述：`PhaseGraph` / `RenderFrameCache` / `TargetPassRequest` / `RenderItem` / `PrimitiveRenderItem` / `MaterialBatch` / `ScenePipelineMode` / `ShaderProgramPipelineKey` |
| 系统 | `systems/tick/` | 相位早于 `RenderSwapchainNextImage` 的系统 |
| | `systems/render/frame/` | 帧边界：`RenderSystemCore` / `SwapchainNextImage` / `RenderTarget` / `SwapchainSubmit` |
| | `systems/render/collect/` | `RenderCollect` 与 `RenderStat`：`RenderPrimitiveCollect` / `LineStats` |
| | `systems/render/buffer/` | `RenderBufferCommit` / `RenderBufferUpload` / `RenderFrameSync` 三类 UBO 与上传系统 |
| | `systems/render/light_shadow/` | `RenderPreBeginFrame` 中的光照/阴影/环境/调色 |
| | `systems/render/streaming/` | 几何与纹理流式加载 |
| 支撑 | `support/{cull,transform,storage,material,pipeline,line,primitive,text}/` | 存储、查找表、剔除、管线基类与三条子管线 |
| 测试 | `tests/` | 独立可执行目标；CMake 统一走 `add_ecs_test()`，归入解决方案文件夹 `ULRE/Tests/ECS` |

`src/ecs/CMakeLists.txt` 的 `ECS_GROUP_DIRS` 是分组的**唯一台帐**：每条只管本层目录（非递归 glob），新增子目录必须登记一行。漏登记的文件照样参与编译，但会落到 IDE 分组 `ECS\Ungrouped` 并在配置期触发 `message(WARNING)` 点名 —— 不会静默漏进构建。

两个互相独立的循环（帧入口 `src/App/Work/WorkManager.cpp:74`）：

| 循环 | 入口 | 遍历对象 | 内容 |
|---|---|---|---|
| **Tick 循环** | `ECSContext::Tick` `src/ecs/render/vulkan/Context.cpp:290-314` | `tick_system_order` | tick 系统 `Update()` 顺序执行 → 末尾 `InputSystem::EndFrame()`（:310-313）。**每帧全实体 × 全组件的 `OnUpdate` 虚分发已删除**（:304-308 注释明示：逻辑更新归 tick 系统，不归组件） |
| **Render 循环** | `ECSContext::Render(dt, pre_render)` `src/ecs/render/vulkan/Context.cpp:598-618` | `render_system_order`（按相位分段） | 结构脏时重算图 → `BeginManagedRenderFrame` → `ExecutePhaseGraph` → `EndManagedRenderFrame`（见 §4） |

两者**共用一套系统注册表与拓扑排序**，靠 `ExecutionPhase` 的数值分界自动分派（见 §3.1）。

---

## 2. 核心对象模型

### 2.0 世界渲染域的当前依赖边界

`ECSContext` 拥有渲染数据、GPU 资源和帧执行器，并先协调实体及组件卸载，
再清理渲染数据。`WorldGPUResources` 通过非拥有的 `IWorldGPUResourcesSource`
获取所需的表、设备和动态地址；世界按需解析变换、环境和模型扩展地址，
写入当前帧槽时仍保留该槽上一次的有效地址。接口实现必须比资源域活得久。

`WorldRenderData` 通过非拥有的 `IWorldRenderDataSource` 通知管线失效并取得世界名，
相机用单独传入的世界身份作跨世界检查。世界在构造时将自身绑定到材质授权、
运行期和模板表；这些表目前仍直接依赖 `ECSContext`，并未完成解耦。
自适应渲染图的世界协调位于 `ECSContext::Render`；`WorldRenderRunner` 的离屏状态
守卫不再持有世界指针，但执行器本身仍直接依赖 `ECSContext` 和 `RenderSystemCore`，
这部分依赖收口尚未完成。

### 2.1 对象三段式

| 类 | 基类 | 身份 | 生命周期动词 | 关键成员 |
|---|---|---|---|---|
| `Object` | — | `objectId` + `objectName` | **无虚生命周期钩子**（`Object::OnUpdate` 链已删除） | `std::string objectName` `inc/hgl/ecs/core/entity/Object.h:15-60`，注释 :54-59 明示三套动词体系 |
| ~~`Component`~~ **（已删，T2-c）** | — | — | — | **基类与 `Component.h` 已不存在**：组件 = 类型化对象池里的裸行，行头 `ComponentRow` 只有 `Entity *owner`（8 B，`inc/hgl/ecs/core/entity/ComponentRow.h`）；类型属性（系统组 / 掩码位 / GPU 行宽 / arena）在 `kComponentTypeTable`（`inc/hgl/ecs/support/storage/ComponentTypeTable.h`）；挂卸钩子是**非虚**成员（池按 `requires` 调用，如 `GeometryData::OnDetach`） |
| `Entity` | `Object` | `EntityID id`（由 `EntityManager` 的**块池**分配，含 `generation` 防悬垂） | 无自有钩子（挂载/卸载转发到类型化池行） | `uint32_t component_rows[COMPONENT_TYPE_COUNT]`（**1 基行号**，0 = 无；**唯一真源**）+ `EntityID id`（`inc/hgl/ecs/core/entity/Entity.h`）；掩码**不再是字段**（A1(b) 2026-10-14 删，需要位图时 `BuildComponentMask()` 现场拼）；**不再有 `shared_ptr<Component>` 容器** |
| `System` | `Object` | `typeid(T).hash_code()` 作为注册键 | `Initialize / Update / Render / Shutdown` | phase / dependencies / enabled / `render_element_type` `inc/hgl/ecs/core/System.h:55-117` |

生命周期动词是**三套不同语义**，不要统一（`inc/hgl/ecs/core/entity/Object.h:54-59` 注释明示）：Component 挂载卸载 / System 初始化运行；Object 层只保留构造函数与析构。`System` **没有** `OnCreate` / `OnDependenciesReady`（全仓 0 命中）；`CreateEntity` 也不触发实体级 `OnCreate`。

### 2.2 组件挂载 → 自动反向注册

`AddComponent<T>(args...)`（`inc/hgl/ecs/core/entity/Entity.h:54-61`）→ `Entity::ReplaceComponent`（`inc/hgl/ecs/core/entity/Entity.h:32`）：

```
components[typeid(T).hash_code()] = component
SetOwner(entity_id, context)           // 组件持回链，可 GetOwnerID()/GetOwner()
RegisterToContext(...) → ECSContext::RegisterComponentInstance   ← 关键：向 Context 反向登记
component->OnAttach()
MarkSceneDirty() → context->MarkSceneStructureDirty()            ← 触发下一帧重算图
RemoveComponent<T>() 对称：UnregisterFromContext → OnDetach → 删除 → MarkSceneDirty（Entity.h:81-93）
```

`ECSContext::RegisterComponentInstance`（`src/ecs/render/vulkan/Context.cpp:1125-1153`）做三件事：

1. 调 `RegisterComponentInstanceInternal`（`src/ecs/render/vulkan/Context.cpp:1189-1212`）把组件按类型 hash 存进 `component_registry`（`weak_ptr` 列表）——`GetComponents<T>` 就是遍历这张表（`inc/hgl/ecs/render/vulkan/Context.h:483-501`）；
2. 组归属读**类型表**（`kComponentTypeTable[].group`，`inc/hgl/ecs/support/storage/ComponentTypeTable.h`；组件虚函数 `GetSystemGroupName()` 已删，T2-c）：挂行即 `OnComponentRowAdded(type)` → **自动安装该组的系统**（`EnsureSystemGroupSystems`）+ **打开该组开关**（`SetSystemGroupEnabled(group, true)`），计数归零自动关组；
3. **查询基类机制已删**（`RegisterComponentQueryBase` / `component_query_bases` 全仓 **0 命中**）：图元枚举改按 `GeometryData` **精确类型**（原话见 `src/ecs/render/vulkan/Context.cpp` A5b 注释），`GetComponents<T>` 直接给类型化池的活跃集视图。

反注册对称处理：`UnregisterComponentInstance`（`src/ecs/render/vulkan/Context.cpp:1154-1187`）在计数归零时关组。**没有** `DisableUnusedSystemGroups` / `CleanupSystemGroup` 这类显式入口（全仓 0 命中）——组开关的唯一驱动点是 `CreateAdaptivePhaseGraph` 按本世界 `SceneStats.active_render_groups` 逐组调用（`src/ecs/core/render/PhaseGraph.cpp:230-237`）。

### 2.3 Entity 管理

`EntityManager`（`inc/hgl/ecs/core/entity/EntityManager.h`、`src/ecs/core/entity/EntityManager.cpp`）持全部 Entity（`ECSContext` 构造时预分配 **1000**，`src/ecs/render/vulkan/Context.cpp:60-68`），EntityID = 句柄（`inc/hgl/ecs/core/entity/EntityHandle.h`）。创建走 Context 模板：

```
CreateEntity<T>(args...)                       inc/hgl/ecs/render/vulkan/Context.h:369-380
  → make_unique<T> → entity_manager->CreateEntity → SetContext(this) → 存入实体表
GetAllEntities(out)                            inc/hgl/ecs/render/vulkan/Context.h:410
```

`Context::CreateChildEntity(parent, desc)` 这类 API **不存在**（全仓 0 命中；只有 `src/WorldAssembly/gizmo/GizmoUnified.AssetVisual.inl` 里的局部助手 `CreateChildEntityWithTransform`，非 ECSContext API）。层级**没有组件承载**（见 §2.1 表格：`TransformComponent` 已删）：父链在 `TransformDataStorage`（`inc/hgl/ecs/support/transform/TransformDataStorage.h`）里，入口 `SetParent` / `GetParent` / `AddChild` / `RemoveChild` / `GetChildCount` / `GetChild`，句柄侧走 `TransformAccessor::GetParent()`。

`Transform` 的**旁路索引**是 `ECSContext` 自己的槽位名单 `static_transforms` / `movable_transforms`（`inc/hgl/ecs/render/vulkan/Context.h:165-166`，`std::vector<TransformID>`，**槽位表、含空洞** `INVALID_TRANSFORM_ID`）：写入点是变换槽的申请 / 迁移（`(isMovable ? movable_transforms : static_transforms)[slot] = id`，`src/ecs/render/vulkan/Context.cpp` 的 `AcquireTransformSlot` 路径与 `MigrateTransform`）——Tick 系统靠它们做到「只遍历 movable」，**遍历必须走 `ForEachMovableTransform` / `ForEachStaticTransform`**（内部跳洞）。旧的 `RegisterTransformComponent` / `MigrateTransformComponent` / `UnregisterTransformComponent` **全仓 0 命中**（按组件登记的旁路索引已随组件化退场）。

---

## 3. 系统模型与阶段模型

### 3.1 ExecutionPhase：全引擎唯一的时间轴

`inc/hgl/ecs/core/System.h:22-48`（枚举值即顺序，共 **15 项**）：

| # | 阶段 | 语义 |
|---|---|---|
| 0 | `TickInput` | 输入 |
| 1 | `TickTransform` | 变换 / 包围盒 / 可见性 |
| 2 | `TickCamera` | 相机矩阵 |
| 3 | `TickPostCamera` | 面向策略变换（gizmo 像素缩放等） |
| 4 | `RenderSwapchainNextImage` | 取 swapchain 图（cmd 尚未开） |
| 5 | `RenderPreBeginFrame` | 每帧环境 / viewport 同步（cmd 尚未开） |
| 6 | `RenderCollect` | 收集 / 剔除可见组件（cmd 已开、pass 外） |
| 7 | `RenderBatch` | 建批、写行表与命令表 |
| 8 | `RenderBufferCommit` | 收尾 CPU 写（相机/视口 UBO） |
| 9 | `RenderBufferUpload` | GPU 传输 + barrier |
| 10 | `RenderFrameSync` | 上传后同步场景 UBO/描述符 |
| 11 | `RenderDrawSubmit` | pass 内录绘制命令 |
| 12 | `RenderDebug` | pass 内调试叠加 |
| 13 | `RenderStat` | pass 后统计 |
| 14 | `RenderSubmit` | 提交呈现 |

**不存在** `RenderResourceSetup` / `RenderMaterialBind` / `RenderBeginFrame` / `RenderPostProcess`（4 名全仓 0 命中）——曾经用数字（9/10/11/12/13/14/16）指代的做法已废弃，一律写枚举名。

分界值 = `RenderSwapchainNextImage`：`AddOrUpdateSystem` 用它判定「tick 系统 or render 系统」（`src/ecs/render/vulkan/ContextSystems.cpp`）——**这是唯一权威**，注册方无从声明（2026-10-09 起 `is_render` 形参已删除）。

### 3.2 系统注册

```
RegisterSystem<T>(args...)              inc/hgl/ecs/render/vulkan/Context.h（tick / render 由系统相位决定）
GetSystem<T>()                          inc/hgl/ecs/render/vulkan/Context.h（先查 tick_systems 再查 render_systems）
EnsureSystem<T>(ctx)                    src/ecs/core/DefaultSystems.cpp（幂等；文件内辅助）
```

**注册没有权限门**：`SystemOwnershipScope` / `ContextRole` / `RegisterTickSystemScoped` / `RegisterRenderSystemScoped` / `rejected_render_system_registration_count` 全部 0 命中（多世界子系统权限门已退役）。`AddOrUpdateSystem`（`src/ecs/render/vulkan/ContextSystems.cpp`）的职责收敛为：

- 按相位决定进 `tick_systems` 还是 `render_systems`；
- 非空 `render_element_type` 时把系统登记进 `systems_by_element_type[type]`——这是「整组开关」的抓手；
- 维护 `OrderedSystem{key, phase, insertion_order, system}` 列表（`next_system_order` 单调递增，`inc/hgl/ecs/render/vulkan/Context.h:102`），置 `*_order_dirty`；
- 把 `system->GetDependencies()` 声明的依赖写进依赖图（`AddSystemDependency`，`src/ecs/render/vulkan/ContextSystems.cpp`）；
- 若 Context 已 active，立即 `Initialize()`（运行期热插拔系统）。

依赖声明方式唯一：`System::AddDependency<T>()`（`inc/hgl/ecs/core/System.h:110-115`）。当前代码里一共 4 处：
`LineBoundsUpdateSystem → TransformSystem`（`src/ecs/systems/tick/LineBoundsUpdateSystem.cpp:14`）、`TextCollectSystem → RenderPrimitiveCollectSystem`（`src/ecs/support/text/TextCollectSystem.cpp:12`）、`TextSyncSystem → TextBuildSystem`（`src/ecs/support/text/TextSyncSystem.cpp:12`）、`TextRenderSystem → PrimitiveRenderSystem`（`src/ecs/support/text/TextRenderSystem.cpp:14`）。

### 3.3 拓扑排序 = 相位优先 + 插入序稳定 + 环回退

`SortSystemList`（`src/ecs/render/vulkan/Context.cpp:879-987`）用 Kahn 拓扑排序，**可用集比较器是 `(phase, insertion_order)`**：

- 依赖只表达「必须先于」，相位表达「阶段」，两者同时满足时按注册先后；
- 依赖目标缺失 → 告警（`src/ecs/render/vulkan/Context.cpp:917`）并跳过该边；
- 出现环 → 打印告警并整体回退 `phase/insertion_order` 稳定排序（:978）；
- 仅在 dirty 时才重排，结果缓存在 `tick_system_order` / `render_system_order`（`SortTickSystems` :869 / `SortRenderSystems` :874）。

### 3.4 初始化顺序

`ECSContext::Initialize(device, target)`（`src/ecs/render/vulkan/Context.cpp:75-155`，W3 合并后原 `InitializeGraphics` 已并入）：

```
1 绑定 gpu_device / render_target；把 device 传播给已注册的 RenderBufferUploadSystem（:84-86）
2 图元枚举按 `GeometryData` **精确类型**（基类查询注册已删）
3 确保基础系统存在：TransformSystem(tick, :132) / RenderBufferUploadSystem(render, :146)
  （相机系统另走 `EnsureCameraSystem`，:179；**VisibilitySystem 已删**：可见性存储由世界构造）
4 SortTickSystems + SortRenderSystems（:133-134）
5 按顺序对每个系统执行 Initialize()：先 tick 序（:137-143）再 render 序（:145-151）
6 active = true（:153）
```

`DefaultSystems.cpp` 再补上「核心 + 三个元素组」：

```
EnsureCoreEcsSystems            src/ecs/core/DefaultSystems.cpp:165-207
  InputSystem / CameraSystem / EnvironmentSystem / ColorPaletteSystem
  RenderTargetSystem / SwapchainNextImageSystem / SwapchainSubmitSystem
  RenderSceneUBOSystem / ViewUBOCommitSystem
  （SetRenderContext / SetViewportInfo / SetRenderTarget 在这里接线）
EnsureSystemGroupSystems(ctx, "Primitive"|"Text"|"Line")   :209-226 → 组安装器
RegisterDefaultEcsSystems       :228-245 → 返回 input_system 给 WorkObject
                                 （由 src/App/Work/AppFramework.cpp:251 调用）
```

组安装器（`src/ecs/core/DefaultSystems.cpp:64-163`）按名字注册到 `SystemGroupRegistry`，内容是「建 pipeline + 注册该组的薄代理系统」：

| 组 | 安装内容 |
|---|---|
| Primitive | `PrimitiveRenderPipeline` + `RenderPrimitiveCollectSystem`（共享）+ `RenderBufferUploadSystem`（共享）+ Cull/Sort/Build/Render/OverlayRender |
| Text | `TextRenderPipeline` + Collect/Build/Sync/Render |
| Line | `LineRenderPipeline` + `LineCollectSystem/LineBuildSystem/LineRenderSystem` + tick 的 `LineBoundsUpdateSystem` + `LineStatsSystem` |

### 3.5 SystemGroup / 元素类型 / 组开关

- `SystemGroup{name, startPhase, endPhase}`（`inc/hgl/ecs/core/SystemGroup.h:28-43`）——**只有组定义，没有 `enabled` 字段**：组的「是否启用」是每世界状态，由 `CreateAdaptivePhaseGraph` 按本世界 `SceneStats` 即时推导（`src/ecs/core/render/PhaseGraph.cpp:226-240`），不写进全局注册表（多世界建图时全局存会被互相覆盖）。
- 注册表 `SystemGroupRegistry`（`inc/hgl/ecs/core/SystemGroup.h:53-89`）是**静态单例**，只承载真正的全局不变量：组定义 + `RegisterGroupInstaller` 插件式安装器；API 为 `RegisterGroup` / `RegisterGroupInstaller` / `EnsureGroupSystems` / `GetAllGroups` / `GetGroup` / `DebugPrint`。**`ScopedSystemGroupState` 与旧别名 `RenderSystemGroup / RenderSystemGroupRegistry / ScopedGroupState` 均已删除**（0 命中）。
- 组元数据在首帧由 `EnsureSystemGroupsRegistered` 从系统集合反推：遍历每个 element type 的系统，取 `min(startPhase)/max(phase)` 作为组区间（`src/ecs/core/render/PhaseGraph.cpp:21-87`，幂等，只补缺失，注册后打印一条组清单日志）。
- 「组是否启用」的落地点唯一：`SetSystemGroupEnabled(SystemGroupID, bool)`（`Context.h:1033`）直接 `SetEnabled(false)` 掉该组所有系统。

对 SimpleSphere：只有 `GeometryData` 存在 → 只有 `"Primitive"` 组有组件计数 → Text/Line 组的系统在首帧就被关掉；这一点在日志里表现为 pass 只有 1 个、且看不到 Line/Text 系统。

### 3.6 PhaseGraph：pass 序列

`PhaseSlice{startPhase, endPhase}`（`inc/hgl/ecs/core/render/PhaseGraph.h:31-47`）。**只有一条构造路径**：

（历史：该结构曾带 `renderTarget` 与 `enabled` / `runUpdate` / `submitTransforms` / `runRender` / `onBeforePass` / `onAfterPass` 六个配置字段 —— `renderTarget` 随 A3「pass 级跨 RT 切换」删除；其余六个**全仓从未有过赋值点**（唯一构造点传全 true/空），2026-10-10 随审计 §1.1 一并删除 ⇒ pass 执行改为无条件。）

| 路径 | 内容 | 触发 |
|---|---|---|
| `CreateAdaptivePhaseGraph(context, stats)`（`inc/hgl/ecs/core/render/PhaseGraph.h`，`src/ecs/core/render/PhaseGraph.cpp`） | 遍历 `SystemGroupRegistry` 全部组：按 `stats.HasGroup(name)` 调 `SetSystemGroupEnabled`；随后 **无条件** `Add` 固定五段切片（`RenderDrawSubmit / RenderDebug / RenderUI2D / RenderOverlay / RenderStat`），切片数量与顺序和活动组无关 | 每帧 `Render` 入口；仅当 `scene_structure_dirty` 且 `SceneStats::GetHash()` 变化才真正重建（`src/ecs/render/vulkan/ContextRender.cpp:37-46`） |

`CreateDefaultLinearGraph` / `use_adaptive_phase_graph` / `SetAdaptivePhaseGraphEnabled` 均已删除（0 命中）。

`SceneStats`（`inc/hgl/ecs/core/render/PhaseGraph.h:112-133`）只持有 `std::set<std::string> active_render_groups` + FNV 风格 `GetHash()`；`GatherSceneStats`（`src/ecs/core/render/PhaseGraph.cpp:179-215`）遍历全部实体及其组件，按 `Component::GetSystemGroupName()` 收敛组名集合。

**pass 不带目标 RT**：`renderTarget` 字段与那条「设了会被忽略」的告警已随 A3 删除（cmd buffer 由帧初始 RT 的 `RenderSystemCore::BeginFrame()` 取得）。跨 RT 渲染的唯一现行路径是 `ECSContext::RenderTo(TargetPassRequest)`（§4.5）。

`EnsureSystemGroupsRegistered` 必须在建图前跑过一次（`src/ecs/core/DefaultSystems.cpp:240`），否则组元数据缺失 → 图里没有对应 pass。

---

## 4. 帧驱动：两遍扫描 + 一次 pass 循环

### 4.1 帧入口

```
ECSContext::Render(dt, pre_render)                        src/ecs/render/vulkan/Context.cpp:598-618
 └ scene_structure_dirty 时 GatherSceneStats + hash 比较（变化才重建图）
 └ ECSContext::Render(dt, graph, pre_render)              src/ecs/core/render/PhaseGraph.cpp:162-177
    ├ BeginManagedRenderFrame(dt)                         src/ecs/render/vulkan/Context.cpp:331-381
    │   ① AcquireSwapchainImage()       → 相位 RenderSwapchainNextImage（Context.cpp:342/:638）
    │   ② RenderPreBeginFrame()         → 相位 RenderPreBeginFrame（Context.cpp:350/:620）
    │   ③ SyncRenderTargetViewport()    ← 目标 RT 尺寸与视口不一致时 OnResize（:351/:679）
    │   ④ TextureManager::UpdateUploadQueue(bindless_mgr)（:353-359）
    │   ⑤ render_core->BeginFrame()     → 开 cmd buffer（:362 / RenderSystemCore.cpp:42）
    │   ⑥ SetCurrentRenderCmd(cmd)      ← 后续所有 Render() 都拿它（:368）
    │   ⑦ PrepareRenderPassSetup(...)   ← 见 4.2（:369/:719）
    │   ⑧ render_core->BeginRenderPass(options) → vkCmdBeginRendering（:372 / RenderSystemCore.cpp:79）
    ├ ExecutePhaseGraph(graph, dt, pre_render)     src/ecs/core/render/PhaseGraph.cpp:91-160
    │   └ pre_render(dt)（= WorkObject::OnRenderPass）在**进入 pass 循环前**调用一次（:95-96）
    └ EndManagedRenderFrame(dt)                           src/ecs/render/vulkan/Context.cpp:383-398
        EndFrame（EndRenderingPresent）→ SubmitFrameToRenderTarget（:389/:394）
```

### 4.2 pass 外的 CPU 阶段（`PrepareRenderPassSetup`）

`src/ecs/render/vulkan/Context.cpp:719-732` 的注释即契约：「所有 CPU 与上传工作在 BeginRenderPass 之前，pass 内只发 GPU 绘制命令」。

```
SetFrameIndex(frameIndex)                  Context.cpp:726 → :1113（给 L2W ring 用）
RunRenderPhaseUpdates(RenderCollect)       Context.cpp:727（收集/剔除：PrimitiveCollect、Cull、Sort；Text/Line Collect）
RunRenderPhaseUpdates(RenderBatch)         Context.cpp:728（建批/写行表与命令表：PrimitiveBuild；Text/Line Build）
RenderBufferCommit(dt)                     Context.cpp:695-701（ViewUBOCommitSystem：相机/视口/天空 UBO）
RenderBufferUpload(dt)                     Context.cpp:703-709（同步 4-ID 存储 + 遍历脏 buffer 做 CopyToDevice + barrier）
RenderFrameSync(dt)                     Context.cpp:711-717（RenderSceneUBOSystem：Scene 集已退场，无绑定可推——只做 global address 表内会变字段的同步）
```

### 4.3 pass 内：一遍 PhaseGraph 循环

`ExecutePhaseGraph`（`src/ecs/core/render/PhaseGraph.cpp:91-160`）对每个 pass：

```
RunRenderPhaseUpdates(max(start, RenderDrawSubmit), endPhase)                （:106-113，只跑 pass 内相位）
RecordPreparedRenderPhaseRange(start, endPhase, dt, true, "[ECS RENDER] Render")  （:115-116）
（2026-10-10 §1.1：原 `!pass.enabled` 跳过、`pass.renderTarget` 告警、`onBeforePass`/`onAfterPass`
 回调与 `runUpdate`/`runRender`/`submitTransforms` 三道闸门**全部删除** ⇒ 只剩上面两步，无条件执行；
 详见 `PhaseGraph.cpp:101-104` 的结案注释。）
```

`RecordPreparedRenderPhaseRange`（`src/ecs/render/vulkan/Context.cpp:400-421`）先按需提交变换，再 `RunRenderSystemsInRange`。

### 4.4 三个遍历函数的区别（容易踩）

| 函数 | 调用哪个虚函数 | 用途 |
|---|---|---|
| `RunRenderPhaseUpdates(phase)`（`src/ecs/render/vulkan/Context.cpp:789-804`）/ `(min,max)`（:805-823） | `system->Update()` | 渲染阶段的 **CPU 工作**（收集、建批、上传、同步） |
| `RunRenderSystemsInRange(min,max)`（`src/ecs/render/vulkan/Context.cpp:839-868`） | `system->Render(cmd, dt)` | pass 内 **录命令** |
| `RunSystemUpdate`（`src/ecs/render/vulkan/Context.cpp:824-838`） | `system->Update()` 单系统 | 上两者的共用启用判断包装（tick 序也用它） |

三者都先 `Sort*Systems()`、都检查 `IsEnabled()`。**当前版本没有 `SystemProfiler` 计时，也没有 `[ECS] Update/Render Begin|End` 日志**（均 0 命中或已注释）——可观测性收敛到组清单日志与各系统自己的日志（§10）。

### 4.5 离屏 / 子 pass：`RenderTo(TargetPassRequest)`

`ECSContext::RenderTo(const TargetPassRequest &req)`（`inc/hgl/ecs/render/vulkan/Context.h:246`，实现 `src/ecs/render/vulkan/Context.cpp:445-547`）与便捷重载 `RenderTo(rt, clear, dt)`（:549-557）是**离屏/子 pass 的标准入口**：

```
保存 render_target → 对旧 RT WaitFence（共享 Camera UBO / L2W ring 上沿保护）
按需覆写目标 RT 的 clear 色（req.use_target_clear == false 时）
同步 RenderTargetSystem::SetRenderTarget(rt)（不同步会把主管线画进 depth-only 离屏 pass）
pass 级相机覆盖：req.camera 非空 → CameraSystem::SetOverrideCamera + 显式 Update(dt)
组装 RenderPassOptions（load_depth / use_scissor / scissor / clear_scissor_depth / clear_depth_value=0.0f）
BeginManagedRenderFrame(dt, /*need_swapchain_acquire=*/false, options)   ← 离屏 RT 无 swapchain 图
  → RenderDrawOnly(render_core->GetRenderCmd(), dt)                      ← 只录 RenderCollect..RenderStat
  → EndManagedRenderFrame(dt)
提交后对目标 RT WaitFence（下沿保护，再恢复主相机共享数据）
恢复 render_target / clear 色 / RenderTargetSystem 的 RT / 覆盖相机
```

`TargetPassRequest` 字段（`inc/hgl/ecs/core/render/TargetPassRequest.h:31-64`）：`target` / `clear` / `use_target_clear` / `delta_time` / `camera` / `load_depth` / `use_scissor` + `scissor` / `clear_scissor_depth` / `mobility_filter`。
`RenderPassOptions`（`inc/hgl/vk/VKCommandBuffer.h:116-125`）：`load_color` / `load_depth` / `depth_old_layout` / `use_scissor` + `scissor` / `clear_scissor_depth` / `clear_depth_value`（Reversed-Z 默认 0.0f）。
实际调用者：`example/Shadow/ShadowMap.cpp:1097`、`example/Shadow/CascadeShadowMap.cpp:683,704`（`RenderTo(const TargetPassRequest&)`）；`src/WorldAssembly/module/OffscreenWorld.cpp` 走的是三参重载 `RenderTo(graph::IRenderTarget*, Color4f, float)`（`src/ecs/render/vulkan/Context.cpp:549`）。

`OffscreenWorldDesc` 默认创建颜色与深度附件；设置 `has_depth = false` 可创建仅颜色的离屏目标，适合按绘制顺序合成的 UI 等场景，不提供深度遮挡。该选项不能与 `depth_only` 或指定的 `depth_format` 同时使用；`depth_only = true` 仍创建仅深度目标。

多窗口拼接示例：`example/Offscreen/MultiWindowRT.cpp`（构建目标 `MultiWindowRT`）创建 3 个独立纯颜色 `OffscreenWorld`，各自用固定种子绘制随机彩块；主世界为每个窗口挂 `Transform2DComponent` + `Sprite2DComponent`，以 `rt:<name>:color0` 按屏幕矩形并排合成。支持 `MWR_FRAMES=<n>` 有限帧退出、`MWR_SELFCHECK=1` 离屏读回自检、`MWR_DUMP=<tag>` 主窗口落盘。受离屏帧槽带限制，示例使用 3 个窗口并将第 4 个槽位留作后续中间表面；主机侧按顺序驱动各离屏世界，不声称并行执行，也不包含输入、透明排序、裁剪或脏矩形。

RT 附件重建（`Resize`）会更换附件纹理：`RenderTargetManager` 先解绑旧附件再绑定新附件，`TextureManager` 的 RT 绑定修订号随之变化；`RenderCollectSystem` 检测到修订号变化后跳过收集快路径并提升物化 epoch，刷新 `rt:` 纹理的 bindless 句柄与材质纹理引用行，避免合成继续采样旧尺寸纹理。

验收用例：`TestOffscreenColorOnlyGPU`（单纯颜色 RT 契约）与 `TestMultiWindowOffscreenGPU`（多窗口独立内容、主画面逐像素拼接、单窗口 resize 及关闭生命周期）已注册为 CTest（label 含 `gpu;offscreen`，后者含 `multiwindow`）。

`RenderDrawOnly`（`src/ecs/render/vulkan/Context.cpp:425-443`）本身不含相位逻辑，它只是 `RecordPreparedRenderPhaseRange(RenderCollect, RenderStat, dt, true, ...)`。

---

## 5. 组件层详解

| 组件 | 职责 | 关键数据 | 更新路径 |
|---|---|---|---|
| 组件（载体） | 职责 | 关键数据 | 更新路径 / 消费者 |
|---|---|---|---|
| `GeometryData` `inc/hgl/ecs/components/GeometryData.h` | 「该实体是一个 **Primitive 渲染元素**」的**唯一标记**（驱动图元组）+ 作者侧几何资源 | `primitiveVariantPurpose` / `primitiveVariantIndex`；primitive asset（`SetPrimitiveAsset` / `ClearPrimitiveAsset`）；非虚 `OnDetach()`（类型化池在析构前调） | 作者 API 写 → 装配期 `RenderPrimitiveCollectSystem` 读；几何数据已 ID 化（落 `MeshDrawParams` / `GeometryAABB` 行，AABB 写者 = `Geometry::RefreshGeometryAABBRow`）。**没有**「可渲染基类」这一层（见下表已删项） |
| `MaterialData` `inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h` | 材质定义 + 具名纹理资源（作者侧） | `MaterialDataAuthoringResource`（按定义变长的行空间载体）；recipe（`SetRecipe` / `HasRecipeOverride`）；非虚 `OnDetach()` | 解析 → `MaterialRuntimeTable`（`MaterialRuntimeSlot` 行，**32 B 冻结**）+ `MaterialVariantTable`（程序变体键）；写者 = 装配期 primitive 路径 |
| `ShadowProxy` `inc/hgl/ecs/components/ShadowProxy.h` | 阴影**投射 / 接收 / 距离 / 偏差**的实体级开关（CPU-only） | `cast_shadow` / `max_cast_distance` / `receive_shadow` / `bias_multiplier`；缺省约定的唯一出处 = 四个实体级自由函数（`CanCastShadow` / `GetShadowMaxDistance` / `CanReceiveShadow` / `GetShadowBiasMultiplier`） | collect 每帧读 → 策略事实（`StrategyFact::CastShadow` / `ReceiveShadow`）+ 阴影事实上行（`EntityGPUTable::SetShadowFacts`）→ 剔除写 per-draw 行；台架 `CPUCullReferenceSystem` 同式对拍 |
| `LinesComponent` `inc/hgl/ecs/components/LinesComponent.h` | 线段元素数据（CPU-only；**全场景收集 + 末次一次绘制**） | `lines`（`LineSegment{from,to,color_index,min_width}`）/ `width` / `style`（`LineStyle`）/ `local_bounds` + `local_bounds_valid` | `src/ecs/support/line/`：`LineCollectSystem` → `LineBuildSystem` → `LineRenderSystem`；`LineBoundsUpdateSystem` 把 local bounds 写进 `BoundingBoxDataStorage` |
| `TextComponent` `inc/hgl/ecs/components/TextComponent.h` | 文本元素数据（CPU-only，**2D 专用**） | `paragraph_style` / `char_style` / `font_source`（不拥有）；`version` + `change_mask`（Content / Style / Layout / Font） | `src/ecs/support/text/`：`TextSyncSystem` → `TextCollectSystem` → `TextBuildSystem` → `TextRenderSystem` |
| `CameraComponent` `inc/hgl/ecs/components/CameraComponent.h`（控制模式见 `CameraControlMode.h`） | 相机参数与控制模式；**世界相机槽的宿主** | `position/target/world_up/fov/near_plane/far_plane/yaw/pitch/roll/forward`、`local_camera_data` / `local_camera_info`（组件自持，不别名共享载体）、`control_mode`、**槽号（0 = 本世界默认相机）**、`matrix_dirty`；行内持 `shared_ptr`（`SharedComponentPool`） | `CameraSystem::Update`（CollectCameras → CollectInput → Publish）+ `CameraInputMapping`；槽申请 / 归还 = 组件析构 + `CameraSlotGuard`（RAII）；参数解算只用 `forward`（**不用** `target`） |

**没有组件类的类型**（别按「有组件」去找）：

| 类型 | 载体 | 说明 |
|---|---|---|
| `Transform` | `TransformDataStorage`（TRS + 世界矩阵 + CSR 子表） | **没有 `TransformComponent` 类**（旧缓存矩阵、`parent_id` / `child_ids` / `matrixDirty` 字段均已删）；父链在存储里：`TransformAccessor::GetParent()`、`TransformDataStorage::GetChildCount/GetChild` |
| `MaterialRuntime` | `MaterialRuntimeSlot` 行表（**CPU 侧行**） | 行宽 **32 B 冻结**（`static_assert`）；物化 epoch 控制重物化时机 |
| `Texture` | **无组件载体** | 纹理授权在 `MaterialData` 的具名纹理资源里；实体级 Texture 组件不进（与欠账 §2.9 同批处理） |

**世界级存储（同样无组件类）**：`BoundingBoxDataStorage`（+ `BoundingBoxAccessor`，`local_bounds` 的唯一真源；写者 = `LineBoundsUpdateSystem` 等）、`VisibilityDataStorage`（可见性权威 —— 三种表示 / 两种极性 / 已知失步见 `doc/visibility-authority-chain.md`）。

**已删（读到按历史口径）**：`PrimitiveComponent` / `MaterialComponent` / `RenderableComponent`（语义分别落到 `GeometryData` / `MaterialData` 一族 / `GeometryData` 的图元标记 + `PrimitiveState` 自由函数）、`BoundingBoxComponent`（→ `BoundingBoxDataStorage`）、`VisibilityComponent` + `VisibilitySystem`（→ `VisibilityDataStorage`，见契约档）、`InstancedPrimitiveComponent`（2026-10-05 多实例能力整体删）。禁复活针在 `TestCSMIncrementalPass` 的「已删类型名零残留」组。

组件变更机制（**`Component` 基类与 `Component.h` 已删**，T2-c）：`version` 单调自增 + `change_mask` 位掩码现按**承载者各一处** —— 变换在 `TransformDataStorage`（`GetVersion()` / `GetChangeMask()`，`TransformChange{Position,Rotation,Scale,Parent,WorldMatrix,Mobility}`，系统按 mask 决定重算）；组件侧各自声明（如 `TextComponent::TouchChange` / `ClearAllChanges`）。行头 `ComponentRow` 只有 `Entity *owner`（8 B）。

---

## 6. Tick 系统层详解

| 系统 | phase | 依赖声明 | 每帧做什么 |
|---|---|---|---|
| `InputSystem` `src/ecs/systems/tick/InputSystem.cpp:24` | `TickInput` | — | 采集输入；`EndFrame()` 由 `Context::Tick` 收尾（`src/ecs/render/vulkan/Context.cpp:310-313`） |
| `TransformSystem` `src/ecs/systems/tick/TransformSystem.cpp:14` | `TickTransform` | — | `Update`（:29-101）：只遍历 **movable**，按 mask/version 决定 `UpdateIfDirty`；`UpdateStaticDirty`（:102-136）；`SubmitTransformUpdates`（:137-355）：static 脏则整批重算 → `EnsureTransformBuffer`（:356）→ `RefreshHandleOrder`（:414）→ `EnsureCapacity` → 静态段/移动段 ring 分开写 → `MarkDirtyRanges` |
| `CameraSystem` `src/ecs/systems/tick/CameraSystem.cpp:224` | `TickCamera` | **无显式依赖**（构造里 `// Declare dependencies` 后为空，:226-227；顺序由相位保证） | `CollectCameras`（:397）→ `CollectInput`（:407）→ `ProcessInput`（:463）→ `UpdateBasis`（:473）/`UpdateTransform`（:485）→ `UpdateMatrices`（:508，写**组件自己的** `camera_info`，清 `matrix_dirty`）——世界共享相机载体 `camera_info` / `camera_ubo` / `CommitCameraUBO` / `EnsureCameraResources` 已在 C1-5 整删；`BindCameraResources`（:731）绑定相机资源（viewport + 槽兜底）；`GetActiveCameraInfo`（:295）= 本 pass 生效相机（pass 覆盖相机 > 主相机），剔除 / gizmo / Line 视锥 / shadow origin 统一从这里取；相机行按**帧槽**发布由 `PublishCameraRows`（:630）/ `PublishCamera`（:602）在 `PrepareRenderPassSetup` / `RenderTo` 中完成（行号 = `camera_id × 帧槽总数 + slot`，0 号槽恒为本世界默认相机） |
| ~~`VisibilitySystem`~~ **（已删，2026-10-14 核实）** | — | — | 原职责（构造存储 + 塞给组件）已消失：存储归世界、可见性由 `SetEntityVisible` 直写；见 `doc/visibility-authority-chain.md` |
| `LineBoundsUpdateSystem` `src/ecs/systems/tick/LineBoundsUpdateSystem.cpp:13` | `TickTransform` | `AddDependency<TransformSystem>()`（:14） | 线的局部包围盒 → 建/更新 `BoundingBoxDataStorage` 行（局部 + 世界 AABB；`BoundingBoxAccessor`） |

`TransformSystem` 的两段结构是本层最容易被误读的地方：**Tick 阶段只处理 movable 的 CPU 侧 dirty**，static 与全部 GPU 侧（静态段重写 + movable ring 段填充）都在 `SubmitTransformUpdates()` 里，而它由渲染图在 pass 执行前调用（`src/ecs/render/vulkan/Context.cpp:406-410`，`src/ecs/core/render/PhaseGraph.cpp:148-149`）。SimpleSphere 的球是 `Mobility::Movable`，所以每帧都进 ring 段。

---

## 7. 渲染系统层详解（以 Primitive 组为主线）

### 7.1 相位 × 系统矩阵

| phase | Primitive 组 | Text 组 | Line 组 | 其它渲染系统 |
|---|---|---|---|---|
| `RenderPreBeginFrame` | — | — | — | `EnvironmentSystem`（`src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp:14`）、`ColorPaletteSystem`（`src/ecs/systems/render/light_shadow/ColorPaletteSystem.cpp:17`）、`RenderTargetSystem`（`src/ecs/systems/render/frame/RenderTargetSystem.cpp:12`） |
| `RenderSwapchainNextImage` | — | — | — | `SwapchainNextImageSystem`（`src/ecs/systems/render/frame/SwapchainNextImageSystem.cpp:11`） |
| `RenderCollect` | `RenderPrimitiveCollectSystem`（`src/ecs/systems/render/collect/RenderPrimitiveCollectSystem.cpp:383`）+ `PrimitiveCullSystem`（`src/ecs/support/primitive/PrimitiveCullSystem.cpp:10`）+ `PrimitiveSortSystem`（`src/ecs/support/primitive/PrimitiveSortSystem.cpp:10`） | `TextCollectSystem`（`src/ecs/support/text/TextCollectSystem.cpp:10`） | `LineCollectSystem`（`src/ecs/support/line/LineCollectSystem.cpp:11`） | — |
| `RenderBatch` | `PrimitiveBuildSystem`（`src/ecs/support/primitive/PrimitiveBuildSystem.cpp:10`） | `TextBuildSystem`（`src/ecs/support/text/TextBuildSystem.cpp:10`）、`TextSyncSystem`（`src/ecs/support/text/TextSyncSystem.cpp:10`） | `LineBuildSystem`（`src/ecs/support/line/LineBuildSystem.cpp:12`） | — |
| `RenderBufferCommit` | — | — | — | `ViewUBOCommitSystem`（`src/ecs/systems/render/buffer/ViewUBOCommitSystem.cpp:14`） |
| `RenderBufferUpload` | — | — | — | `RenderBufferUploadSystem`（`src/ecs/systems/render/buffer/RenderBufferUploadSystem.cpp:17`） |
| `RenderFrameSync` | — | — | — | `RenderSceneUBOSystem`（`src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp:99`，即原 `RenderDescriptorBindingSystem`） |
| `RenderDrawSubmit` | `PrimitiveRenderSystem`（`src/ecs/support/primitive/PrimitiveRenderSystem.cpp:30`） | `TextRenderSystem`（`src/ecs/support/text/TextRenderSystem.cpp:12`） | `LineRenderSystem`（`src/ecs/support/line/LineRenderSystem.cpp:13`） | — |
| `RenderDebug` | `PrimitiveOverlayRenderSystem`（`src/ecs/support/primitive/PrimitiveOverlayRenderSystem.cpp:26`） | — | — | — |
| `RenderStat` | — | — | `LineStatsSystem`（`src/ecs/systems/render/collect/LineStatsSystem.cpp:12`） | — |
| `RenderSubmit` | — | — | — | `SwapchainSubmitSystem`（`src/ecs/systems/render/frame/SwapchainSubmitSystem.cpp:14`） |

**`RenderFrameUBOSyncSystem` 不存在**（0 命中）：`RenderFrameSync` 相位上只有 `RenderSceneUBOSystem`，它的职责是场景 UBO 数据流 + 材质化资源注册（`inc/hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h:35-43` 类注释）。

显式依赖只有 4 条（§3.2）；其余顺序全部由相位决定。

### 7.2 薄代理系统 + pipeline 的双层结构

`RenderPipelineSystem` 家族把「相位 × 元素类型」标准化（`inc/hgl/ecs/support/pipeline/RenderPipelineSystem.h:24-153`）：

```
RenderPipelineSystem::ValidatePipeline(context)     src/ecs/support/pipeline/RenderPipelineSystem.cpp:6-22
   = IsEnabled() && context && GetPipeline(context) != nullptr
CollectSystem::Update       override final → OnCollect(pipeline)     :24-33
CullSystem::Update          override final → OnCull                  :36-45
SortSystem::Update          override final → OnSort                  :48-57
BuildSystem::Update         override final → OnBuild                 :60-69
SyncSystem::Update          override final → OnSync                  :72-81
RenderPipelineDrawSystem::Render override final → OnRender(pipeline, cmd)  :84-91
```

于是具体系统只剩三步样板（`src/ecs/support/primitive/PrimitiveCullSystem.cpp:7-22` 为例）：构造里 `SetExecutionPhase(...)` + `SetRenderElementType("Primitive")`；`GetPipeline()` 返回 `context->GetRenderPipeline("Primitive")`；`OnCull` 转调 `pipeline->RunCull()`。**Update/Render 被 `final` 封死**——想插入逻辑必须经 pipeline 或新加阶段基类。

pipeline 侧接口 `RenderPipelineBase`（`inc/hgl/ecs/support/pipeline/RenderPipelineBase.h:16-56`）：`GetName/GetWorld/PrepareFrame/RunCollect/RunCull/RunSort/RunBuild/RunSync/Render/Shutdown`。`PrimitiveRenderPipeline` 只是把请求转给 `PrimitiveBatchPipeline` 实现体（`src/ecs/support/primitive/PrimitiveRenderPipeline.cpp:24-56`）：

```
PrepareFrame → impl_->PrepareFrame(context_)
RunCull      → PrepareFrame() + RunCulling()
RunSort      → PrepareFrame() + RunSorting()
RunBuild     → PrepareFrame() + RunTransformIndexing() + RunBatching()
Render       → 空实现（绘制由 PrimitiveRenderSystem 直读帧缓存发给 PipelineMaterialRenderer）
```

`PrimitiveBatchPipeline::PrepareFrame`（`src/ecs/support/pipeline/PrimitiveBatchPipeline.cpp:89-118`）是幂等守门：确认 `cache.renderItems` 非空、取 cameraInfo/device、对齐帧序号——所以 Cull/Sort/Build 三个系统各自调都没问题。`PrimitiveBatchPipeline` 的成员声明见 `inc/hgl/ecs/support/pipeline/PrimitiveBatchPipeline.h:31-76`。

### 7.3 收集阶段：RenderPrimitiveCollectSystem

`Update`（`src/ecs/systems/render/collect/RenderPrimitiveCollectSystem.cpp:1090-1449`）是本层最重的系统：

1. **帧缓存开帧**：`cache.BeginFrame()` 清 `renderItems`、清计数、调各 `MaterialBatch::Clear()` 但保留 batch 对象复用（:1106-1108）；
2. **取可见性 storage**（O(1) 跳过不可见实体，:1110-1116）+ `active_mobility_filter`（:1118）；
3. **预扫描 + 物化 epoch**（:1141-1216）：逐 primitive 判 `fast_path_holds`（program 未脏 + `tracked_material_authored_generation` 一致 + recipe hash 非 0，:1186-1191）、`epoch_stale`（用到 runtime rows 且 `last_materialize_epoch` 落后，:1193-1195），合并成 `needs_work`（:1207-1209）；`any_material_work && any_possible_runtime_rows_visible` 时 `++materialize_epoch`（:1215-1216；epoch 语义：物化会重写共享行表，被跳过的 primitive 下次必须重物化）；
4. **主循环**（:1225-1439）：过滤 `!IsVisible / !CanRender` / storage 不可见 / 无 owner / 无 transform / mobility filter / 无 recipe → 解析配方并取 / 建 `MaterialRuntimeTable` 行（`MaterialRuntimeRow`）→ 三条路径：
   - **全清帧快速路径**（`fast_path_holds && last_materialize_epoch == materialize_epoch`，:1286-1311）：只跑 `ResolveMaterialProgramForPrimitive` + `EnsureRuntimeGeometryFromAsset` + `ResolveRuntimePipelineForPrimitive`，成功 `MarkValid()`；
   - **需要工作帧**（:1312-1372）：`MarkResourcesPending()` → `PrepareActivePlanResources` → `MaterializeRecipeRowsForPrimitive` → `EnsureRuntimeGeometryFromAsset` → `ResolveRuntimePipelineForPrimitive` → `MarkValid()`；任一步失败 `InvalidateRecipeRuntime` + `MarkFailed()`（`valid` 保持 false，下一帧重试而不是静默跳过）；
5. **产出 4-ID 并生成 RenderItem**（:1377-1438）：`transform_id = transform->GetStorageHandle()`、`geometry_id`（必要时现场 `EnsureMeshDrawParams`，:1394）、`material_id = data_index_row`、`texture_id = material_texture_configuration.row_index`；实体 4-ID 表的**唯一发布点** `world->GetEntityRenderIDTable().SetRenderIDs(pass, entity, ids)`（`inc/hgl/ecs/support/storage/EntityRenderIDTable.h`）；`make_unique<PrimitiveRenderItem>`，填 `distanceToCamera = length(worldPos - camera_pos)`（:1432），`UpdateWorldMatrix()`（:1434），push 进 `cache.renderItems`，`renderableCount++`（:1437）。

材质行地址物化在 `MaterializeRecipeRowsForPrimitive`（:653-1088）里：`TryGetRowBuffer`（:750）→ `IsActive(type, data_index)`（:762）→ 容量检查（:779-791）→ `material_row_gpu = gpu_base + data_index*row_bytes`（:801）、`data_index_row = data_index`（:815）；纹理引用行走 `AcquireMaterialTextureConfiguration`（:990）/ `WriteMaterialTextureConfiguration`（:1004）/ `RetireMaterialTextureConfiguration`（:1010）。

`PrimitiveRenderItem`（`inc/hgl/ecs/core/render/PrimitiveRenderItem.h:28-72`、`src/ecs/core/render/PrimitiveRenderItem.cpp`）是 `RenderItem` 接口的实现：对外暴露实体/组件句柄、`GetShaderProgram/GetPipeline(render_pass)/GetGeometryDataBuffer/GetGeometryDrawRange`（几何侧走 `GeometryData` + `MeshDrawParams` 行；材质侧 = `GetMaterialRuntimeRow()`），构造时缓存世界矩阵。批处理只需要 `RenderItem*` 这层接口（`inc/hgl/ecs/core/render/RenderItem.h:32-46`，含 `isVisible` / `draw_key`(=`MeshDrawKey`)）。`index`（零读者）与 `Compare`（零调用者）2026-10-10 随审计 §1.1 删除 —— 排序/聚簇一律读 `draw_key` 这份行派生 POD 键 —— 这是 ECS 与渲染层解耦的接缝。

### 7.4 批处理阶段：PrimitiveBatchPipeline

> ⚠ **T3i 之后本节已有增量、且行号属旧修订**：多批/混材质 ⇒ "批标签 + 共享行竞技场切片 + 每批 GPU 计数"、
> 逐批 guard（可接管前提）与 CPU 账/GPU 接管的双路分流，现状见 `doc/render-flow-cull-sort-drawcall.md` §2.3/§4。

| 步骤 | 函数（`src/ecs/support/pipeline/PrimitiveBatchPipeline.cpp`） | 内容 |
|---|---|---|
| 剔除 | `RunCulling → PerformFrustumCulling` `:120/:153-186` | 视锥测试（`TestFrustumWithWorldAABB` `:187` / `LocalAABB` `:197` / `BoundingSphere` `:209`），置 `item->isVisible` |
| 排序 | `RunSorting → SortByDistance` `:125/:231-243` | 按 `distanceToCamera` | 【A6-d T3 已删除：接管恒开 ⇒ 该 CPU 序不再参与渲染；GPU 路径序 = 批内项序（收集序）/ 批间批号，见 `doc/future/entity-rows-gpu-cull-plan.md` §9 §三、§10】
| （空）变换缓冲就绪 | **2026-10-14（A5）整步删除** | 原步骤（`RunTransformSetup`，再往前叫 `RunTransformIndexing`）只调 `EnsureTransformBuffer()` + `RefreshHandleOrder()` —— 而这两步的**唯一执行者**是 `TransformSystem::SubmitTransformUpdates`（`src/ecs/render/vulkan/ContextRender.cpp:839`，**M8-needle / Test 42 钉住"必须在 collect/派发之前"**），它在管线步骤之前就跑过 ⇒ 管线里那份是**重复调用**（实测注掉它，示例帧摘要逐位不变）。同批删除的还有：原空壳 `RunSorting`、原"行号分配"函数、以及渲染项上的 L2W 行号副本（该副本在批 D / T4c4 删掉读写两端后**只写不读**）。**L2W 行号的权威** = 变换侧算式（静态 `1 + slot` / 动态 `GetDynamicBaseIndex() + slot`）+ GPU 剔除写的 per-batch `l2w_index` 表（`ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl:390`） |
| 成批 | `RunBatching → BuildMaterialBatches` `:147/:1014-1088` | 按 `ShaderProgramPipelineKey{shader_program, pipeline, pipeline_config}`（`inc/hgl/ecs/core/render/ShaderProgramPipelineKey.h`）归批；`pipeline_config` 来自 `RenderItem::GetPipelineConfig(pass)`（EDS 下管线不带渲染状态，形态不同必须拆批）；缺 recipe rows 或未解析 pipeline 的 item 直接跳过并告警 |
| 批内定型 | `FinalizeBatches → FinalizeBatch` | `EnsureBatchIndexRows` → `EnsureMeshDrawParams` → `WriteBatchIndexRows`。⚠ **2026-10-10 订正**：`SortBatchItems` / `BuildBatches` / `WriteMeshDrawCommands` **全仓已不存在**（CPU 建批 / 排序 / 写命令链随 T4c4「删 CPU 绘制链」消失）；批间排序现为 `PrimitiveRenderSystem::RenderBatches` 里的 `std::sort(ordered_batches)`（按 `MaterialBatch::key`），`PrimitiveOverlayRenderSystem` 转发同一函数（`overlay_only=true`） |

`MaterialBatch`（`inc/hgl/ecs/core/render/MaterialBatch.h:40-94`）是「一个 shader program 的全部待绘项」：`key`（shader+pipeline）、`items`（`RenderItem*`）、`draw_batches`/`draw_batches_count`、**`mesh_draw_params_buffer`（现装 `MeshDrawCommand` 表，每 DrawBatch 一行 8B）+ `mesh_draw_params_capacity`**、`icb_mesh_tasks`（mesh 间接命令）、`icb_count_buffer`/`icb_count_buffer_offset`（GPU 计数，可选）、`l2w_index_buffer`、`material_data_index_rows_buffer`、`texture_reference_base_addr`、`gpu_driven_override`/`own_*` 所有权位（`uses_render_item_resolve` 于 2026-10-09 删除：恒假死开关，4-ID 运行时解析从未启用）、`transform_buffer`（非拥有，来自 TransformSystem）、`renderer`（`PipelineMaterialRenderer`）。

### 7.5 提交阶段：从帧缓存到 vkCmd

> ⚠ **T3i 之后的提交分两路**（未接管批走 CPU 账 `DrawMeshTasksIndirect`；接管批按切片走
> `DrawMeshTasksIndirectCount` + GPU 计数缓冲），现状见 `doc/render-flow-cull-sort-drawcall.md` §5。

`PrimitiveRenderSystem::OnRender`（`src/ecs/support/primitive/PrimitiveRenderSystem.cpp:39-94`）：从 `cache.materialBatches` 收集非空批 → 按 `MaterialBatch::key` 排序（:60-65）→ 跳过 `pipeline->GetOverlay()` 的批（:72-73，交给 Overlay 系统）→ 逐个 `renderer->Render(cmdBuffer, draw_batches, count, transform_buffer, batch, context->GetRenderContext(), context->GetActiveCameraRow())`（:86-92）。批次内动作见配套文档 `doc/simple-sphere-ecs-render-chain.md` §5。

### 7.6 描述符现状（BDA 终态）

| 项 | 现状 |
|---|---|
| 描述符集 | **只有 1 个**：**Bindless(0)**（纹理数组 + sampler 数组 + cube 数组）。**Scene 集与 `enum class SceneBinding` 已随 S3 整体退场**——相机 / 调色板 / 全局地址表 / sky / viewport / shadow 全部改走 BDA（地址进 `GlobalAddresses` 表，表基址经 `pc_root.addr_global_addresses`）。真源 `inc/hgl/graph/contracts/DescriptorSetTypeDef.h:9-23`（集号收敛为 Bindless=0） |
| per-material / per-object / per-draw 描述符集 | **已退役**：`PerObject/Material/Vertex` 集随 BDA 化删除（`inc/hgl/graph/contracts/DescriptorSetTypeDef.h:55-60` 注释明示）；`MaterialBind` 之类的绑定动作 0 命中 |
| 绑定点 | `GraphicsContext::BindGlobalDescriptorSets(cmd, layout)`（`inc/hgl/scene/vulkan/GraphicsContext.h:140`，compute 版 :143）：唯一集合 Bindless 由 `BindlessTextureManager` 维护。`RenderSceneUBOSystem::ApplyResourceLayoutBindings`（`src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp:401-410`）**已无绑定可推**，只调 `SyncGlobalAddressesTable()`（:169-194，把每帧会变的渲染项 / 绘制项地址刷进 `GlobalAddresses` 表） |
| 材质行 / 纹理引用行的载体 | `GlobalSSBOBufferRegistry`（`ActiveRowPool` 行池，`inc/hgl/scene/module/GlobalSSBOBufferRegistry.h:88`）+ `MaterialTextureReferencePool`（每 (definition, layout) 一池，`inc/hgl/scene/module/MaterialTextureReferencePool.h:49-128`） |
| 行寻址 | `payload_index`（→ 全局池行号）/ `texture_reference_index`（→ 纹理引用池行号），经 `pc_root.addr_mtl_data_addrs` 行表 + `pc_root.addr_texture_references` 基址 BDA 解引用（`src/ShaderGen/compile/MaterialShaderEmitter.cpp:291-325`） |
| 地址载体 | ① `GlobalAddresses` **SSBO**（**无绑定无集**；按 `HGL_FRAME_SLOT_TOTAL` 帧槽 × 128B 步长分份，基址经 `pc_root.addr_global_addresses` 下发；池基址等长期地址启动写一次，渲染项 / 绘制项两字段每帧同步，`inc/hgl/scene/ubo/GlobalAddresses.h:11-57`）② `RootAddresses` push constant（**80B**，每 MaterialBatch 一次；首字段 `addr_global_addresses`，末位 `camera_row` + `_pad_camera`，`inc/hgl/mtl/ShaderBufferSources.h:267-336`、`inc/hgl/scene/RootAddressPush.h:31-75`） |
| 顶点路径 | mesh shader（`vkCmdDrawMeshTasksIndirectEXT`）是唯一路径；**无 `vkCmdBindVertexBuffers` / `vkCmdBindIndexBuffer` / vertex input state**（全仓 0 命中） |

---

## 8. ECS 与 GPU 的接口面（谁写哪块 GPU 数据）

| GPU 数据 | 写入者（ECS 侧） | 载体 |
|---|---|---|
| L2W 矩阵（静态段 + movable ring 段） | `TransformSystem::SubmitTransformUpdates`（tick 系统，渲染前被图调用） | `TransformAssignmentBuffer`（`src/ecs/support/transform/TransformAssignmentBuffer.cpp`，`GetTransformDataBuffer()` `inc/hgl/ecs/support/transform/TransformAssignmentBuffer.h:73`） |
| 实体 4-ID 表（世界私有；按 `EntityID.index` 直索引、按 pass 分半） | `RenderPrimitiveCollectSystem`（**唯一发布点**：collect 的「几何行成立 ⇒ 本项进批」判据块内 `SetRenderIDs`） | `EntityRenderIDTable`（`inc/hgl/ecs/support/storage/EntityRenderIDTable.h`；地址 `WorldAddresses::addr_entity_render_ids`） |
| L2W 索引行 / `MaterialInstanceAddresses` 行 | `PrimitiveBatchPipeline::WriteBatchIndexRows`（RenderBatch 相位） | `MaterialBatch::l2w_index_buffer` / `material_data_index_rows_buffer` |
| `MeshDrawCommand` 行（geometry_id + first_instance）+ mesh 间接命令 | `PrimitiveBatchPipeline::WriteMeshDrawCommands` | `MaterialBatch::mesh_draw_params_buffer` / `icb_mesh_tasks` |
| 几何参数行（112B `MeshDrawParams`，含全部顶点流 BDA 地址） | **几何创建期**：`Geometry::RegisterMeshDrawParams`（由 `GeometryCreater::Create()` 自动调用） | `GlobalSSBOBufferRegistry` 的 `MeshDrawParams` 池，按 `geometry_id` 索引 |
| 材质参数行（`PBRSurfaceRow` …） | 作者侧 `GlobalSSBODataAccessor::Write`；地址由 RPCS `MaterializeRecipeRowsForPrimitive` 解析 | `GlobalSSBOBufferRegistry` 的 `ActiveRowPool` |
| 纹理引用行（`uvec2` handle/layer） | RPCS 材质化（`AcquireMaterialTextureConfiguration` / `WriteMaterialTextureConfiguration`） | `MaterialTextureReferencePool`（按 definition 一池） |
| CameraInfo / SkyInfo / ViewportInfo | 相机：**每个相机组件自持** `local_camera_info`，`CameraSystem::PublishCamera(Rows)` 在 pass 设置阶段 / `RenderTo` 写**世界表相机行**（C1-5 之前的 `CommitCameraUBO` 写世界共享载体已删）；~~sky：**按世界**取址（`ECSContext::GetEnvProfileID()` → `EnvironmentManager::GetSkyAddress`，单份 buffer）由 `ECSContext::SyncWorldAddresses` 写**世界表** `addr_sky`~~（**2026-10-07：`SkyInfo` / `addr_sky` 已整删**，外观标量搬成 `sky_atmosphere.glsl` 常量 ⇒ 无 sky 地址可发布）；**影子数据：世界私有**（T6b/P4）——CPU 权威 `ECSContext::shadow_info`、世界私有缓冲按帧槽各一份（`InitializeShadowInfoTable`）、地址 `addr_shadow` = 基址 + 帧槽 × `sizeof(ShadowInfo)`、设备写入点 = `ECSContext::CommitShadowInfo`（写本世界帧 RT 的当前槽）；**ambient_env（IBL 句柄）自 T1 起独立成段**（`AmbientEnvInfo` / `addr_ambient_env`，`ambient_env` 宏）（C2；旧的 `RenderSceneUBOSystem::ResolveSkyUBO/ResolveShadowUBO` + registry `SetSkyAddress/SetShadowAddress` 已整删；profile 侧 `GetShadowAddress` 亦已随 P4 删除）；viewport：`ViewUBOCommitSystem` → `RenderSceneUBOSystem::CommitViewportUBO`（仍全局表 `addr_viewport`） | **无描述符集**：相机经 `CameraInfoBufferRef(...).cameras[pc_root.camera_row]` 读（`ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl:149`），sky / shadow / viewport 经 `world_addresses` / `global_addresses` 表内地址解引用（`sky`/`shadow` 宏 C2 起读世界表）。相机行、sky / shadow、世界私有各列地址**随世界**（世界表 `WorldAddresses`，C1/C2 落地；**viewport 保持全局**） |
| 脏 buffer 的 GPU 传输 + barrier | `RenderBufferUploadSystem::Update`（先同步世界行表族（实体行 / 实体 4-ID 表等），再遍历 `device->GetGPUBufferRegistry()`） | `IGPUBuffer::CopyToDevice` + `MemoryBarrier2`（`src/ecs/systems/render/buffer/RenderBufferUploadSystem.cpp:46-56,135-148`） |
| swapchain 图获取 / 提交 | `SwapchainNextImageSystem`（帧首）/ `SwapchainSubmitSystem`（帧尾） | `SwapchainRenderTarget::NextFrame/Submit` |

---

## 9. 帧缓存与生命周期

### 实体及关联数据的所有权和同步通知

`ECSCoreContext` 协调实体和组件生命周期；`EntityManager` 管理槽位和 generation，组件池拥有组件行，`WorldSpatialState` 拥有空间数据，`WorldRenderData` 拥有其材质及管线关联数据。实体仅持行号和非拥有 Core 指针，`GetContextAs<T>()` 用类型检查获取派生世界，纯 Core 世界不会被当成渲染世界。

销毁按有效 ID 标记实体、清理空间数据、卸载组件、清理渲染关联数据、销毁实体槽，再同步发布仅含 ID 的销毁事实。组件卸载期间运行期材质数据仍存活，关联数据清理完成前实体槽不会复用；Shutdown 复用逐实体销毁并保留槽 generation。观察者不拥有数据或执行必要清理，行刷新回调中的实体仅在回调期间有效；回调不得重入实体/组件生命周期或更换观察者。观察者由绑定方负责在自身销毁前注销。

空间域在变换成功创建或销毁时同步通知渲染侧，使主帧拓扑缓存失效；静态变换集合的修订仍由 TransformSystem 消费存储变更后推进。

渲染侧将变化映射到拓扑或动态事实；模型模板绑定变化使对应管线失效，部件掩码及其他逐帧动态字段仍由完整收集和快路径重发布。CPU 逻辑失效不意味着 GPU 资源立即释放，仍需遵守原有引用计数、帧槽及退休同步规则。

- `ECSContext::PrepareRenderPassSetup` 在每次主帧或离屏 pass 的 collect 之前推进并清空 `RenderFrameCache`；帧边界不依赖 Primitive 系统。Line 渲染缓冲按 `IRenderTarget::GetCurrentFrameIndex()` 分槽，每槽只在对应 RT 等待前次提交完成后复用。
- `GPUCullSystem` 的 gather、间接命令及可见计数输出在帧槽间共享：剔除与消费绘制必须提交到同一图形队列，且上一轮消费的绘制提交必须先于下一轮剔除提交。剔除前的 GPU 屏障等待此前访问，剔除后的屏障使写入对间接绘制及图形着色器可见；不能仅依赖队列提交顺序。该保守方案会限制跨帧流水线重叠。批标签和布局虽按帧槽分份，CPU 重写前仍须等待该槽上次剔除的 fence；命令缓冲重录使用同一等待。
- 交换链图像的获取信号量等待阶段与首次颜色布局转换的源阶段共用 `SemaphoreSubmit::SwapchainAcquireStage`；改变图像首次使用阶段时必须同时维护两者的执行依赖。
- 有桌面、支持所需 Vulkan 功能和 Khronos validation layer 的开发机可配置 `ULRE_ENABLE_GPU_SYNC_VALIDATION_TEST=ON`，编译 `GPUDrivenCull` 后运行 `ctest -R ^GPUCullSyncValidation$`：测试启用 synchronization validation，检查 120 帧实际接管绘制、验证层加载及同步/VUID 错误。
- `RenderFrameCache`（`inc/hgl/ecs/render/vulkan/Context.h:48-63`）：`renderItems`（`unique_ptr` 数组，每帧重建）、`materialBatches`（key→`MaterialBatch` 的 map，**跨帧保留对象**只 `Clear()` 内容）、`cameraInfo`、`renderableCount`；实例挂载在 `ECSContext::render_frame_cache`（`inc/hgl/ecs/render/vulkan/Context.h:128`），经 `GetRenderFrameCache()` 暴露。
- 跨帧存活的还有：`TransformAssignmentBuffer`（TransformSystem 持有）、`MaterialBatch` 的各类 buffer（`Ensure*` 按 pow2 扩容）、行池（`GlobalSSBOBufferRegistry` / `MaterialTextureReferencePool` 持有）。（另两个 4-ID 存储已随 2026-10-14 整族删除，见文首订正。）
- 非拥有关系要小心：`MaterialBatch::transform_buffer` 是 TransformSystem 的指针（`inc/hgl/ecs/core/render/MaterialBatch.h:78` 注释明示勿跨帧缓存系统指针）；`PrimitiveRenderItem` 持 `shared_ptr` 组件句柄（会延长组件寿命到当帧结束）。
- `frame_index`（`SetFrameIndex`，`src/ecs/render/vulkan/Context.cpp:1113-1124`）供 ring 分段；`render_submission_serial` 是**帧计数**（录制尾推进，非 GPU 完成凭据，R3-G 起禁止用于回收）；资源回收改用 `WorldRenderData/WorldRenderEnvironment::GetGraphicsSubmitSerial()`（主图形队列成功提交数）+ `IsGPUQuiescent()` 门（纹理引用池 retire 延迟 `MaterialTextureConfigurationRetireEpochDelay = 3u` 以成功提交数计，`inc/hgl/scene/module/MaterialTextureReferencePool.h`）。
- 活跃相机/可见性过滤：成员 `active_camera_id`（`inc/hgl/ecs/render/vulkan/Context.h:275`；读取口 `GetActiveCameraRow()` :520）与 `active_mobility_filter`（:471，`GetActiveMobilityFilter()`）由 `RenderTo` 的 pass 级设置在区间内覆盖，供 RPCS 与渲染器消费。⚠ **2026-10-10**：裸读成员槽号的 `GetActiveCameraID()` 已删除（零调用者）。

---

## 10. 可观测性

| 手段 | 位置 / 形态 |
|---|---|
| 组注册清单 | **`phasegraph` 通道门控**：`[PhaseGraph] Registered %zu system groups (total %zu)`（`src/ecs/core/render/PhaseGraph.cpp`）+ `SystemGroupRegistry::DebugPrint()` 全表；`[PhaseGraph]   active group: %s` 逐个活跃组（同文件） |
| 帧边界 / pass 执行日志 | **`phasegraph` 通道门控**：Frame Start/End、`Completed pass %zu`（`src/ecs/core/render/PhaseGraph.cpp`）与 phase range（`src/ecs/render/vulkan/ContextRender.cpp` 的 `RecordPreparedRenderPhaseRange`）。原为注释行，2026-11 起改为通道控制（Release 亦可开） |
| 系统级计时 | **`SystemProfiler` 已删除**（0 命中）。逐系统 `[ECS] Update/Render Begin|End` 日志也已注释（`src/ecs/render/vulkan/Context.cpp:824-868` 的 `RunSystemUpdate` / `RunRenderSystemsInRange`）——「某系统没跑」改由组开关 + 系统自身日志判断 |
| 材质/寻址诊断 | `ULRE_DEBUG.toml` 的 `channels.binding/batch/collect/text = true` 开启 `[ArenaTrace]`（`src/ecs/systems/render/collect/RenderPrimitiveCollectSystem.cpp:684/:735/:806`）；`[ArenaDebug]` 首次行表诊断由 `MaterialBatch::debug_blocks_logged` 控制（`inc/hgl/ecs/core/render/MaterialBatch.h:80`） |
| 渲染层一次性日志 | `[IndirectMeshDraw] mesh indirect flush engaged: first=%d count=%u`（`src/ecs/support/pipeline/PipelineMaterialRenderer.cpp:47-48`）；`[MaterialTextureReferencePool] created …`（`src/Scene/module/MaterialTextureReferencePool.cpp:82-89`）；`[LineStats] total=…`（`src/ecs/systems/render/collect/LineStatsSystem.cpp:34`）；`[SceneUBO] viewport addr=0x%llX 入表（全帧槽）`（`src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp:146`） |

---

## 11. SimpleSphere 的 ECS 映射

| 示例代码（`example/GettingStarted/SimpleSphere.cpp`） | ECS 对象 | 驱动者 | 产出 |
|---|---|---|---|
| `CreateEntity<Entity>("SphereEntity")`（:171） | Entity + EntityID | `Context::CreateEntity`（`inc/hgl/ecs/render/vulkan/Context.h:369`） | EntityManager 表项 |
| `CreateTransform(sphere_entity, Mobility::Movable)`（:173）+ `SetMobility(Mobility::Movable)`（:177） | **变换不是组件**：`TransformDataStorage` 的一行 | `ECSContext` 的变换槽申请（进 `movable_transforms` 名单） | movable_transforms 一项（L2W 走 movable ring） |
| `SetLocalPosition/Rotation` + 每帧 `Tick` 自转（:248-258） | 同上（版本 / mask 变化） | `TransformSystem::Update` → `SubmitTransformUpdates` | L2W 矩阵写入 movable ring 段 |
| `GetOrCreateGeometryData(sphere_entity)`（:180 / :184）+ `SetPrimitiveAsset(&sphere_asset)` | `GeometryData`（图元唯一标记） | 类型表组列 → 自动安装并打开 **"Primitive" 组** | 组激活 + 系统注册 |
| `GetOrCreateMaterialData(sphere_entity)`（:181）+ `SetTextureResource("base_color"/"normal"/"roughness")` + `SetDataResource(...)`（:186-192） | `MaterialData`（材质定义 + 具名纹理资源） | 解析 → `MaterialRuntimeTable` 行 | `MaterialRuntimeRow`（程序 + `data_index_row` + 材质行 + 纹理引用行） |
| `sphere_recipe`（Lit/PBR，:115-119） | 挂在 `PrimitiveAsset` 上 | `RenderPrimitiveCollectSystem` 解析 / 物化 | 材质运行期行（程序 + `data_index_row` + 材质行 GPU 地址 + 纹理引用行 GPU 地址） |
| `ecs_context->EnsureCameraSystem()`（:199）+ `CreateEntity<Entity>("MainCamera")`（:202）+ `AddComponent<CameraComponent>`（:203，`ControlMode::ViewModel`、`is_main_camera=true`、`matrix_dirty=true`） | CameraComponent | `CameraSystem` | `camera_id`（世界内相机槽号）→ 相机行（行号 = 槽号 × 帧槽总数 + slot）→ shader 经 `pc_root.camera_row` 读 |
| 球体几何（私有 VAB/IBO，`GeometryCreater::Create` @`src/Scene/geo/GeometryCreater.cpp:194`） | `GeometryData`（几何数据落 `MeshDrawParams` / `GeometryAABB` 行） | 装配期 `RenderPrimitiveCollectSystem` | `geometry_id`（全局 `MeshDrawParams` 行号）+ 行为 11 个 `addr_*` |

单实体场景下 ECS 的实际执行面：**1 个 Entity、2 个组件行**（`GeometryData` + `MaterialData`）+ **1 条变换行**（`CreateTransform`；变换不是组件类）、**1 个 MaterialBatch、1 个 DrawBatch、1 行 `MeshDrawCommand`、1 行材质地址、1 行纹理引用**——渲染层表现为 `[IndirectMeshDraw] mesh indirect flush engaged: first=0 count=1`。

---

## 12. 扩展点与雷区

1. **不要手写遍历顺序**：顺序 = `ExecutionPhase` + 显式依赖（`AddDependency<T>`，`inc/hgl/ecs/core/System.h:110-115`）+ 注册先后；想插到某系统前就加依赖，别改相位数值。
2. **Update 与 Render 是两套遍历**（§4.4）：`RenderCollect/RenderBatch/...` 阶段的工作写在 `Update()` 里，pass 内录命令写在 `Render()` 里；把录命令逻辑写进 `Update()` 会在 cmd buffer 未开时崩。
3. **`final` 封死的阶段基类**：要扩展 Collect/Build/Render 的行为，必须经对应 pipeline（`RenderPipelineBase` 虚函数）或新增阶段基类，不能直接 override。
4. **组开关是单向收敛的**：`CreateAdaptivePhaseGraph` 每帧按 `SceneStats` 推导组开关，组件计数归零即 `SetSystemGroupEnabled(group, false)` 关掉整组系统；因此「系统没跑」的第一嫌疑是**组里没有组件**（而不是系统没注册）。新增元素类型必须同时提供：组件（`GetSystemGroupName`）+ 组安装器（`DefaultSystems`）+ 相位区间可推导的系统。
5. **图构造依赖组元数据**：`EnsureSystemGroupsRegistered` 必须先于建图（`src/ecs/core/DefaultSystems.cpp:240` 已保证）；运行期新出现的元素类型会让 `MarkSceneStructureDirty` 生效，下一帧重建图时才真正换 pass 集合。
6. **帧缓存生命周期**：`cache.renderItems` 每帧重建（持有对象的是 `unique_ptr`），`materialBatches` 跨帧复用但每帧 `Clear()`——**不要跨帧缓存 `RenderItem*`**；`MaterialBatch::transform_buffer` 是非拥有指针。
7. **物化 epoch 语义**：共享行表被重写会让「本帧被跳过的 primitive」行号失效，因此 `materialize_epoch` 不匹配时必须重物化（RPCS `:1141-1216` 的预扫描就是为此）。改收集逻辑时保留这条不变量。
8. **静态/移动双通道**：`Mobility::Static` 的 GPU 写只在 `SubmitTransformUpdates` 里按需整批重写，`Movable` 每帧进 ring 段。把大量常驻对象设成 Movable 会每帧付出全量 ring 写代价。
   - **静态物体的写入是"罕见且有全局代价的事件"（D4/A′）**：静态 L2W 只在被判脏时算；任一次写入都会让**整段**静态矩阵重写 + A3 链失效**全部**静态级联缓存（当帧 4 级全量重绘），`MarkDirty` 还会连带标脏整棵子树。因此运行期写 Static 会打一条一次性告警（`[Transform] 运行期写入 Static transform（<setter>｜实体 '<名字>' id=…）`，`TransformAccessor::WarnStaticRuntimeWrite`，**每个变换行只报一次**），**搭建期（首次被渲染侧识别前）写入不告警**。
   - **会动的对象就迁到 Movable**：`SetMobility(Mobility::Movable)`（`TransformDataStorage` 的换边迁移，`ECSContext::MigrateTransform`）——不要在每帧里写一个 Static 物体；同值写也一样（判据是版本号，不做值比较）。
9. **`geometry_id == 0` 是「未注册」而不是「第 0 行」**：几何参数行 0 是预留零行（全 0 地址），shader 解引用不崩但什么都不画。`GeometryCreater::Create()` 会自动注册，私有构造路径要自己 `EnsureMeshDrawParams`。
10. **诊断开关**：`ULRE_DEBUG.toml` 的 `channels.binding/batch/collect/text`（材质/寻址）、`SystemGroupRegistry::DebugPrint`（组定义）+ `[PhaseGraph] active group`（谁在跑，需临时打开注释）、`[IndirectMeshDraw]`（合批是否生效）——排查「某系统没生效」按三层依次排除：组是否启用 → 系统是否注册/启用 → 相位是否被 pass 覆盖。

---

## 13. 基线后的新进展（以代码为准）

本节以现状为基线，逐条列本次校正涉及的「旧说法 → 现状 + 依据」。

### 13.1 执行阶段名与相位表

| 旧说法 | 现状 | 依据 |
|---|---|---|
| `RenderResourceSetup`（惰性一次性 GPU 资源） | 相位不存在 | `inc/hgl/ecs/core/System.h:22-48`；全仓 0 命中 |
| `RenderMaterialBind`（每实体材质/纹理绑定） | 相位不存在；材质/纹理经全局行池 + BDA，无 per-entity 绑定相位 | 同上；`src/ShaderGen/compile/MaterialShaderEmitter.cpp:291-325` |
| `RenderBeginFrame`（开 cmd、录帧 UBO） | 相位不存在。开 cmd buffer 是 `RenderSystemCore::BeginFrame()`（非 System），帧 UBO 写在 `RenderBufferCommit` | `src/ecs/systems/render/frame/RenderSystemCore.cpp:42`；`src/ecs/systems/render/buffer/ViewUBOCommitSystem.cpp:17-36` |
| `RenderPostProcess` | 相位不存在；pass 内只有 `RenderDrawSubmit` 与 `RenderDebug` | `inc/hgl/ecs/core/System.h:42-44` |
| 用数字指代相位（9/10/11/12/13/14/16） | 数字标签废弃。真实渲染段为 `RenderSwapchainNextImage(4)` → `RenderPreBeginFrame(5)` → `RenderCollect(6)` → `RenderBatch(7)` → `RenderBufferCommit(8)` → `RenderBufferUpload(9)` → `RenderFrameSync(10)` → `RenderDrawSubmit(11)` → `RenderDebug(12)` → `RenderStat(13)` → `RenderSubmit(14)` | `inc/hgl/ecs/core/System.h:22-48` |
| 「slice 0 的各 render phase」 | 切片表固定为五段，数量与活动组无关；活动组只驱动系统组 Enable | `src/ecs/core/render/PhaseGraph.cpp`（`kFixedSegments`） |

### 13.2 系统名 / 系统组名

| 旧说法 | 现状 | 依据 |
|---|---|---|
| `RenderFrameUBOSyncSystem` | 类型不存在（0 命中）。`RenderFrameSync` 相位上只有 `RenderSceneUBOSystem` | `src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp:99`；`inc/hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h:35-43` |
| `RenderDescriptorBindingSystem` | 已改名 `RenderSceneUBOSystem`（类注释保留改名记录） | `inc/hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h:35` |
| `BoundingBoxUpdateSystem` | 类型不存在（0 命中）。世界 AABB 由 `LineBoundsUpdateSystem`（线）与几何注册流程维护；`TransformSystem` 管 L2W | `src/ecs/systems/tick/LineBoundsUpdateSystem.cpp:13` |
| `SystemProfiler`（per-system / per-group 计时） | 类型不存在（0 命中），`componentCount` 组状态字段也随之删除 | 全仓 0 命中 |
| `RenderSystemGroup` / `RenderSystemGroupRegistry` / `ScopedGroupState`（旧别名） | 全部删除（0 命中）；只有 `SystemGroup` / `SystemGroupRegistry` | `inc/hgl/ecs/core/SystemGroup.h:28-89` |
| `SystemGroup{name, startPhase, endPhase, enabled}` | **`enabled` 字段已移除**：组开关是每世界状态，由 `CreateAdaptivePhaseGraph` 按 `SceneStats` 即时推导，不再存全局注册表 | `inc/hgl/ecs/core/SystemGroup.h:28-43,45-52`；`src/ecs/core/render/PhaseGraph.cpp:226-240` |
| `ScopedSystemGroupState` 临时开关 | 不存在（0 命中）；开关唯一入口 `SetSystemGroupEnabled(SystemGroupID, bool)` | `Context.h:1033`、`src/ecs/render/vulkan/Context.cpp:685,701` |
| `OnCreate` / `OnDependenciesReady`（System 生命周期） | 两个钩子都不存在（0 命中）。System 生命周期 = `Initialize / Update / Render / Shutdown`；`ECSContext::Initialize` 里直接按拓扑序调 `Initialize()` | `inc/hgl/ecs/core/System.h:75-84`；`src/ecs/render/vulkan/Context.cpp:136-151` |
| `Context::CreateChildEntity(parent, desc)` | API 不存在（0 命中）。层级走 `TransformAccessor::SetParent/AddChild/RemoveChild/GetParent`（底层 `TransformDataStorage`，**CSR 子表**）+ `CreateEntity<Entity>` + `CreateTransform(...)` | `inc/hgl/ecs/support/transform/TransformAccessor.h:96-100` |
| `DisableUnusedSystemGroups` / `CleanupSystemGroup` | 两个 API 都不存在（0 命中）。组关闭只发生在 `CreateAdaptivePhaseGraph` 与反注册计数归零路径 | `src/ecs/core/render/PhaseGraph.cpp:230-237`；`src/ecs/render/vulkan/Context.cpp:1154-1187` |
| `SystemOwnershipScope{GlobalShared,LocalIsolated,Auto}` × `ContextRole{RootShared,LocalSubWorld}` 及被拒计数器 | **全部不存在**（0 命中）。注册无权限门，只有 `RegisterSystem` 与 `EnsureSystem` 幂等包装 | `inc/hgl/ecs/render/vulkan/Context.h`；`src/ecs/core/DefaultSystems.cpp` |
| `RegisterTickSystemScoped` / `RegisterRenderSystemScoped` | 不存在（0 命中） | 同上 |
| `CameraSystem` 依赖 `InputSystem`、`TransformSystem` | 构造里依赖声明为空（仅一句注释）；顺序由相位 `TickInput < TickTransform < TickCamera` 保证。当前仓库显式依赖只有 4 条（LineBoundsUpdate→Transform、TextCollect→RenderPrimitiveCollect、TextSync→TextBuild、TextRender→PrimitiveRender） | `src/ecs/systems/tick/CameraSystem.cpp:219-232`；`grep AddDependency<` 命中 4 处 |
| `swapchain 提交系统依赖三个 RenderSystem` | `SwapchainSubmitSystem` 未声明显式依赖，靠相位 `RenderSubmit` 保证在三个 `RenderDrawSubmit` 系统之后 | `src/ecs/systems/render/frame/SwapchainSubmitSystem.cpp:14`；`grep AddDependency<` 无该文件 |
| `RenderSystemGroup` 里「把每个已注册系统组变成一段启用 pass：`CreateDefaultLinearGraph`」 | 线性图路径删除，只有 `CreateAdaptivePhaseGraph`；`use_adaptive_phase_graph` / `SetAdaptivePhaseGraphEnabled` 一并删除（0 命中） | `src/ecs/core/render/PhaseGraph.cpp:217-262`；`src/ecs/render/vulkan/Context.cpp:598-618` |

### 13.3 描述符 / 材质绑定 → 现载体

| 旧说法 | 现状 | 依据 |
|---|---|---|
| 「Scene UBO / Bindless 纹理两个集，首次绑一次」 | **作废（2026-09-28）**：Scene 集与 `enum class SceneBinding` 已整体退场，唯一集合 = **Bindless(0)**（`DescriptorSetTypeDef.h:9-23`）；`RenderSceneUBOSystem::ApplyResourceLayoutBindings` 已无绑定可推，只做 `SyncGlobalAddressesTable()`（`RenderSceneUBOSystem.cpp:401-410`），绑定由 `GraphicsContext::BindGlobalDescriptorSets` 做 | `inc/hgl/graph/contracts/DescriptorSetTypeDef.h:9-23`；`src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp:169-194,401-410`；`inc/hgl/scene/vulkan/GraphicsContext.h:140` |
| `MaterialSSBOBufferRegistry` 的 `ActiveRowPool` 写材质行 | 现载体 = `GlobalSSBOBufferRegistry`（`pools[GlobalSSBOTypeCount]`）+ `GlobalSSBODataAccessor`；容量来自 `kGlobalSSBOConfigs`（PBRSurface 1024×32B / MeshDrawParams 16384×112B / CameraInfo 64 行）；**注**：CameraInfo 64 行 = 过渡期的「全局 8 相机 × 8 帧槽」，相机是**世界级数据**，本轮改为**世界私有 16 槽 × 8 帧槽**（该 pool 配置项、全局相机号位图与全局 8 相机上限将删，`inc/hgl/scene/module/GlobalSSBOBufferRegistry.h:288-311`，批次 C1） | `inc/hgl/scene/module/GlobalSSBOBufferRegistry.h:31-61,88`；`src/Scene/module/GlobalSSBOBufferRegistry.cpp:13-20` |
| `MaterialTextureReferencePool`（按 definition 一池，uvec2 handle/layer） | 现为按 **(definition, layout)** 一池，行 0 预留零行，retire 走 `ReleaseDeferred`/`CollectRetired`，常量 `MaterialTextureConfigurationRetireEpochDelay = 3u` | `inc/hgl/scene/module/MaterialTextureReferencePool.h:15,40-47,102-110` |
| `MaterialSSBODataAccessor::Write` | `GlobalSSBODataAccessor::Write(row)` → `ActiveRowLease::Write` → `ActiveRowView::WriteAs` → `ActiveRowPool::CommitRow`（按行标脏） | `inc/hgl/vk/buffer/ActiveRowLease.h:157-166`；`inc/hgl/vk/buffer/ActiveRowView.h:174-188`；`src/Vulkan/buffer/ActiveRowPool.cpp:191-203` |
| `payload_address` / `texture_reference_address` | 字段改名 `payload_index` / `texture_reference_index`（行号语义） | `inc/hgl/mtl/ShaderBufferSources.h:129-140`；`src/ecs/support/pipeline/PrimitiveBatchPipeline.cpp:975-994` |
| `PBRSurfaceRowRef(...)`（凭地址直解引用） | 生成的宏形态为 `MTL_ROW(i) = PBRSurfaceRowRef(global_addresses.addr_pbr_surface + uint64(...values[i].payload_index) * 32)`；纹理侧 `MTL_TEX(i) = MaterialTextureReferencesRef(pc_root.addr_texture_references + uint64(...values[i].texture_reference_index) * 48)` | `src/ShaderGen/compile/MaterialShaderEmitter.cpp:291-297,322-325` |
| `pc_root` 7 张表 / 56B / 72B | **80B / 9×uint64 + 2×uint32**：首字段 `addr_global_addresses`，第二位 `addr_batch_mesh_draw_params`（本批 MeshDrawCommand 表），`addr_texture_references` 与文本三表齐备，末位 `camera_row` + `_pad_camera` | `inc/hgl/mtl/ShaderBufferSources.h:267-336`；`inc/hgl/scene/RootAddressPush.h:31-75` |
| `MeshDrawParams` 88B 按 DrawBatch 写行 | 几何参数行 112B（24B 头 + 11×uint64，几何创建期写一次，按 `geometry_id` 索引）+ 命令行 `MeshDrawCommand` 8B（`geometry_id` + `first_instance`，每 DrawBatch 一行，按 `gl_DrawID` 索引）；`MaterialBatch::mesh_draw_params_buffer` 现在装的是后者 | `inc/hgl/mtl/ShaderBufferSources.h:16-127`；`src/Scene/VKGeometry.cpp:112-176`；`src/ecs/support/pipeline/PrimitiveBatchPipeline.cpp:591-730`；`inc/hgl/ecs/core/render/MaterialBatch.h:55-56` |
| `camera_ubo_dirty`（相机 UBO 脏标记） | 字段不存在（0 命中）；**camera UBO 本身已于 C1-5 删除**（相机数据只存在于世界表相机行，`CameraComponent` 侧只有 `matrix_dirty` 决定是否重解算） | `inc/hgl/ecs/components/CameraComponent.h:85` |
| `worldPosition`（RenderItem 上的世界坐标缓存） | 字段不存在（0 命中）。`RenderItem` 只有 `distanceToCamera`（排序用）；世界坐标现取现算（`transform->GetWorldPosition()`） | `inc/hgl/ecs/core/render/RenderItem.h:40-44`；`src/ecs/systems/render/collect/RenderPrimitiveCollectSystem.cpp:1431-1432` | 【A6-d T3 已删除：接管恒开 ⇒ 该 CPU 序不再参与渲染；GPU 路径序 = 批内项序（收集序）/ 批间批号，见 `doc/future/entity-rows-gpu-cull-plan.md` §9 §三、§10】
| 材质行 `row_id` / `material_texture_*` 命名 | 材质运行期行现为 `MaterialRuntimeSlot`（`MaterialRuntimeTable`，行宽 **32 B 冻结**）+ 材质行 GPU 地址 + 纹理引用行（`MaterialData` 侧）—— `MaterialComponent` 已删 | `inc/hgl/ecs/support/material/MaterialRuntimeTable.h`；`inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h` |
| `RenderTo` / 离屏 pass 相关描述缺失 | 现有一等入口 `ECSContext::RenderTo(const TargetPassRequest&)`（+ `RenderTo(rt, clear, dt)` 便捷重载）与 `TargetPassRequest` / `RenderPassOptions` 结构；`PhaseSlice::renderTarget` 仍**未生效**（非当前 RT 只告警） | `inc/hgl/ecs/core/render/TargetPassRequest.h:31-64`；`src/ecs/render/vulkan/Context.cpp:445-557`；`inc/hgl/vk/VKCommandBuffer.h:116-125`；`inc/hgl/ecs/core/render/PhaseGraph.h:38-48` |
| `RenderFrameCache` 里 `componentCount` 与 profiler 组状态 | `RenderFrameCache`（`inc/hgl/ecs/render/vulkan/Context.h:48-63`）只有 `renderItems` / `materialBatches` / `cameraInfo` / `renderableCount`；`componentCount` 与 SystemProfiler 一并删除 | `inc/hgl/ecs/render/vulkan/Context.h:48-63`；全仓 0 命中 |
| 逐系统 `[ECS] Update/Render Begin|End` 日志、`[ECS RENDER] ===== Frame Start` | 均已注释掉；现存可观测面 = 组清单日志 + 各系统自身日志（§10） | `src/ecs/render/vulkan/Context.cpp:824-868`；`src/ecs/core/render/PhaseGraph.cpp:104-176` |
| 「Object 生命周期 `OnCreate/OnUpdate/OnDestroy`」「Tick 循环含每 Entity `OnUpdate()`」 | Object 无虚生命周期钩子；`ECSContext::Tick` 只跑 tick 系统 + `InputSystem::EndFrame()`，每帧全实体 × 全组件的 `OnUpdate` 虚分发已删除 | `inc/hgl/ecs/core/entity/Object.h:54-59`；`src/ecs/render/vulkan/Context.cpp:290-314` |
| `Context::RegisterDefaultEcsSystems`（Context 内部调用） | 改为应用框架显式调用：`src/App/Work/AppFramework.cpp:251` | `src/ecs/core/DefaultSystems.cpp:228-245` |
| `Context 构造时预分配 1000` + `RegisterComponentQueryBase` 注册三个基类 | 1000 仍然成立（`src/ecs/render/vulkan/Context.cpp:62`）；**查询基类机制已删**（0 命中）⇒ 图元枚举按 `GeometryData` 精确类型 | `src/ecs/render/vulkan/Context.cpp:60-68,124-125` |
| 组件版本机制 | **`Component` 基类与 `Component.h` 已删**（T2-c）：`version` + `change_mask` 现按承载者各一处 —— 变换在 `TransformDataStorage`（`GetVersion/GetChangeMask`，`TransformChange{Position,Rotation,Scale,Parent,WorldMatrix,Mobility}`）；组件侧各自声明（如 `TextComponent::TouchChange/ClearAllChanges`）；行头 `ComponentRow` 只有 `Entity*owner`（8 B） | `inc/hgl/ecs/support/transform/TransformDataStorage.h`；`inc/hgl/ecs/core/entity/ComponentRow.h`；`inc/hgl/ecs/components/TextComponent.h` |

**未能核实（本文未改动、未确认，勿引用本文作为其结论）**：

- `Component::version` 是否彻底移除：基类 `Component.h` 无该字段，但未逐一排查各派生组件是否自带同名成员，故 §5 只按基类现状描述。
- `PrimitiveOverlayRenderSystem` 与 `PrimitiveRenderSystem` 的 `GetOverlay()` 分流是否覆盖全部 overlay 场景，未逐一验证（仅核实接口点存在：`src/ecs/support/primitive/PrimitiveRenderSystem.cpp:18-24,72-73`）。
- 未实跑示例，§11 的最后一行数值（`first=0 count=1`）沿用旧基线观测，未在本基线复测。
