# GPU 批量实例变换改造：阶段 0 路径审计

## 审计范围与结论

目标是为 2D 图元、未来粒子和 Blender 实例导入建立通用批量实例变换基础。本轮重点审计了现有自动合批、实例组件、模型展开、shader 变换配置、2D 路径和缓冲生命周期设施。

**结论：采用路径 C（通用实例数据流 + 专用 draw/shader 路径），复用引擎共同的缓冲管理、着色器编译、材质/管线键和资源使用登记设施。**

现有路径不能满足目标，原因如下。

## 现有路径事实

### 1. 自动合批绑定实体和模型模板

- `RenderBatchPipeline` 的批构建依赖 `RenderItem`、实体 `MaterialRuntimeRow`、`GPUModelRefComponent`、模型模板及 `TemplateFactCache`。普通图元仍按每个实体创建 `PrimitiveRenderItem`，变换来自实体 `TransformAccessor`。
- `PipelineMaterialRenderer::ProcIndirectRender` 通过 `DrawMeshTasksIndirect` 提交间接 mesh 任务；命令来自 `GPUCullSystem` 的输出切片（`icb_mesh_tasks_handle`、`l2w_index_buffer`、`material_data_index_rows_buffer`、`mesh_draw_params_buffer`）。
- 这不是可直接承载“数十至数千个轻量实例、每实例一个紧凑记录”的通用实例 API。若把每个粒子做实体，仍要付出逐实体收集/变换/L2W 成本。

### 2. `GPUInstancedModelBatchComponent` 只是数据占位

- 组件只有 `template_id`、`cpu_matrices`、`device_matrices`、`custom_data_index` 等字段和矩阵计数操作。
- 全仓搜索未发现生产渲染消费者；只有 `TestGPUModelComponents.cpp` 验证其计数/脏标记/挂载。注释中的 T3 接线尚未落地。
- 它没有实例变换模式、每实例像素尺寸或通用图元批次绘制入口。因此不能作为已完成能力直接复用。

### 3. `ModelExpansionArena` 是模型模板/部件展开设施

- 它处理模板实例、部件矩阵展开、素材桶路由及历史/剔除输出，依赖实体行中的根变换和 GPU 剔除输出。
- 它适合 `GPUModelRefComponent` 模型模板实例，不适合作为单位四边形/简单 2D 图元的通用实例参数通路。硬把粒子塞进去会引入模板/部件/实体行等无关复杂度。

### 4. 现有 shader 朝向和固定像素实现只是部分原型

- `VertexShaderNodeConfig` 已有 `OrientationMode::CameraFacingFree`、`CameraFacingAxisY` 和独立 `ScaleMode::FixedPixelSize` 枚举。
- `VertexNodeConfigResolver` 只在 `orientation` 为 CameraFacing 且 `scale == FixedPixelSize` 时选择 `transform_camera_facing_fixed_pixels.glsl`；否则相机朝向使用 `transform_camera_facing_world.glsl`。**当前没有普通朝向 + 固定像素的 Stage 3 路径。**
- 两个 camera-facing shader 都假设 `local_pos.xy` 是四边形局部偏移，沿相机 right/up 展开；这不等价于保持形状的一般 3D 模型整体朝向旋转。
- `scale_fixed_pixels.glsl` 把 `local_pos.xy` 当像素偏移，从 `clip_center` 直接换算 clip/NDC；它没有从实例记录读取每实例像素宽高，也不构成一般 3D 几何的通用固定像素支持。
- 这些选项和 recipe 字段是材质/程序级配置，并非逐实例数据。新增批量实例要求在 shader 内按实例号读取变换记录并针对批次模式求值。

### 5. 2D 与纹理数组路径

- `Sprite2DComponent` / `Sprite2DSyncSystem` 在 CPU 把 `Transform2D` 的世界边界换算成 3D TRS；它只支持平移+各向异性缩放，不随 2D 旋转。它不能作为 GPU 批量变换基础。
- 现有 2D 材质（如 `TextureArrayStreaming.UnlitTexture.recipe.toml`）采用 `Vec2Position`、`ZeroOneToNDC`、`LocalToWorldOnly`；`TextureArrayStreaming.cpp` 通过给每个实体的配方执行 `AddTexture(..., layer)` 来选数组层。
- 因此当前 50 个图标并非靠逐实例层号同批变化；必须把 TextureArray layer 放入逐实例数据，才能避免逐实例配方/管线变体。

### 6. 缓冲与资源生命周期约束

- 引擎使用 `BufferManager`、帧槽、GPU 使用证据/退休和 `GlobalSSBOBufferRegistry`；GPU 资源错误地裸持有或绕开使用登记会造成 UAF/关闭顺序回归。
- 新实例 buffer 必须走与现有渲染一致的帧内使用登记与退休路径；实例数据不能塞入固定 128B 的 `EntityGPU` 行或破坏既有 ABI。
- ECS 新增系统须遵守 `ECS_GROUP_DIRS`、Core/Render 显式清单分层及 `SetRenderElementType`/`AddDependency` 规则。`PhaseGraph` 只是 CPU 相位调度，不是 barrier/资源图。

## 方案比较

| 方案 | 复用能力 | 主要问题 | 结论 |
|---|---|---|---|
| A. 扩展 Primitive 自动合批 | 现有 collect/batch/render 设施 | 每实例仍带实体/RenderItem/材质行；GPU 变换依赖实体 L2W；固定像素/view-dependent billboard 需要绕过现有 L2W 通路；大批量实例 CPU 对象成本仍高 | 不选为通用基线 |
| B. 扩展 `GPUInstancedModelBatchComponent` 并接现有模型展开 | 既有组件字段 + GPU 剔除 | 模型模板/部件展开与简单图元实例语义不匹配；无生产消费者；会继承大量模型专用 ABI | 不选为通用底层 |
| C. 通用实例数据流 + 专用 draw/shader 子路径 | `BufferManager`、帧槽/上传、shader 编译/材质键、资源使用登记、既有渲染 pass 边界 | 需新增最小缓冲数据 ABI、变换 shader 模式和批量 draw 接线；必须防止另起一套绕过安全设施 | **选为首选路径** |

## GPU 变换落点比较

| 方案 | 优点 | 代价/风险 |
|---|---|---|
| 顶点 shader 直接求值 | 相机朝向/固定像素依赖当前相机/viewport，可直接随 draw 的相机求值；不产生额外中间矩阵；无 compute barrier 和跨 pass 同步 | 同一实例在多相机下重复做顶点数学；每顶点读取少量实例参数 |
| Compute 预计算 | 适合一次计算、多消费者复用的纯世界空间矩阵 | 相机朝向/固定像素是视图相关量，多相机时要按视图/相机行分开；需额外 SSBO、barrier、帧槽和生命周期管理；当前需求无跨消费复用证据 |

**选择：顶点 shader 直接求值。** 若将来证明实例变换要被多个 pass/相机大量复用，再单独评审 compute，不在首期引入。

## 阶段 1 必须锁定的契约

1. 通用实例记录采用紧凑字段（位置、朝向/四元数、缩放或等价 TRS），不做逐实例 4×4 CPU 世界矩阵。
2. 朝向策略和尺寸策略是两个独立批次级开关，不默认同时启用：
   - 朝向策略：普通 3D 模型绕实例中心旋转 basis，使资产本地 +Y 正面指向当前相机；保持实例中心、几何形状和既定世界尺寸；需定义相机 up/roll 与退化方向处理。
   - 尺寸策略：通用固定屏幕像素能力，每实例携带 vec2 像素宽高；需定义参考几何范围和透视/正交相机语义，不限于 2D/粒子。
   - 首期分别验收“仅朝向”和“仅固定像素”；是否允许二者同时组合作为后续显式决策。
3. 每批次一种策略组合；每实例只提供变换数值和可选的逐实例属性（如 TextureArray layer）。不按实例切换 shader/pipeline。
4. GPU/CPU ABI 必须有静态尺寸/偏移校验和 GLSL 对拍；实例缓冲区由统一帧槽管理，支持首次上传、dirty 更新、容量/越界诊断和安全退休。
5. 通用实例绘制先完成共享单位 quad 的端到端垂直切片，再扩展 2D 图元、纹理数组逐实例层号和有界静态粒子式演示。
