#pragma once

#include<hgl/mtl/MtlIncludes.h>

/**
 * RenderCollectInternal.h —— 收集系统**跨实现单元**的内部辅助。
 *
 * `RenderCollectSystem` 的实现按职责拆到多个 TU。这里只登记跨实现单元共用的辅助：
 *
 *   · 实体/组件查询、实体枚举和材质事实解析；
 *   · 「primitive 类型 + 顶点格式」的采集口径（program 构建与几何级错误判据共用一份）；
 *   · 模板组 program 获取及材质配方解析、校验；
 *   · 阴影 caster 行未就绪时的重试降频常量。
 *
 * 其余辅助仍留在使用它们的 TU 内，保持内部链接（可内联、不扩大重编面）。
 * 本头文件是**实现细节**，不属于 `inc/` 公开接口。
 */

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/support/pipeline/PassCandidateExtractor.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/scene/GraphTypes.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::ecs
{
    class Entity;
    class MaterialVariantTable;

    namespace detail
    {
        namespace render_collect
        {
            /// 阴影 caster 行未就绪时的重试降频窗口：前 N 帧每帧 bump，之后每 M 帧一次。
            inline constexpr uint32_t kShadowRetryFullBumpFrames = 120;
            inline constexpr uint32_t kShadowRetryBumpPeriod     = 60;

            /// 实体名（nullptr ⇒ `"<null-entity>"`）
            const char *GetOwnerName(const Entity *entity);

            MaterialData *FindMaterialDataOf(Entity *entity);

            /// 实体的几何资产组件（无实体/无世界/未挂载 ⇒ nullptr）
            GeometryData *FindGeometryOf(Entity *entity);

            /// 统一资产解析：普通图元走 GeometryData，SplineMesh 组件走其 PrimitiveHandle。
            GeometryData::PrimitiveAssetView BorrowPrimitiveAssetForResolution(Entity *entity);

            /// Ensure the MeshDrawParams row of borrowed real geometry (including
            /// GeometryData-less Spline sources), then re-read its published row id.
            /// Missing resources/failed registration return false and stay retryable.
            bool EnsureBorrowedGeometryRowReady(ECSContext *world,
                                                const scene::PrimitiveAsset *asset,
                                                uint32_t &out_geometry_id);

            hgl::PrimitiveHandle GetSplinePrimitiveHandleForResolution(Entity *entity);

            const ::hgl::mtl::MaterialRecipe *ResolvePrimitiveAssetMaterialRecipe(
                ECSContext *world,
                const ::hgl::scene::PrimitiveAsset *asset,
                scene::PrimitiveVariantPurpose purpose = scene::PrimitiveVariantPurpose::Surface);

            /// 世界级运行期材质表（无世界 ⇒ nullptr）
            MaterialRuntimeTable *GetRuntimeTable(ECSContext *world);

            uint32_t MaterialAuthoredGenerationOf(Entity *entity);
            extern uint32_t g_fallback_recipe_builds;
            MaterialVariantTable *GetVariantTable(ECSContext *world);
            ::hgl::render::vulkan::ShaderProgram *GetForwardProgram(MaterialVariantTable *table,
                                                    const MaterialRuntimeRow *row);
            const AnsiString &ResolveAmbientProviderModule(ECSContext *world);
            uint64_t HashAmbientProviderModule(const AnsiString &name);

            /// Read-only entity scan: emits stable identities only, never cached raw entity pointers.
            void CollectPrimitiveCandidates(ECSContext *world,
                                            ValueArray<pass_prepare::PassCandidateIdentity> &candidates);

            void ResolveMaterialFacts(ECSContext *world, EntityID entity_id,
                                      const MaterialRuntimeRow *row,
                                      uint32_t &material_id, uint32_t &texture_id);

            ::hgl::render::vulkan::ShaderProgram *EnsureTemplateGroupProgram(
                ECSContext *world, MaterialVariantTable *variant_table,
                MaterialRuntimeTable *runtime_table, MaterialRuntimeRowID row_id,
                bool shadow_pass, ::hgl::render::PrimitiveType primitive_type,
                const scene::GeometryVertexFormat *vertex_format,
                bool use_meshlet_task_pipeline,
                const ::hgl::mtl::MaterialRecipe *recipe_override = nullptr,
                EntityID owner_entity_id = {},
                uint32_t template_id = 0u,
                uint32_t group_index = 0xFFFFFFFFu);

            bool ApplyComplementDitherRecipe(::hgl::mtl::MaterialRecipe &recipe);
            bool ResolveResolvedMaterial(const ::hgl::mtl::MaterialRecipe &recipe,
                                         ::hgl::mtl::ResolvedMaterial &definition);
            bool ValidateMaterialRecipeForRuntime(const ::hgl::mtl::MaterialRecipe &recipe,
                                                  const ::hgl::scene::GlobalSSBOBinding &material_binding,
                                                  const ::hgl::render::vulkan::ShaderProgram *program,
                                                  const ::hgl::mtl::ResolvedMaterial &definition,
                                                  const char *owner_name);

            struct DepthPrepassPipeline
            {
                MaterialDepthPrepassRole role = MaterialDepthPrepassRole::None;
                ::hgl::render::vulkan::Pipeline *pipeline = nullptr;
                ::hgl::render::vulkan::RenderPass *pass = nullptr;
                RenderPassHandle pass_handle;
                ::hgl::render::vulkan::ShaderProgram *program = nullptr;
                ::hgl::mtl::MaterialPipelineConfig config;
            };

            bool ClassifyDepthPrepassRole(
                const ::hgl::mtl::MaterialRecipe &recipe,
                ::hgl::render::PrimitiveType primitive_type,
                MaterialDepthPrepassRole &role,
                ::hgl::mtl::MaterialPipelineConfig &source_config);

            bool ResolveDepthPrepassPipeline(
                ECSContext *world,
                const ::hgl::mtl::MaterialRecipe &recipe,
                const ::hgl::mtl::MaterialPipelineConfig &source_config,
                ::hgl::render::vulkan::ShaderProgram *forward_program,
                ::hgl::render::vulkan::ShaderProgram *shadow_program,
                MaterialDepthPrepassRole role,
                DepthPrepassPipeline &result);
            ::hgl::render::vulkan::ShaderProgram *AcquireDepthPrepassProgram(
                ECSContext *world,
                const ::hgl::mtl::MaterialRecipe &recipe,
                ::hgl::render::PrimitiveType primitive_type,
                const scene::GeometryVertexFormat *vertex_format,
                bool use_meshlet_task_pipeline);
            bool ProgramUsesMeshletTask(const ::hgl::render::vulkan::ShaderProgram *program);

            /// program 构建与几何级错误判据共用的采集口径（无 asset ⇒ Triangles + 空格式）
            void GetPrimitiveProgramBuildInputs(
                Entity *primitive_comp,
                ::hgl::render::PrimitiveType &out_primitive_type,
                const scene::GeometryVertexFormat *&out_geometry_vertex_format);

            /// 优先保留组已有格式，否则按部件 geometry_id 查找；失败不修改输出。
            bool ResolveTemplateGroupBuildInputs(
                ECSContext *world,
                const ValueArray<uint32_t> &slot_geometry,
                const scene::GeometryVertexFormat *&out_geometry_vertex_format);
        }//namespace render_collect
    }//namespace detail
}//namespace hgl::ecs
