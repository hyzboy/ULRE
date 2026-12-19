# 纹理数组资产契约

本文是 `texarray:` 资产、同步加载、烘焙与异步流送共同遵守的契约。字段的 C++ 声明由 AssetGen 生成序列化；本文规定跨字段语义。

## 1. 作者态与发布态

- 作者态扩展名为 `.texarray.toml`，模式版本 `schema = 2`。数组名、尺寸、格式、mip 级数、mip 策略和有序层是作者维护的契约。
- 作者态每层保存 `name`、`uri`，以及工具维护的 `guid`、`content_hash`；数组自身保存工具维护的 `id`。GUID 与路径的权威映射是 `AssetIndex`/清单，内容哈希由同步工具从实际源文件计算。同步只写工具字段，不替作者修改契约。
- 发布态扩展名为 `.texarray.fb`，只保留模式、数组 ID、名称、尺寸、格式、目标 mip 级数、mip 策略和有序层名/层 GUID。不得保存作者文件名、物理路径、作者内容哈希或可重算的字节预算。
- 模式 1 没有显式数组契约，运行时明确拒绝，不按首层推断，也不保留双解析路径。

## 2. 数组契约

- `width`、`height` 必须非零且在引擎纹理尺寸上限内；`format` 是规范可读格式名，由纹理模块唯一的像素格式映射解析，不保存裸 `VkFormat` 整数；`mipmaps` 是 `1..floor(log2(max(width,height)))+1` 的具体整数。
- 层由有序表给出，顺序就是数组层号，层名唯一且稳定。交换层顺序即改变资产内容。
- 目标格式由数组声明，不从首层文件推断；首层只作为第 0 层验证。

## 3. Mip 真值与字节口径

`mip_policy` 只有两种取值：

| 策略 | 源链 | 结果 |
|---|---|---|
| `source` | 源级数 >= 目标级数 | 只复制前目标级数；较长尾部不拷入 |
| `source` | 源级数 < 目标级数 | 失败，不混用生成 |
| `generate` | 非压缩、源级数 = 1、目标级数 > 1 | 复制首级并生成到目标级数；设备必须支持所需格式的传输/blit 能力 |
| `generate` | 块压缩、或源级数 > 1 但 < 目标级数 | 失败 |

目标为 1 级时只取首级。同步装配、异步上传与烘焙共用同一个纯策略函数，不在调用点重写条件。

字节分三种口径，全部用带溢出检查的 64 位整数计算：

- **逻辑纹理字节**：目标数组实际占用的全部目标 mip，不含源文件多出的尾部 mip。
- **IO 字节**：层源文件实际读入的字节，含可能不拷入的尾部 mip。
- **上传/staging 字节**：实际进入暂存缓冲的字节；峰值按同时允许在途的任务及对齐计算。

资产只存决定逻辑占用的契约，不存耗时、带宽承诺或预算缓存。运行时可计时并分别汇报三种字节。

## 4. 身份、URI 与烘焙

- 纹理数组是独立资产类型，与单张纹理分开；层仍是普通 `Texture` 依赖。
- 数组 ID 与层 GUID 使用既有 `AssetID`。身份不按路径临时哈希生成，也不能由作者手改来掩盖错误映射。
- 开发态可按名称或文件加载 TOML；发布态按数组 ID 经索引与资产流读取 `.texarray.fb`，并核对解码出的 ID。读取失败不得静默回退到 TOML。
- 烘焙纹理依赖时先查 URI 的逻辑路径；若直接查找失败，只按解析出的 URI 类型补 `.Tex2D`、`.TexCube` 或 `.TexOct`。不得跨类型猜测后缀。
- 烘焙把材质配方中的 `texarray:` 引用解析为数组 ID；发行验收必须从最终配方入口打开数组，再按有序层 GUID 解析所有层，且发布包内不存在作者 TOML 和层文件名。
- 烘焙失效判断包含数组的模式版本、策略，以及所有层的身份、物理来源、大小、时间与内容哈希。子层替换但数组 TOML 未变也必须失败或重烘。

## 5. 加载与就绪

一次受管数组加载是管理侧拥有的操作；调用方只取得句柄、查询状态、提交取消/重试并释放自己的引用。

- 状态区分：排队、读盘、等待上传、等待 GPU 完成、全部可采样、失败、取消。
- IO 完成、上传提交、GPU 完成和渲染可见是不同事件。只有具备 GPU 完成证据并完成所需布局/可见性转换，且渲染帧开始发布的不可变快照允许该层后，层才可采样。
- `Resident` 只表示整组层全部可采样。普通材质不得采样部分数组。逐层绘制必须显式使用逐层模式；着色器用就绪层集合/数量阻止访问未完成层。
- 任一层终态失败后停止新提交，不把部分数组发布给普通材质；晚到回调不得把失败或已取消操作改回成功。
- IO 在 `LoadedFileManager` 有效时取消/排空，之后等待上传和 GPU 完成，再等待渲染引用归零。业务不得直接销毁托管资源；管理侧凭完成和引用证据退役。重复取消与关闭幂等。
- 同一数组身份的不同 URI 写法合并为同一操作与同一组层读取。

### 5.0 运行时自动加载实现（2026-12）

- `TextureAssetTable::GetOrCreateTextureArray` 只登记 URI 与规约路径，句柄立即返回 `MetaOnly`；不再在创建期同步 `LoadTextureArraySpec` / `BuildTextureArray`。
- `TextureStreamingSystem` 是 2D / Cube / Octa / TextureArray 的统一自动驱动者：
  - 普通 2D / Octa 经 `LoadedFileManager` 读盘后由 `TextureLoadCommitter` 提交；Cube 六面按 mip-major 布局由 `CreateTextureCubeFromStagingAsync/FromMemoryAsync` 提交；
  - TextureArray 先异步读规约字节（`ParseTextureArraySpecBytes`，支持开发态 TOML 与发布态 `.fb`），建立空数组容器，再逐层异步读取；每层读取回调提交 `CreateTexture2DArrayLayerFromMemoryAsync`，只寻址目标层的 mip 范围，不重建图像、不破坏已就绪层；
  - 每数组同时在途层数上限为 2（已读待上传背压）；全部层 `Ready` 后句柄才 `Resident`，普通材质等整组就绪。
- 显式逐层模式：`MaterialTextureAuthoringResource::per_layer_ready` 为 true 时，只以声明层 `TextureArrayLayerState::Ready` 作为就绪判据；`TextureAsset::BindPendingArrayTexture` 让数组容器在层上传期间可被显式逐层材质绑定，但 `TextureAsset::IsReady()` 仍为 false。默认 false 的普通材质绝不会采样部分数组。
- **部分失败语义：** 任一层终态失败后停止新 IO/GPU 准入，冻结失败前已 `Ready` 的层集合；整组标 `LoadFailed` 且不发布 `Resident`，失败层与未完成层报错。没有就绪层的未发布数组在所有任务证明已结算后由管理侧回收一次；已经对显式消费者可见的数组保留本体和就绪层，直到正常消费者/GPU 证据允许退休。迟到或重复回调只能结算自身任务，不能扩充 Ready 集或复活失败操作。
- 普通数组的操作记录、规约、共享本体、逐层 IO/GPU 任务与终止状态由 `TextureManager` 持有；`TextureStreamingSystem` 仅转发读取路由，不再保存第二份层状态。队列终态回调在释放队列锁后派发；每层上传用本次提交凭据结算，借用共享数组的任务不获得销毁目标的权限。

## 5.1 工具入口

- `AssetBakeTool --sync-texarray`：经权威索引补写/更新作者态 `id`、层 `guid` 和 `content_hash`，并校验尺寸、格式、mip 策略及源文件头。只修改工具字段。
- `AssetBakeTool --check-texarray`：只检查不写盘，包括不回写资产清单；CI 用它检测快照漂移。
- `AssetBakeTool`：把同步后的数组烘焙为仅含契约、数组 ID 与有序层 GUID 的 `.texarray.fb`。数组任一层的 GUID 映射或内容哈希与快照不一致时拒绝烘焙，必须先重新同步；发布产物解码后再次核对数组 ID 与层数。
- 发行验收在隔离包中烘焙配方和数组，再移除 `.recipe.toml` / `.texarray.toml`，保留 `.recipe.fb`、`.texarray.fb`、纹理文件及清单；从实际示例入口验证全部数组层就绪。
- Windows 自动验收入口：`scripts/ci/verify_texture_array_release_package.ps1 -Config Release`（CTest 名称 `TestTextureArrayReleasePackageGate`）。脚本只在系统临时目录生成和清理隔离包，验证实际 `TextureAsyncArray.UnlitTexture` 配方入口解析到 50 层 GUID、全部 Ready、最终 512×512/BC7UN/8 mip 契约，并覆盖错误数组 GUID、截断 `.texarray.fb`、缺一层的明确失败；无设备时返回 77 由 CTest 标为跳过。

## 6. 工作范围

迁移目标是 `BillboardSpiralShowcase`、`TextureArrayStreaming`、`GPUInstanceTextureArray`，它们改为加载独立的 50 层 `freepik_icons_50`。`TextureRectArray` 保持引用原有四层 `freepik_icons`。数组规约与示例配方位于带清单的 `res` 资产包；`ShaderLibrary` 不进入清单烘焙流程，仍作为独立的原始文本挂载。

不在本契约内：数组转码/重压缩、跨进程显存共享、发布资产热重载、把 Vulkan 数字写进资产。

## 7. 任务与测试对照

- Task 0：本契约与基线。
- Task 1–4：schema 2、AssetGen、格式/mip/字节纯函数、无探针同步加载、9 份规格迁移。
- Task 5–8：独立资产类型、工具字段同步、依赖失效烘焙、无 TOML 的发布与配方消费。
- Task 9–12：受管操作、预算与合并、非阻塞上传与就绪门控、终态/关闭与诊断。
- Task 13–16：50 层资产、三个示例迁移、全链路回归。
