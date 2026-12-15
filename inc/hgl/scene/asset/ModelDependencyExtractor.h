// ModelDependencyExtractor.h — 从模型包 / 材质配方里抽出依赖，喂给 AssetLoadGraph
//
// 阶段三的关键约束：**不装载也能知道要装什么**。
// 因此这里的两个函数都只读原始字节 —— 不碰 `GraphicsContext`、不建 GPU 资源、
// 不解析几何顶点，只把「引用」翻成规范化身份后写进图里。
//
// 依赖来源全部来自 MDL4 的显式 AssetID 引用：
//   1. `MaterialTable` 的 recipe/data ID 与行号
//   2. `Primitive.geometry_index -> GeometryTable -> geometry AssetID`
// 纹理依赖不在模型包里，而在各配方的 `[[textures]] resource_id`，
// 由 `ExtractRecipeDependencies` 处理。

#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/asset/AssetLoadGraph.h>
#include <hgl/type/String.h>
#include <hgl/type/ManagedArray.h>

#include <cstdint>

namespace hgl::scene
{
    /// 把包内相对名接到基准目录上。`base_dir` 为空时原样返回；
    /// 否则保证中间只有一个 `/`（`base_dir` 末尾带不带分隔符都可以）。
    AnsiString JoinAssetRef(const AnsiString &base_dir, const AnsiString &name);

    /**
     * 模型包里的一条材质引用。
     *
     * `name` 是**给人看的材质名**（`Chessboard`），`key` 是**给图用的身份**
     * （`material_recipe:abeautifulgame.staticmesh/abeautifulgame.0.chessboard`）。
     * 两者都要：配方文件名按名字匹配，依赖边按身份连接。
     */
    struct ModelMaterialEntry
    {
        AnsiString  name;           ///< NameTable 中的展示名（可为空，不参与身份判定）
        AnsiString  recipe_ref;     ///< MaterialTable 显式给出的 recipe 相对路径
        AnsiString  data_ref;       ///< MaterialTable 显式给出的 material_data 相对路径；空 = 无
        AnsiString  recipe_open_ref;///< 可直接用于 OpenAssetInputStream 的配方引用
        AnsiString  data_open_ref;  ///< 可直接用于 OpenAssetInputStream 的数据块引用；空 = 无
        hgl::asset::AssetID recipe_id;
        hgl::asset::AssetID data_id;
        int32_t     data_row = -1;  ///< 绑定行号；无数据块时为 -1
        AssetDepKey key;            ///< 规范化后的配方资产身份
    };

    /**
     * 从已取到的 MDL4 包头 + 载荷中抽出场景的外部依赖。
     *
     * @param pack_header_raw `ModelPackHeader` 条目首地址
     * @param header_len      该条目字节数
     * @param payload_raw     `ModelPayload` 条目首地址
     * @param payload_len     该条目字节数
     * @param base_dir        包内相对目录（`res` 包裹里即 `ABeautifulGame.StaticMesh/`）
     * @param scene_ref       场景自身的引用（用于规范化出根节点）
     * @param graph           依赖写进这张图（整体替换 `scene_ref` 的出边）
     * @param out_edge_count  可为 nullptr；返回实际写入的边数
     * @param out_materials   可为 nullptr；非空时写入包内材质表（名字 + 身份），
     *                        供上层按名字匹配同目录的 `*.recipe.toml`
     *
     * @return false = 包结构或跨表引用不合法。
     *                 此时**不要**把「零依赖」当成结论。
     */
    bool ExtractModelDependencies(const void *pack_header_raw, uint32_t header_len,
                                  const void *payload_raw,    uint32_t payload_len,
                                  const AnsiString &base_dir,
                                  const AnsiString &scene_ref,
                                  AssetLoadGraph &graph,
                                  int *out_edge_count = nullptr,
                                  ManagedArray<ModelMaterialEntry> *out_materials = nullptr);

    /**
     * 从配方文本中抽出纹理依赖（`[[textures]]` 的 `resource_id`）。
     *
     * 只登记 `resource_id` 明确给出的项：配方级 `TextureAsset*` 句柄是运行期对象，
     * 不在文本里出现。纹理名（`texture_name`）是语义键而不是资源位置，不能当依赖。
     *
     * @return false = 配方解析失败（键值错误）。缺 `resource_id` 不算失败。
     */
    bool ExtractRecipeDependencies(const char *content, int content_size,
                                   const AnsiString &base_dir,
                                   const AnsiString &recipe_ref,
                                   AssetLoadGraph &graph,
                                   int *out_edge_count = nullptr);
}//namespace hgl::scene
