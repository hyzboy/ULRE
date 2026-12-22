# 资产格式兼容性审计（A03 阶段记录）

本记录在 A02 后核对现有格式声明与读写入口。A03 尚未完成几何/图元规格的完整设备解耦，因此不宣称 A03 已完成，也不修改任何持久化格式。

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
| 几何规格 | schema 1 | `ParseGeometryAssetSpec` / `LoadGeometryAssetSpecFromTOML` 当前位于 Vulkan 文件 | `AssetBakeTool` / 规格写工具 | 本轮不升版；解析与设备创建尚未分文件 |
| 图元规格 | schema 1 | `ParsePrimitiveAssetSpec` / `LoadPrimitiveAssetSpecFromTOML` 当前位于 Vulkan 文件 | `AssetBakeTool` 等 | 本轮不升版；规格仍依赖 `PrimitiveAsset.h` 的用途枚举 |
| 纹理数组规格 | schema 2（`kTextureArraySpecSchema`） | `TextureArraySpec.cpp` / `TextureArrayLayout.cpp` | 规格与烘焙读取 | 保持 schema 2；A03 未验证全部旧产物，不宣称迁移完成 |

## A03 尚未完成的结构工作

- `GeometryAssetSpec.h` 同时包含纯规格结构、`VertexNormalFormatDesc` 的 `VkFormat` 表、`NormalFormat()` 以及 `CreateGeometryFromSpec` 声明；解析与几何创建也在同一个 `GeometryAssetFile.cpp`。
- `PrimitiveAssetSpec.h` 为了 `PrimitiveVariantPurpose` 包含运行时 `PrimitiveAsset.h`；解析与实例装配边界需要进一步拆分。
- 因此 A03 的静态描述归 Asset.Data、注册上传留设备域的验收未达成。不得通过移动头文件后留下 Vulkan 类型依赖来形式完成。

## 后续保护要求

若后续为上述拆分调整格式，必须先登记字段、生产者/消费者与回滚点，落实新写双读、转换或重烘和旧样本测试；存量未清点为零前不删除旧读路径。当前只读验证继续复用 `TestModelDependencyExtractor`、`TestAssetLoadGraph`、`TestModelLoadPlan` 与新增 `TestAssetPlanningStandalone`。
