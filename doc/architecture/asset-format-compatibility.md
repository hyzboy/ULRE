# 资产格式兼容性审计（A03 结果）

本记录核对现有格式声明与读写入口。A03 不修改任何持久化格式；未发现需要升版的持久化变更，因此不引入双写格式。

## 当前版本与读写边界

| 资产 | 现有版本/标识 | 读取与校验 | 写入或产出 | 本次决定 |
|---|---|---|---|---|
| 模型包 | MDL4，major 4 / minor 0，魔数 `0x344C444D` | `ModelPackView`、`ModelDependencyExtractor`、`ModelLoadPlan` | `ModelPackWriter`、`AssetBakeTool` | 保持 MDL4；A02 只迁移代码位置，逐字节行为由模型依赖与加载计划测试复核 |
| 包摘要 | `ASUM`，版本 1 | `PackSummaryFormat` | 同一格式写入函数 | 不升版，保留版本拒绝路径 |
| 材质数据块烘焙 | 二进制版本 1 | `MaterialDataBlockPacking` | 同模块 | 不升版；仍由数据面负责打包 |
| 材质数据引用集 | schema 常量 | `MaterialDataReferenceSetFile` | 文件创建函数 | 保持读取兼容；替换不是本任务目标 |
| 材质纹理配置 | schema 常量 | `MaterialTextureConfigurationFile` | 文件创建函数 | 保持读取兼容 |
| 关卡规格 | schema 1；文本与 FlatBuffers 入口 | `LevelAssetFile` | `SaveLevelSpecFromFlatBuffers` | 不升版，拒绝未知 schema |
| 环境规格 | schema 1 与 2 | `EnvironmentAsset` 归一化、环境注册器接受 1..2 | `AssetBakeTool` 等 | 保留 schema 1 读入归一化；未知版本拒绝 |
| 几何规格 | schema 1 | `GeometryAssetFile` / `GeometryAssetSpec`（Asset.Data） | `AssetBakeTool` / 规格写工具 | 不升版；数据规格、解析在 Asset.Data，Vk 格式映射和创建留 Scene.Vulkan |
| 图元规格 | schema 1 | `PrimitiveAssetFile` / `PrimitiveAssetSpec`（Asset.Data） | `AssetBakeTool` 等 | 不升版；用途枚举与规格解析在 Asset.Data，实例与 GPU 对象留 Scene.Vulkan |
| 纹理数组规格 | schema 2（`kTextureArraySpecSchema`） | `TextureArraySpec.cpp` / `TextureArrayLayout.cpp` | 规格与烘焙读取 | 保持 schema 2；A03 未验证全部旧产物，不宣称迁移完成 |

## A03 结构落点

- `NTBType` 移到 `inc/hgl/scene/geo/NTBType.h`，由 Scene.Core 与 GeometryAssetSpec 共用；不携带任何 Vulkan 头。
- `inc/hgl/scene/assets/GeometryAssetSpec.h` 只含规格枚举、参数、构建参数与枚举登记；`GeometryAssetSpec.h` 旧路径保留设备扩展，含 `VkFormat` 映射与设备创建声明。解析实现移到 `src/Scene/assets/GeometryAssetSpec.cpp`，几何创建留在 `src/Scene/vulkan/assets/GeometryAssetFile.cpp`。
- `PrimitiveAssetSpec` 与解析头/实现留在资产数据域；用途枚举移出运行时 `PrimitiveAsset.h`，旧 Vulkan 路径为登记过的转发头。
- `inc/hgl/asset/generated/GeometryMeta.gen.h` 与 AssetGen 配置改用数据头；独立程序 `TestAssetPlanningStandalone` 只链接 `ULRE.Asset.Data` 与基础库即可解析几何、图元、模型包、抽取依赖并检测依赖环。

## A03 验收收口（几何/图元拆分之后）

### 目标与头文件归属

- `ULRE.Asset.Data` 的清单成员均已核对；目标元数据依赖闭包为 Scene.Core、Render.Contracts、ShaderMaterialData、CMCore/CMMath/CMAssetsManage 等数据/基础库，不链接 Scene.Vulkan、Render.Vulkan 或 ECS。
- 扫描 Asset.Data 清单源文件与头文件的直接包含：没有 Vulkan、Render.Vulkan、ECS 或 GraphicsContext 引用；唯一渲染层包含是 `PrimitiveAssetSpec.h` 对后端无关 `render/contracts/PrimitiveType.h` 的使用，符合契约依赖。
- 几何/图元的纯规格和 TOML 解析位于 `Asset.Data`；几何创建、VkFormat 映射、注册与 GPU 对象留在 `Scene.Vulkan`。材质数据块、引用集、纹理配置、纹理数组规格/加载、环境、关卡、骨骼与碰撞文件均在 Asset.Data 清单内，设备注册表/上传对象留在 Scene.Vulkan。

### 版本与旧产物验证

- 不修改持久化格式、版本或字段。包摘要、材质数据块/引用集/纹理配置、环境、关卡、纹理数组的测试覆盖旧 schema 读入或未知版本拒绝；几何、图元测试覆盖其当前 schema 和非法输入。
- 本轮实际构建并运行 14 项无设备测试全部通过：`TestMaterialDataBlockCodec`、`TestMaterialDataReferenceSet`、`TestMaterialTextureConfiguration`、`TestTextureArraySpec`、`TestEnvironmentAssetURI`、`TestGeometryAssetFile`、`TestPrimitiveAssetFile`、`TestLevelFile`、`TestAssetLoadGraph`、`TestModelDependencyExtractor`、`TestPackSummary`、`TestAssetPlanningStandalone`、`TestModelLoadPlan`、`TestStaticMeshModelProgressive`。
- 收口时修复两处迁移后验证暴露的问题：`TestPrimitiveAssetFile` 显式使用 `hgl::render::PrimitiveType` 命名空间；未命名环境资产在成功日志中不再把空 `AnsiString::c_str()` 传给格式化器导致调试运行中断（仅修正日志，不改解析结果）。
- 已构建相关 GPU 消费者 `TestLevelLoadGPU`、`TestGeometryRetireGPU` 与 `ULRE.Scene.Vulkan`/`ULRE.ECS.Render.Vulkan`；本包未运行这些 GPU 用例或进行画面比较。骨骼、碰撞由模型依赖/渐进解析测试和源码归属核对覆盖，没有单独的二进制旧样本夹具；不据此宣称外部存量资产已全部清点。

## 后续保护要求

若后续为上述拆分调整格式，必须先登记字段、生产者/消费者与回滚点，落实新写双读、转换或重烘和旧样本测试；存量未清点为零前不删除旧读路径。当前只读验证继续复用上述 14 项测试，并在涉及 GPU 资产注册的包中运行对应消费者。
