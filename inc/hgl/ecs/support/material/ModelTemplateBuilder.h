#pragma once

#include <hgl/CoreType.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>
#include <hgl/scene/vulkan/assets/ModelAsset.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/math/geometry/AABB.h>

namespace hgl::scene
{
    class GlobalSSBOBufferRegistry;
    class Geometry;
    class PrimitiveAsset;
}


namespace hgl::ecs
{
    class ECSContext;

    /**
     * 部件材质输入配置
     */
    struct MultiMaterialPartInput
    {
        MaterialRuntimeRowID runtime_row = INVALID_MATERIAL_RUNTIME_ROW_ID;
        uint32_t material_id = 0;
        uint32_t texture_id = 0;
        bool can_cast_shadow = true;
        bool is_opaque = true;
    };

    /**
     * 单图元模型模板构建描述
     */
    struct SinglePrimitiveModelTemplateDesc
    {
        MultiMaterialPartInput material_input{};
        bool can_cast_shadow = true;
        bool is_opaque = true;
        ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;
    };

    /**
     * 多材质模型模板构建描述
     */
    struct MultiMaterialModelTemplateDesc
    {
        ValueArray<MultiMaterialPartInput> material_inputs;
        bool by_material_index = true; ///< true: 按 PrimitiveAsset::GetMaterialIndex() 索引；false: 按部件展开顺序索引
    };

    enum class ModelTemplateBuildStatus : uint8_t
    {
        Ready,
        Pending,
        Failed
    };

    struct ModelTemplatePartInput
    {
        scene::Geometry *geometry = nullptr;
        /**
         * @brief `geometry` 的注册表代际身份（rh7-geometry-retire / R5-c3 图强制）。
         *
         * 模板行把 `geometry_id` 烘进 VRAM 却只持有裸指针，因此模板在世期间几何不得退休。
         * 本字段有效时，构建成功后据此登记 `模板 → 几何` 依赖边；无效 = 同步手工来源
         * （不经资产表退休），跳过登记，行为与接入前逐字一致。留空不影响任何既有路径。
         */
        hgl::GeometryHandle geometry_handle;
        hgl::math::Matrix4f local_matrix{1.0f};
        hgl::math::AABB local_bounds;
        MultiMaterialPartInput material;
        ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;
    };

    /// Publishes nothing until all required geometry and runtime rows are ready.
    /// uses_instance_material skips runtime-row requirements and publishes one
    /// geometry/topology group whose material facts are resolved from host entities.
    uint32_t BuildMultiMaterialModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                            ECSContext *context,
                                            const ModelTemplatePartInput *parts,
                                            uint32_t part_count,
                                            ModelTemplateBuildStatus *status = nullptr,
                                            bool uses_instance_material = false);

    /**
     * @brief 构建并注册一个包含多材质绑定的 GPU 模型模板。
     *
     * 1. 遍历 content.nodes 与 primitiveIndices，打包所有部件为连续的 ModelPartRow；
     * 2. 根据 material_inputs 为每个部件映射 material_id, texture_id, shading_group, bucket_slot；
     * 3. 统计各 shading group 与素材桶总数，在 GlobalSSBOBufferRegistry 分配并写入 GPU 模板行与部件区间；
     * 4. 组装 TemplateRenderBinding 并在 ECSContext::RenderData().TemplateMaterials() 中注册并增加材质行引用。
     *
     * @note material_inputs 必须提供已物化的 MaterialRuntimeRowID；资产实例化阶段的
     * 原始材质 SSBO 行不能代替运行期行。该接口保留用于显式多组模板构建。
     *
     * @return 模板池行号 (template_id != 0)，失败返回 0
     */
    uint32_t BuildMultiMaterialModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                            ECSContext *context,
                                            const scene::ModelAssetContent &content,
                                            const MultiMaterialModelTemplateDesc &desc);

    /**
     * @brief 构建并注册一个单图元极简 GPU 模型模板 (part_count=1, group_count=1)。
     * 具备按 (geometry_id, can_cast_shadow, is_opaque, primitive_type) 的共享缓存机制。
     * 材质数据和纹理行只作为逐实例事实，模板不持有运行期材质行。
     * 使用该模板的实体必须以自动规范化方式绑定，并提供有效的材质运行期 slot。
     *
     * @return 模板池行号 (template_id != 0)，失败返回 0
     */
    uint32_t BuildSinglePrimitiveModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                              ECSContext *context,
                                              uint32_t geometry_id,
                                              const hgl::math::AABB &local_aabb,
                                              const SinglePrimitiveModelTemplateDesc &desc,
                                              uint32_t meshlet_offset = 0u,
                                              uint32_t meshlet_count = 0u);

    uint32_t BuildSinglePrimitiveModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                              ECSContext *context,
                                              scene::Geometry *geo,
                                              const SinglePrimitiveModelTemplateDesc &desc);

    uint32_t BuildSinglePrimitiveModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                              ECSContext *context,
                                              const scene::PrimitiveAsset *asset,
                                              const SinglePrimitiveModelTemplateDesc &desc);

    /**
     * @brief 注销多材质/单图元模型模板（同时注销材质绑定并归还 GPU 模板池行与部件区间）
     *
     * @param expected_handle 调用方在创建时捕获的原始代际身份。有效时必须仍解析到
     *        `template_id` 才允许退休；行号被复用后旧句柄失效 ⇒ 拒绝，避免误杀新模板。
     *        缺省（无效）用于刚构建、尚无复用风险的清理路径。
     */
    bool DestroyMultiMaterialModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                          ECSContext *context,
                                          uint32_t template_id,
                                          hgl::ModelTemplateHandle expected_handle = hgl::ModelTemplateHandle());
}
