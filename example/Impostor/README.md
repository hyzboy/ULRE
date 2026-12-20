# ImpostorShowcase

FlightHelmet 实时 Impostor 生成、原模型/Impostor 并排对照、显式导出及预烘焙资产加载示例。

默认布局：左侧为真正的原始 FlightHelmet 模型（GPU 模型模板展开），右侧为实时生成的 Impostor Billboard；按住鼠标左键拖动环绕旋转相机，滚轮缩放。

## 运行

在仓库根目录启动构建出的 `ImpostorShowcase.exe`（未设置 `IMP_FRAMES` 时交互运行，设置后定帧退出并在统一关闭流程中收尾）：

```powershell
# 默认并排对照：左原始模型 / 右实时 Impostor（PBR / 全球面 16 方位 × 5 俯仰环 = 50 层 / 128px），左键拖动环绕全角度旋转、滚轮缩放
build\out\Windows_64_Release\ImpostorShowcase.exe

# FixedColor + 禁用 8-bit Depth 并排对照
$env:IMP_MAT=0; $env:IMP_DEPTH=0
build\out\Windows_64_Release\ImpostorShowcase.exe

# 可选 LOD 演示：原模型/Impostor 按屏幕占比切换
$env:IMP_MODE="live"; $env:IMP_ANIM=1
build\out\Windows_64_Release\ImpostorShowcase.exe

# 生成后在 build/impostor_export 显式导出 PNG/TGA 与元数据（示例用 4 层水平环加快导出）
$env:IMP_EXPORT=1; $env:IMP_DIST=0; $env:IMP_SIZE=128; $env:IMP_AZ=4; $env:IMP_EL=1
build\out\Windows_64_Release\ImpostorShowcase.exe
```

### 森林式批量演示

```powershell
$env:IMP_MODE="live"; $env:IMP_ONDEMAND="1"; $env:IMP_FOREST="8"; $env:IMP_FRAMES="30"
$env:IMP_SIZE="64"; $env:IMP_VPS="2"; $env:IMP_CAM_DIST="22"
build\out\Windows_64_Release\ImpostorShowcase.exe
```

此模式验证一个模型 LOD 主体加多个共享同一快照的 Impostor-only 实例，并按所有实例变换向作业请求方向；它不等于已完成 GPU 权威实例模型渲染、由 GPU 自动分类模型/Impostor 绘制的完整森林系统。未就绪实例保持隐藏，不声称存在独立原模型回退。

### 环境变量

| 变量 | 含义 |
|---|---|
| `IMP_MODE=compare\|live\|baked` | `compare`（默认）左原始模型/右实时 Impostor 并排；`live` 单对象 LOD 切换；`baked` 并排对照且右侧加载预烘焙 Impostor |
| `IMP_MAT=0\|1` | `0` FixedColor RGBA；`1`（默认）PBRSurface 五通道（前向重光照，与左侧原模型照明一致） |
| `IMP_DEPTH=0\|1` | 禁用/启用 8-bit Unorm Depth 通道（默认启用；无深度时 PBR 只显示主视角，不做邻视角重投影混合） |
| `IMP_FMT=rgba8\|rgb5a1\|mixed` | 实时快照 GPU 通道格式（`rgba8` 默认；`rgb5a1` 全 16-bit；`mixed` 为颜色 `RGB5A1` + 法线/材质 `RGBA8UN` + 深度 `R8UN`） |
| `IMP_ONDEMAND=1` | 开启按观察方向增量生成（仅捕获可见实例当前需要的方向，旋转后再补齐） |
| `IMP_DIST=0..4` | `0` HorizontalRing、`1` LimitedPitchBand、`2` UpperHemisphere、`3` FullSphere（默认）、`4` Octahedral（八面体分布） |
| `IMP_OUTSIDE=nearest\|fallback` | 并排模式观察方向超出分布范围时：`nearest`（默认）最近边缘近似，`fallback` 隐藏右侧 Billboard 回退 |
| `IMP_SIZE=16..256` | 捕获/纹理分辨率（默认 128，参数有界） |
| `IMP_AZ` / `IMP_EL` | 方位/俯仰采样数（默认 `16` / `5`，全球面 50 层），分别钳制到 `1..16` / `1..8` 且总层数不超过 64 |
| `IMP_VPS=1..8` | 每帧生成视角数（默认 4） |
| `IMP_CAM_DIST` / `IMP_CAM_YAW` / `IMP_CAM_PITCH` | 初始相机距离/方位/俯仰（并排默认 `3.0` / `-90` / `0`，左键拖动可全角度环绕旋转至近极点、滚轮缩放） |
| `IMP_ANIM=1` | 相机距离自动往返，用于 LOD 模式观察 `enter/exit` 迟滞不抖动 |
| `IMP_ENTER` / `IMP_EXIT` | LOD 进入/退出屏幕占比阈值（默认 `0.18` / `0.24`，要求 `enter < exit`） |
| `IMP_FOREST=0..15` | 额外 Impostor 实例数量（与主实例共享模型/快照纹理），用于森林式批量演示；建议配合 `IMP_MODE=live`、`IMP_ONDEMAND=1`、`IMP_FRAMES` 限定运行 |
| `IMP_MODEL` | 源模型 URI，默认 `pack(res):FlightHelmet.ModelAsset/FlightHelmet.model` |
| `IMP_BAKED_URI` | `baked` 模式的发布资产 URI，默认 `imp:pack(res):impostor/FlightHelmet` |
| `IMP_EXPORT=1` / `IMP_EXPORT_DIR=dir` | 快照就绪后显式导出 PNG/TGA 和元数据 TOML |
| `IMP_FRAMES=N` / `IMP_SELFCHECK=1` / `IMP_DUMP=tag` | 公共有界运行、自检与回读落盘钩子 |

## 状态与回退

- 原模型通过 `ModelStreamingSystem` 流送并走 GPU 模型模板展开；Billboard 由 `ImpostorBillboardBatch`/`ImpostorLodController` 接入，独立于模型模板 LOD 槽。并排模式下左侧原模型始终显示，右侧 Billboard 随相机实时选层并保持朝向/尺寸匹配；`live` 模式才启用 LOD 控制器切换。
- 快照未就绪、生成失败/取消、预烘焙缺层或契约不符、观察方向越出采样范围（`IMP_OUTSIDE=fallback`）或 LOD 配置无效时，日志打印原因并保持原模型可见。
- 固定像素 Billboard 不投射阴影；原模型及其 `ShadowProxy` 阴影保持原配置。

## 实时 GPU 转换与离线导出

- 实时生成全程在 GPU/VRAM 完成：离屏渲染后由 compute shader 一次性转换全部所需通道并打包为目标格式，再直接拷贝到 `Texture2DArray` 层；不回读 CPU、不生成 `.Tex2D`。`IMP_FMT=rgb5a1` 使用 `R5G5B5A1_UNORM_PACK16`（16-bit，覆盖 alpha 仅 1-bit，PBR/深度精度相应降低；默认 `rgba8` 保持完整精度）。
- CPU 侧只保留显式 PNG/TGA 导出：`IMP_EXPORT=1` 调用 `ExportImpostorCapture` 输出每视角/通道 8-bit RGBA PNG、32-bit TGA 与元数据 TOML；ULRE 不再内置 `ImpostorTexConv` 或 `.Tex2D` 写入 API。

## 离线转换、烘焙与加载

导出目录包含每个视角/通道的 8-bit RGBA PNG 与 32-bit TGA，以及 `*.impostor_export.toml` 元数据。按元数据执行（转换在 ULRE 之外的离线阶段用外部 `TexConv.exe` 完成）：

1. 用部署的 `TexConv.exe` 把颜色通道 PNG/TGA 转为 RGBA8 `.Tex2D`（`/RGBA:RGBA8`，仅 base mip）；可选 Depth 通道先由外部脚本取 R 字节写为灰度 TGA，再以 `/gray /discard_alpha /R:R8` 转为 R8 `.Tex2D`。如需语义化 mip（覆盖加权颜色、法线重新单位化、深度覆盖加权等），由外部离线工具生成并通过 `DecodeTexture2DFromFileBytes` 校验；ULRE 不提供该生成器。
2. 按每通道逐视角图层顺序组装 `TextureArray`（`.texarray.toml` 或 `.texarray.fb`），每层与视角图层 GUID 对应。
3. 编写作者态 `.impostor.toml`，显式声明 `schema = 3` 及单位、bounds、anchor，引用源模型/材质依赖与各通道 `TextureArray`，参数与导出元数据一致。旧 schema 1/2 TOML 需由作者明确填写这些字段后迁移；旧 `.imp.fb` 运行时拒绝并需重新烘焙，不在加载时迁移。
4. 在仓库根目录运行烘焙流程（按需传入 `--mount asset_mount.toml`）：

```powershell
build\out\Windows_64_Release\AssetBakeTool.exe --mount asset_mount.toml --sync-texarray
build\out\Windows_64_Release\AssetBakeTool.exe --mount asset_mount.toml --sync-impostor
build\out\Windows_64_Release\AssetBakeTool.exe --mount asset_mount.toml --check-impostor
build\out\Windows_64_Release\AssetBakeTool.exe --mount asset_mount.toml --only-impostor --force
```

5. 确认索引已挂载后以预烘焙资产运行：

```powershell
$env:IMP_MODE="baked"; $env:IMP_BAKED_URI="imp:pack(res):impostor/FlightHelmet"
build\out\Windows_64_Release\ImpostorShowcase.exe
```

发布态 `.imp.fb` 使用 `IMPF` FlatBuffers 文件标识与根表首字段显式 `schema = 3`，只包含模式、视角/通道契约与图层 GUID，不依赖作者 PNG/TGA 或源模型路径；源模型、配方、生成参数或层内容变化以及结构/枚举契约变化后需重新同步/烘焙，AssetBake 以清单 stamp 判断失效并仅保留成功写入的记录。
