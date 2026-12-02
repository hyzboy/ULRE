# DebugView 支持非 Meshlet 几何与 GeometryID 像素交错网格方案及实施计划

- **状态**：方案与实施计划草案
- **相关模块**：`DebugViewPass`、`ShaderLibrary/topology`、`ShaderLibrary/module`、`ShaderMaterialData`
- **执行原则**：设计与计划文档，独立会话实施

---

## 1. 背景与目标

### 1.1 现状分析
当前引擎的 `DebugViewMode::MeshletID` 模式在包含 Meshlet 离线构建数据的模型上运行正常，能以 `meshlet_id % 256` 查调色板并着色输出各个 Meshlet 块。然而对于尚未生成 Meshlet 或无需 Meshlet 的普通 Direct 绘制模型（例如简单几何体、动态网格等），进入 DebugView 时无法正常显示。

### 1.2 目标
1. **完整覆盖**：使 DebugView 能同时兼容并正确渲染非 Meshlet 模型，避免非 Meshlet 模型在调试视图中隐形或被丢弃。
2. **多对象区分**：非 Meshlet 模型之间须能互相区分，直接以其 `GeometryID % 256` 从调色板获取基准色。
3. **视觉显著区分**：非 Meshlet 模型与 Meshlet 模型需有一眼可辨的视觉差异。采用屏幕空间像素交错网格（Screen-Space Checkerboard/Stipple）生成双色交替图案，既保留其基准色的可识别性，又通过点阵网格明确标识其“非 Meshlet”身份。

---

## 2. 根因分析与架构机理

### 2.1 DebugViewPass 管线硬编码
在 `src/ecs/support/debug/DebugViewPass.cpp` 的 `PrepareBatch()` 中：
```cpp
MaterialBuildRequest request{};
request.recipe = debug_recipe;
request.primitive_type = primitive_type;
request.geometry_vertex_format = format;
request.use_meshlet_task_pipeline = true; // <-- 硬编码强制使用 Task+Meshlet 管线
```
- **实际分路**：引擎在 `RenderBatchPipeline.cpp` 与 `GPUCullSystem.cpp` 中支持两种间接 Mesh 派发模式：
  - 含有 `VK_SHADER_STAGE_TASK_BIT_EXT` 的批次走 `kBatchDispatchMeshlet`（派发给 `meshlet.task` + `meshlet_64.mesh`，`groupCountX` 按 Meshlet 数量计算）；
  - 无 Task stage 的批次走 `kBatchDispatchDirect`（派发给 `tri_192.mesh`，`groupCountX` 按顶点/三角形总数计算）。
- **错配后果**：无 Task 阶段的原批次所生成的 GPU 间接命令 `groupCountX` 是为 `tri_192.mesh` 计算的；而 `DebugViewPass` 强制要求 Task 管线，导致其间接命令驱动了错误的 Task 着色器，并且 `meshlet_64.mesh` 在非 Meshlet 批次上尝试读取全局 Meshlet 描述符池，发生越界或无效调用，致使模型未被渲染。

### 2.2 GeometryID 与顶点色的传递机制
- **数据来源**：在 `tri_192.mesh` 的主体 `stage_body.glsl` 中，工作组开始时即读取了间接命令中的 `geometry_id`：
  ```glsl
  uint geometry_id = MeshDrawCommandsRef(pc_root.addr_batch_mesh_draw_params).cmds[gl_DrawID].geometry_id;
  ```
- **写入槽位**：
  - Meshlet 模型在 `meshlet_64.mesh` 中调用 `WriteMeshletDebugColor(lid, descriptor_row)` 将调色板颜色写入 `fragVertexColor[vid]`，其解包后的 Alpha 分量恒为 `1.0`（来自 `ColorPalette.h` 中 `GetABGR` 填充的颜色）。
  - Direct 模型在 `stage_body.glsl` 中调用 `WriteMeshVertexOutputs(vid)`，仅写出普通顶点色，未接入调试色。
- **阶段间接口**：根据 `InterStageVaryingOptions.cpp`，`InterStageSemantic::Color` 在所有非 Shadow 材质中均恒定置位并生成 `HGL_VARYING_VERTEX_COLOR 1`，因此片元阶段无条件接收 `fragVertexColor`。

---

## 3. 技术方案设计

### 3.1 DebugViewPass 管线自适应匹配（C++ 端）
修改 `src/ecs/support/debug/DebugViewPass.cpp`，使构建请求自适应沿用原批次的管线类型：

```cpp
bool has_task_stage = false;
if (batch->key.shader_program)
{
    const auto &stages = batch->key.shader_program->GetStageList();
    for (int i = 0; i < stages.GetCount(); ++i)
    {
        if (stages[i].stage == VK_SHADER_STAGE_TASK_BIT_EXT)
        {
            has_task_stage = true;
            break;
        }
    }
}
request.use_meshlet_task_pipeline = has_task_stage;
```
- 若批次为 Meshlet 模型，构建 Task + `meshlet_64.mesh` 调试管线；
- 若批次为 Direct 模型，构建纯 `tri_192.mesh` 调试管线，与 GPU Cull 生成的间接命令天然自洽。

### 3.2 网格着色器调试颜色写入（GLSL 端）

1. **在 `ShaderLibrary/module/stage/interstage_varying_writer.glsl` 中定义写入函数**：
   ```glsl
   void WriteDirectGeometryDebugColor(uint vid, uint geometry_id)
   {
   #if defined(HGL_DEBUG_VIEW_MESHLET) && defined(HGL_VARYING_VERTEX_COLOR)
       vec4 col = unpackUnorm4x8(color_palette.color[geometry_id % 256u]);
       col.a = 0.0; // 核心标记：Alpha 设为 0.0 代表非 Meshlet 几何（Meshlet 为 1.0）
       fragVertexColor[vid] = col;
   #endif
   }
   ```
2. **在 `ShaderLibrary/module/stage/stage_body.glsl` 中调用**：
   ```glsl
   for (uint vid = gl_LocalInvocationIndex; vid < verts_this_group; vid += ULRE_MESH_INVOCATIONS)
   {
       MeshVertexIndex = group_base_vertex + vid;
       if (draw_params.is_indexed != 0u)
           MeshVertexIndex = sbo_vertex_index.data[draw_params.index_base + MeshVertexIndex];

       LoadVertexData();
       WriteMeshVertexOutputs(vid);
       WriteDirectGeometryDebugColor(vid, geometry_id);
       gl_MeshVerticesEXT[vid].gl_Position = GetClipPos(GetLocalPos());
   }
   ```
   *说明：当 `HGL_DEBUG_VIEW_MESHLET` 未定义时，宏为空操作，生产环境零开销。*

### 3.3 片元着色器屏幕空间双色交错网格（GLSL 端）

在 `ShaderLibrary/module/provider/material_source/material_source_debug_attribute.glsl` 中增强 `#elif defined(HGL_DEBUG_VIEW_MESHLET)` 分支：

```glsl
#elif defined(HGL_DEBUG_VIEW_MESHLET)
    vec3 base_id_color = sourceInput.surface.vertexColor.rgb;
    // 判断是否为非 Meshlet 模型（通过 Alpha 分量判断，三角形内三个顶点均为 0.0，插值结果恒为 0.0）
    if (sourceInput.surface.vertexColor.a < 0.5)
    {
        // 屏幕空间像素交错网格 (Checkerboard pattern)
        ivec2 pix = ivec2(sourceInput.surface.screenPos);
        bool checker = ((pix.x ^ pix.y) & 1) != 0;

        // 双色交替方案：保留 GeometryID 调色板基色，网格暗点乘 0.25（或 0.2）形成高对比度点阵
        vec3 color_a = base_id_color;
        vec3 color_b = base_id_color * 0.25;
        channel = checker ? color_a : color_b;
    }
    else
    {
        // Meshlet 模型：原样输出实心块
        channel = base_id_color;
    }
```
*注：`debug_attribute.frag` 中已无条件赋值 `si.screenPos = gl_FragCoord.xy;`，因此 `sourceInput.surface.screenPos` 原生就绪，无需额外连接。*

---

## 4. 方案评估与设计权衡

| 考虑维度 | 选用设计 | 替代方案 | 选用理由 |
|---|---|---|---|
| **几何类型标识传递** | `fragVertexColor.a = 0.0` | 新增 Flat varying 标记 | 复用现有的 `fragVertexColor`，无需更改阶段间接口与 Varying 开关表，改动量与风险最小。 |
| **几何唯一性** | `geometry_id % 256` 调色板 | 自定义递增哈希 | `geometry_id` 在同一个批次与场景内已在 GPU Draw 参数池中分配，可直接取用；与 MeshletID 统一走 256 色调色板。 |
| **网格交错粒度** | 单像素交错 `(x ^ y) & 1` | $2\times 2$ 像素交错块 | 单像素点阵最具屏幕空间“非几何纹理”特征，一眼可区分为诊断标记；若后续实机分辨率过高有闪烁，可微调为 `((pix.x>>1) ^ (pix.y>>1)) & 1`。 |
| **双色设计** | 基色 vs 基色 $\times 0.25$ | 基色 vs 黑白纯色 | 纯黑白在小面积几何上可能冲淡材质原本分配的调色板颜色，导致难以分辨 GeometryID；暗化方案在远距离视角仍能看出物体整体色相。 |

---

## 5. 详细实施计划

### 阶段一：着色器层实现与编译回归
1. **修改 `ShaderLibrary/module/stage/interstage_varying_writer.glsl`**：
   - 添加 `WriteDirectGeometryDebugColor(uint vid, uint geometry_id)`，在 `HGL_DEBUG_VIEW_MESHLET` 下将 `color_palette.color[geometry_id % 256u]` 写入 `fragVertexColor[vid]`，置 `alpha = 0.0`。
2. **修改 `ShaderLibrary/module/stage/stage_body.glsl`**：
   - 在顶点循环内调用 `WriteDirectGeometryDebugColor(vid, geometry_id)`。
3. **修改 `ShaderLibrary/module/provider/material_source/material_source_debug_attribute.glsl`**：
   - 在 `HGL_DEBUG_VIEW_MESHLET` 分支实现屏幕空间双色交错网格。
4. **编译与回归验证**：
   - 运行 ShaderTooling / 编译工具验证相关着色器无编译错误、无阶段间接口错配。

### 阶段二：DebugViewPass 批次准备与管线调度修正
1. **修改 `src/ecs/support/debug/DebugViewPass.cpp`**：
   - `PrepareBatch()` 中检测 `batch->key.shader_program` 的阶段列表，若含 `VK_SHADER_STAGE_TASK_BIT_EXT` 则 `request.use_meshlet_task_pipeline = true`，否则设为 `false`。
2. **审查批次准备约束**：
   - 确保 `PrimitiveRenderItem` 与未切分 Meshlet 的 `ModelTemplateRenderItem` 均能顺利通过 `PrepareBatch` 的格式判定。

### 阶段三：综合测试与实机验证
1. **单元测试回归**：
   - 运行 `TestDebugViewLifecycle`，确保 DebugView 模式生命周期、模式切换状态机不受影响。
2. **混合渲染示例测试**：
   - 选取同时含有 Meshlet 模型与普通几何体（如基础模型示例、Gizmo、调试球体）的场景；
   - 切换至 `MeshletID` 模式（Alt+2）；
   - 观察验证：
     - Meshlet 模型呈现原本的纯色 Meshlet 分块；
     - 非 Meshlet 模型正常显现，不同模型显示不同色相（GeometryID 区分），表面呈现均匀的像素交替点阵网格。
