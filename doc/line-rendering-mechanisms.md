# 线条渲染机制与契约（RenderBoundBox / SimpleLineRender）

> 入口示例：`example/DebugDraw/RenderBoundBox.cpp`（LineQuad 三角化线框）与
> `example/Geometry/SimpleLineRender.cpp`（LineList 原生线图元）。
> 相关契约测试：`src/ecs/tests/TestSimpleLineContract.cpp`。
> Editor/Debug 辅助线框（无 Entity/Component 的 `DebugLineShapeManager`）见
> `doc/editor-debug-line-shapes.md` 与 `example/DebugDraw/RenderBoundBoxLineList.cpp` /
> `example/DebugDraw/RenderDebugLineShapes.cpp`。

## 1. 两条线管线总览

| | RenderBoundBox（材质路径） | SimpleLineRender（专用管线） |
|---|---|---|
| 数据入口 | `GeometryData` + `PrimitiveAsset` + `MaterialData` | `SimpleLinesComponent` |
| 几何来源 | 内建 `geo:builtin:bounding_box`（8 顶点 / 24 索引） | `SimpleLineRenderPipeline` 的 CPU 动态 `LineBuffer` |
| 图元发射 | `MeshShaderMode::LineQuad`：每段扩成 2 个三角形 | `MeshShaderMode::LineList`：每段发射 1 个 `layout(lines)` 原生线图元 |
| 光栅化 | 屏幕空间 quads，可加宽（本示例默认 1px） | 与经典 `VK_PRIMITIVE_TOPOLOGY_LINE_LIST` 逐像素一致，恒 1px |
| 颜色来源 | 实体材质数据行 `EmissiveSurfaceRow.color` | 顶点流 `Color(R8_UINT)` → `color_palette` 查表 |
| 变换来源 | 实体 `Transform` 层级 + 材质实例 | 顶点流 `TransformID(R32_UINT)` → `l2w.mats[id]` |
| 组织方式 | 每实体独立 batch / cull / 材质实例 | 全场景收集 → 单 buffer → 单次 `vkCmdDrawMeshTasks` |
| 管线归属 | 通用 ECS 材质管线 | 专用 `SimpleLineRenderPipeline` |
| 并行管线 | `LineRenderPipeline`（`LinesComponent`，LineQuad + Size 宽度流） | 与 `LineRenderPipeline` 平行共存，共用 `"Line"` 系统组开关 |

## 2. RenderBoundBox：`PrimitiveType::Lines` → LineQuad

### 2.1 示例侧
- 材质数据块 `mtldata:pack(ShaderLibrary):asset/material_data/render_bound_box`：16 行
  `EmissiveSurface`（每行 `vec4 color`，16B）；`InitMaterialForDBS()` 用
  `RowOffset(i)` 展开 16 个连续行号。
- 配方：`RenderBoundBox.Solid`（`domain = DebugNormal`）、`RenderBoundBox.Wire`（`domain = UnlitSolid`）；
  默认 `material_ssbo_binding` 指向第 0 行。
- 网格几何走共享顶点池 `mesh_vdm`（Position + Normal）；包围盒几何用
  `GetGeometry("geo:builtin:bounding_box", &bbox_format)`，`bbox_format` 仅含 Position（`VF_V3F`）。
- `bbox_asset = PrimitiveAsset(bbox_geometry, &wire_recipe, PrimitiveType::Lines)`：
  **图元类型在 `PrimitiveAsset` 上，不在 `Geometry` 上**。
- 每个网格实体创建子实体 `BBox_i`（`SetParent(mesh transform)`）：
  - 局部变换由父网格的局部 AABB（`GeometryData::GetLocalAABB`）与包围盒几何自身 AABB 计算：
    `scale = size / unit_size`、`localPos = center - unit_center * scale`；
    对当前单位盒 `[-0.5, +0.5]³`，等价于 `scale = size`、`localPos = center`，但不再硬编码该假设。
  - 材质行使用 `wire.material_data_ssbo_accessors[BOUND_BOX_COLOR_ROW]`（`BOUND_BOX_COLOR_ROW = 5`，
    与 `render_bound_box.material_data.toml` 第 6 行一致）。
- 自检 `RBB_SELFCHECK=1`：
  - 校验每个包围盒实体的 `program->GetPrimitiveType() == PrimitiveType::Lines`；
  - 帧内回读颜色目标（`ReadbackColorTarget`）：按格式（RGBA8/BGRA8/A2B10G10R10/A2R10G10B10，含 sRGB 适配）
    解码像素，要求存在接近包围盒颜色行 5 的像素（`SELFCHECK_BBOX_TOLERANCE`）且非清屏像素占比 ≥ 0.01%；
  - 连续 3 帧 FNV1a 哈希一致才 PASS。
  - `SetInFrameReadbackHook` 为一次性（执行后清除）；`Tick` 每帧 ≥ 8 时重挂，以完成 3 帧采样。

### 2.2 几何 `geo:builtin:bounding_box`
- `res/geo/presets/bounding_box.geo.toml`：`shape = "bounding_box"`、`ntb = "none"`。
- `src/Scene/InlineGeometry/AxisBoundingBoxSquareArray.cpp::CreateBoundingBox`：
  - 8 顶点（`±0.5` 立方体角）、24 索引（12 条线段：底面 4 + 顶面 4 + 竖边 4）；
  - `pc->Init("BoundingBox", 8, 24, IndexType::U32)`、`SetMeshletBuildEnabled(false)`；
  - `WriteVertexAttribBuffer(Position, VF_V3F, points)` + `WriteIBO`；
  - `CreateWithAABB(-0.5, +0.5)` 写入 `Geometry::GetBoundingVolumes().aabb`。

### 2.3 管线与着色器
- 收集阶段 `RenderCollectInternal::GetPrimitiveProgramBuildInputs` 从 `PrimitiveAsset` 取
  `primitive_type` 与几何顶点格式。
- `MaterialProgramAssembler` 分派：
  - `definition.mesh_shader_mode == LineList` 优先；
  - 否则 `primitive_type == Lines` → `MeshShaderMode::LineQuad`，
    `mesh_max_invocations = kMeshLineQuadMaxInvocations(64)`；
  - 其余走 `VertexPassthrough`。
- 固定主着色器 `ShaderLibrary/topology/linequad_256.mesh`：
  - `layout(local_size_x = 64) in;`
  - `layout(triangles, max_vertices = 256, max_primitives = 128) out;`
  - `WriteLineQuadVertexOutputs(base_vid)` 仅支持 `DataIndexID / Luminance / VertexColor`，
    编译期禁止 `WorldPosition / WorldNormal / UV0 / StyleID / FragDirection`。
- `ShaderLibrary/module/stage/line_quad_body.glsl`：
  - `total_elements = is_indexed ? index_count : vertex_count`，`total_lines = total_elements >> 1`
    （对 8 顶点 / 24 索引盒为 12 段；历史上按 `vertex_count >> 1` 算成 4 条线，属于回归点）；
  - 每线程处理 1 段：索引路径读 `sbo_vertex_index` 两端点，`LoadVertexData()` 后 `GetClipPos(GetLocalPos())`；
  - 屏幕空间垂直方向 `n_ndc = (-dir.y, dir.x)` 撑成 4 顶点 quad：
    `offset_ndc = n_ndc * (width_eff / viewport.viewport_resolution.y)`；
  - 线宽 `GetLineSize()`：未装载 `stream_size` 时默认 `(1,1)`，因此示例线框恒 1px；
  - `SetMeshOutputsEXT(lines_this_group*4, lines_this_group*2)`，饱和计算本组线段数。
- `VKRenderPass::CreatePipeline(recipe)`：`PrimitiveType::Lines` 强制 `cull_mode = None`
  （quad 绕序不固定，双面绘制）。
- `RenderBatchPipeline`：`batch_is_lines` → `topology = kBatchTopologyLines(1)`、
  `group_size = MeshDispatchGroupSize(true) = 64`；GPU 剔除脚本 `element_count >>= 1` 按段数派发。
- 颜色：`MaterialData::BuildResolvedRecipe` 用实体的 `data_resource` 覆盖配方默认绑定；
  `UnlitSolid` 的 `material_source_unlit.glsl` 经 `MTL_ROW(dataIndex)` 读 `EmissiveSurfaceRow.color`；
  `dataIndex` 来自 `fragDataIndexID`（LineQuad 写为 `gl_InstanceIndex`）。

### 2.4 重要契约
- `format_override` 编入几何资产身份（`GeometryAsset::MakeFormatOverrideSuffix`）；共享顶点池
  （`SharedCreaterScope`）激活时忽略 `format_override`，仍按 source 归并。
- `Lines` 的逻辑图元类型不代表 Vulkan 光栅拓扑：LineQuad 输出三角形。自检中的
  `GetPrimitiveType() == Lines` 仅证明走对了 shader 分派，不能替代像素判据。

## 3. SimpleLineRender：LineList 原生线图元

### 3.1 示例侧
- `DebugSimpleLines` 与三个 `create_fancy_group` 实体：`SimpleLinesComponent::AddLine(from, to, color_index)`
  追加线段；`color_index` 是调色板索引（R8_UINT）。
- 两个实体无 Transform（构建期 `transform_id = 0`，使用 `l2w.mats[0]` 单位矩阵），
  两个实体带 `Mobility::Movable` Transform，`Tick` 中更新旋转/缩放脉冲/轨道位置。
- 相机 ViewModel，`distance=16`、`yaw=45`、`pitch=-20`。

### 3.2 系统与管线注册
- `DefaultSystems` 的 `InstallLineGroup`：
  - `SimpleLineBoundsUpdateSystem`（`TickTransform`）：重算组件局部 AABB 并写入世界包围盒；
  - `SimpleLine` 三系统：`SimpleLineCollectSystem`（`RenderCollect`）、
    `SimpleLineBuildSystem`（`RenderBatch`）、`SimpleLineRenderSystem`（`RenderDrawSubmit`）；
  - `SimpleLineStatsSystem`。
- `RunCollect()` 开头若 `GetComponents<SimpleLinesComponent>` 为空，管线保持空闲，
  不初始化材质/PSO/GPU buffer。

### 3.3 初始化与材质
- 顶点 ABI（`CreateSimpleLineGeometryVertexFormat`）：
  `Position(R32G32B32_SFLOAT)` + `Color(R8_UINT)` + `TransformID(R32_UINT)`，**无 Size 流**。
- 配方 `domain = MaterialDomain::VertexPaletteLines`，`primitive_type = Lines`，`ForwardUnlit` profile。
- 领域契约（`src/MtlData/MaterialDomain.cpp`）：
  - 顶点语义 `Position | Color | TransformID`；
  - `mesh_shader_mode = MeshShaderMode::LineList`（优先于 `Lines → LineQuad`）；
  - `emit_vertex_color_from_palette = true`、`use_transform_id_attr = true`；
  - `material_private_data = PBRSurface`，但 `vertex_color.frag` 固定 `materialDataIndex = 0u`，实际不读材质行。
- `MaterialProgramAssembler` 对 `LineList` 锁死 `kMeshLineListMaxInvocations = 64`；
  `ResolveMeshModeTopology(LineList, 64)` = `max_vertices = 128, max_primitives = 64`，
  与 `linelist_128.mesh` 的 layout 字面量装配期逐位校验。
- 头文件 `static_assert`：`SimpleLineRenderPipeline::MESH_GROUP_SIZE == kMeshLineListMaxInvocations`，
  `LineRenderPipeline::MESH_GROUP_SIZE == kMeshLineQuadMaxInvocations`。
- 管线配置 `MakeLineMeshConfig()`：双面 + 深度 test/write；`VkPipeline` 按当前 `RenderPass` 懒创建，
  只含 shader stages/附件格式，可变状态走 `ApplyPipelineState` 动态下发。

### 3.4 每帧 CPU 流程
1. `PrepareFrame()`：以 `FrameCache().frame_serial` 去重；重置单槽 `line_buffers_[0]`；
   按“已证明完成”水位线 `FlushRetired`（`submit_serial + 3`，无凭据则 `UINT64_MAX` 挂起）。
2. `RunCollect()`：遍历组件；空线段跳过；实体可见性检查；按世界 AABB 视锥剔除
   （`Frustum::SphereIn(center, length(extent))`），通过者加入 `collected_`。
3. `RunBuild()`：
   - `transform_system->Update(0.0f)` + `SubmitTransformUpdates()` + `SyncTransformBinding()`，
     取 `dynamic_base`；避免 Tick 顺序导致 L2W 表或 `transform_id` 滞后；
   - 统计总线段数，上限 `detail::kSimpleLineMaxLines = 0x7FFFFFFF`（保证 `vertex_count = lines*2` 不溢出 `uint32`）；
   - `LineBuffer::EnsureCapacity()`：容量单位为**线段数（行，每行 2 顶点）**，粒度 `LINES_GRANULE = 1024`，
     至少翻倍；先建候选三元组（Geometry/GeometryDataBuffer/GeometryDrawRange）再替换，
     旧三元组走有界退休；
   - `transform_id` 约定（`TransformAssignmentBuffer.h`）：无 Transform = 0；
     Static = `kFirstObjectL2WSlot + slot`；Movable = `dynamic_base + slot`；
   - `AddSegment()` 每段写 2 个顶点（位置 from/to、颜色索引×2、TransformID×2），三流锁步回退；
     任一写入失败 ⇒ `build_ok = false`，整帧放弃构建派发；
   - 写 `MeshDrawParams` 行（`is_indexed=0`、`vertex_count = line_count*2`、
     `addr_position/addr_color/addr_transform_id` = VertexAttribBuffer BDA，其余写 null row 地址）
     与单行 `MeshDrawCommand{geometry_id, first_instance=0}`；
   - **就绪门禁** `draw_ready = build_ok && params_row_ok && command_ok`：
     `mesh_draw_params` 创建失败、`geometry_id == 0`、`MeshDrawParams` 行写失败、
     命令 Map 失败或 `AddSegment` 失败时，`Draw()` 直接跳过，绝不派发读取空/陈旧参数的网格任务。
4. `Render()`：跳过空帧/`card shadow layer`/无颜色附件 pass；当前 pass 变化时创建管线；
   登记管线 Read 用途；`BindPipeline` + `ApplyPipelineState` + 全局描述符集绑定；
   `PushRootAddresses` 下发 global/world addresses、`mesh_draw_params`、L2W、camera row；
   `LineBuffer::Draw(cmd, max_group_count_x)`：
   - 检查 `draw_ready` 与相关指针；
   - `ComputeSimpleLineDispatchPlan(line_count, 64, max_compute_work_group_count_x, plan)`：
     拒绝超过 `kSimpleLineMaxLines`、组数为 0、或 `group_count > maxComputeWorkGroupCount[0]` 的派发；
   - 登记几何 VertexAttribBuffer 与 `mesh_draw_params` 的 Read 用途；
   - `cmd->DrawMeshTasks(plan.group_count)`，`group_count = ceil(line_count / 64)`。

### 3.5 GPU 着色器
- `ShaderLibrary/topology/linelist_128.mesh`：
  - `layout(local_size_x = 64) in;`
  - `layout(lines, max_vertices = 128, max_primitives = 64) out;`
  - `WriteLineListVertexOutputs(base_vid)` 写 `fragVertexColor[base+0/1]`；
    编译期禁止请求 `WorldPosition / WorldNormal / UV0 / StyleID / FragDirection`。
- `ShaderLibrary/module/stage/line_list_body.glsl`：
  - 与 LineQuad 同口径取 `total_elements`、`total_lines = total_elements >> 1`；
  - 每线程 1 段 2 顶点：
    `gl_MeshVerticesEXT[base+0].gl_Position = GetClipPos(GetLocalPos())`（端点 A），
    端点 B 同理，`gl_PrimitiveLineIndicesEXT[local_invocation] = uvec2(base, base+1)`；
  - 不做屏幕空间撑宽，无 `Size` 顶点流，线宽恒 1px。
- 顶点解码：
  - 颜色 `stream_palette_index.glsl`：`ColorIndex` 从 R8 流解包（每 uint 打包 4 索引），
    `GetVertexColor() = unpackUnorm4x8(color_palette.color[ColorIndex])`；
  - 变换 `stream_transform_id.glsl`：`TransformID` 读自 `addr_transform_id` 流，
    `l2w.mats[TransformID]`；L2W 表地址经 `PushRootAddresses` 下发。
- 片段 `domain/vertex_color/vertex_color.frag`：白基色 × 顶点色，无 `fragDataIndexID`。
- Vulkan 原生线语义：mesh shader 管线中 `input_assembly.topology` 为占位值（被忽略），
  实际输出拓扑由 mesh shader 的 `layout(lines)` + `gl_PrimitiveLineIndicesEXT` 决定；
  光栅化线宽配置 `lineWidth = 1.0`，顶点 ABI 无宽度流。

## 4. 坑点与契约对照

| 坑点/契约 | 落地位置 |
|---|---|
| 图元类型位于 `PrimitiveAsset`，同一 bbox 几何给 `Triangles` 会走 `VertexPassthrough` | `PrimitiveAsset` + `RenderCollectInternal` + `MaterialProgramAssembler` |
| LineQuad 段数必须 `index_count >> 1`（24 索引 = 12 段，避免 8 顶点 >> 1 = 4 段回归） | `line_quad_body.glsl` / `line_list_body.glsl` |
| `format_override` 编入资产身份；共享顶点池忽略 override | `GeometryAssetRegistry::GetOrCreateFromSpec` |
| 内建 `bounding_box` 为单位盒 ±0.5；示例改为按几何实际 AABB 缩放/偏移 | `CreateBoundingBox` + `RenderBoundBox.cpp::InitBoundingBoxScene` |
| LineQuad 仅支持有限 varying（编译期 `#error`） | `linequad_256.mesh` / `linelist_128.mesh` |
| RenderBoundBox 自检不能只看逻辑图元类型，需像素/颜色/跨帧稳定性判据 | `RenderBoundBox.cpp::CheckWireframe` |
| 默认线宽 1px（`GetLineSize()=(1,1)`；SimpleLine 无 Size 流） | `line_quad_body.glsl` / `SimpleLineRenderPipeline` |
| 两条线管线平行共存（LineQuad 加宽 vs 原生 1px LineList） | `LineRenderPipeline` / `SimpleLineRenderPipeline` |
| `VertexPaletteLines` 的 `mesh_shader_mode = LineList` 优先于 `Lines → LineQuad` | `MaterialDomain.cpp` + `MaterialProgramAssembler` |
| 64 线程组 CPU/Shader 契约需编译期绑定 | 两个头文件的 `static_assert` + `TestSimpleLineContract` |
| 容量单位为线段数（行），每线段 2 顶点 | `LineBuffer::EnsureCapacity` / `AddSegment` / `line_list_body.glsl` |
| `transform_id` 约定与无 Transform = 0（L2W[0] identity） | `SimpleLineRenderPipeline::RunBuild` + `TransformAssignmentBuffer.h` |
| Color 为 R8 调色板索引而非 RGBA8 | `CreateSimpleLineGeometryVertexFormat` + `stream_palette_index.glsl` |
| 扩容/退休与用途登记失败不得继续绘制 | `EnsureCapacity` + `RecordGeometryReadUses` + `draw_ready` |
| 单 buffer / 单 dispatch 边界与派发上限 | `ComputeSimpleLineDispatchPlan` + `LineBuffer::Draw` |
| 示例禁用 STL 容器/字符串 | `RenderBoundBox.cpp` 改为 `ManagedArray` / `ValueArray` / `AnsiString` |

## 5. 后续候选（P2，不在本次范围）

- SimpleLine 的 GPU 剔除与大规模线集分片 dispatch（多组超过 `maxComputeWorkGroupCount[0]` 时的分段偏移方案）。
- 跨帧脏区缓存/增量上传，降低全量 CPU 拷贝成本。
- 可变线宽扩展（`Size` 流或屏幕空间加宽）。
- `Line` 与 `SimpleLine` 两套线管线的进一步整合或公共化。
