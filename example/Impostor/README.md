# ImpostorShowcase

FlightHelmet 实时 Impostor 生成、原模型/Impostor 并排对照、显式导出及预烘焙资产加载示例。

默认 `compare` 布局：左侧为真正的原始 FlightHelmet 模型（GPU 模型模板展开），右侧为实时生成的 Impostor Billboard；按住鼠标左键拖动环绕旋转相机，滚轮缩放。`forest` 模式改用单个 `GPUInstancedModelBatchComponent` 承载多个同源 FlightHelmet 实例，由批次而非逐树 loader/纹理/Billboard 管理。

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

### GPU 批次森林演示

`IMP_MODE=forest`（或 `IMP_FOREST>0`）使用单个 GPU 批次实体承载 1..64 个同源 FlightHelmet 实例。默认按深度行列布置近/远实例，近处保留真实模型、远处进入共享源 Impostor；不再创建逐树 loader、纹理或 Billboard。

```powershell
# 按需实时生成（默认）：单个批次实体 + 受管 device_source + AutoGenerate
$env:IMP_MODE="forest"; $env:IMP_FOREST="4"; $env:IMP_FOREST_SOURCE="ondemand"; $env:IMP_FRAMES="180"
$env:IMP_SIZE="64"; $env:IMP_AZ="8"; $env:IMP_EL="4"; $env:IMP_DIST="3"
build\out\Windows_64_Release\ImpostorShowcase.exe

# 移动/旋转相机：自动推拉并小幅环绕，观察逐实例模型/Impostor 切换与按需追加方向
$env:IMP_ANIM="1"
build\out\Windows_64_Release\ImpostorShowcase.exe

# 固定镜头真实帧回读与逐实例可见列表（原始 RT 落盘到当前目录，文件名含宽高与格式）
$env:IMP_ANIM="0"; Remove-Item Env:IMP_FRAMES
$env:IMP_DUMP="forest_mix"; $env:IMP_DUMP_FRAME="30"
build\out\Windows_64_Release\ImpostorShowcase.exe

# 预烘焙来源配置：批次级 BakedAssetUri + CPU 权威矩阵，只读发布资产
$env:IMP_FOREST_SOURCE="baked"; $env:IMP_BAKED_URI="imp:pack(res):impostor/FlightHelmet"
$env:IMP_FRAMES="60"
build\out\Windows_64_Release\ImpostorShowcase.exe
```

森林模式运行日志：
- `森林 GPU 批次就绪 instances=... template=... source=ondemand|baked ...`：批次创建与阈值配置。
- `森林统计 frame=... demand=... ready=... missing=... capture=... attempts=... inflight=... model=... proxy=... fallback=... hidden=... total=...`：需求、就绪、缺失、捕获、尝试、在途与逐实例模型/代理/回退/隐藏统计；统计变化时输出，并每 30 帧周期输出。
- `森林可见列表 frame=... index=... state=Model|Crossfade|Impostor|Hidden|Rejected reason=... ratio=... layer=... ideal_layer=... weight_q9=...`：来自示例每 10 帧一次、最多 64 项的连续诊断读回 `ReadbackModelBatchDecisionRange`，用于与真实回读帧对照；它不属于引擎正常帧提交路径。

I43 实测（Windows x64 Release / AMD RX 6700 XT，日志与截图保存在会话 artifacts）：
- 首次缺视角时 `frame=10 fallback=4`，可见列表四项均为 `Model reason=LayerNotReady`；`frame=16 ready=2`，`frame=20` 自动切为 `model=2 proxy=2 fallback=0`（近排 `ratio≈0.23`、远排 `ratio≈0.16`）。
- 固定 4 实例 `az=8/el=4`（18 层）在 `frame=30..180` 保持 `capture=5 attempts=5`，不重复捕获已就绪方向；旋转后需求与捕获按新方向逐步增至 8。
- 自动生成与预烘焙运行期间仓库根/res 均无新增纹理文件写入（`IMP_EXPORT` 未开启时）。仓库目前不含 FlightHelmet 发布态 `.imp.fb`，因此 `baked` 实测为只读加载失败后 `fallback=4` 的真实模型回退；发布资产成功加载契约由 `TestImpostorAssetLoadGPU`/`TestImpostorEndToEndGPU` 覆盖，不把配置路径表述为已完成预烘焙画面验收。GPU 权威外部批次当前阴影 pass 为空（不宣称外部批次阴影代理），外部来源仅 `AutoGenerate` 进入 GPU 自动布局/需求反馈路径。

### 环境变量

| 变量 | 含义 |
|---|---|
| `IMP_MODE=compare\|live\|baked\|forest` | `compare`（默认）左原始模型/右实时 Impostor 并排；`live` 单对象 LOD 切换；`baked` 并排对照且右侧加载预烘焙 Impostor；`forest` 共享源 GPU 批次森林 |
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
| `IMP_ANIM=1` | 相机距离自动往返；森林模式同时小幅环绕旋转，用于观察逐实例切换与按需追加方向 |
| `IMP_ENTER` / `IMP_EXIT` | LOD 进入/退出屏幕占比阈值（默认 `0.18` / `0.24`，要求 `enter < exit`） |
| `IMP_FOREST=1..64` | 森林实例数量（默认 8；`IMP_FOREST>0` 或 `IMP_MODE=forest` 启用单批次共享源森林） |
| `IMP_FOREST_SOURCE=ondemand\|baked` | 森林来源：`ondemand`（默认）按需实时生成（受管矩阵 publication + AutoGenerate）；`baked` 走批次级 `BakedAssetUri`（CPU 权威矩阵）只读发布资产 |
| `IMP_CROSSFADE=1` | 森林批次启用 `enter/exit` 过渡带 dither crossfade（CPU 量化权重传入 GPU 做互补 dither，不宣称 GPU 计算权重） |
| `IMP_MODEL` | 源模型 URI，默认 `pack(res):FlightHelmet.ModelAsset/FlightHelmet.model` |
| `IMP_BAKED_URI` | `baked` 模式的发布资产 URI，默认 `imp:pack(res):impostor/FlightHelmet` |
| `IMP_EXPORT=1` / `IMP_EXPORT_DIR=dir` | 快照就绪后显式导出 PNG/TGA 和元数据 TOML（仅显式导出路径写文件） |
| `IMP_FRAMES=N` / `IMP_SELFCHECK=1` / `IMP_DUMP=tag` / `IMP_DUMP_FRAME=N` | 公共有界运行、自检与真实帧回读落盘钩子（`IMP_DUMP_FRAME` 默认 8） |

## 状态与回退

- 原模型通过 `ModelStreamingSystem` 流送并走 GPU 模型模板展开；并排/`live` 模式的 Billboard 由 `ImpostorBillboardBatch`/`ImpostorLodController` 接入，独立于模型模板 LOD 槽。并排模式下左侧原模型始终显示，右侧 Billboard 随相机实时选层并保持朝向/尺寸匹配；`live` 模式才启用 LOD 控制器切换。
- `forest` 按需模式：单个批次实体通过 `ManagedDeviceMatrixSourceRegistry::UploadCpuMatrices` 以真实 GPU copy、Write 用途和提交 token 生成受管矩阵 publication，再绑定 `device_source.publication` + `AutoGenerate`；`ModelBatchBuildSystem` 通过 GPU classify 逐实例决策，首次缺少目标视角时保持真实模型（`reason=LayerNotReady`），共享源视图就绪后自动切换远处实例并为缺失方向建立一次共享捕获；固定镜头不追加已就绪方向，旋转出现新方向后才追加需求。外部 GPU 批次当前仅 `AutoGenerate` 进入该路径，阴影 pass fail-closed 不输出外部批次阴影。
- `forest` 预烘焙模式：使用批次级 `BakedAssetUri` + CPU 权威矩阵，由批次内 `ImpostorAssetLoader` 只读加载发布资产，不创建逐树资源；缺层/版本/契约不符、缺资产或加载失败时整体回退真实模型并在统计中显示 `fallback`。仓库无 FlightHelmet 发布资产时不会伪造代理画面。
- 快照未就绪、生成失败/取消、预烘焙缺层或契约不符、观察方向越出采样范围（`IMP_OUTSIDE=fallback`）或 LOD 配置无效时，日志打印原因并保持原模型可见。
- 固定像素 Billboard 不投射阴影；CPU 权威批次的逐实例阴影代理按 `doc/impostor-asset-contract.md` 的光源方向/回退边界执行；原模型及其 `ShadowProxy` 阴影保持原配置。多视角混合权重在 CPU 就绪表计算后传入 GPU 做代理重投影，不把 CPU 权重描述为 GPU 计算，也不宣称等价真实几何重建。

## 实时 GPU 转换与离线导出

- 捕获与通道转换在 GPU/VRAM 完成：离屏渲染后由 compute shader 一次性转换全部所需通道并打包为目标格式，再直接拷贝到 `Texture2DArray` 层；不回读 CPU、不生成 `.Tex2D`。`IMP_FMT=rgb5a1` 使用 `R5G5B5A1_UNORM_PACK16`（16-bit，覆盖 alpha 仅 1-bit，PBR/深度精度相应降低；默认 `rgba8` 保持完整精度）。
- 同步/异步边界：按需捕获可经 `StepIncremental` 分帧提交并轮询完成凭据，但完成后的 GPU 转换与 `TextureManager::ChangeTexture2DArray` 纹理发布仍是同步受栅栏保护的回退路径并计入 `sync_conversion_fallbacks`；不宣称全异步捕获/发布。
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
