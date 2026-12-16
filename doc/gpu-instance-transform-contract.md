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
   - 在中心深度换算世界单位/像素；正交投影使用投影矩阵的线性尺度，透视投影考虑中心 `clip.w` 深度；结果保留深度 `clip.z/clip.w`。
   - `scale` 在 FixedPixelSize 下不作为屏幕尺寸来源（可用作几何自身形状参数由实现明确记录）。
   - 该项是通用实例能力，不限制于 2D 图元或粒子；任意 3D 几何只要给出其参考范围即可使用。

### 首期支持的组合

| orientation | size | 支持 |
|---|---|---|
| World | World | 是（基础 TRS） |
| FaceCameraLocalY | World | 是（仅面向屏幕，保持模型形状和世界尺寸） |
| World | FixedPixelSize | 是（普通朝向 + 固定屏幕像素尺寸） |
| FaceCameraLocalY | FixedPixelSize | 否（显式返回 `UnsupportedCombination`，后续单独评审） |

`ValidateInstanceTransformBatch` 在创建批次/提交绘制前校验；非法组合和参考范围不得静默回退。

### 逐实例 Texture2DArray 图层

- 批次可通过 `InstanceRenderPipeline::SetBatchTextureArray` 绑定一张共享的 `Texture2DArray`（`TextureHandle` 跨帧身份，每帧 fail-closed 解析 `TextureAsset::IsReady()` 并注册 bindless 句柄）。
- 数组图层由每条 `InstanceTransformRow.texture_layer` 提供；同一批次的全部实例共享一个 program/pipeline、一个网格和一个数组纹理句柄，不因图层不同拆批，也不创建逐实例 material recipe。
- `MeshDrawParams.addr_uv` 使用图元 TexCoord；着色器按 `texture_layer` 采样共享数组纹理。图元 UV 约定 `u=0..1` 左到右，`v=0` 对应模型顶部。
- 纹理未就绪/非数组纹理时跳过该批绘制并告警；任一实例 `texture_layer >= array.layer_count` 时记录错误并跳过整批，不访问越界层；片元侧仍保留 `texture_layer < layer_count` 守卫。失败层由上层决定不加入批次（诊断并跳过该实例），不影响其余有效图层。

### 内置 2D 图元

`InstanceRenderPipeline::CreateBatch` 的 `primitive` 参数选择批次图元（同一通用实例路径，不引入独立变换系统）：

- `Square`：本地 XZ 平面单位四边形 `[-1,1]×[-1,1]`，正面法线 `+Y`。
- `Circle`：本地 XZ 平面单位圆盘（半径 1，64 段三角扇），正面法线 `+Y`。

两者本地参考范围均为 `(1,1)`，与 `FixedPixelSize` 的宽（X）/高（Z）映射一致；位置、朝向/尺寸策略和每实例数据契约完全相同。图元差异只影响几何与顶点数量，不拆分为独立材质或变换路径。

## 3. 批次与索引规则

- 朝向与尺寸策略是**批次/绘制级**选择，不是逐实例模式位。不同策略不合并到同一 draw。
- 每实例 `texture_layer` 与变换数据位于同一条记录，使用同一实例索引取证，不通过逐实例材质配方拆分批次。
- 实例索引 = 批次实例起始偏移 + 绘制实例号（实现时以现有 mesh draw 的真实 `first_instance` 语义核对，不硬编码假定）。
- 空批次不提交 draw；越界访问、容量不足和非法 `pixel_size` 必须报错/跳过而非读取错误行。

## 4. 语义与退化规则

- 坐标系遵守引擎约定：右手系、世界 Z-up、Vulkan NDC ZO；投影 Y 方向按现有 viewport 约定处理。
- 相机 up 与 `F` 接近平行时，改用相机 right 或世界参考轴构造稳定的 `U`，不返回 NaN。
- 实例四元数非单位时由 shader 归一化；零长度四元数使用单位四元数。
- `pixel_size` 任一轴非正/NaN 视为非法实例，不生成有效绘制数据。
- 固定像素尺寸保留实例中心的深度；不承诺相机近视场外/裁剪面上的完整屏幕尺寸，由常规裁剪处理。

## 5. 与未来 Blender 导入的边界

Blender 导入只负责把导入对象的位置/旋转/缩放映射到 `InstanceTransformRow`、把每实例纹理层映射到 `texture_layer`，并按需要创建批次配置。它不改变本 ABI，也不需理解粒子模拟；Blender 的 billboard/实例化语义通过选择批次朝向策略表达。
