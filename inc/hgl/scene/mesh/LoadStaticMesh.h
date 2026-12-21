#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>
#include <hgl/type/String.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/mesh/StaticMesh.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/asset/AssetID.h>
#include <vector>
#include <hgl/render/vulkan/VkFwd.h>
namespace hgl
{
    namespace io
    {
        class InputStream;
    }//namespace io
}
namespace hgl::scene
{

    class GeometryAssetRegistry;
    class GeometryVertexFormat;
    class GraphicsContext;

    /**
     * @brief 装载 `.model` 包为「图元资产 + 场景节点树」。
     *
     * 变换真源约定（T5）：`out_nodes` 每个节点的**局部 TRS**（`hasTRS`/
     * `translation`/`rotation`/`scale`）与父子关系（`parentIndex`/`children`）
     * 是 GLTFConvert 直接导出的无损数据；`localMatrix`/`worldMatrix` 只是
     * `ComposeNodeMatrices` 顺带组合出的派生便利值。
     *
     * 因此装载 ECS 时**不要**对 `worldMatrix` 做 `DecomposeTransform` 再摊平
     * 层级 —— `StaticMeshModelInstance` 将 `worldMatrix` 直接烘焙进 ModelPart 行，
     * CPU 侧只保留一个根实体（且自持资产副本，指针不会悬垂）。
     *
     * 多材质（可选）：`material_recipes` 为按源场景材质下标索引的配方表
     * （glTF `materials[]` 顺序）。每个图元按其 `material_index` 选取配方；
     * 下标缺失/越界/条目为空时回退到 `recipe`。不传（默认）则整场景共用
     * `recipe`，与既有单材质行为完全一致。选中的材质下标会随
     * `PrimitiveAsset::GetMaterialIndex()` 透给实例化层。
     */
    bool LoadModelAsPrimitiveAssets(
        ::hgl::render::vulkan::Device                     *device,
        GeometryAssetRegistry            *geo_registry,
        const GeometryVertexFormat       &geometry_vertex_format,
        const ::hgl::mtl::MaterialRecipe        *recipe,
        const OSString                   &pack_path,
        const OSString                   &base_dir,
        std::vector<PrimitiveAsset>      &out_assets,
        std::vector<StaticMeshNode>      &out_nodes,
        std::vector<int32_t>             &out_root_nodes,
        const ::hgl::mtl::MaterialRecipe *const *material_recipes = nullptr,
        const uint32_t                    material_recipe_count = 0,
        ModelMeta                        *out_meta = nullptr);

    bool LoadModelAsPrimitiveAssets(
        ::hgl::render::vulkan::Device                     *device,
        GeometryAssetRegistry            *geo_registry,
        const GeometryVertexFormat       &geometry_vertex_format,
        const ::hgl::mtl::MaterialRecipe        *recipe,
        const OSString                   &pack_path,
        const OSString                   &base_dir,
        ManagedArray<PrimitiveAsset>     &out_assets,
        ManagedArray<StaticMeshNode>     &out_nodes,
        ValueArray<int32_t>              &out_root_nodes,
        const ::hgl::mtl::MaterialRecipe *const *material_recipes = nullptr,
        const uint32_t                    material_recipe_count = 0,
        ModelMeta                        *out_meta = nullptr);

    /**
     * @brief 从**已读入内存**的 `.model` 字节构造场景（异步加载路径）。
     *
     * 与 `LoadModelAsPrimitiveAssets` 解析逻辑完全一致，只是数据来源从
     * 磁盘映射换成了内存块 —— 因此可以把「读盘」搬到后台 IO 线程，主线程只在
     * 数据就绪后做一次解析与 GPU 建 buffer。
     *
     * @param pack_bytes 完整模型包字节（本调用期间必须有效，不会被保留）
     * @param pack_name  仅用于日志/诊断的资产名
     * @note 这里创建的 `Geometry*` 由 `GeometryAssetRegistry` 的句柄持有，与同步路径一致。
     * @note `material_recipes`/`material_recipe_count` 语义与
     *       `LoadModelAsPrimitiveAssets` 相同（可选多材质表）。
     */
    bool LoadModelFromMemory(
        ::hgl::render::vulkan::Device                     *device,
        GeometryAssetRegistry            *geo_registry,
        const GeometryVertexFormat       &geometry_vertex_format,
        const ::hgl::mtl::MaterialRecipe        *recipe,
        const void                       *pack_bytes,
        const uint32                      pack_size,
        const OSString                   &pack_name,
        const OSString                   &base_dir,
        std::vector<PrimitiveAsset>      &out_assets,
        std::vector<StaticMeshNode>      &out_nodes,
        std::vector<int32_t>             &out_root_nodes,
        const ::hgl::mtl::MaterialRecipe *const *material_recipes = nullptr,
        const uint32_t                    material_recipe_count = 0,
        ModelMeta                        *out_meta = nullptr);

    /**
     * @brief 从**已打开的输入流**装载 `.model`（包裹化 / 流化路径的统一入口）。
     *
     * 语义与 `LoadModelFromMemory` 完全一致 —— 内部先把流读完到一块
     * 连续内存，再走同一份字节解析路径。存在的意义是把「资产从哪来」与「怎么解析」
     * 彻底解耦：调用方可以直接喂资产包的 `OpenAssetStream`，不需要物理路径、
     * 不需要先落盘、也不需要自己管缓冲区生命周期。
     *
     * @param stream    已定位到模型包首字节的输入流（**所有权留在调用方**，本函数不关闭）
     * @param pack_name 仅用于日志/诊断的资产名（可以是逻辑路径）
     * @param base_dir  解析外部 `.geometry` 文件名时使用的基础目录
     * @param out_meta  可选；接收 `ModelBoundsSummary` 与扩展描述占位
     *
     * @note 流的读取位置会被推进到结尾；失败不影响流的可用性。
     */
    bool LoadModelFromStream(
        ::hgl::render::vulkan::Device                     *device,
        GeometryAssetRegistry            *geo_registry,
        const GeometryVertexFormat       &geometry_vertex_format,
        const ::hgl::mtl::MaterialRecipe        *recipe,
        io::InputStream                  *stream,
        const OSString                   &pack_name,
        const OSString                   &base_dir,
        std::vector<PrimitiveAsset>      &out_assets,
        std::vector<StaticMeshNode>      &out_nodes,
        std::vector<int32_t>             &out_root_nodes,
        const ::hgl::mtl::MaterialRecipe *const *material_recipes = nullptr,
        const uint32_t                    material_recipe_count = 0,
        ModelMeta                        *out_meta = nullptr);

    /**
     * @brief 自包含模型目录装配出的材质集（下标 = pack 材质表行号 = material_index）。
     *
     * `table` 指向 `recipes`（本结构拥有配方副本，并已写入
     * `material_ssbo_binding`），可直接喂给上面两个装载函数的
     * `material_recipes`/`material_recipe_count`；`bindings` 可喂给
     * `StaticMeshModelInstance::Options::material_rows`。
     */
    struct ModelMaterialBindingSpec
    {
        std::string recipe_file;    ///< AssetSource URI（通常为 rcp:pack(...):id:...）
        std::string data_file;      ///< AssetSource URI；空 = 未声明
        int32_t     data_row = -1;  ///< 数据块行；未声明数据块时 -1
        std::string name;           ///< 展示名（可为空，不参与查找）
        hgl::asset::AssetID recipe_id; ///<烘焙 recipe 身份
        hgl::asset::AssetID data_id;   ///<可选 material_data 身份；zero = 未声明
    };

    struct SelfContainedModelMaterials
    {
        std::vector<::hgl::mtl::MaterialRecipe>        recipes;    ///< 每材质一份副本（含行绑定或分类回退配方）
        std::vector<GlobalSSBOBinding>          bindings;   ///< 与 `recipes` 平行
        std::vector<const ::hgl::mtl::MaterialRecipe*> table;      ///< 指向 `recipes`
        std::vector<::hgl::mtl::MaterialErrorKind>     errors;     ///< 与 `recipes` 平行；None = 健康
        const ::hgl::mtl::MaterialRecipe              *fallback = nullptr; ///< 首个健康配方；全坏时为 nullptr
        bool HasErrors() const
        {
            for (const auto kind : errors)
                if (kind != ::hgl::mtl::MaterialErrorKind::None)
                    return true;
            return false;
        }
    };

    /** 从已读入内存的 MDL4 包读取 MaterialTable 的 AssetID 绑定列表。 */
    bool ReadModelPackMaterialSpecsFromBytes(const void            *pack_bytes,
                                             const uint32           pack_size,
                                             const OSString        &pack_name,
                                             std::vector<ModelMaterialBindingSpec> &out_specs);

    /**
     * @brief 纯绑定装配：零磁盘扫描、零装载触发，只消费**已在注册表里**的
     *        配方与材质数据块（同步装载过、或材质车道已落地均可）。
     *
     * 匹配与行绑定规则和 `BuildSelfContainedModelMaterials` 完全一致（同一份
     * 尾段代码），差别只在配方来源：本函数查不到就返回 false，绝不代劳装载。
     * 异步通路由 `ModelStreamingSystem` 在配方门禁放行后调用它，把车道落地的
     * 数据组装成喂给 `Build()` / `AttachMaterials()` 的配方表与行绑定。
     *
     * @param specs     `ReadModelPackMaterialSpecsFromBytes` 得到的显式绑定列表
     * @param model_dir 模型目录（recipe/data 相对路径的基准）
     * @note 资源级故障不返回 false，而是按种类写入 `errors` 与错误棋盘格配方并记录日志。
     */
    bool ResolveSelfContainedModelMaterials(
        GraphicsContext                          &ctx,
        const std::vector<ModelMaterialBindingSpec> &specs,
        const OSString                           &model_dir,
        SelfContainedModelMaterials              &out);

    /**
     * @brief 从**自包含模型目录**装配材质：scene、geometry、recipe、tex2d、
     *        material_data 全部住在 pack 自己的目录里，**严禁跨目录查找**。
     *
     * 流程：
     * 1. 经统一校验器解析 MDL4，读取 MaterialTable 显式 recipe/data AssetID 与行号；
     * 2. 只按这些精确路径装载/绑定 recipe 与 material_data（不枚举目录、不按名称匹配）；
     * 3. 逐材质生成配方副本与行绑定；资源故障以分类错误棋盘格回退并写入 `errors`。
     *
     * @note 仅支持 MDL4 模型包；结构与引用校验失败返回 `false`，材质资源故障以分类回退记录在 `errors`。
     * @note 成功后 `out` 即材质真源；装载 scene 时把 `out.table` 传入即可，
     *       `out` 需活到 `PrimitiveAsset` 使用完毕（同示例自持配方副本的惯例）。
     * @note 本函数 = 「显式文件装载触发」+ `ResolveSelfContainedModelMaterials`（纯绑定）。
     *       异步路径不要用本函数，改用系统自装配（见 `ModelStreamingSystem`）。
     */
    bool BuildSelfContainedModelMaterials(
        GraphicsContext             &ctx,
        const OSString              &pack_path,
        SelfContainedModelMaterials &out);

}//namespace hgl::scene
