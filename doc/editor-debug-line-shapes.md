# Editor/Debug 原生线条几何体系统（DebugLineShape）

> 相关代码：
> - `inc/hgl/ecs/support/line/LineShapeTypes.h`、`LineShapeGenerator.h`
> - `src/ecs/support/line/LineShapeGenerator.cpp`
> - `inc/hgl/ecs/support/line/DebugLineShapeManager.h`
> - `src/ecs/support/line/DebugLineShapeManager.cpp`
> - `inc/hgl/ecs/support/line/DebugLineShapeSystems.h`
> - `src/ecs/support/line/DebugLineShapeSystems.cpp`
> - 示例：`example/Debug/RenderBoundBoxLineList.cpp`、`example/Debug/RenderDebugLineShapes.cpp`
> - 契约测试：`src/ecs/tests/TestLineShapeGenerator.cpp`、`TestDebugLineShapeContract.cpp`

## 1. 设计目标

Editor/Debug 场景常需要绘制大量参数化辅助线框：包围盒、圆角盒、球、胶囊、圆柱、聚光灯圆锥、摄像机与视锥等。它们的共同特征：

- 只在调试/编辑器使用；
- 不需要参与 ECS 的组件/实体体系（不产生 Entity、不占 Component 行、不写渲染组件数据）；
- 线宽恒 1px 实线，颜色用全局调色板（`color_palette`）索引；
- 需要方便地合并成一次绘制，避免为每个辅助形状建立 Geometry/PrimitiveAsset/MaterialData/LineQuad 实体链路。

因此本系统采用：

1. **纯 CPU 线段生成器**：参数化形状 -> 本地空间 `LineSegmentData{from, to, role}`；
2. **世界级 `DebugLineShapeManager`**：集中持有全部形状注册表、本地线段缓存、世界矩阵与颜色方案、单一 `LineBuffer` 与 GPU 管线；形状通过 `{index, generation}` 句柄管理；
3. **复用现有原生线渲染链**：`VertexPaletteLines` 材质领域 + `linelist_128.mesh`（`layout(lines)`，1px 原生线）+ `MakeLineMeshConfig()`；全部形状的线段合并进一个 `LineBuffer`，单次 `vkCmdDrawMeshTasksEXT` 绘制；
4. **不创建 Entity/Component**：形状增删改查全部在管理器内存中进行，GPU 资源按需初始化；无任何活动形状时不初始化材质/管线/缓冲（空集零成本）。

## 2. 为什么不按形状拆 shader / 不用 TaskShader

- 引擎通用材质线管线的 Task 阶段只服务于 meshlet 路径（`use_meshlet_task_pipeline` → `topology/meshlet.task`）；普通 `LineList` 材质管线只有 Mesh + Fragment。为调试线框引入 TaskShader 需要扩展 shader 装配/管线创建/测试链路，收益仅是调试形状分支。
- 形状分支在 CPU 生成器中是一段纯逻辑，零 GPU 风险；在 MeshShader 中按 shape type 分支则需要为每种形状维护固定参数结构、单 dispatch 混合形状的段号映射/前缀和，以及按形状拆管线带来的 draw call 增长。
- 调试形状数量级（数十~数百）下 CPU 生成成本很小：圆角盒约 168 段、球约 160 段、视锥约 12 段；且本地线段仅在参数变化时重建，无变化时跳过顶点重写，只提交 draw。
- 未来若出现明确瓶颈（例如上千个高细分动态形状），可为热点形状增加独立的 GPU 程序化后端；当前不引入。

## 3. 形状与生成器

纯 CPU 生成器位于 `LineShapeGenerator`，无 GPU/ECS 依赖、确定性输出：

| 形状 | 参数 | 生成内容 |
|---|---|---|
| `Box` | `size` | 8 角点、12 条边 |
| `Axis` | `length` | X/Y/Z 三条线段（AxisX/AxisY/AxisZ 角色） |
| `RoundedBox` | `size`、`edge_radius`、`arc_segments` | 6 个外表面圆角矩形轮廓（直边 + 4 个 1/4 圆弧）；半径夹取，半径 <= epsilon 退化为 Box |
| `RoundedSphere` | `radius`、`segments`、`latitude_rings` | 3 个正交大圆 + 可选纬线环 |
| `Capsule` | `radius`、`half_height`、`segments`、`meridians` | 上下圆环 + 竖线母线 + 两端半球弧 |
| `Cylinder` | `radius`、`half_height`、`segments`、`vertical_lines` | 上下圆环 + 竖线母线 |
| `SpotlightCone` | `radius`、`height`、`segments`、`ray_count`、`include_axis` | 基圆环 + 顶点到基圆母线 + 可选轴线（局部朝向 -Z，顶点在 +Z） |
| `CameraFrustum` | `fov_y_degrees`、`aspect`、`near_plane`、`far_plane` | 近/远矩形 8 边 + 4 条侧棱（相机局部空间朝向 -Z） |
| `Camera` | 视锥参数 + `body_size` | 视锥 + 相机原点到近平面四角的锥体 + 机身盒 |
| `Compound` | `compound_parts[最多 8]`（子形状参数 + 局部矩阵） | 合并多个子形状；不允许嵌套 Compound |

参数校验：尺寸/半径/高度必须为正有限值，非法 FOV / far<=near / 空或超量 Compound 返回 `false` 并清空输出；细分段数在生成器内做上界夹取（例如球/圆柱 segments 夹在 8..256）。

颜色角色 `LineColorRole`：`Primary / Secondary / AxisX / AxisY / AxisZ / Accent`；每个形状实例的 `LineColorScheme` 把角色映射到 `color_palette` 索引（默认：主色 GoldenYellow、辅色 LightGray、坐标轴红/绿/蓝、强调 Cyan）。

## 4. DebugLineShapeManager

### 4.1 API 摘要

```cpp
LineShapeHandle CreateShape(const LineShapeDesc& desc,
                            const LineColorScheme& colors = {},
                            const math::Matrix4f& world_matrix = math::Matrix4f(1.0f));
bool UpdateShape(LineShapeHandle, const LineShapeDesc&);       // 参数变化时重建本地线段
bool SetWorldMatrix(LineShapeHandle, const math::Matrix4f&);   // 矩阵变化时标脏重写缓冲
bool SetColorScheme(LineShapeHandle, const LineColorScheme&);
bool SetVisible(LineShapeHandle, bool);
void DestroyShape(LineShapeHandle);
void Clear();
uint32_t GetShapeCount() const;
uint32_t GetTotalLineCount() const;
```

获取入口：`DebugLineShapeManager *GetDebugLineShapeManager(ECSContext*)`（内部从 `PipelineRegistry().Get("DebugLineShape")` 取得）。

### 4.2 句柄与生命周期

- `LineShapeHandle{index, generation}`；槽位销毁后保留在池中，下一次创建复用槽位时 `generation` 单调递增（用管理器的 `next_generation_`），旧句柄必然失效；`Clear()` 后旧句柄同样失效。
- 管理器随世界创建/注册，世界关闭时 `Shutdown()` 释放 `LineBuffer`（等待 GPU 静默）与材质引用；重复注册检查按 `PipelineRegistry().Get(kName)` 幂等。

### 4.3 数据流与缓存

- 创建/更新形状时调用 `BuildLineShape()` 生成并缓存本地线段（`ShapeEntry::local_geometry`），参数未变不重复生成。
- 任何影响输出的操作（创建、更新、世界矩阵变化、颜色变化、可见性变化、销毁、清空）置 `buffer_dirty_`。
- `RunBuild()`：
  1. 统计活动且可见形状的总线段数并检查 `kSimpleLineMaxLines` 上限；空集或全隐藏时 `total_line_count_=0`、不初始化 GPU；
  2. 首次有内容时 `Initialize()`：创建 `VertexPaletteLines` 材质程序（`ForwardUnlit`）、`MakeLineMeshConfig()`；
  3. 按 `LineBufferCommon` 的有界退休策略释放过期旧三元组，容量不足时 `EnsureCapacity`（粒度 `LINES_GRANULE=1024` 线段，先建候选再替换，旧三元组挂退休表）；
  4. 若 `buffer_dirty_` 或未就绪：重置缓冲游标，遍历可见形状，把本地线段用 `world_matrix` 变换到世界空间，写入 Position/Color(R8 调色板索引)/TransformID(恒 0) 流；`TransformID` 恒 0 依赖 `l2w.mats[0]` 为单位阵（与 SimpleLine 无 Transform 分支同约定）；
  5. 写 `MeshDrawParams` 行（`is_indexed=0`、`vertex_count = line_count*2`、三个 VAB BDA 地址）与 `MeshDrawCommand{geometry_id, first_instance=0}`；
  6. `draw_ready = build_ok && params_row_ok && command_ok`；任一失败跳过本帧绘制并保留重试脏标记。
- 若 `buffer_dirty_==false` 且 `draw_ready` 且线段数未变：跳过顶点重写与参数行更新，只进入绘制阶段。
- `Render(cmd)`：
  - 空帧/未初始化/材质缺失/阴影卡层 pass/无颜色附件 pass 早退；
  - 当前 `RenderPass` 变化时按 `material_` 重建/获取管线并登记 `pipeline_handle_`；
  - 登记管线 Read 用途，`BindPipeline` + `ApplyPipelineState` + 全局描述符集绑定；
  - `PushRootAddresses` 下发 global addresses、world addresses、`mesh_draw_params`、L2W buffer、camera row；
  - `LineBuffer::Draw(cmd, maxComputeWorkGroupCount[0])`：检查 `draw_ready`，用 `detail::ComputeSimpleLineDispatchPlan` 校验组数并取得 `group_count`，登记几何 VAB 与 `mesh_draw_params` 的 Read 用途，最后 `DrawMeshTasks(group_count)`。

### 4.4 薄代理系统与相位

| 系统 | 相位 | 职责 |
|---|---|---|
| `DebugLineShapeBuildSystem` | `RenderBatch` | `Update()` 调用 `DebugLineShapeManager::RunBuild()` |
| `DebugLineShapeRenderSystem` | `RenderDrawSubmit` | `Render(cmd)` 调用 `DebugLineShapeManager::Render(cmd)` |

- 两个系统**不调用 `SetRenderElementType`**，不挂到组件驱动的系统组，因此不会被“场景无组件就禁用组”的逻辑关闭；空形状集由管理器早退。
- 注册位置：`src/ecs/core/DefaultSystems.cpp::EnsureCoreEcsSystems()`（与 Instance/Particle 管线同级的始终启用路径）。Release/发行包可按构建开关决定是否注册（当前代码在通用路径中注册，管理器无形状时零 GPU 初始化）。

## 5. 示例与对照

### 5.1 `RenderBoundBoxLineList`（新示例）

- 复制 `RenderBoundBox.cpp` 的场景（12 个内建网格、圆周布局、相机、ViewModel、自检结构），**旧 `RenderBoundBox.cpp` 保持原样**（LineQuad 旧路径）。
- 普通网格继续使用 `RenderBoundBox.Solid` 配方与 `render_bound_box.material_data` 的 Solid 行。
- 包围盒不再创建 `BBox_*` 实体/组件/线框材质；在 `InitBoundingBoxShapes()` 中读取每个网格的 `GetLocalAABB`，通过 `DebugLineShapeManager::CreateShape(MakeBoxShapeDesc(size), LineColorScheme{}, mesh_world * translate(center))` 注册 12 个 Box 形状（Primary = GoldenYellow 调色板色）。
- 自检 `RBBLL_SELFCHECK=1`（从仓库根运行）：验证 `GetShapeCount()==12`、`DrawReady`、`GetTotalLineCount()==144`；帧内回读颜色目标，要求存在 GoldenYellow 像素（容差 `SELFCHECK_BBOX_TOLERANCE`）与非清屏像素占比；连续 3 帧 FNV1a 哈希一致后 `PASS` 退出 0。

### 5.2 `RenderDebugLineShapes`（展示示例）

- 场景摆放 9 种形状（Box、Axis、RoundedBox、RoundedSphere、Capsule、Cylinder、SpotlightCone、Camera、Compound），使用不同调色板颜色与旋转/平移矩阵；
- 自检 `DLS_SELFCHECK=1`：验证 `shape_count==9`、`line_count>0`、`draw_ready`、回读非清屏像素阈值与连续 3 帧哈希稳定后 `PASS`。

### 5.3 与旧 `RenderBoundBox` 对比

| | 旧 `RenderBoundBox` | 新 `RenderBoundBoxLineList` |
|---|---|---|
| 包围盒表示 | 每个盒子一个 Entity + GeometryData + MaterialData + `geo:builtin:bounding_box` + Wire 配方 + `PrimitiveType::Lines` | `DebugLineShapeManager` 内的 Box 形状句柄，无 Entity/Component/材质行 |
| 图元发射 | `MeshShaderMode::LineQuad`（线段扩成 2 三角形） | `MeshShaderMode::LineList`（`layout(lines)` 原生 1px 线） |
| 颜色来源 | 材质数据行 `EmissiveSurfaceRow.color`（行 5） | 调色板 `color_palette[LineColorScheme::Primary]` |
| 合并度 | 各盒子独立实体/材质批 | 12 个盒子合并进单个 LineBuffer、一次 dispatch |
| 线框几何 | 内建索引盒（8 顶点/24 索引）经 LineQuad | 每次生成的 12 条线段直接写入 LineList VAB |

## 6. 测试矩阵

- `TestLineShapeGenerator`（纯 CPU）：各形状段数、包围范围、颜色角色、确定性、非法/退化参数、Compound 子局部矩阵。
- `TestDebugLineShapeContract`（纯 CPU）：句柄 generation/槽位复用/Clear 失效、非法参数拒绝、无 Entity/Component/无 TaskShader 源码契约、复用 `VertexPaletteLines`/`MakeLineMeshConfig`/`ComputeSimpleLineDispatchPlan`、`draw_ready` 门禁、相位与不设 RenderElementType、注册位置。
- `TestSimpleLineContract`：既有 SimpleLine 契约仍通过。
- 真机自检：`RBBLL_SELFCHECK=1 RenderBoundBoxLineList`、`DLS_SELFCHECK=1 RenderDebugLineShapes`、旧 `RenderBoundBox` 回归。

## 7. 已知边界与后续方向

- 当前单 buffer 单 dispatch；线段总数上限 `kSimpleLineMaxLines`（0x7FFFFFFF），组数上限由设备 `maxComputeWorkGroupCount[0]` 校验，超限时跳过本帧并报错。
- 当前沿用 `MakeLineMeshConfig()`（双面 + 深度 test/write，主场景渲染相位）；如果 Editor 后续需要 X-Ray/置顶绘制，可在管理器增加深度模式选项并切换管线配置/相位。
- 无量线宽/虚线/点标记能力（顶点 ABI 无 Size 流，恒 1px 实线）。
- 每个形状的世界矩阵由调用方提供/更新（管理器不依赖 Entity/Transform 表）；若需直接跟随实体变换，可由上层编辑器在对象移动时调用 `SetWorldMatrix()` 或加辅助函数读取实体 Transform。
- 未来若性能证据表明 CPU 生成/上传成为瓶颈，可对热点形状增加 GPU 程序化 MeshShader 后端；当前仍坚持 CPU 生成 + 复用原生 LineList 管线。
