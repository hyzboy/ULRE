# 资产元信息契约与工具索引（Asset Metadata Contract）

本文冻结「资产派生数据失效检测 + 元信息提取 + 独立工具索引库」的分层契约。
目标不是让所有资产都经过 `AssetBakeTool`，而是让每一类资产的派生步骤都能按输入与契约变化独立失效、增量更新，并向大地图/资产管理工具提供统一查询索引。

## 1. 三层职责

1. **元信息层（authored / observed）**
   - `authored`：作者态 TOML 中的期望配置（例如 `.model.toml`、`.texarray.toml`、`.impostor.toml`、`.recipe.toml`、`.material_data.toml`；纹理可选伴生 `<physical_path>.texmeta.toml`，例如 `foo.Tex2D.texmeta.toml`）。
   - `observed`：从实际产物读取/提取的事实（例如 `.Tex2D` 头里的实际格式/尺寸/Mip，以及模型 `.model` pack 内的实际包围体/计数）。
   - 两者必须分开存储；不一致时报告，不允许静默互相覆盖。
   - 资产身份始终是 `AssetID`（UUIDv7），逻辑路径只用于人工寻址。

2. **步骤级增量记录（Stamp）**
   - 每个处理步骤独立记录：步骤 ID、源文件大小/修改时间/可选内容哈希、契约指纹 `schema_fingerprint`、处理器版本 `processor_version`、状态。
   - 只有该步骤**成功写出产物**后才更新其 stamp；失败、`--dry-run`、被 `--only-*` 排除的资产不得更新。
   - 任一条件变化即判定过期：产物缺失、源变化、契约指纹变化、处理器版本变化、上次失败。

3. **独立工具索引库**
   - 独立于引擎运行时的 `.asset_summary.bin`（后者保持零分配、定长、二分查找的紧凑摘要契约不变）。
   - 以挂载包为单位生成 `.asset_meta_index.toml`，按 `AssetID` 排序，支持大地图与离线分析工具按条件筛选。
   - 索引条目区分 `authored` 与 `observed` 字段，并携带生成它的契约指纹与处理器版本。

## 2. 契约指纹

| 来源 | 生成方式 | 覆盖范围 |
|---|---|---|
| `HGL_ASSET_STRUCT` / `HGL_ASSET_CLASS` | `src/Tools/AssetGen/asset_gen.py` 在 `<Group>Meta.gen.h` 中输出 `kSchemaFingerprint_<Struct>` | 结构全限定名、字段名/顺序、TOML key、类型描述（含容器/嵌套/枚举）、序列化与编辑器旗标、字段声明文本摘要（含类内默认值初始化表达式）、嵌套结构指纹与枚举值表 |
| 手写格式（`Model` MDL4、`Texture` `.Tex2D` 头） | 各自模块维护版本常量 | 磁盘格式版本与导出规则变更 |
| 通用编解码/烘焙实现 | `processor_version` 常量 | 解析/写出逻辑变更 |

> 默认值：TOML 缺键时回退到 C++ 类内默认值，因此字段声明文本（去掉注释并折叠空白后）纳入指纹；仅改注释不改变指纹。指纹是离线失效判定材料，不是发布格式版本；FB 的 `schema`、文件标识与安全路由见 `doc/impostor-asset-contract.md` 的版本契约。枚举登记表及其数值、嵌套依赖和版本常量也影响有效契约，必须随对应类型纳入契约或明确版本。

## 3. 步骤与资产矩阵

| 资产类型 | 步骤 ID | 作者源 | 运行期产物 | 指纹来源 |
|---|---|---|---|---|
| Model | `bake_model` | `.model.toml` | `.model` (MDL4) | `ModelContract` 版本 + `ModelPackWriter` 版本 |
| MaterialRecipe | `bake_recipe` | `.recipe.toml` | `.recipe.fb` | `kSchemaFingerprint_MaterialRecipeSpec` |
| MaterialData | `bake_material_data` | `.material_data.toml` | `.material_data.fb` | `kSchemaFingerprint_MaterialDataBlockSpec` |
| TextureArray | `sync_texarray` / `bake_texarray` | `.texarray.toml` | `.texarray.fb` | `kSchemaFingerprint_TextureArraySourceData` |
| Impostor | `sync_impostor` / `bake_impostor` | `.impostor.toml`（显式 schema 3） | `.imp.fb`（`IMPF`，schema 3） | `kSchemaFingerprint_ImpostorSourceData` + `kSchemaFingerprint_ImpostorBakedData` + AssetBake processor 版本 |
| Texture | `extract_texture_meta` | `.Tex2D` + 可选 `<physical_path>.texmeta.toml` | `.asset_meta_index.toml` 条目 | `TextureContract` 版本 |
| Model 元信息 | `extract_model_meta` | `.model.toml` / `.model` | `.asset_meta_index.toml` 条目 | `ModelContract` 版本 |

说明：
- Meshlet、LOD 等离线导入数据仍只由 `GLTFConvert` 生成；`AssetBakeTool` 与索引工具只消费配置/实测结果，不承担运行时或烘焙期切分。
- `TexConv` 保持零 HGL 依赖（独立发布）；纹理元信息提取由独立工具读取 `.Tex2D` 头或作者态 `<physical_path>.texmeta.toml` 完成。

## 4. 持久化位置

- 烘焙状态（`schema_fingerprint`、`processor_version` 等）写入各包 `.asset_manifest.toml` 的 `[[assets]]` 条目，缺字段的旧清单视为未记录（首次触发一次重烘）。成功状态不替代作者态版本校验：旧 TOML 先按版本契约迁移，旧 `.imp.fb` 则由运行时拒绝并重新烘焙。
- 独立工具索引写入各包根目录 `.asset_meta_index.toml`，不进入运行时加载路径。

## 5. 非目标

- 不自动迁移旧 TOML；不兼容的作者数据在解析期报错。
- 不改动运行时 `.asset_summary.bin` 结构。
- 不在运行时重新计算内容哈希。
