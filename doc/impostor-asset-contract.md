# Impostor 生成与资产契约

本文是 Impostor 生成器、导出/转换链、预烘焙资产与前向运行时的公共语义。实现可以扩展字段，但不得改变下列已发布含义。

## 1. 范围与两种模式

Impostor 只用于生成纹理，不引入延迟渲染。

| 模式 | 捕获内容 | 运行时 |
|---|---|---|
| `FixedColor` | 固定捕获光照的 RGBA 颜色与覆盖 | 直接采样显示，不重新受光 |
| `PBRSurface` | 未受光 baseColor、局部空间法线、PBR 标量、自发光 | 重建表面并走现有前向光照 |

首期支持静态模型、`StandardOpaque` / `StandardAdvanced` 领域中的金属度工作流 PBR 材质，覆盖模式 Opaque 与 AlphaTest。AlphaBlend、Dither、蒙皮动画、非 PBR 材质明确拒绝，不静默回退为另一种语义。模型命名单位与局部轴直接进入资产。

## 2. 坐标系与视角

局部坐标采用引擎约定：右手、Z-up，Vulkan NDC ZO。`direction` 是**从模型局部中心指向观察者**的单位方向。方位角从 +X 逆时针（从 +Z 看）量向 +Y；俯仰角从局部 XY 平面量起，+Z 为正：

```
direction = (cos(el)*cos(az), cos(el)*sin(az), sin(el))
```

每个视角使用正交捕获相机，方向为 `-direction`。基向量：

```
forward = -direction
referenceUp = |dot(direction, +Z)| > 0.999 ? +Y : +Z
right = normalize(cross(forward, referenceUp))
up = cross(right, forward)
```

图像坐标原点左上，`u` 向右、`v` 向下；局部 +up 对应图像上方。每视角保存 `center`、`right/up/direction`、方形正交半宽 `half_extent` 及沿 `direction` 轴的有效深度区间 `[depth_min, depth_max]`。`half_extent` 必须覆盖模型投影范围；空/退化包围范围明确失败。缩放必须为正或一致反射；非均匀负缩放或退化矩阵显式拒绝，不做 world-up 猜测。

### 2.1 五种分布

- `HorizontalRing`：固定 `base_elevation`（默认 0），`azimuth_count >= 1` 个方位采样。
- `LimitedPitchBand`：`elevation_count >= 2` 个俯仰环，在 `[min_elevation, max_elevation]` 上等距（含端点），每环 `azimuth_count >= 1` 个方位采样。
- `UpperHemisphere`：`elevation_count >= 2` 个从 0° 到 +90° 的等距俯仰环；0..<90° 每环 `azimuth_count` 个，+90° 极点仅一个视角。
- `FullSphere`：`elevation_count >= 2` 个从 -90° 到 +90° 的等距俯仰环；-90°、+90° 极点各一个，其余环 `azimuth_count` 个。
- `Octahedral`：`azimuth_count = N` 是方形图集网格边长，总视角 `N*N`，按行优先 `layer = gy*N + gx` 记录 `azimuth_index = gx`、`elevation_index = gy`。`min_elevation_deg >= 0` 选择上半球八面体映射，最小 `N = 2`；`min_elevation_deg < 0` 选择全球八面体映射，最小 `N = 3`（`N = 2` 的四个单元中心全在赤道，只覆盖一个环，作为退化布局显式拒绝）。`min_elevation_deg` 必须在 `[-90, 90]`，在 Octahedral 中仅用于选择半球/全球，不表示实际俯仰范围。两个映射均在**单元中心** `u=(gx+0.5)/N, v=(gy+0.5)/N` 解码方向，不在网格边/角采样，因此极点/面缝不会产生重复单元中心方向；接缝处选图按角距离而非图集格号，避免跨图集边缝误选。

方位角环首尾相邻（0° 与 360° 同一方向，不重复生成）；首方向为方位 0°。采样参数校验角度/NaN/极点重复、总视角数与设备上限，非法参数不截断。当前新布局由资产 schema 3 固化；schema 1/2 的旧排序不再被解释或自动迁移，旧源须作者显式迁移到 schema 3 后重烘（见 5.1）。

### 2.2 运行时选图

透视相机使用模型中心指向相机位置的方向；正交相机使用相机观察方向的反向（指向场景）。方向先变换到实例/模型局部空间（使用逆转置线性部分并归一化）。有效区域内选择球面最近中心方向（最大点积）；平局按较小层号，结果与烘焙顺序一致。球面边缘和极点使用同一公式，不依赖角度回绕。零/无效方向明确失败。

实际观察方向落在分布合法域之外时：`FallbackToModel`（默认）保留真实模型；`NearestEdge` 只有显式开启才对最近合法采样方向做近似。两者均为资产/实例的显式策略，状态可查询。

多视角权重由 CPU 就绪表决定：最多取三个球面点积最大的视角，`floor = top_dot - 0.35`，原始权重为 `max(0, dot - floor)`（最高项保证正权重），归一化到 1；精确命中（`top_dot >= 1 - 1e-6`）只返回该层权重 1，不混入邻层。平局按较小层号。状态表存在时绝不采样 `Queued/Capturing/Missing/Failed` 层：`FallbackToModel` 在最近主视角未就绪时整片回退真实模型，即使其他层就绪也不拿近似方向替代；`NearestReadyWithinAngle` 仅在 `max_angle_deg` 预算内选择已就绪层并对这些层重新归一化，预算内无就绪层时回退模型。GPU 多视角混合消费同一 CPU 选择结果与就绪层，不得自行采样未就绪层；其重投影与重建细节见 2.4。

### 2.3 Billboard 四边形与平面深度

RGBA Billboard 使用世界尺寸 `Square` 四边形，本地 X/Z 对应捕获图像的 `right/up`，UV 为 `u=(x+1)/2`、`v=(1-z)/2`。四边形中心为实例变换后的 `framing.center`，半宽为 `framing.half_extent` 乘实例均匀缩放；朝向与尺寸来自所选视角保存的捕获基，不按屏幕相机重新猜测 up。实例变换仅支持正缩放且线性部分为旋转×均匀缩放；反射、非均匀缩放或退化矩阵不支持并回退真实模型。透明覆盖（alpha 低于 0.5）必须在写深度前丢弃，不得让透明背景写入有效深度。未启用 `Depth` 通道时采用平面代理深度 `kImpostorPlanarLocalDepth = 0`，即穿过 `framing.center`、与所选捕获基正交的四边形平面；后续重建/片元深度也只使用该常量平面，不伪造凹凸深度。

### 2.4 PBR 前向重建与片元深度

`PBRSurface` Billboard 通过引擎内部前向重建域 `ImpostorPBR` 绘制（非美术材质域，不依赖资产纹理槽），直接采样该实例所选层的 `BaseColor`/`Normal`/`Material`/`Emissive` 及可选 `Depth` 纹理数组：

- 世界位置：平面片上点 `planePos` 沿世界空间观察方向减去 `linearDepth * modelScale`，其中 `linearDepth = depth_min + d*(depth_max-depth_min)`，`modelScale = abs(instance.scale.z) / half_extent`；无 `Depth` 或 Depth 覆盖无效时退化为平面片位置。
- 世界法线：`Normal` 解码为模型局部单位法线，经实例旋转乘捕获基逆变换得到世界法线，参与标准前向 BRDF；光照来自场景主光与环境 provider，不烘焙进 Impostor 纹理。材质通道 R/G/B 分别映射 roughness（下限 0.04）、metallic、AO；`Emissive` 可直接注入发射项。
- 覆盖判定：`BaseColor.a` 与（启用 Depth 时）`Depth.g` 相乘得到覆盖度，低于阈值（alpha test）在写入颜色和 `gl_FragDepth` 前丢弃，透明背景既不写颜色也不写深度。
- 片元深度：片上重建出的世界位置经当前相机 `viewProjection` 投影，`gl_FragDepth = clamp(clip.z / clip.w, 0, 1)`，遵循引擎 Vulkan RH ZO 深度约定并参与普通深度测试/写入，使深度重建的 Impostor 能与真实几何、其他 Impostor 按真实位置遮挡；无 `Depth` 时为平面片投影深度。该深度仅用于可见表面代理，不恢复背面、遮挡后几何或投射基于 Impostor 的精确阴影。
- 渲染通道：`ImpostorPBR` 批次只参与颜色前向绘制，不参与 main shadow/card shadow 通道；实例变换必须为旋转×均匀正缩放，无有效视角时按实例策略保持隐藏或回退真实模型。`FixedColor` 批次直接显示保存的固定光照颜色，不受场景光照/环境影响。
- 多视角混合（I40）：CPU 选出的最多三层权重（2.2）经实例行传给 GPU；只有显式混合（权重组有效）时启用。每个视角按自己的 `ImpostorViewMeta` 独立处理，不假设相邻视角 UV 相同：先用主视角深度（无深度时为平面代理点）重建模型局部代理表面点，再把该点正交投影到邻视角的 `right/up/center/half_extent` 得到邻视角采样 UV；UV 越界、深度覆盖无效或该层 BaseColor.a 为零的视角不参与表面贡献。每个有效视角用自身深度范围重建模型局部位置、用自身 UV 采样模型局部法线；局部位置与法线按 `CPU权重 × coverage` 归一化混合后，统一经实例模型旋转/缩放变换到世界空间。最终 `gl_FragDepth` 使用混合后的世界位置投影；材质标量、BaseColor/Emissive 在各自重投影 UV 上按同一覆盖权重平均，alpha 为各视角覆盖权重之和。无深度通道时邻视角使用其自身平面上的重投影代理点，仍不能恢复真实视差。`FixedColor` 无深度，使用共享批次绑定的视角元数据把主平面点重投影到邻视角并做覆盖加权混色；单层或无元数据的普通实例纹理批次保持原采样语义。图集经 3.2 转为运行时数组后走同一 GPU 混合路径。这是代理视角混合，不等价于真实多视角几何重建；大角度、不同轮廓/遮挡变化仍可能重影，必须按测试覆盖范围如实描述。

## 3. 通道与编码

所有颜色输出为 8-bit `RGBA8_UNORM`；未受光材质值在捕获后不再应用 sRGB 转换。固定光照 RGBA alpha 为覆盖度（0 或 255）。PBR 通道：

| 层 | 通道 | 含义 |
|---|---|---|
| 0 | `ShadedColor` | 固定捕获光照 RGB；A=覆盖度。用于 `FixedColor`；PBR 模式也保存，便于对照 |
| 1 | `BaseColor` | 未受光线性 baseColor RGB；A=覆盖度 |
| 2 | `Normal` | 模型局部空间单位法线，编码 `rgb = normal*0.5+0.5`，保留正负 Z；A=覆盖度 |
| 3 | `Material` | R=roughness，G=metallic，B=AO；A=1 表示无近似 subsurface。`explicit_approximate` 下 A = 1 - clamp(max(subsurface_power, thickness), 0, 1)，供前向近似透射读取；该量化会丢失原材质的 clearcoat/sheen/anisotropy 与 subsurface 方向参数 |
| 4 | `Emissive` | 未缩放线性 emissive RGB；A=量化 fresnel（解码 fresnel=A/255） |
| 5 | `Depth` | R=量化深度字节（线性轴向深度，0..1 映射到 0..255，最近取整）；G=覆盖度（有效=255）；B=0；A=255 |

`PBRSurface` 必须完整产生并校验通道 0..4；`FixedColor` 必须产生通道 0。两种模式的 `Depth` 均可选，启用时产生通道 5。覆盖有效性以通道内 A 或 Depth.G 为准，背景与无效像素不得写入有效 depth；Depth 为可选增益，不改变固定 RGBA 的显示语义。`StandardAdvanced` 默认采用 `material_policy = strict`：仅接受高级字段全为零（退化为标准金属度工作流）的材质；非零 clearcoat/sheen/anisotropy 或不等值的 subsurface/thickness 明确拒绝。作者可显式设置 `material_policy = explicit_approximate`（资产 schema 3 与烘焙后端均保留该值）：严格模式对任一非零 clearcoat、clearcoat_roughness、sheen_roughness/color、anisotropy 或 power != thickness 的高级行返回 `UnsupportedMaterial`，不做隐式近似；显式近似模式才允许继续（捕获初始化记录带 `kImpostorMaterialApproximationVersion` 与完整源字段的 warning 诊断），近似算法版本 1 把 subsurface 强度取 `clamp(max(subsurface_power, thickness), 0, 1)` 编码到 Material.A 的 `1 - strength`，clearcoat/sheen/anisotropy 被忽略。此策略是可识别的有损近似（源/发布数据均保留 `explicit_approximate`，非该策略不会产生近似通道），不等于等价重建，也不声称已实现真实 subsurface 方向散射。schema 3 记录模型局部 bounds、单位 `unit` 和放置点 `anchor`（旧 schema 不再自动迁移，见 5.1）。纹理通道可指定 `storage = texture_array` 或 `storage = atlas_2d`；图集声明 `atlas_columns`/`atlas_rows` 且必须覆盖全部逻辑视角，具体契约见 3.2。

固定捕获光照由生成请求提供（默认主光方向与色温固定、环境项固定）；同一请求下重复生成一致。PBR 捕获不做前向 BRDF 光照，故运行时光源变化只影响 `PBRSurface`。

### 3.1 运行时纹理格式与 GPU/VRAM 转换

`ImpostorGenerateSpec::channel_formats[kImpostorChannelCount]` 支持**按通道独立配置**实时快照纹理的 GPU 输出格式（默认全 `RGBA8UN`，提供 `SetAllChannelFormats` / `SetChannelFormat` 便捷接口），可选 `RGBA8UN`（`PF_RGBA8UN`，4 字节/像素）、`RGB5A1`（`PF_RGB5A1`，即 `VK_FORMAT_R5G5B5A1_UNORM_PACK16`，2 字节/像素，要求偶数宽）以及单通道 `R8UN`（`PF_R8UN`，1 字节/像素，用于 `Depth` 通道，要求 4 的倍数宽）。

实时生成线程全程在 GPU/VRAM：每个视角渲染到离屏目标后，由单个 compute shader 一次性读取全部所需颜色/深度附件，按各通道目标格式编码并写入设备本地 SSBO，再由 GPU DMA 直接写入对应 `Texture2DArray` 层；不把像素读回 CPU、不经过 CPU staging 上传，也不创建任何 `.Tex2D` 文件。按需模式（`ImpostorGenerationStrategy::OnDemand`）仅捕获可见实例与相机当前请求的方向，逐视角原子发布就绪状态，未就绪方向默认回退原模型或按 `NearestReadyWithinAngle` 近似；显式 `ExportImpostorSnapshot` 对实时快照导出 PNG/TGA 时，若全部方向未就绪则明确报错拒绝。预烘焙资产的通道契约独立：`TextureArray` 通道经 `ImpostorAssetLoader` 持有受管数组份额；`Atlas2D` 通道由加载器校验并转置为快照自有的单 mip `RGBA8UN` 运行时数组（见 3.2）。实时快照可配置的 `RGB5A1`/`R8UN` 格式不改变预烘焙资产契约。

### 3.2 `atlas_2d` 作者/发布/运行时契约

- **作者输入**：`storage = "atlas_2d"`、`array_uri = "tex2d:pack(...):..."`、`atlas_columns > 0`、`atlas_rows > 0`，且 `atlas_columns * atlas_rows >= 逻辑视角数`。`width`/`height` 是单个 Impostor 单元格尺寸；完整图集固定为 `(width * atlas_columns) × (height * atlas_rows)`。图集是实际资产索引中的 `.Tex2D` 纹理，必须为解码后的单 layer、**单 mip**、`RGBA8UN`、完整像素数据；多 mip、非 RGBA8、层数不符、尺寸不符或缺失资产均拒绝，不做缩放、裁剪或 mip 拼接。作者可直接手写 TOML，也可由生成器写出。
- **单元格排列**：视角层 `layer` 使用行优先单元格 `column = layer % atlas_columns`、`row = layer / atlas_columns`。宽高不是方形也可；当前不定义旋转/翻转，单元格内像素坐标与普通视角图像一致（原点左上、`u` 向右、`v` 向下）。超出逻辑视角的剩余单元格被忽略。
- **同步与发布**：`AssetBakeTool --sync-impostor` 解析 `array_uri`，验证纹理头、完整基础 mip、网格及格式后写回：`array_guid` 是图集纹理的 AssetID；`format = "RGBA8UN"`、`mipmaps = 1`、`mip_policy = "source"`、`layer_count = 视角数`；每个逻辑视角保留一条 `[[channels.layers]]`，其 `guid` 都等于该图集 ID、`content_hash` 都等于图集文件内容哈希。`content_hash` 聚合包含 `storage`/网格/单元格尺寸，因此改像素或改网格都会使同步字段及烘焙失效；同步失败不重写 TOML，过期源被 `--check-impostor`/烘焙拒绝。发布态 `.imp.fb` 保留 storage、图集 ID 与网格，并校验每条 layer 引用同一图集 ID、单 mip/source；发布文件仍不保存哈希、URI 或路径。
- **运行时**：`ImpostorAssetLoader` 经资产索引读取受管 `.Tex2D`，将每视角单元格按行复制进单个自有的单 mip `RGBA8UN` `Texture2DArray` 上传；等待纹理队列完成后才释放 staging，上传失败不发布快照。快照的 `borrowed_channels=true` 且对自有通道设置 `owned_channels[channel]`，析构/关闭/重启时把自有数组交还 `TextureManager`；源图集资产与 `TextureManager` 的其他使用者不受影响。运行时只支持上述单 mip 布局，不生成或改写 `.Tex2D`，也没有 CPU 磁盘缓存回写。此实现是加载期同步转置，不应描述为异步/零拷贝图集采样。

## 4. 8-bit Depth

只有可选的 `Unorm8` 深度；16-bit 和自动 GPU 块压缩留待后续（BC4 等只能在实测设备/转换链后作为可选，不作为正确性前提）。正交捕获中：

```
d = clamp((depth - depth_min) / (depth_max - depth_min), 0, 1)
byte = round(d * 255)
```

`depth = dot(center - localPos, direction)`，即沿相机前向的视空间距离（越靠近观察者越小）；`depth_min < depth_max`，退化区间明确失败。解码为 `d = byte / 255`，位置：

```
localPos = center
         + right * ((u*2-1) * half_extent)
         + up * ((1-2*v) * half_extent)
         - direction * (depth_min + d*(depth_max-depth_min))
```

无压缩量化最大误差为半个步长（`0.5/255 * (far-near)`）。`coverage==0` 的像素不能用于重建或写深度；捕获深度只是可见表面的代理，不恢复背面或遮挡后的几何。

## 5. 资产与转换

作者态 `.impostor.toml` 保存生成请求、分布参数、模式、可选深度、模型/材质源身份、视角布局与通道名；工具字段（`id`、`guid`、`content_hash`）由同步/烘焙工具维护。发布态 `.imp.fb` 保存模式、版本、几何/视角映射、捕获光照摘要、通道格式及有序图层 GUID 引用，不保存作者路径、PNG/TGA 名或原始纹理文件名。源模型、配方、生成参数或任一图层内容哈希变化时烘焙失效。

离线导出为每个视角、每个所需通道写出 PNG 与 TGA 8-bit 文件及配套元数据 TOML，并记录坐标、顺序、模式与依赖。`ExportImpostorCapture` 从 `ImpostorCaptureData`（或附带 `ImpostorSnapshot` 元数据的重载）显式导出；不在渲染每帧触发。输出写入 `<output_directory>/<sanitized snapshot name>/` 子目录，文件名 `<channel>_vNNNN.png|.tga`，元数据 `<file_stem>.impostor_export.toml`：

- PNG：8-bit RGBA（color type 6）、无隔行、filter 0、顶部先行；zlib 流使用标准 stored-deflate（无外部压缩库依赖），含有效 CRC32 与 Adler32。不声称 16-bit。
- TGA：32-bit true-color（image type 2）、顶部先行、alpha 深度 8、无 RLE；标准 TGA 存储顺序为 B,G,R,A，对应逻辑 RGBA 通道字节与 PNG 完全一致（包含法线符号字节、深度字节与 alpha 覆盖）。不声称 16-bit。
- 元数据 `schema = 1`、`export_complete = true`：写出模式/深度/分布/尺寸/光照参数、逐视角 `layer` 顺序、`azimuth/elevation`、`direction/right/up`、`center/half_extent/depth_min/depth_max` 与列主序局部到裁剪矩阵 `capture_matrix`、逐通道语义/编码/颜色空间、逐文件相对路径/格式/像素布局/尺寸，以及 `[dependencies]` 中的 `model_uri`/`resolved_model_path`/来源 spec 名（可选附带 snapshot bounds）。
- 原子性：所有图像与元数据先写同一 `.staging_*` 临时目录，全部成功后按图像→元数据顺序改名；任何路径无效、写盘失败或显式取消（`ImpostorExportOptions::should_cancel`）都会清理临时与已改名文件，绝不留下标记完成的元数据；已有目标文件默认拒绝（`AlreadyExists`），仅 `overwrite_existing=true` 时显式替换。

作者态 `.impostor.toml` 的作者字段包括生成设置（`mode`/`depth`/分布参数/尺寸/`alpha_cutoff`/捕获光照）、`unit`/`anchor`/源 bounds、`[[dependencies]]`（模型、材质配方、材质数据或纹理 URI）与 `[[channels]]`（通道名、`storage` 及 `array_uri`）。`storage = "texture_array"`（默认）时引用受管 `.texarray` 资产，每层按视角顺序对应且各层 GUID 不重复；`storage = "atlas_2d"` 时引用 `.Tex2D` 图集，规则见 3.2。两种存储的逻辑层数都必须等于视角记录数：数组按视角对应实际层，图集按行优先单元格对应，图集 texture asset 必须为单 mip `RGBA8UN` 且覆盖网格。`AssetBakeTool --sync-impostor` 解析依赖与纹理索引后写回工具字段：资产 `id`、依赖 `guid`/`content_hash`（按 mount 算法计算实际源文件内容哈希）、逐视角 `[[views]]` 记录（层/方位/俯仰/基向量/中心/half_extent/depth_min/depth_max，与 `bounds` 和分布确定性对应）、通道 `array_guid`/格式/尺寸/mip/storage/网格/层 GUID 与内容哈希，以及覆盖参数、源依赖、通道图层哈希和视角记录的聚合 `content_hash`。任何源模型/材质文件、纹理内容、生成参数、bounds、storage 或网格变化都会改变该指纹；`--check-impostor` 不写盘并报告过期，`--only-impostor` 烘焙在工具字段过期时拒绝。发布态 `.imp.fb`（AssetType `imp`，逻辑路径与作者文件一致）只保存版本、身份/名称、生成参数、捕获光照摘要、bounds、逐视角记录和按必需通道有序的通道描述（图集/数组 GUID、storage/网格、格式/尺寸/mip、语义/颜色空间/编码、有序层 GUID），不保存作者 URI/路径、PNG/TGA 名、内容哈希或原始层名。解码经 `DecodeImpostorBakedData`/`LoadImpostorAsset` 严格校验版本、必需通道集合、格式、尺寸、GUID 顺序、storage/网格、层数与视角一致性；缺层、截断、错误版本/格式/GUID 或非发布态内容明确拒绝，运行时不依赖作者源。

### 5.1 格式版本与重新烘焙

Impostor 资产格式版本为 **schema 3**（`kImpostorAssetSchema`），`schema` 是作者态 `.impostor.toml` 与发布态 `.imp.fb` 的必填显式字段。不兼容的字段布局、字段语义、默认值契约或视角排列变化必须升级版本，不能复用旧版本号。PNG/TGA 导出元数据的 `schema = 1` 是独立协议，与 Impostor 资产版本无关。

- `.imp.fb` 是标准 FlatBuffers，文件标识固定为 `IMPF`。根表首个序列化字段（`PF_SerializedFlatBuffers` 序号 1，voffset 4）是显式写入的 `uint32 schema`，是发布格式不可变的版本前导契约。写入端由 AssetGen 的字段顺序与显式版本值保证；仅改变结构默认值不能改变这个槽的布局或依赖缺席读取来写版本。
- 解码端先验证缓冲长度、`IMPF` 标识、根偏移、根 vtable 及首字段的宽度/对齐/存在性，再读取 schema；非法或缺失版本立即拒绝。只有版本受支持后才运行完整反射校验和解析。schema 1、2 的 FB 没有该标识和版本前导，必须拒绝并要求从源重新烘焙；未知未来版本、缺失/截断/畸形文件同样失败，不做猜测。运行时使用现有 `ImpostorAssetError::InvalidSchema` 报告版本问题，其他畸形失败保持非 schema 错误。
- `.impostor.toml` 只接受显式 schema 3。旧版（1、2）或缺版本 TOML 必须由作者手工更新：明确填写物理单位、模型局部 bounds、放置 anchor、视角及通道布局，不自动推定米制、树根或旧八面体排序。解析、`--sync-impostor`、`--check-impostor` 和 `--only-impostor` 在版本不合格时失败且不修改源文件；没有 TOML 的发布包只能用源资产重新同步、烘焙、发布，不在运行或导入时迁移。
- manifest 的 `schema_fingerprint`、`processor_version`、`bake_step` 只是离线增量 stamp，不代替格式版本，也不随 FB 分发。I34/IV 的版本升级采用新的 schema 3；AssetGen/AssetBake 的结构、枚举和手写实现变化应触发对应步骤重烘，成功写出后才更新 stamp。资产、工具和运行时必须来自一致版本；不可混用旧 FB。

验收版本矩阵（固定样本，不依赖仓库中是否存在旧资产产物）：

| 输入 | 作者态 TOML | 发布态 FB |
|---|---|---|
| schema 1 | 拒绝，提示作者迁移；源文件不变 | 拒绝并提示重新烘焙 |
| schema 2 | 拒绝，提示作者迁移；源文件不变 | 拒绝并提示重新烘焙 |
| schema 3 | 显式字段完整时同步、烘焙并加载 | round-trip 后仅发布包加载 |
| 缺失 schema | 拒绝，不填默认版本 | 拒绝，不把默认值视为已写入 |
| 未来版本/非 `IMPF` 标识/截断或越界字段 | 版本错误或损坏诊断 | 先安全拒绝，不进入当前布局完整解码 |


### 5.2 支持范围、拒绝条件与同步回退速查

| 项目 | 支持 | 拒绝 / 明确回退 |
|---|---|---|
| 模型与材质 | 静态模型，`StandardOpaque`/`StandardAdvanced` 金属度工作流，Opaque 与 AlphaTest | AlphaBlend、Dither、蒙皮/动画、非 PBR 材质、透明源与深度目标结构不合约时拒绝；不回退为另一种材质语义 |
| 材质近似 | `material_policy = explicit_approximate`，近似算法版本 1（`Material.A = 1 - clamp(max(subsurface_power, thickness),0,1)`，忽略 clearcoat/sheen/anisotropy 并输出 warning 诊断） | 默认 `strict` 对任何非零 clearcoat/sheen/anisotropy 或 `power != thickness` 返回 `UnsupportedMaterial`；近似不声称等价重建或真实 subsurface 散射 |
| 作者态 `.impostor.toml` | 显式 `schema = 3`、生成设置、`unit`/`anchor`/bounds、`[[dependencies]]`、`[[channels]]`（`texture_array` 或 `atlas_2d`）、视图/通道/存储完整且与源依赖一致 | 缺失/旧 schema 1/2、缺显式单位/anchor/bounds、缺依赖/通道、层数与视图不一致、图集未覆盖网格、非单 mip RGBA8 图集、外源哈希过期：`--sync-impostor`/`--check-impostor`/烘焙失败且不写半成品 |
| 发布态 `.imp.fb` | `IMPF` + 显式 `schema = 3`，仅发布字段；经受管索引解码并校验必需通道/格式/尺寸/GUID 顺序/storage/网格/层数 | schema 1/2、缺失/未来版本、缺失 `IMPF`、截断/越界、缺层或契约不符整体拒绝并回退真实模型，不采样部分数组 |
| 纹理存储与排列 | `texture_array` 按视角层顺序，或 `atlas_2d` 行优先单元格（`column = layer % columns`、`row = layer / columns`）；加载期转为单 mip RGBA8 `Texture2DArray` | 多 mip、非 `RGBA8UN`、层数/尺寸/网格不符、缺资产均拒绝；运行时只读发布资产，不生成/改写 `.Tex2D` 或磁盘缓存 |
| 实时纹理格式 | `RGBA8UN`（4 B/px）、`RGB5A1`（2 B/px，偶宽）、`R8UN`（1 B/px，宽度为 4 的倍数，用于 Depth）按通道独立配置 | 奇数宽 RGB5A1、非法宽度/格式、超过预算或转换失败拒绝/回退真实模型；实时路径 GPU/VRAM 转换与 DMA 写层，不回读 CPU、不写 `.Tex2D` |
| 同步回退边界 | 捕获提交与完成由队列提交凭据/栅栏证明，`StepIncremental` 可非阻塞推进视角提交 | GPU 转换/发布完成后的 `TextureManager::ChangeTexture2DArray` 仍走同步受栅栏保护路径并计入 `sync_conversion_fallbacks`；不宣称纹理发布已全异步；图集加载期转置为同步上传 |

PNG/TGA 只是作者态中间物，也是 ULRE 运行时唯一支持的离屏导出形式；ULRE 不包含 `ImpostorTexConv` 或任何 `.Tex2D`/语义 mip 生成 API，实时生成路径不创建 `.Tex2D` 文件。发布运行时只通过索引与烘焙资产读取既有的 `.Tex2D`/`.imp.fb`。离线转换由外部部署的 `TexConv.exe` 在 ULRE 之外执行（ULRE 不负责查找/启动该进程）：

- RGBA8 通道：4 通道 PNG/TGA 由外部 TexConv 使用 `/RGBA:RGBA8` 转换，正确性基线是仅 base mip 的未压缩 RGBA8 `.Tex2D`；不启用普通 `/mip`，元数据必须如实声明单级 mip。
- 8-bit Depth 离线：外部工具从深度通道 RGBA PNG/TGA 取 R 字节，写成单通道 8-bit 灰度 TGA，再以 `/gray /discard_alpha /R:R8` 转换；输出 R8 `.Tex2D` 仅 base mip，level0 必须与深度 R 通道一致（覆盖度 G 仅供捕获/元数据参考）。
- 语义化 mip（如需）：ULRE 不再内置生成器；外部离线工具必须自行完成覆盖加权降采样：BaseColor/ShadedColor 只对有效覆盖像素平均 RGB、alpha 记录覆盖比例；Normal 只平均有效覆盖像素并在每级重新单位化（保留负 Z）；Material 用 BaseColor 覆盖排除透明像素；Emissive 保留 fresnel 加权；Depth 以 G 为覆盖加权 R 并重新量化为 R=深度、G=覆盖比例、B=0、A=255。写入 `.Tex2D` 的完整 mip 链须遵循引擎每级至少 8 字节的布局并通过 `DecodeTexture2DFromFileBytes` 验证；由于引擎 `.Tex2D` mip 布局按 2 的幂计算，非 2 的幂尺寸无法安全写入完整链。普通 `/mip` 不满足 coverage/normal 语义，禁止用于上述通道。

## 6. 运行时与所有权

- 实时生成按请求在运行时执行，结果在当前场景经同一版本化 `ImpostorSnapshot` 立即使用；分帧执行不算失败。只有全部所需视角/通道在 GPU 完成渲染、compute shader 格式转换并直接写入目标 `Texture2DArray` 层后才原子发布新快照；旧快照继续有效，直到引用释放。实时路径不读回 CPU、不使用 CPU staging 上传、不写 `.Tex2D` 文件；`ImpostorCaptureRenderer::CaptureAll` 的 CPU 读回仅用于显式 PNG/TGA 导出与离线作者态捕获，不在生成作业热路径中调用。
- 多观察视图通过 `ImpostorBillboardBatch::CreateView` 建立独立视图槽（独立实例行批次，共享同一快照纹理与 PBR 视图元数据），`BindView` 只启用当前绘制视图；同一对象在不同相机/RT 间交替绘制时各自行数据不互相覆盖。新视图默认未绑定，切换视图不重建纹理。
- 运行时 `SetSnapshot` 仅在快照校验、句柄包装和全部视图批次绑定全部成功后替换；失败保留旧快照与绑定并返回原因（`ResourceNotReady`/`InvalidSpec`/`GpuFailed`）。替换成功后旧纹理句柄按 GPU 静默退休，已有相机的视图立即按新布局重选图层；未支持实例变换或资源未就绪的实例隐藏 Billboard 并标记 `fallback_to_model`，由调用方保留真实模型。范围外默认回退，`NearestEdge` 仅显式设置时近似。
- 预烘焙通过受管纹理数组/资产加载所有通道；缺少任一必要通道、版本不符、GUID 错配、截断或资源未就绪时整体失败并回退真实模型，不采样部分数组。`ImpostorAssetLoader` 经受管资产索引读取 `.imp.fb` 并校验发布态字段，再在每个必需通道取得 `texarray:pack(<mount>):id:<array_guid>` 的受管 `TextureAsset` 句柄，由 `TextureStreamingSystem` 逐层流送；启动前核对数组契约（ID/尺寸/格式/mip/有序层 GUID）与烘焙通道一致，`Update()` 仅在必需通道全部整组 Ready 且底层纹理数组尺寸/层数/格式/mip 一致时事务性生成借用纹理的 `ImpostorSnapshot`（`borrowed_channels=true`，析构不销毁管理器拥有的纹理）。任一通道缺失/加载失败/契约不一致、取消或重启都丢弃半成品并保持原模型回退；取消后迟到完成不复活快照，可再次 `Start` 重试；`Shutdown`/析构放弃快照引用，不使在途受管数组操作悬挂。
- 生成与加载资源归管理器所有。业务层只持句柄/借用；取消、失败、退出和 GPU 在途按管理侧完成凭据退休，不直接销毁托管资源。`ImpostorJobManager::Shutdown`（析构自动调用）取消全部在途作业、等待设备静默并清空作业/发布表，外部仍持有的旧快照保持有效。
- 捕获路径支持 Opaque/AlphaTest 覆盖；AlphaTest 丢弃在写入颜色/深度之前发生。固定像素 Billboard 不投射阴影；Impostor 首期阴影使用原模型或显式简化代理，不支持基于 Impostor 深度的精确阴影。
- LOD 可见性由独立边界适配器 `ImpostorLodController` 负责，而不是复用 `ModelTemplateManager` 的模型模板 LOD 槽（后者只能绑定其它模型模板，无法表达 Billboard Impostor，不假装已接通）：控制器将 `ImpostorBillboardBatch` 的单个实例与承载原模型的实体关联，按模型局部 AABB 投影后的屏幕占比 `max(像素宽/视口宽, 像素高/视口高)` 切换；`enter_screen_ratio < exit_screen_ratio` 双阈值迟滞，切入 Impostor 需 `ratio <= enter`，回到原模型需 `ratio >= exit`，阈值带内保持原状态，距离往返不抖动。快照未就绪、变换不支持、范围外默认回退、配置无效或行更新失败时恢复原模型颜色并隐藏 Billboard。切换时 Billboard 选层/中心/尺度/朝向来自同一快照 framing，与模型包围盒中心和捕获基一致。
- `enable_dither_crossfade` 启用时，`[enter, exit]` 过渡带内的权重 `t = clamp((exit - ratio)/(exit - enter), 0, 1)` 同时驱动两侧：Impostor 实例行 `flags[22..30]` 保存 9-bit 量化权重（0 = 1.0），批次切换到 `Dither` 覆盖模式并在 PBR/FixedColor alpha 上乘该权重；模型实体在淡化期间使用世界受管的**私有组合行**（由 `WorldRenderData` / `InstanceCustomDataRowTable` 持有租约，保留共享基础色 RGB、合成 `custom_color.a = 基础色.a × (1 - t)`，由 `EntityGPU::custom_data_index` 发布），共享基础色行不被淡化改写；淡化结束、实体销毁或替换时私有行按提交凭据归还，陈旧行号 fail-closed。该组合色在 `StandardOpaque`/`StandardAdvanced` 前向着色器中用同一屏幕阈值 `HGLDitherThreshold` 做互补丢弃（模型保留 `d >= t`，Impostor 保留 `t >= d`）。过渡带内不抑制模型主颜色且显式启用 Billboard；`t → 1` 离开进入阈值后模型主颜色抑制，`t → 0` 跨出退出阈值后隐藏 Billboard、恢复模型权重 1。行/资源/权重更新失败或缺少可用自定义数据时回退原模型并报告原因，不把 CPU 权重数值当作已实现 GPU 过渡。当前互补 dither 覆盖 `StandardOpaque` 与 `StandardAdvanced` 前向域，其它模型域不声称支持。
- 隐藏原模型颜色只设置 `WorldSpatialState::SetEntityMainPassSuppressed`（独立于 `SetEntityVisible` 真值）：主颜色 pass 的收集事实与 `EntityGPU` 可见派生位将其视为不可见，普通实体（`GeometryData`）与 GPU 模型展开（`GPUModelRefComponent`）共用该收集/发布路径；阴影 pass 不受抑制，原模型或挂在其上的既有 `ShadowProxy`（含卡片代理）阴影表示保持可见且不重复绘制。`ImpostorLodDecision::model_shadow_visible` 如实报告原模型当前阴影配置，控制器不修改 `ShadowProxy`。
- ECS 自动单实体显示：实体添加 `ImpostorComponent` 并设置 `asset_uri` 即可，`EnsureCoreEcsSystems` 注册的 `ImpostorComponentBuildSystem` 在 `RenderBatch` 阶段（先于实例批次构建）按当前 pass 生效相机刷新组件；开发者不手工创建 `ImpostorAssetLoader`/`ImpostorBillboardBatch`。同一 URI 的多个实体归入同一资产组，共享一个 loader、快照与共享 `ImpostorBillboardBatch`（批容量按 4 起步按需增长，槽位回收复用），每组每相机只调用一次 `UpdateForCamera`。实体世界变换先与资产 `anchor` 对齐（`world * translate(-anchor)`），bounds/framing 仍保持模型局部坐标语义；禁用/移出实体释放槽位，URI 改变移到新组并回收旧组，空组销毁 loader/batch。加载中或失败时 `visible=false` 并暴露 `load_state`/`reason`，迟到成功仅在仍绑定且 Ready 后显示；纯显示组件未就绪只隐藏并报告，不伪造真实模型回退（模型/LOD 切换由独立适配器负责）。该自动系统在无相机的 pass 只推进 Refresh，不绘制。
- 增量按需捕获：`ImpostorJobManager::StepIncremental` 以 `SetMaxInFlightCaptures` 限制全局在途渲染数，轮询已提交视角的队列提交凭据而不阻塞等待；完成后的 GPU 转换与 `TextureManager::ChangeTexture2DArray` 发布仍走同步受栅栏保护的完成路径（明确保留的回退，不宣称纹理发布已全异步）。`Step` 保留原有同步完成语义；取消会同步收敛已提交渲染。失败尝试也消耗每次 Step 的捕获预算，视图失败次数与显式重试策略不变。
- CPU 权威模型实例批次：`GPUInstancedModelBatchComponent` 的矩阵数组由 `ModelBatchBuildSystem` 暂存到模型展开竞技场，GPU 模板展开按实体描述符遍历全部实例并逐部件输出；不创建每实例 ECS 实体。外部 `device_matrices` 缓冲以 BDA 直接读取。组件可选配置 `impostor_snapshot`（预解析快照）或 `impostor_asset_uri`（异步加载）、`lod_enter_screen_ratio` / `lod_exit_screen_ratio` 迟滞阈值与 `enable_dither_crossfade`；CPU 权威批次逐实例按屏幕占比分类，远实例进入共享 `ImpostorBillboardBatch`，近实例保留真实模型矩阵，过渡带内两侧使用互补 dither alpha。`material_runtime_row` 缺省时按模板 Shading Group 行解析。CPU 批次可通过 `instance_ids`（`AddMatrix(m, id)` / `SetInstanceId` / `RemoveMatrixAt`）提供与矩阵一一对应的唯一非零 64 位稳定实例 ID；迟滞状态按 ID 迁移，重排、删除中间实例或纯变换更新不会串用或重置，同槽位换 ID 从真实模型重新分类。未提供 ID、含 0 或重复 ID 时退化为按槽位迟滞：仅保证实例数不变时保留状态，实例数变化即全部从真实模型重新开始。屏幕占比分类与 Billboard 放置统一使用 `matrix * translate(-anchor)`，非中心 anchor 同时影响选级和画面位置；迟滞状态按观察相机独立缓存（最多 8 个相机，超出淘汰最旧项），相机 A 在带内保持模型时切到相机 B 进入 Impostor 再切回 A 仍保持各自状态。`ModelBatchBuildSystem` 在分配 Billboard 前先检查实例数不超过 `kModelExpansionBatchMatrixCapacity`（65536），超限直接报告 `CapacityExceeded` 而不创建大规模批次；`GPUCullSystem::SetModelBatchMatrices` 同时拒绝单批超限、跨批累计超过竞技场矩阵容量和空矩阵指针，`SetModelBatchExternalMatrices` 拒绝空地址/超限计数。两阶段 HZB 下批次不参与 early 输出与 part history，在 late 阶段每帧重新剔除并输出（安全回退，不冒充两阶段缓存）。外部 `device_matrices` 是调用方拥有的借用缓冲：组件不释放，每帧/每 pass 校验非空缓冲地址并重新登记 BDA；调用方必须在 GPU 完成使用前保持该缓冲有效，改为 CPU 矩阵或置空后立即释放前应先静默设备。外部 GPU 权威批次（`device_matrices` / 受管 `device_source`）与 CPU 权威批次共用模板展开和 GPU 批次输出路径；当前外部来源仅在 `AutoGenerate` 时由 `ModelBatchBuildSystem` 经 `GPUCullSystem` 的 GPU classify 与有界需求反馈环发布逐实例模型/代理决策，并通过同一 `InstanceRenderPipeline` 间接指令入口绘制，外部来源的预解析快照/烘焙 URI 尚无 GPU 自动布局路径（保持真实模型，详见 6.1/6.2）；CPU 权威批次支持 `AutoGenerate`、预解析快照与批次级烘焙 URI 路径。默认可见行/decision/proxy 上限为 `ULRE_MAX_VISIBLE_ENTITIES=40960`（矩阵存储上限 `kModelExpansionBatchMatrixCapacity=65536`），超限返回 `CapacityExceeded`/模型回退，不截断或部分预留。逐槽 `ReadbackModelBatch*` 属于测试/诊断路径，不进入正常帧提交；实测与正常路径审计见 `doc/I42-h2-capacity-sync-evidence.md`、`doc/I42-h2-normal-path-audit.md`。
- 世界尺寸 Impostor 批次可通过 `ImpostorBillboardBatch::SetCastShadow` 显式进入普通阴影 pass，投影其 `ShadedColor` 数组覆盖；默认关闭，FixedPixelSize 与 Dither/AlphaBlend 不接受。启用后使用独立的 shadow-only 管线批次（`InstanceRenderPipeline::SetBatchShadowProjectionOnly`，仅普通阴影 pass 绘制，颜色与卡片层 pass 跳过），其行数据由 `ImpostorBillboardBatch::UpdateShadowForCamera(light_camera)` 按光源方向选取已就绪视角层重建，不再复用主相机颜色行；`SetInstanceShadowEnabled` 选择参与光源方向投影的实例，缺视角或资源失败的实例隐藏阴影行并在 `GetShadowInstanceState` 标记 `fallback_to_model`。CPU 批次在普通 CSM 阴影 pass 中按各 cascade 光源相机的实际视图方向逐实例重建：主相机分类为远 Impostor 的槽位投影光源方向 Billboard，近处真实模型、crossfade 过渡、非均匀缩放/缺失资源回退实例只投影真实模型，二者互斥；光源方向缺视角的远实例单独回退真实模型阴影，整批更新失败才回退并报告 `ShadowUnsupported`。阴影 pass 不再改写主相机的 LOD/迟滞状态。PBR 批次从 ShadedColor 覆盖投影；仍是平面代理投影，不宣称精确几何阴影。
- 阴影支持边界补充：上述逐实例光源方向阴影与真实模型/代理互斥回退属于 CPU 权威批次路径；GPU 权威外部批次（`device_source` 或旧 `device_matrices`）在阴影 pass 中按 fail-closed 清空批次输出（`disable_shadow_rows` + `SetModelBatchEmpty`），当前不提供外部批次的阴影代理，不把 `impostor_cast_shadow` 误报为 GPU 外部批次阴影能力。F1 的 shadow observation slices 仍是诊断输入（`suppress_model=false`），生产阴影抑制保持未开启。
- 交叉渐隐的模型侧通过 `HGL_ALPHA_DITHER_COMPLEMENT_V1` 编译变体启用 `VertexColor` varying：模型覆盖权重经 `InstanceCustomData.a` 到达片元，`forward_lit` 与 `shadow_caster_masked` 使用与 Impostor 标准 dither 互补的阈值条件。`GPUModelRefComponent::crossfade_dither_active` 仅在控制器写入部分覆盖权重时为真。
- 图像/读回和示例必须有限帧或外部超时；无 GPU 返回 77 跳过，不算通过。

### 6.1 I42 GPU 批次与按需生成契约（已验收）

- 组件入口：`GPUInstancedModelBatchComponent` 是唯一的数据承载；CPU 权威使用 `cpu_matrices`/`instance_ids`，GPU 权威优先使用受管 `GPUModelBatchMatrixSource device_source`（buffer/offset/count/layout/topology/lease/producer completion 必须成套有效），旧兼容 `device_matrices` 为调用方借用的裸 BDA 来源；两类来源与 CPU 来源互斥，冲突按 `InvalidDeviceBuffer` 拒绝。组件不释放借用缓冲，调用方须在 GPU 完成使用前保持其有效。
- 构建与分类：`ModelBatchBuildSystem::OnBuild` 每 pass 先复位本 pass 批次；颜色 pass 在实时需求开启时仅调用一次有界 `PollModelBatchDemandRequests`。CPU 批次逐实例分类/迟滞，支持 `BakedAssetUri`（批次级 `ImpostorAssetLoader`）、`PreResolvedSnapshot` 与 `AutoGenerate`（CPU 侧发布/快照绑定）；GPU 权威批次通过 `GPUCullSystem::ReserveModelBatchOutput`、`BindModelBatchGpuOutput`、`SetModelBatchClassifyParams` 和 GPU classify 发布模型/代理决策，再由 `InstanceRenderPipeline::GetModelBatchGpuDrawSource` 间接绘制。当前 GPU 权威外部来源只有 `AutoGenerate` 会建立自动方向布局、视图元数据、就绪位图与需求反馈并允许代理切换；外部来源声明 `BakedAssetUri`/`PreResolvedSnapshot`/Legacy 时不进入该 GPU 自动布局路径，保持真实模型绘制（不隐式加载或回退到 CPU 路径）。分类/决策失败不得截断批次或伪装成成功；`GetUploadState`、模型/代理/回退计数和 `GetSourceGenerations` 是公开诊断口径。GPU 权威批次的 CPU 计数访问器不反映逐实例 GPU 决策，示例/诊断读取真实状态须使用有界只读决策接口并标明诊断属性，不得进入正常引擎帧提交。
- 阴影与观察者：F1/F2/F3 的稳定观察者/光向级联契约继续生效：CSM 按所属观察者冻结快照与光源实际矩阵选层，每级联使用独立 `ImpostorBillboardBatch` shadow slot；阴影先行只推进一次观察历史，颜色 pass 复用；缺光向层或阴影不支持时该级联回退真实模型，`FixedPixelSize` 永不投影，真实模型与代理不双投影。
- 按需生成与共享：`ImpostorDemandCoordinator` 以生产域/订阅 ticket 隔离多上下文，跨相机/批次/阴影/订阅者合并需求；`FindOrSubmitOnDemand` 与逐位 `RequestView` 不依赖 CPU 矩阵；`StepIncremental` 按每 GraphicsContext 固定更新点调度，受在途、预算、公平轮转和有限重试约束，捕获失败/初始化失败/同步转换均扣预算；`ImpostorFeedbackLedger` 每宿主帧最多 16 packet × 320 B = 5120 B，反馈环只经 host-visible 有界预算读取；需求槽规划器按轮转从符合条件的批次中最多选 16 个，未选中批次不得伪造需求。`ImpostorDemandCoordinator::SetMaxCapturesPerStep` 默认 1 次捕获/宿主 token 更新，`ImpostorJobManager::SetMaxInFlightCaptures` 默认上限 4（0 复位为 4），失败视角采用有限 tick 退避重试；同一 `JobUnion` 的相同共享源实例/多观察者只申请并捕获缺失方向一次。同步纹理发布回退由 `sync_conversion_fallbacks` 显式计数，不宣称全异步。
- 容量与所有权：默认 GPU 输出上限 40960 行；`PlanModelBatchOutput` 与 `RenderBatchPipeline` 共同校验行、decision、proxy、间接段容量，40960 恰好支持，40961 明确 `CapacityExceeded` 并保持回退/零部分预留；65535/65536/65537、多批累计和多部件仅作为自定义 envelope 的 planner contract 边界。公开 `ReadbackModelBatchDecision/Observation/Row/CustomColor/IndirectCommand/Counter/DemandPacket` 仅供测试/诊断；正常帧不得全量/逐槽回读，详细静态与运行时审计见 `doc/I42-h2-normal-path-audit.md`。
- I42 验收与移交：I42-F1/F2/F3、G5/G6/G7、H1/H2 已完成，证据归档于 `doc/I42-h2-capacity-sync-evidence.md`、`doc/I42-h2-normal-path-audit.md` 与 `doc/I42-infrastructure-status.md`；I42 关闭。I43（FlightHelmet 森林示例）复用上述 `GPUInstancedModelBatchComponent` + `ModelBatchBuildSystem` GPU 批次入口及按需共享路径，不建立逐树 loader/纹理/Billboard 旁路；I43 实跑证据见 6.2，I44 继续执行文档/全链路/证据验收。

### 6.2 设备矩阵生命周期与 I43 GPU 森林示例

- **受管设备矩阵源契约**：`GPUModelBatchMatrixSource` 的 `buffer` 必须是有效 `BufferHandle` 且能经 `BufferManager::BorrowDeviceBuffer` 解析成功；`decoded byte_offset` 必须 16 字节对齐，`instance_count` 在 `1..65536` 且 `byte_offset + count*64 <= buffer_size`；`layout_version` 必须为 `kGPUModelBatchMatrixLayoutRowMajor4x4 = 1`；`topology_generation`、`lease_id`、`lease_generation` 非零；`producer_completion` 必须是真实成功队列提交（`Queue::Submit`）发布的 `GpuSubmissionToken`，不得事后拼装或猜测。任一字段缺失、越界、布局不支持、token 无效或缓冲解析失败均返回 `InvalidDeviceBuffer` 并保留模型回退，不读取部分矩阵。`device_source` 任一字段非零即视为声明，不得再同时设置旧 `device_matrices`/`device_instance_count` 或 `cpu_matrices`，冲突同样拒绝。
- **所有权与退休**：组件只借用外部缓冲，不释放 `device_source.buffer` 或 `device_matrices`。受管 `BufferManager` 缓冲由创建者持有并负责 `ReleaseDeviceBuffer`（示例在关闭时释放，退休环在 GPU 完成证据后回收）；在 GPU 仍可能使用时不得释放、改写为 CPU 矩阵或置空。旧裸 `device_matrices` 无租约/退休保护，调用方必须在 `WaitIdle`/完成证据后才可销毁或复用。`BufferManager` 在矩阵源解析失败或绑定丢失时 fail-closed，不接受失效 BDA。
- **I43 森林实现**：单个 `GPUInstancedModelBatchComponent` 实体承载全部森林实例矩阵，不创建逐树 loader/纹理/Billboard；`IMP_FOREST_SOURCE=ondemand` 使用受管 `device_source` + `AutoGenerate`，通过 GPU classify 逐实例在近处真实模型与远处 Impostor 间切换并走按需共享捕获；`IMP_FOREST_SOURCE=baked` 使用批次级 `BakedAssetUri` + CPU 权威矩阵（因 6.1 所述外部来源限制），由批次内 `ImpostorAssetLoader` 只读加载发布资产，缺失资产时整体回退真实模型。示例默认按深度行列排布实例（近排约 `ratio≈0.23` 保留模型，远排约 `ratio≈0.16` 进入代理），并记录需求/就绪/缺失/捕获/尝试/在途/模型/代理/回退/隐藏统计；逐实例可见列表来自有界诊断读回 `ReadbackModelBatchDecisionRange`（仅示例诊断路径按 10 帧节流调用，不进入引擎正常帧提交）。
- **I43 实跑证据（Windows x64 Release，AMD RX 6700 XT）**：固定 4 实例 `az=4/el=2` 运行在首帧缺视角时 `fallback=4 reason=LayerNotReady`，就绪后自动切为 `model=2 proxy=2`；真实帧回读与可见列表见 `i43-c1-forest-mix.png/raw` 与 `i43-c1-mix.log`。相机自动旋转/推拉时 `model/proxy` 随视角在 `4/0 → 1/3 → 0/4 → 2/2` 切换；`az=8/el=4`（18 层）固定镜头只请求并捕获 5 个方向（frames 30..180 保持 `capture=5`），旋转后需求与捕获按新方向逐步增至 8；自动生成全程根目录/res 无新增纹理文件；预烘焙路径无写入且缺失发布资产时回退模型。缺口：仓库不含 FlightHelmet 发布态 `.imp.fb`，示例的预烘焙成功加载画面未实测（发布资产读取契约由 `TestImpostorAssetLoadGPU`/`TestImpostorEndToEndGPU` 覆盖）。

## 7. 验证基线

I00 的固定夹具为 `res/FlightHelmet.ModelAsset/FlightHelmet.model`（6 个 Opaque PBR 材质）以及合成多材质/镂空模型（测试内创建）。单元测试核对视角方向、象限/极点/接缝、范围外策略和深度量化；GPU 测试核对通道、覆盖、遮挡、前向重光照、PNG/TGA 往返和发布加载。`TestImpostorLod`（CPU）核对双阈值配置、屏幕占比投影与主 pass 抑制/祖先继承/销毁清理；`TestImpostorLodGPU` 核对阈值迟滞往返、未就绪/无效配置回退、切换前后中心/尺度/朝向匹配、模型与 Billboard 可见性切换、网格不投射阴影及原模型阴影标志保持。

`TestImpostorGpuConvertGPU` 核对 `CaptureViewToTextures` 的纯 GPU/VRAM 转换：默认 RGBA8 与 RGB5A1（FixedColor、PBR+Depth）逐通道读回与 CPU 渲染参考对拍（RGB5A1 按硬件位序解码，5-bit 通道允许 ±1 量化误差），并验证作业层 RGB5A1 格式、字节预算（16-bit texel）及奇数宽度/未知格式拒绝。`TestImpostorPbrCaptureGPU` 的 I36 用例确认：带 clearcoat 的 `StandardAdvanced` 材质在默认 strict 策略下以 `UnsupportedMaterial` 拒绝，切到 `explicit_approximate` 后才可捕获，且输出的 BaseColor/Material 仍保持覆盖与合法编码；`material_policy` 参与 TOML 往返、资产哈希和发布态字段，不会静默混同为 strict。`TestImpostorEndToEndGPU` 为阶段门禁：对 FlightHelmet 实测 2 种材质模式 × 4 种视角分布 × Depth 开/关的实时作业生成与通道/选层/可见渲染（含一个 PBR+Depth 的 RGB5A1 快照渲染）；并执行单条链路：实时生成并显示（RGB5A1 固定色快照，确认无 `.Tex2D` 运行时输出）→ `ExportImpostorCapture` 输出 PNG/TGA+元数据 → 测试内本地 `.Tex2D` 夹具（真实离线 TexConv 转换属于 ULRE 外部工具链，不在运行时测试中）→ 生成 `.texarray.toml`/`.impostor.toml` → 真实 `AssetBakeTool --sync-texarray/--sync-impostor/--check-impostor/--only-texarray/--only-impostor` 烘焙 → 仅复制运行态 `.Tex2D/.texarray.fb/.imp.fb` 与精简清单到隔离 release 根（无作者 TOML/PNG/TGA）→ `ImpostorAssetLoader` 经受管流送加载并渲染显示。缺层/损坏/错误契约、材料不支持、越界回退与取消由 `TestImpostorAsset`、`TestImpostorAssetLoadGPU`、`TestImpostorFixedColorGPU`、`TestImpostorPbrCaptureGPU`、`TestImpostorBillboardGPU`、`TestImpostorLodGPU`、`TestImpostorLifecycleGPU` 等同套件覆盖；`TestImpostorPbrForwardGPU` 还以真实 `StandardOpaque` 模型与合成 Impostor 在同一帧的离屏像素读回验证：低/高过渡权重下，模型完整足迹内模型侧与 Impostor 侧 dither mask 精确互补（空洞 0、重叠 0，合成帧与两侧并集逐像素一致），且两侧保留占比分别匹配 `1-w` / `w`；`UnlitTexture` 的 `HGL_INSTANCE_TEXTURE_ARRAY` 变体现固定 `vertexColor=1`，不再经 `ResolveInstanceCustomColor(gl_InstanceIndex)` 误乘无关实体的自定义数据 alpha（此前会把 Impostor 权重变成 `w(1-w)` 并在同帧留下空洞）。并验证 `GPUInstancedModelBatchComponent` 两个实例经 GPU 模板展开实际绘制；`TestImpostorJobGPU` 验证单在途限额下两个持续按需作业的轮询推进。同帧互补验收在模型足迹内逐像素检查零空洞、零双绘与合成并集一致，并覆盖 CPU 批次的稳定实例 ID 迁移；回归命令：`ctest --test-dir build -C Release -R "^TestImpostor" --output-on-failure --timeout 300`。示例与离线流程见 `example/Impostor/README.md`。

I42-H2 的本机 Windows x64 Release 证据由 `TestCullOutputStreamContract`、`TestImpostorGpuBatchGPU`、`TestImpostorPbrForwardGPU` 实跑（退出码 0）记录：GPU timestamp/逐 pass `gpu_ms` 与提交 delta、40960 支持/40961 拒绝、诊断开启/关闭 ABBA 对照、正常路径回读审计及未覆盖项见 `doc/I42-h2-capacity-sync-evidence.md`、`doc/I42-h2-normal-path-audit.md`；未测的 65535/65536 默认 GPU 渲染、峰值显存遥测与全设备等待全局计数器在上列文档明确保留。I43 森林验收证据见 6.2 与 `example/Impostor/README.md`。

I44 文档/回归/证据审计（2026-12-21）已完成：`TestImpostorAsset`、`TestImpostorAssetLoadGPU`、`TestImpostorEndToEndGPU`、`TestImpostorGpuBatchGPU`、`TestImpostorLod`、`TestImpostorLodGPU`、`TestImpostorLifecycleGPU`、`TestImpostorJobGPU`、`TestImpostorBillboardGPU`、`TestImpostorPbrForwardGPU`、`TestImpostorShadowGPU`、`TestGPUModelComponents` 在 Windows x64 Release / RX 6700 XT 实跑全部退出码 0；最终 `ImpostorShowcase` 森林烟雾运行退出码 0（`model=2 proxy=2 fallback=0`，逐实例可见列表与 6.2 一致）。真实帧回读 PNG/raw（`i43-c1-forest-mix`、`i43-c1-forest_anim90/150`、`i44-b2-crossfade`）与逐项同步/取消/双相机/双向渐变/多视角混合/GPU 完成退休证据保存在会话 artifacts，摘要见 `i44-b2-evidence.md`。保留缺口与边界：仓库无 FlightHelmet 发布态 `.imp.fb`，示例预烘焙成功加载画面未实测；65535/65536 默认 GPU 渲染、峰值显存遥测、全设备等待计数、独立 GPU 同步 trace 时间线与设备丢失注入未验证；`texture-target-platform-visual-acceptance` 仍为外部平台阻塞项。上述未完成/未覆盖项不表述为通过。
