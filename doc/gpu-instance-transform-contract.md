# GPU 批量实例变换契约

## 1. 数据 ABI

`inc/hgl/scene/ssbo/InstanceTransform.h` 定义 `InstanceTransformRow`（64B、16B 对齐）及其 GLSL 镜像 `ShaderLibrary/module/descriptor/ssbo/instance_transform.glsl`（由 BufferGen 生成）。

| 偏移 | 字段 | 含义 |
|---:|---|---|
| 0 | `position[3]` + pad | 实例原点世界坐标 |
| 16 | `rotation[4]` | 四元数 `(x,y,z,w)`；World 朝向使用 |
| 32 | `scale[3]` + pad | 本地三轴缩放；World 尺寸使用 |
| 48 | `pixel_size[2]` | 每实例目标像素宽高；FixedPixelSize 尺寸使用 |
| 56 | `texture_layer` | 可选的 Texture2DArray 层号 |
| 60 | `flags` | 保留，当前必须为 0 |

记录中**没有** CPU 生成的 4x4 世界矩阵；顶点 shader 从该行读取所需参数，结合当前相机/viewport 求值。

## 2. 两个独立策略

批次配置 `InstanceTransformBatchConfig` 同时携带朝向策略和尺寸策略，二者相互独立，**不能互相隐式启用**：

1. `orientation = World`：最终旋转为 `rotation`（四元数）；`scale` 决定世界尺寸。
2. `orientation = FaceCameraLocalY`：绕实例中心求朝向旋转，使模型本地 `+Y` 指向相机。该模式**不改变世界尺寸**，也不要求启用固定像素尺寸。
   - 透视相机：目标方向 `F = normalize(camera_position - instance_position)`。
   - 正交相机（`projection[3][3] > 0.5`）：视线为平行线，`F = normalize(-camera.view_line)`，使同屏实例平行面向屏幕平面，避免正交投影下逐实例向相机点汇聚产生倾斜。
   - 取相机 up 参考 `camera.camera_facing_up`，投影到垂直于 `F` 的屏幕平面得到 `U`。
   - 令 `X = normalize(cross(F, U))`，最终 rotation 矩阵列 `[X, F, U]`（保持右手系，本地 `+Z` 对应屏幕向上）。
   - 朝向策略为覆盖式旋转：`rotation` 字段在 FaceCameraLocalY 下不参与。资产默认正面为本地 `+Y`。
   - 相机位置与实例中心重合时使用相机 view line 反向或单位朝向作为明确退化输出，不产生 NaN。
3. `size = World`：`scale` 直接作用于几何本地坐标。
4. `size = FixedPixelSize`：每实例 `pixel_size` 表示模型本地参考范围在屏幕上的目标像素宽高：宽对应本地 `X`（`[-reference_extent.x, +reference_extent.x]`），高对应本地 `Z`（`[-reference_extent.y, +reference_extent.y]`）；本地 Y 作为正面深度轴不决定屏幕宽高。
   - `reference_extent` 是批次/几何元数据（以本地 +Y 为正面、XZ 平面的单位四边形取 `(1,1)`）；必须两轴为正。
   - 在中心深度换算世界单位/像素；正交投影使用投影矩阵的线性尺度，透视投影考虑中心 `clip.w` 深度；结果保留深度 `clip.z/clip.w`。本地 Y（正面深度轴）按 Y 比例缩放以保留厚度，但不决定目标屏幕宽高。
   - 这是**中心深度参考尺度**，不是任意几何的屏幕包围盒保证：只有位于中心深度平面、局部 X/Z 与相机基轴对齐的几何才可精确量到 `pixel_size`；斜向平面、有非零深度跨度或透视下的 3D 几何会随深度和投影产生不同屏幕跨度。
   - `scale` 在 FixedPixelSize 下不作为屏幕尺寸来源（可用作几何自身形状参数由实现明确记录）；但 `scale[0]` 的符号保留镜像语义：`scale[0] < 0` 时本地 X 镜像（与 World 尺寸路径负缩放一致），供 `FaceCameraLocalY`/`ScreenParallel` 等朝向基（本地 +X 落在屏幕左侧）配合标准 UV 抵消水平镜像。
   - 中心 `clip.w <= 1e-6`（含透视相机背后/近重合）、viewport 任一轴非正、投影对角绝对值 `<= 1e-6` 或输入非有限时返回中心裁剪坐标，不放大几何；正常视锥外中心仍由后续裁剪处理。
   - 该项是通用实例能力，不限制于 2D 图元或粒子；任意 3D 几何只要给出其参考范围即可使用，但不因此承诺投影包围盒严格恒定。

### 支持的组合

朝向策略 5 种、尺寸策略 2 种完全正交，共 10 个 shader/pipeline 变体（`mode = orientation_index * 2 + fixed`）：

| orientation | 语义 |
|---|---|
| World | 使用实例 rotation 四元数的普通世界朝向 |
| FaceCameraLocalY | 本地 +Y 面向相机；透视逐实例朝相机位置，正交使用平行视线 |
| ScreenParallel | 本地 +Y 对齐相机朝向，所有实例使用同一平行屏幕 basis |
| AxisLocked | 圆柱 billboard：本地 +Y 水平朝向相机，本地 +Z 锁定世界 +Z；近顶视时先尝试水平 fallback forward/right，最终水平长度平方 `<= 1e-6`（CPU/GLSL 同阈值）回退 `(0,1,0)` |
| VelocityAligned | 本地 +Y 对齐每实例行进方向；方向向量写入 `rotation[0..2]`（`rotation[3]` 忽略），零向量退回朝向相机而非 NaN |

| size | 语义 |
|---|---|
| World | 使用实例 scale |
| FixedPixelSize | 使用 `pixel_size` 与批次 `reference_extent`；与任意朝向组合，按朝向 basis 的本地 X/Z 参考范围在实例中心深度换算 |

`ValidateInstanceTransformBatch` 在创建批次/提交绘制前校验；非法组合和参考范围不得静默回退。`draw_params.instance_transform_flags` 保留诊断用位：低 3 位为朝向枚举，bit 3 表示 FixedPixelSize；最终程序选择仍由 program/pipeline key 决定。

### 逐实例 Texture2DArray 图层

- 批次可通过 `InstanceRenderPipeline::SetBatchTextureArray` 绑定一张共享的 `Texture2DArray`（`TextureHandle` 跨帧身份，每帧 fail-closed 解析 `TextureAsset::IsReady()` 并注册 bindless 句柄）。
- 数组图层由每条 `InstanceTransformRow.texture_layer` 提供；同一批次的全部实例共享一个 program/pipeline、一个网格和一个数组纹理句柄，不因图层不同拆批，也不创建逐实例 material recipe。
- `MeshDrawParams.addr_uv` 使用图元 TexCoord；着色器按 `texture_layer` 采样共享数组纹理。图元 UV 约定 `u=0..1` 左到右，`v=0` 对应模型顶部。
- 纹理未就绪/非数组纹理时跳过该批绘制并告警；任一实例 `texture_layer >= array.layer_count` 时记录错误并跳过整批，不访问越界层；片元侧仍保留 `texture_layer < layer_count` 守卫。失败层由上层决定不加入批次（诊断并跳过该实例），不影响其余有效图层。

### 内置图元

`InstanceRenderPipeline::CreateBatch` 的 `primitive` 参数选择批次图元（同一通用实例路径，不引入独立变换系统）：

- `Square`：本地 XZ 平面单位四边形 `[-1,1]×[-1,1]`，正面法线 `+Y`。
- `Circle`：本地 XZ 平面单位圆盘（半径 1，64 段三角扇），正面法线 `+Y`。
- `Cube`：本地立方体 `[-1,1]^3`，`+Y` 为正面，6 面 36 顶点带区分色（3D 几何整模型朝向验证用，非 2D 平铺）。

`Square`/`Circle` 本地参考范围均为 `(1,1)`，与 `FixedPixelSize` 的宽（X）/高（Z）映射一致；位置、朝向/尺寸策略和每实例数据契约完全相同。图元差异只影响几何与顶点数量，不拆分为独立材质或变换路径。`Cube` 使用同一组顶点流/实例记录/Shader，用于验证“只启用朝向策略时保持 3D 模型形状”，不代表已实现通用模型资产实例化加载器。

## 3. 批次与索引规则

- 朝向与尺寸策略是**批次/绘制级**选择，不是逐实例模式位。不同策略不合并到同一 draw。
- 每实例 `texture_layer` 与变换数据位于同一条记录，使用同一实例索引取证，不通过逐实例材质配方拆分批次。
- 每个批次持有独立实例缓冲，行号 = 本次 draw 的实例号（`gl_WorkGroupID.y`，0..count-1）。`mesh_draw_commands_` 每批一行，`PushRootAddresses` 传入该行偏移；`gl_DrawID` 查命令行得到 `MeshDrawParams` 行，`gl_InstanceIndex` 在 mesh shader 中展开为 `draw_params.first_instance + gl_WorkGroupID.y`。当前 `first_instance` 固定 0，因此实例索引与行号一致；若未来引入批次内嵌套偏移，需同步调整 `first_instance` 与纹理采样索引契约。
- 空批次不提交 draw；越界访问、容量不足和非法 `pixel_size` 必须报错/跳过而非读取错误行。

## 4. 语义与退化规则

- 坐标系遵守引擎约定：右手系、世界 Z-up、Vulkan NDC ZO；投影 Y 方向按现有 viewport 约定处理。
- 相机 up 与 `F` 接近平行时，改用相机 right 或世界参考轴构造稳定的 `U`，不返回 NaN。
- 实例四元数非单位时由 shader 归一化；零长度四元数使用单位四元数。
- `pixel_size` 任一轴非正/NaN 视为非法实例，不生成有效绘制数据。
- 固定像素尺寸保留实例中心的深度；不承诺相机近视场外/裁剪面上的完整屏幕尺寸，由常规裁剪处理。
- 相机朝向顶点变换直接读取 `InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex]`；不生成每实例 CPU 4×4 矩阵。`transform_instance_*.glsl` 的 10 个 Stage3 模块对应 5 朝向 × 2 尺寸组合；程序构建键包含 transform mode、纹理域和配方编译宏，20 个变体（10 模式 × 无纹理/纹理数组）互不复用。
- 带纹理数组的批次使用 `MaterialDomain::UnlitTexture3D` + 配方编译宏 `HGL_INSTANCE_TEXTURE_ARRAY`；片元通过 `fragDataIndexID`（= `gl_InstanceIndex`）读 `texture_layer`，使用共享 bindless 数组句柄采样，`texture_layer >= layer_count` 时返回诊断色且不采样，CPU 侧在绘制前已整批拒绝并记录错误。

## 5. 使用流程与生命周期

1. 系统注册：`InstanceRenderPipeline` 由 `DefaultSystems` 自动注册为 `"Instance"` 渲染管线，`InstanceBuildSystem`（`RenderBatch` 相位）驱动 `RunBuild`，`InstanceRenderSystem`（`RenderDrawSubmit` 相位）驱动 `Render`；不创建逐实例 ECS Entity/TransformAccessor，也不进入自适应系统组过滤。
2. 创建批次：`pipeline->CreateBatch(config, capacity, debug_name, enabled=true, primitive=Square)` 返回批次索引；非法模式组合/参考范围/容量返回 `UINT32_MAX` 并记录诊断。`config` 是批次级 `InstanceTransformBatchConfig`。
3. 填充：CPU staging `InstanceBatch::AddInstance/SetInstance/Clear`；越界、保留 `flags != 0`、FixedPixelSize 下非正 `pixel_size` 被拒绝并保持原状态。`data_revision` 单调递增。
4. 纹理：可选 `pipeline->SetBatchTextureArray(index, TextureHandle)` 绑定共享 `Texture2DArray`；每帧 `ResolveTextureAsset` 检查 `IsReady()`，通过 `BindlessTextureManager::RegisterTexture` 取得/复用句柄。未就绪或类型不符时跳过该批并告警；纹理资产归 `TextureManager` 所有，管线只持句柄和借用指针。
5. GPU 上传：`InstanceBatch::UploadToGPU(BufferManager*, debug_name, frame_slot)` 为 `HGL_FRAME_SLOT_TOTAL` 个帧槽各持有一份独立 storage + shader device address 缓冲（Frame-in-flight Ring），仅在对应帧槽的数据版本落后时整批上传；静态批次在所有帧槽各自首传一次后不再写入。`GetGPUAddress(..., frame_slot)` 返回该槽 16B 对齐 BDA 地址。`mesh_draw_commands_` 与 `texture_bindings_` 同样按帧槽分区，`RunBuild` 写入当前帧槽，`Render` 使用相同槽的偏移。同一槽的复用以帧栅栏证明上一轮 GPU 读取已完成为前提；宿主写入在本帧提交前完成，由队列提交的隐式 host→device 依赖提供可见性（动态渲染 pass 内不插入非法的 buffer memory barrier）。静态示例已验证有界运行无 validation 报错；`GPUInstanceDynamicParticles` 的 90 帧逐帧更新并由 ring 上传当前帧槽，实机有界运行 rc=0、无 VUID。
6. 绘制：`RunBuild` 逐批写 `MeshDrawParams` 行（含 `addr_uv`、实例地址、`instance_transform_flags`、`reference_extent`）和 `InstanceTextureBindingGpu`（`instance_transforms`/`texture_handle`/`layer_count`）；`Render` 登记 pipeline/geometry/命令表/纹理绑定表/实例缓冲的 Read 用途（登记失败放弃绘制），绑定全局 descriptor sets，按模式与实例数 `DrawMeshTasks(groups_x, instance_count, 1)`；顶点数超过 192 时 `groups_x` 向上取整。
7. 关闭：`Shutdown` 先 `WaitIdle` 证明设备静默，释放实例缓冲和 `MeshDrawParams` 行，销毁命令表/纹理绑定表，释放 6 个 shader program；运行期几何由 `GeometryAssetRegistry` 在设备关闭静默点统一回收。已验证所有新示例有界运行正常退出，关闭状态 `Closed`、无 VUID/Validation Error。

## 6. 与未来 Blender 导入的边界

Blender 导入器另立任务，不属于本基建范围；本基建只提供导入器可直接映射的通用数据 contract：

| Blender 来源/语义 | 映射到通用实例 contract |
|---|---|
| 对象/实例的位置、四元数旋转、缩放 | `InstanceTransformRow.position/rotation/scale`（导入器负责坐标轴与四元数分量顺序适配） |
| 实例纹理/图集/层索引 | `InstanceTransformRow.texture_layer`（同一批次共享一个 `Texture2DArray` 句柄） |
| billboard / 朝向策略 | 批次 `InstanceOrientationMode::FaceCameraLocalY`（资产约定本地 `+Y` 正面）或 `World` |
| 固定尺寸/像素大小 | 批次 `InstanceSizeMode::FixedPixelSize` + 每实例 `pixel_size[2]` 与批次 `reference_extent` |
| 静态粒子/散布实例 | 一次性写入 `InstanceBatch` 行并上传；不创建逐实体 ECS Transform |
| 模拟/发射/生命周期/碰撞 | 不在本 contract 内；由未来粒子/导入任务产生每帧数据，本阶段不实现 |

Blender 导入只负责把导入对象的位置/旋转/缩放映射到 `InstanceTransformRow`、把每实例纹理层映射到 `texture_layer`，并按需要创建批次配置。它不改变本 ABI，也不需理解粒子模拟；Blender 的 billboard/实例化语义通过选择批次朝向策略表达。

## 7. 验证记录与边界

- GPU 变换数值对照（2026-12-17）：新增 `TestInstanceTransformGPU`，对 5 种朝向 × 2 种尺寸 × Square/Cube × 透视/正交共 40 个案例实际渲染，按像素包围盒与 CPU 投影参考逐项比较（容差 2.5 px），覆盖离中心实例的透视朝向、旋转 World、VelocityAligned 和固定像素参考行为。RX 6700 XT、Vulkan validation 开启下通过且无验证错误；`TestInstanceTransformContract` 同时通过退化阈值与无效/背后固定像素测试。
- CPU ABI/契约：`TestInstanceTransformContract` 全部通过，覆盖 64B 布局/offset、模式校验、容量/非法数据拒绝、dirty revision、两种朝向数学（透视/正交及退化）、固定像素（正交/透视、viewport 变化、独立于 scale/朝向）与纹理层越界查询。
- Shader/生成契约：重建并运行 `ShaderResourceSchemaRegressionGate`，58 项全部通过（含模块元数据/接口 parity、MeshDrawParams head parity、domain backend equivalence/cache）；`ShaderDocumentProductionRegression` 通过（105 个模块加载、0 error、smoke fixtures 通过）。
- 既有回归：`TestMaterialTextureHandles`、`TestMaterialTextureFallback`、`TestTextureArraySpec`、`TestPrimitiveHandleLifecycle` 通过；`TestCSMIncrementalPass` Tests 1–26 通过，Test 27 为既有无关失败（`example/Geometry/LoadModel/LoadModel.cpp` 提及旧组件类型名，非本任务改动）。`Sprite2DShowcase`/`TextureArrayStreaming` 目标保持可编译；Sprite2D 层级同步实现未改动。
- GPU 图像证据（Vulkan 实机，使用隔离 shader cache 从最新 GLSL 编译）：
  - `GPUInstanceBatch`：支持 `GIB_MODE=0..9`（全部 10 种朝向×尺寸组合）与 `GIB_FRAMES=N` 有界运行；已实测 mode 3/5/7/9（FaceCamera+Fixed、ScreenParallel+Fixed、AxisLocked+Fixed、VelocityAligned+Fixed）有限帧退出 rc=0 且无 VUID。`TransformMath` CPU 单测覆盖 ScreenParallel、AxisLocked（含正顶视退化）、VelocityAligned（含零向量退化）与 FaceCamera+FixedPixelSize 屏幕跨度。
  - `GPUInstanceTextureArray`：50 个图标异步读盘、逐层上传并写入同一批次；单批绘制出 10×5 图层顺序一致的 50 个不同图标；纹理未就绪/失败/越界 batch 跳过逻辑与单元测试通过。
  - `GPUInstanceStaticParticles`：默认 seed=20261216 一次生成 64 个随机位置/尺寸/图层的静态实例；相同 seed 两次渲染原始帧 SHA-256 完全一致；`GSP_FACING=1` 与 `GSP_FIXED_PIXEL=1` 可分别启用，二者同时启用明确报错退出（非零、不挂起）；`GSP_SKIP_LAYER=3` 时 49 成功/1 失败且其余 64 实例正常渲染；`GSP_TEXTURE=0` 可走无纹理批次。
- 边界：逐帧实例更新 ring 已完成（见 §5）。仍不实现 Blender importer/粒子行为兼容或逐实例模式混合；粒子模拟与影响器由后续工作包承担。
