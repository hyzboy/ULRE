#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/storage/CameraInfoStorage.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/ecs/support/render/ShadowPassUse.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/mesh/GeometryDataBuffer.h>
#include<hgl/scene/mesh/GeometryDrawRange.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/scene/render/InstanceTransformMath.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/render/InstanceVisibilityContract.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/common/RenderOptions.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cmath>
#include<cstring>

namespace hgl::ecs
{
    namespace
    {
        bool TryCaptureRecipePipelineState(const ::hgl::mtl::MaterialRecipe &recipe,
                                           ::hgl::mtl::ResolvedMaterialRenderState &out_state)
        {
            out_state = {};
            if (::hgl::mtl::TryGetNormalizedRecipeRenderState(recipe, out_state))
                return true;

            MLogErrorF(Vulkan,"[RenderPass::CreatePipeline] recipe not normalized (call NormalizeRecipe at the authoring/acquire boundary): '{}' domain={}",
                      recipe.recipe_name.c_str(), ::hgl::mtl::GetMaterialDomainName(recipe.domain));
            return false;
        }
    }

    const AnsiString InstanceRenderPipeline::kName{"Instance"};

    namespace
    {
        // Unit quad in the local XZ plane with +Y as its front normal. This
        // matches the FaceCameraLocalY model convention (+Y faces the camera);
        // fixed-pixel width maps local X and height maps local Z.
        constexpr float kInstanceQuadPosition[6 * 3] =
        {
            -1.0f, 0.0f, -1.0f,
            -1.0f, 0.0f,  1.0f,
             1.0f, 0.0f, -1.0f,
             1.0f, 0.0f, -1.0f,
            -1.0f, 0.0f,  1.0f,
             1.0f, 0.0f,  1.0f
        };

        constexpr float kInstanceQuadColor[6 * 4] =
        {
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f
        };

        constexpr float kInstanceQuadTexCoord[6 * 2] =
        {
            0.0f, 1.0f,
            0.0f, 0.0f,
            1.0f, 1.0f,
            1.0f, 1.0f,
            0.0f, 0.0f,
            1.0f, 0.0f
        };

        struct InstanceTextureBindingGpu
        {
            uint64_t instance_transforms;
            uint32_t texture_handle;
            uint32_t layer_count;
            uint32_t layer1_owner_tex_handle;
            uint32_t _pad0;
            uint64_t _pad1;
            uint32_t base_color_handle;
            uint32_t normal_handle;
            uint32_t material_handle;
            uint32_t emissive_handle;
            uint32_t depth_handle;
            uint32_t flags;
            uint64_t view_meta_addr;
        };
        static_assert(sizeof(InstanceTextureBindingGpu) == 64u,
                      "InstanceTextureBindingGpu must match GLSL scalar layout");
        static_assert(offsetof(InstanceTextureBindingGpu, layer1_owner_tex_handle) == 16u,
                      "InstanceTextureBindingGpu owner handle offset");
        static_assert(offsetof(InstanceTextureBindingGpu, base_color_handle) == 32u,
                      "InstanceTextureBindingGpu impostor channel offset");
        static_assert(offsetof(InstanceTextureBindingGpu, view_meta_addr) == 56u,
                      "InstanceTextureBindingGpu view metadata offset");

        constexpr uint32_t kCircleSegments = 64u;
        constexpr uint32_t kCircleVertexCount = kCircleSegments * 3u;

        constexpr uint32_t kInstancePassColor = 0u;
        constexpr uint32_t kInstancePassShadow = 1u;
        constexpr uint32_t kInstancePassCardLayer1 = 2u;
        constexpr uint32_t kInstancePassCardLayer2 = 3u;
        constexpr uint32_t kProgramFlagShadowReceive = 1u;
        constexpr uint32_t kProgramFlagCardShadow = 2u;
        constexpr uint32_t kProgramFlagImpostorPBR = 4u;

        bool ResolveGpuIndirectSource(const InstanceRenderPipeline::BatchRecord &record,
                                      const uint32_t pass_kind, const uint32_t frame_serial,
                                      scene::InstanceDrawSourceView &out)
        {
            out = scene::InstanceDrawSourceView{};
            const InstanceRenderPipeline::GpuIndirectSourceBinding &binding = record.gpu_indirect_binding;
            if (!binding.cull)
                return false;
            if (pass_kind == kInstancePassColor)
            {
                if (binding.cull_pass != 0u)
                    return false;
            }
            else if (pass_kind == kInstancePassShadow)
            {
                if (binding.cull_pass != 1u)
                    return false;
            }
            else
                return false;
            GPUCullSystem::ModelBatchGpuDrawSource source{};
            if (!binding.cull->GetModelBatchGpuDrawSource(
                    binding.cull_pass, binding.entity_index, source))
                return false;
            if (source.frame_serial != static_cast<uint64_t>(frame_serial)
             || source.pass_index != binding.cull_pass
             || source.source_generation == 0u
             || source.topology_generation == 0u)
                return false;
            out.buffer = source.row_buffer;
            out.device_address = source.row_address;
            out.instance_count = 0u;
            out.indirect_buffer = source.command_buffer;
            out.indirect_address = source.command_address;
            out.indirect_offset = source.indirect_offset;
            out.indirect_command_count = source.command_count;
            out.indirect_rows_per_segment = source.rows_per_segment;
            out.row_capacity = source.row_capacity;
            out.source_generation = source.source_generation;
            out.draw_version = source.draw_version;
            out.topology_generation = source.topology_generation;
            out.frame_serial = source.frame_serial;
            return out.IsIndirectValid();
        }

        struct InstancePassContext
        {
            uint32_t pass_kind = kInstancePassColor;
            uint32_t card_layer_index = 0u;
            bool shadow_pass = false;
            bool card_layer_pass = false;
            bool shadow_like_pass = false;
        };

        InstancePassContext ResolveInstancePassContext(const RenderPassScopeState &scope)
        {
            InstancePassContext context{};
            switch (scope.GetRoute())
            {
            case RenderPassRoute::ShadowMap: context.pass_kind = kInstancePassShadow; break;
            case RenderPassRoute::CardShadowLayer1: context.pass_kind = kInstancePassCardLayer1; break;
            case RenderPassRoute::CardShadowLayer2: context.pass_kind = kInstancePassCardLayer2; break;
            default: context.pass_kind = kInstancePassColor; break;
            }
            context.shadow_pass = context.pass_kind == kInstancePassShadow;
            context.card_layer_pass = context.pass_kind >= kInstancePassCardLayer1;
            context.shadow_like_pass = context.shadow_pass || context.card_layer_pass;
            context.card_layer_index = context.pass_kind == kInstancePassCardLayer2 ? 1u : 0u;
            return context;
        }

        scene::GeometryVertexFormat MakeInstanceQuadVertexFormat()
        {
            scene::GeometryVertexFormat gvf{
                {::hgl::render::VertexSemantic::Position, VF_V3F},
                {::hgl::render::VertexSemantic::Color, VF_V4F},
                {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
            };
            return gvf;
        }

        ::hgl::mtl::VertexShaderNodeConfig MakeInstanceNodeConfig(uint32_t mode)
        {
            ::hgl::mtl::VertexShaderNodeConfig cfg = ::hgl::mtl::MakeDefault3DNodeConfig();
            cfg.input = ::hgl::mtl::VertexInputMode::Vec3Position;
            cfg.position_mapping = ::hgl::mtl::PositionMappingMode::Passthrough3D;
            cfg.projection = ::hgl::mtl::ProjectionMode::WorldCameraVP;
            const uint32_t orientation_index = mode / 2u;
            switch (orientation_index)
            {
            case 1u: cfg.orientation = ::hgl::mtl::OrientationMode::InstanceFaceCameraLocalY; break;
            case 2u: cfg.orientation = ::hgl::mtl::OrientationMode::InstanceScreenParallel; break;
            case 3u: cfg.orientation = ::hgl::mtl::OrientationMode::InstanceAxisLocked; break;
            case 4u: cfg.orientation = ::hgl::mtl::OrientationMode::InstanceVelocityAligned; break;
            default: cfg.orientation = ::hgl::mtl::OrientationMode::InstanceWorld; break;
            }
            cfg.scale = ((mode & 1u) != 0u)
                ? ::hgl::mtl::ScaleMode::InstanceFixedPixelSize
                : ::hgl::mtl::ScaleMode::World;
            return cfg;
        }

        ::hgl::mtl::MaterialRecipe MakeInstanceShadowRecipe()
        {
            // Opaque shadow currently has fixed depth shaders only in the
            // StandardOpaque/StandardAdvanced domains. The empty opaque shadow
            // fragment does not sample material data; the vertex node config and
            // instance transform override supply the actual geometry.
            ::hgl::mtl::MaterialRecipe recipe{};
            recipe.domain = ::hgl::mtl::MaterialDomain::StandardOpaque;
            recipe.recipe_name = "Instance.ShadowOpaque";
            return recipe;
        }

        void GetPrimitiveLocalBounds(InstancePrimitiveType primitive,
                                     glm::vec3 &out_min, glm::vec3 &out_max)
        {
            out_min = glm::vec3(-1.0f, 0.0f, -1.0f);
            out_max = glm::vec3(1.0f, 0.0f, 1.0f);
            if (primitive == InstancePrimitiveType::Cube)
            {
                out_min = glm::vec3(-1.0f);
                out_max = glm::vec3(1.0f);
            }
        }

        ::hgl::mtl::MaterialRecipe MakeInstanceMaterialRecipe(bool textured)
        {
            ::hgl::mtl::MaterialRecipe recipe{};
            if (textured)
            {
                recipe.domain = ::hgl::mtl::MaterialDomain::UnlitTexture3D;
                recipe.recipe_name = "Instance.Texture2DArray";
                recipe.has_compile_defines = true;
                recipe.compile_defines.push_back("HGL_INSTANCE_TEXTURE_ARRAY");
            }
            else
            {
                recipe.domain = ::hgl::mtl::MaterialDomain::VertexColor;
                recipe.recipe_name = "Instance.VertexColor";
            }
            return recipe;
        }

        ::hgl::mtl::MaterialRecipe MakeInstanceCoverageRecipe(InstanceRenderPipeline::InstanceCoverageMode coverage,
                                                              float alpha_cutoff = 0.5f)
        {
            ::hgl::mtl::MaterialRecipe recipe = MakeInstanceMaterialRecipe(true);
            recipe.recipe_name = coverage == InstanceRenderPipeline::InstanceCoverageMode::Dither
                ? "Instance.Texture2DArray.Dither"
                : "Instance.Texture2DArray.AlphaTest";
            auto &overrides = recipe.render_state_overrides;
            overrides.has_alpha_test = true;
            overrides.alpha_test = coverage == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest;
            overrides.has_alpha_cutoff = true;
            overrides.alpha_cutoff = alpha_cutoff;
            overrides.has_dither = true;
            overrides.dither = coverage == InstanceRenderPipeline::InstanceCoverageMode::Dither;
            return recipe;
        }

        bool BuildInstanceShadowReceiveRequest(
            uint32_t shader_mode,
            InstanceRenderPipeline::InstanceCoverageMode coverage,
            ::hgl::mtl::MaterialBuildRequest &request)
        {
            request = {};
            request.recipe = MakeInstanceCoverageRecipe(coverage, 0.5f);
            request.recipe.recipe_name = coverage == InstanceRenderPipeline::InstanceCoverageMode::Opaque
                ? "Instance.Texture2DArray.ShadowReceive"
                : (coverage == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
                    ? "Instance.Texture2DArray.ShadowReceive.AlphaTest"
                    : "Instance.Texture2DArray.ShadowReceive.Dither");
            request.recipe.compile_defines.push_back("HGL_INSTANCE_SHADOW_RECEIVE");
            request.recipe.has_sampler_names = true;
            request.recipe.sampler_names.push_back("Trilinear");
            request.recipe.sampler_names.push_back("TrilinearClamp");
            request.recipe.sampler_names.push_back("ShadowPCF");
            request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
            static const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.has_vertex_node_config_override = true;
            request.vertex_node_config_override = MakeInstanceNodeConfig(shader_mode);
            ::hgl::mtl::PassProfileValidationDiagnostic diag{};
            return ::hgl::mtl::ResolveScenePassProfileRequest(
                ::hgl::mtl::PassProfileID::ForwardUnlit,
                ::hgl::render::ShaderStage::Fragment,
                ::hgl::mtl::MakeForwardUnlitProfile(),
                request.render_template_request, diag);
        }

        bool BuildInstanceCardLayerRequest(
            uint32_t layer_index,
            float alpha_cutoff,
            ::hgl::mtl::MaterialBuildRequest &request)
        {
            request = {};
            request.recipe = MakeInstanceCoverageRecipe(
                InstanceRenderPipeline::InstanceCoverageMode::AlphaTest, alpha_cutoff);
            request.recipe.recipe_name = layer_index == 0u
                ? "Instance.CardShadowLayer1"
                : "Instance.CardShadowLayer2";
            request.recipe.compile_defines.push_back("HGL_CARD_SHADOW_LAYER_WRITE");
            if (layer_index == 1u)
                request.recipe.compile_defines.push_back("HGL_CARD_SHADOW_LAYER2");
            request.recipe.has_sampler_names = true;
            request.recipe.sampler_names.push_back("Trilinear");
            request.recipe.sampler_names.push_back("TrilinearClamp");
            request.recipe.sampler_names.push_back("Nearest");
            request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
            static const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.has_vertex_node_config_override = true;
            request.vertex_node_config_override = MakeInstanceNodeConfig(0u);
            request.vertex_node_config_override.orientation =
                ::hgl::mtl::OrientationMode::InstanceSunFacingCard;
            ::hgl::mtl::PassProfileValidationDiagnostic diag{};
            return ::hgl::mtl::ResolveScenePassProfileRequest(
                ::hgl::mtl::PassProfileID::ForwardUnlit,
                ::hgl::render::ShaderStage::Fragment,
                ::hgl::mtl::MakeForwardUnlitProfile(),
                request.render_template_request, diag);
        }

        uint32_t InstanceCoverageIndex(InstanceRenderPipeline::InstanceCoverageMode coverage)
        {
            switch (coverage)
            {
            case InstanceRenderPipeline::InstanceCoverageMode::AlphaTest: return 1u;
            case InstanceRenderPipeline::InstanceCoverageMode::Dither: return 2u;
            default: return 0u;
            }
        }

        bool BuildInstanceAlphaBlendRequest(uint32_t shader_mode,
                                            const ::hgl::mtl::MaterialPipelineConfig &base_config,
                                            ::hgl::mtl::MaterialBuildRequest &request)
        {
            request = {};
            request.recipe = MakeInstanceMaterialRecipe(true);
            request.recipe.recipe_name = "Instance.Texture2DArray.AlphaBlend";
            auto &overrides = request.recipe.render_state_overrides;
            overrides.has_pipeline_config = true;
            overrides.pipeline_config = base_config;
            overrides.pipeline_config.cull_mode = ::hgl::mtl::MaterialCullMode::None;
            overrides.pipeline_config.depth_test = true;
            overrides.pipeline_config.depth_write = false;
            overrides.pipeline_config.alpha_blend = true;
            overrides.pipeline_config.blend_src = ::hgl::mtl::MaterialBlendFactor::SrcAlpha;
            overrides.pipeline_config.blend_dst = ::hgl::mtl::MaterialBlendFactor::OneMinusSrcAlpha;
            request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
            static const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.has_vertex_node_config_override = true;
            request.vertex_node_config_override = MakeInstanceNodeConfig(shader_mode);
            ::hgl::mtl::PassProfileValidationDiagnostic diag{};
            return ::hgl::mtl::ResolveScenePassProfileRequest(
                ::hgl::mtl::PassProfileID::ForwardUnlit,
                ::hgl::render::ShaderStage::Fragment,
                ::hgl::mtl::MakeForwardUnlitProfile(),
                request.render_template_request, diag);
        }

        ::hgl::mtl::MaterialRecipe MakeInstanceImpostorPBRRecipe(
            InstanceRenderPipeline::InstanceCoverageMode coverage,
            float alpha_cutoff)
        {
            ::hgl::mtl::MaterialRecipe recipe{};
            recipe.domain = ::hgl::mtl::MaterialDomain::ImpostorPBR;
            recipe.recipe_name = coverage == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
                ? "Instance.ImpostorPBR.AlphaTest" : "Instance.ImpostorPBR.Opaque";
            recipe.has_sampler_names = true;
            recipe.sampler_names.push_back("Nearest");
            recipe.sampler_names.push_back("Trilinear");
            recipe.sampler_names.push_back("TrilinearAniso");
            recipe.sampler_names.push_back("Linear");
            recipe.sampler_names.push_back("ShadowPCF");
            auto &overrides = recipe.render_state_overrides;
            overrides.has_alpha_test = true;
            overrides.alpha_test = coverage == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest;
            overrides.has_alpha_cutoff = true;
            overrides.alpha_cutoff = alpha_cutoff;
            overrides.has_dither = true;
            overrides.dither = false;
            overrides.has_pipeline_config = true;
            overrides.pipeline_config = ::hgl::mtl::MaterialPipelineConfig{};
            overrides.pipeline_config.cull_mode = ::hgl::mtl::MaterialCullMode::None;
            overrides.pipeline_config.depth_test = true;
            overrides.pipeline_config.depth_write = true;
            overrides.pipeline_config.depth_compare_op = ::hgl::mtl::MaterialCompareOp::GreaterOrEqual;
            overrides.pipeline_config.alpha_blend = false;
            return recipe;
        }

        bool BuildInstanceImpostorPBRRequest(
            InstanceRenderPipeline::InstanceCoverageMode coverage,
            ::hgl::mtl::MaterialBuildRequest &request,
            float alpha_cutoff,
            const char *ambient_module_name)
        {
            request = {};
            request.recipe = MakeInstanceImpostorPBRRecipe(coverage, alpha_cutoff);
            ::hgl::mtl::NormalizeRecipe(request.recipe);
            request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
            static const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.has_vertex_node_config_override = true;
            request.vertex_node_config_override = MakeInstanceNodeConfig(0u);
            request.ambient_module_name = ambient_module_name;

            ::hgl::mtl::ResolvedMaterial definition{};
            if (!::hgl::mtl::ResolveMaterialFromRecipe(request.recipe, definition))
                return false;
            ::hgl::mtl::PassProfileValidationDiagnostic diag{};
            return ::hgl::mtl::SelectScenePassProfileRequest(
                definition,
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor,
                request.recipe,
                request.render_template_request,
                ambient_module_name);
        }

        bool BuildInstanceCoverageRequest(bool shadow,
                                          uint32_t shader_mode,
                                          InstanceRenderPipeline::InstanceCoverageMode coverage,
                                          ::hgl::mtl::MaterialBuildRequest &request,
                                          bool sun_facing_card = false,
                                          float alpha_cutoff = 0.5f)
        {
            request = {};
            request.recipe = MakeInstanceCoverageRecipe(coverage, alpha_cutoff);
            request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
            static const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.has_vertex_node_config_override = true;
            request.vertex_node_config_override = MakeInstanceNodeConfig(shader_mode);
            if (sun_facing_card)
                request.vertex_node_config_override.orientation =
                    ::hgl::mtl::OrientationMode::InstanceSunFacingCard;
            ::hgl::mtl::PassProfileValidationDiagnostic diag{};
            if (shadow)
            {
                request.shader_program_purpose = ::hgl::mtl::ShaderProgramPurpose::ShadowDepth;
                return ::hgl::mtl::ResolveScenePassProfileRequest(
                    ::hgl::mtl::PassProfileID::ShadowCasterMasked,
                    ::hgl::render::ShaderStage::Fragment,
                    ::hgl::mtl::MakeShadowCasterProfile(),
                    request.render_template_request, diag);
            }
            return ::hgl::mtl::ResolveScenePassProfileRequest(
                ::hgl::mtl::PassProfileID::ForwardUnlit,
                ::hgl::render::ShaderStage::Fragment,
                ::hgl::mtl::MakeForwardUnlitProfile(),
                request.render_template_request, diag);
        }

        const InstanceRenderPipeline::BatchShadowState &ShadowStateOf(
            const InstanceRenderPipeline::BatchRecord &record) noexcept
        {
            static const InstanceRenderPipeline::BatchShadowState empty{};
            return record.shadow_state ? *record.shadow_state : empty;
        }

        bool IsOrdinaryShadowCandidate(const InstanceRenderPipeline::BatchRecord &record,
                                       const scene::ssbo::InstanceTransformBatchConfig &cfg) noexcept
        {
            if (record.coverage_mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend)
                return false;
            if (ShadowStateOf(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::Disabled
             || ShadowStateOf(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard)
                return false;
            if (ShadowStateOf(record).impostor_shadow_managed)
                return ShadowStateOf(record).cast_shadow
                    && ShadowStateOf(record).impostor_shadow
                    && InstanceRenderPipeline::SupportsShadowCasting(cfg);
            if (InstanceRenderPipeline::SupportsShadowCasting(cfg))
                return true;
            return ShadowStateOf(record).cast_shadow
                && InstanceRenderPipeline::SupportsReferenceViewShadowCasting(cfg);
        }

        bool RequiresReferenceObservationCamera(const InstanceRenderPipeline::BatchRecord &record,
                                                const scene::ssbo::InstanceTransformBatchConfig &cfg) noexcept
        {
            return ShadowStateOf(record).cast_shadow
                && InstanceRenderPipeline::SupportsReferenceViewShadowCasting(cfg)
                && ShadowStateOf(record).card_shadow_proxy.selection != scene::render::CardShadowSelection::Disabled
                && ShadowStateOf(record).card_shadow_proxy.selection != scene::render::CardShadowSelection::SunFacingCard
                && record.coverage_mode != InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend;
        }

        bool IsCardShadowProxyEligible(const InstanceRenderPipeline::BatchRecord &record) noexcept
        {
            return ShadowStateOf(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
                && record.batch.GetConfig().size == scene::ssbo::InstanceSizeMode::World;
        }

        uint64_t HashReferenceCameraForShadow(const ::hgl::graph::CameraInfo *camera)
        {
            if (!camera)
                return 0u;
            hgl::hash::FNV1aHasher64 hasher;
            const auto append_matrix = [&](const math::Matrix4f &matrix) {
                for (int column = 0; column < 4; ++column)
                    for (int row = 0; row < 4; ++row)
                        hasher << matrix[column][row];
            };
            append_matrix(camera->view);
            append_matrix(camera->projection);
            append_matrix(camera->vp);
            hasher << camera->pos.x << camera->pos.y << camera->pos.z
                   << camera->view_line.x << camera->view_line.y << camera->view_line.z
                   << camera->world_up.x << camera->world_up.y << camera->world_up.z
                   << camera->camera_facing_up.x << camera->camera_facing_up.y << camera->camera_facing_up.z
                   << camera->camera_facing_right.x << camera->camera_facing_right.y << camera->camera_facing_right.z
                   << camera->znear << camera->zfar << camera->use_reversed_z;
            return static_cast<uint64_t>(hasher);
        }
    }//namespace

    InstanceRenderPipeline::InstanceRenderPipeline(ECSContext *context)
        : context_(context)
    {
    }

    InstanceRenderPipeline::~InstanceRenderPipeline()
    {
        Shutdown();
    }

    const AnsiString &InstanceRenderPipeline::GetName() const { return kName; }
    ECSContext *InstanceRenderPipeline::GetWorld() const { return context_; }

    uint32_t InstanceRenderPipeline::ResolveShaderMode(const scene::ssbo::InstanceTransformBatchConfig &config)
    {
        uint32_t orientation_index = 0u;
        switch (config.orientation)
        {
        case scene::ssbo::InstanceOrientationMode::FaceCameraLocalY: orientation_index = 1u; break;
        case scene::ssbo::InstanceOrientationMode::ScreenParallel: orientation_index = 2u; break;
        case scene::ssbo::InstanceOrientationMode::AxisLocked: orientation_index = 3u; break;
        case scene::ssbo::InstanceOrientationMode::VelocityAligned: orientation_index = 4u; break;
        default: orientation_index = 0u; break;
        }
        return orientation_index * 2u
             + (config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize ? 1u : 0u);
    }

    bool InstanceRenderPipeline::Initialize()
    {
        if (initialized_)
            return true;

        scene::GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!gc && context_)
        {
            if (auto *rc = context_->Environment().GetRenderContext())
                gc = rc->GetGraphicsContext();
        }
        if (!gc)
            return false;

        auto *rt = context_->Environment().GetRenderTarget();
        if (!rt || rt->GetViewportInfo() == nullptr)
        {
            rt = nullptr;
            // Render target may be installed later; device-side resources can still initialize.
        }

        device_ = gc->GetDevice();
        buffer_manager_ = gc->GetBufferManager();
        if (!device_ || !buffer_manager_)
            return false;

        auto *mat_mgr = gc->GetMaterialManager();
        if (!mat_mgr)
            return false;

        const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();

        // Acquire independent shader program variants per transform mode, for
        // both plain VertexColor and per-instance Texture2DArray layer sampling.
        for (uint32_t mode = 0u; mode < kTransformModeCount; ++mode)
        {
            for (uint32_t textured = 0u; textured < 2u; ++textured)
            {
                ::hgl::mtl::MaterialRecipe recipe = MakeInstanceMaterialRecipe(textured != 0u);

                ::hgl::mtl::MaterialBuildRequest request{};
                request.recipe = recipe;
                request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
                request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
                request.has_vertex_node_config_override = true;
                request.vertex_node_config_override = MakeInstanceNodeConfig(mode);

                ::hgl::mtl::PassProfileValidationDiagnostic diag{};
                if (!::hgl::mtl::ResolveScenePassProfileRequest(
                        ::hgl::mtl::PassProfileID::ForwardUnlit,
                        ::hgl::render::ShaderStage::Fragment,
                        ::hgl::mtl::MakeForwardUnlitProfile(),
                        request.render_template_request, diag))
                    return false;

                InstanceProgramKey key{};
                key.pass_kind = kInstancePassColor;
                key.shader_mode = mode;
                key.coverage = static_cast<uint32_t>(InstanceCoverageMode::Opaque);
                key.textured = textured;
                ModeResources *slot = FindOrCreateProgram(key);
                slot->program_attempted = true;
                slot->program = mat_mgr->AcquireShaderProgram(request);
                if (!slot->program)
                {
                    MLogErrorF(ECSInstance,"[InstanceRenderPipeline] shader program build failed mode={} textured={}",
                              mode, textured);
                    ReleaseModeResources();
                    return false;
                }
            }
        }

        // World-size shadow programs. FixedPixelSize (odd shader modes) is never
        // compiled for shadow passes and is rejected by caster eligibility.
        for (uint32_t shader_mode = 0u; shader_mode < kTransformModeCount; shader_mode += 2u)
        {
            for (uint32_t textured = 0u; textured < 2u; ++textured)
            {
                ::hgl::mtl::MaterialBuildRequest request{};
                request.recipe = MakeInstanceShadowRecipe();
                request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
                request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
                request.has_vertex_node_config_override = true;
                request.vertex_node_config_override = MakeInstanceNodeConfig(shader_mode);
                request.shader_program_purpose = ::hgl::mtl::ShaderProgramPurpose::ShadowDepth;

                ::hgl::mtl::PassProfileValidationDiagnostic diag{};
                if (!::hgl::mtl::ResolveScenePassProfileRequest(
                        ::hgl::mtl::PassProfileID::ShadowCasterOpaque,
                        ::hgl::render::ShaderStage::Fragment,
                        ::hgl::mtl::MakeShadowCasterProfile(),
                        request.render_template_request, diag))
                {
                    MLogErrorF(ECSInstance,"[InstanceRenderPipeline] shadow pass profile resolve failed mode={} textured={}",
                              shader_mode, textured);
                    ReleaseModeResources();
                    return false;
                }

                InstanceProgramKey key{};
                key.pass_kind = kInstancePassShadow;
                key.shader_mode = shader_mode;
                key.coverage = static_cast<uint32_t>(InstanceCoverageMode::Opaque);
                key.textured = textured;
                ModeResources *slot = FindOrCreateProgram(key);
                slot->program_attempted = true;
                slot->program = mat_mgr->AcquireShaderProgram(request);
                if (!slot->program)
                {
                    MLogErrorF(ECSInstance,"[InstanceRenderPipeline] shadow shader program build failed mode={} textured={}",
                              shader_mode, textured);
                    ReleaseModeResources();
                    return false;
                }
            }

            for (uint32_t cov = 0u; cov < 2u; ++cov)
            {
                const auto coverage = cov == 0u
                    ? InstanceCoverageMode::AlphaTest
                    : InstanceCoverageMode::Dither;
                ::hgl::mtl::MaterialBuildRequest request{};
                const bool resolved = BuildInstanceCoverageRequest(true, shader_mode, coverage, request);
                ::hgl::mtl::NormalizeRecipe(request.recipe);
                InstanceProgramKey key{};
                key.pass_kind = kInstancePassShadow;
                key.shader_mode = shader_mode;
                key.coverage = static_cast<uint32_t>(coverage);
                key.textured = 1u;
                ModeResources *slot = FindOrCreateProgram(key);
                slot->recipe_pipeline = true;
                slot->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, slot->recipe_state);
                slot->program_attempted = true;
                slot->program = resolved ? mat_mgr->AcquireShaderProgram(request) : nullptr;
                if (!slot->program)
                {
                    MLogErrorF(ECSInstance,"[InstanceRenderPipeline] masked shadow shader program build failed mode={} cov={}",
                              shader_mode, cov);
                    ReleaseModeResources();
                    return false;
                }
            }
        }

        {
            ::hgl::mtl::MaterialBuildRequest request{};
            const bool resolved = BuildInstanceCoverageRequest(
                true, 0u, InstanceCoverageMode::AlphaTest, request, true);
            ::hgl::mtl::NormalizeRecipe(request.recipe);
            float cutoff = 0.5f;
            uint32_t cutoff_bits = 0u;
            std::memcpy(&cutoff_bits, &cutoff, sizeof(cutoff_bits));
            InstanceProgramKey key{};
            key.pass_kind = kInstancePassShadow;
            key.shader_mode = 0u;
            key.coverage = static_cast<uint32_t>(InstanceCoverageMode::AlphaTest);
            key.textured = 1u;
            key.flags = kProgramFlagCardShadow;
            key.alpha_cutoff_bits = cutoff_bits;
            ModeResources *slot = FindOrCreateProgram(key);
            slot->recipe_pipeline = true;
            slot->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, slot->recipe_state);
            slot->program_attempted = true;
            slot->program = resolved ? mat_mgr->AcquireShaderProgram(request) : nullptr;
            if (!slot->program)
            {
                MLogErrorF(ECSInstance,"[InstanceRenderPipeline] card shadow shader program build failed");
                ReleaseModeResources();
                return false;
            }
        }

        auto *geometry_registry = gc->GetGeometryAssetRegistry();
        if (!geometry_registry)
        {
            ReleaseModeResources();
            return false;
        }

        // Built-in square: local XZ unit quad, +Y front.
        {
            scene::GeometryCreater creater(device_, gvf, buffer_manager_);
            if (!creater.Init("InstanceSquare", 6u)
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::Position, VF_V3F, kInstanceQuadPosition)
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::Color, VF_V4F, kInstanceQuadColor)
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::TexCoord, VF_V2F, kInstanceQuadTexCoord))
            {
                MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 方形四边形创建失败");
                ReleaseModeResources();
                return false;
            }

            scene::Geometry *geometry = creater.Create();
            geometries_[0] = geometry ? geometry_registry->AdoptRuntimeGeometry(
                geometry, U8String(u8"runtime:InstancePipeline.Square"), "[InstanceRenderPipeline]") : nullptr;
            if (!geometries_[0])
            {
                ReleaseModeResources();
                return false;
            }
        }

        // Built-in circle: local XZ unit disc (radius 1), +Y front, 64 segments.
        {
            ValueArray<float> circle_position;
            ValueArray<float> circle_color;
            ValueArray<float> circle_uv;
            circle_position.Reserve(static_cast<int>(kCircleVertexCount * 3u));
            circle_color.Reserve(static_cast<int>(kCircleVertexCount * 4u));
            circle_uv.Reserve(static_cast<int>(kCircleVertexCount * 2u));

            constexpr float kTwoPi = 6.28318530717958647692f;
            for (uint32_t i = 0u; i < kCircleSegments; ++i)
            {
                const float a0 = kTwoPi * static_cast<float>(i) / static_cast<float>(kCircleSegments);
                const float a1 = kTwoPi * static_cast<float>(i + 1u) / static_cast<float>(kCircleSegments);
                const float p0x = cosf(a0);
                const float p0z = sinf(a0);
                const float p1x = cosf(a1);
                const float p1z = sinf(a1);

                // Counter-clockwise around +Y: center, p1, p0.
                const float tri[9] = {
                    0.0f, 0.0f, 0.0f,
                    p1x,  0.0f, p1z,
                    p0x,  0.0f, p0z
                };
                circle_position.Add(tri, 9);
                const float uv[6] = {
                    0.5f, 0.5f,
                    (p1x + 1.0f) * 0.5f, (1.0f - p1z) * 0.5f,
                    (p0x + 1.0f) * 0.5f, (1.0f - p0z) * 0.5f
                };
                circle_uv.Add(uv, 6);
                for (uint32_t v = 0u; v < 3u; ++v)
                {
                    const float col[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    circle_color.Add(col, 4);
                }
            }

            scene::GeometryCreater creater(device_, gvf, buffer_manager_);
            if (!creater.Init("InstanceCircle", kCircleVertexCount)
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::Position, VF_V3F, circle_position.GetData())
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::Color, VF_V4F, circle_color.GetData())
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::TexCoord, VF_V2F, circle_uv.GetData()))
            {
                MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 圆形图元创建失败");
                ReleaseModeResources();
                return false;
            }

            scene::Geometry *geometry = creater.Create();
            geometries_[1] = geometry ? geometry_registry->AdoptRuntimeGeometry(
                geometry, U8String(u8"runtime:InstancePipeline.Circle"), "[InstanceRenderPipeline]") : nullptr;
            if (!geometries_[1])
            {
                ReleaseModeResources();
                return false;
            }
        }

        // Built-in cube: non-planar 3D geometry to validate whole-model facing
        // (local +Y is the front face; faces carry distinct colors for visibility).
        {
            static constexpr float kCubeFacePos[6][6][3] =
            {
                { {-1, 1,-1}, {-1, 1, 1}, { 1, 1,-1}, { 1, 1,-1}, {-1, 1, 1}, { 1, 1, 1} }, // +Y
                { { 1,-1,-1}, { 1,-1, 1}, {-1,-1,-1}, {-1,-1,-1}, { 1,-1, 1}, {-1,-1, 1} }, // -Y
                { { 1,-1,-1}, { 1, 1,-1}, { 1,-1, 1}, { 1,-1, 1}, { 1, 1,-1}, { 1, 1, 1} }, // +X
                { {-1,-1,-1}, {-1,-1, 1}, {-1, 1,-1}, {-1,-1, 1}, {-1, 1, 1}, {-1, 1,-1} }, // -X
                { {-1,-1, 1}, { 1,-1, 1}, {-1, 1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1} }, // +Z
                { {-1,-1,-1}, {-1, 1,-1}, { 1,-1,-1}, { 1,-1,-1}, {-1, 1,-1}, { 1, 1,-1} }, // -Z
            };
            static constexpr float kCubeFaceColor[6][4] =
            {
                { 1.0f, 0.85f, 0.25f, 1.0f },
                { 0.20f, 0.35f, 1.0f, 1.0f },
                { 0.25f, 0.85f, 0.35f, 1.0f },
                { 0.85f, 0.25f, 0.85f, 1.0f },
                { 0.20f, 0.85f, 0.90f, 1.0f },
                { 0.95f, 0.45f, 0.20f, 1.0f },
            };
            static constexpr float kFaceUv[6][2] =
            {
                { 0.0f, 1.0f }, { 0.0f, 0.0f }, { 1.0f, 1.0f },
                { 1.0f, 1.0f }, { 0.0f, 0.0f }, { 1.0f, 0.0f }
            };

            ValueArray<float> cube_position;
            ValueArray<float> cube_color;
            ValueArray<float> cube_uv;
            cube_position.Reserve(36 * 3);
            cube_color.Reserve(36 * 4);
            cube_uv.Reserve(36 * 2);
            for (uint32_t face = 0u; face < 6u; ++face)
            {
                for (uint32_t v = 0u; v < 6u; ++v)
                {
                    cube_position.Add(kCubeFacePos[face][v], 3);
                    cube_color.Add(kCubeFaceColor[face], 4);
                    cube_uv.Add(kFaceUv[v], 2);
                }
            }

            scene::GeometryCreater creater(device_, gvf, buffer_manager_);
            if (!creater.Init("InstanceCube", 36u)
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::Position, VF_V3F, cube_position.GetData())
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::Color, VF_V4F, cube_color.GetData())
             || !creater.WriteVertexAttribBuffer(::hgl::render::VAN::TexCoord, VF_V2F, cube_uv.GetData()))
            {
                MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 立方体图元创建失败");
                ReleaseModeResources();
                return false;
            }

            scene::Geometry *geometry = creater.Create();
            geometries_[2] = geometry ? geometry_registry->AdoptRuntimeGeometry(
                geometry, U8String(u8"runtime:InstancePipeline.Cube"), "[InstanceRenderPipeline]") : nullptr;
            if (!geometries_[2])
            {
                ReleaseModeResources();
                return false;
            }
        }

        // Per-frame, per-pass-kind (color, shadow, card layer 1/2) command/binding
        // tables so same-frame passes never overwrite each other's rows.
        const uint32_t ring_slots = scene::InstanceBatch::kGPURingSlotCount;
        const VkDeviceSize command_table_bytes =
            static_cast<VkDeviceSize>(kMaxInstanceBatches) * ring_slots * kPassKindCount
            * sizeof(::hgl::mtl::MeshDrawCommand);
        const VkDeviceSize binding_table_bytes =
            static_cast<VkDeviceSize>(kMaxInstanceBatches) * ring_slots * kPassKindCount
            * sizeof(InstanceTextureBindingGpu);

        mesh_draw_commands_ = device_->CreateSSBO("ECS:Instance:MeshDrawCommands", command_table_bytes);
        if (!mesh_draw_commands_)
        {
            Shutdown();
            return false;
        }

        const VkDeviceSize gpu_segment_command_bytes =
            static_cast<VkDeviceSize>(kMaxGpuSegmentCommands) * ring_slots * kPassKindCount
            * sizeof(::hgl::mtl::MeshDrawCommand);
        gpu_segment_commands_ = device_->CreateSSBO(
            "ECS:Instance:GpuSegmentCommands", gpu_segment_command_bytes);
        if (!gpu_segment_commands_)
        {
            Shutdown();
            return false;
        }

        texture_bindings_ = device_->CreateSSBO("ECS:Instance:TextureBindings", binding_table_bytes);
        if (!texture_bindings_)
        {
            Shutdown();
            return false;
        }

        pipeline_config_ = ::hgl::mtl::MakeLineMeshConfig();
        shadow_pipeline_config_ = ::hgl::mtl::MakeLineMeshConfig();
        shadow_pipeline_config_.depth_test = true;
        shadow_pipeline_config_.depth_write = true;
        shadow_pipeline_config_.depth_compare_op = ::hgl::mtl::MaterialCompareOp::GreaterOrEqual;
        shadow_pipeline_config_.alpha_blend = false;
        initialized_ = true;
        return true;
    }

    void InstanceRenderPipeline::ReleaseModeResources()
    {
        scene::GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;

        for (auto &kv : programs_)
        {
            ModeResources &mode = kv.second;
            if (mat_mgr && mode.program)
                mat_mgr->Release(mode.program);
            mode = ModeResources{};
        }
        programs_.Clear();
        pipelines_.Clear();
    }

    InstanceRenderPipeline::ModeResources *InstanceRenderPipeline::FindOrCreateProgram(
        const InstanceProgramKey &key)
    {
        if (ModeResources *existing = programs_.GetValuePointer(key))
            return existing;
        programs_.Add(key, ModeResources{});
        return programs_.GetValuePointer(key);
    }

    InstanceRenderPipeline::PipelineEntry *InstanceRenderPipeline::GetOrCreatePipeline(
        const InstanceProgramKey &key, ModeResources &mode, ::hgl::render::vulkan::RenderPass *active_pass)
    {
        InstancePipelineKey pipeline_key{};
        pipeline_key.program = key;
        pipeline_key.render_pass = active_pass;
        if (PipelineEntry *existing = pipelines_.GetValuePointer(pipeline_key))
            return existing;
        pipelines_.Add(pipeline_key, PipelineEntry{});
        PipelineEntry *entry = pipelines_.GetValuePointer(pipeline_key);
        if (!entry || !mode.program || !active_pass)
            return nullptr;
        if (mode.recipe_pipeline)
        {
            if (!mode.recipe_state_valid)
                return nullptr;
            entry->pipeline = active_pass->CreatePipeline(mode.program, mode.recipe_state, &entry->resolved_config);
            if (entry->pipeline)
                entry->resolved_config.cull_mode = ::hgl::mtl::MaterialCullMode::None;
        }
        else
        {
            const ::hgl::mtl::MaterialPipelineConfig &config = key.pass_kind == kInstancePassShadow
                ? shadow_pipeline_config_ : pipeline_config_;
            entry->pipeline = active_pass->CreatePipeline(mode.program, config);
            entry->resolved_config = config;
        }
        entry->pipeline_handle = entry->pipeline
            ? active_pass->HandleOfPipeline(entry->pipeline) : PipelineHandle{};
        return entry;
    }

    bool InstanceRenderPipeline::PrepareFrame()
    {
        return true;
    }

    uint32_t InstanceRenderPipeline::CreateBatch(const scene::ssbo::InstanceTransformBatchConfig &config,
                                                uint32_t capacity,
                                                const char *debug_name,
                                                bool enabled,
                                                InstancePrimitiveType primitive)
    {
        if (static_cast<uint32_t>(primitive) >= static_cast<uint32_t>(InstancePrimitiveType::Count))
        {
            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 非法图元类型 {}", static_cast<uint32_t>(primitive));
            return UINT32_MAX;
        }
        const bool has_free_slot = !free_batch_slots_.IsEmpty();
        if (!has_free_slot && batches_.GetCount() >= static_cast<int>(kMaxInstanceBatches))
        {
            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次数超过上限 {}", kMaxInstanceBatches);
            return UINT32_MAX;
        }

        const scene::ssbo::InstanceTransformModeStatus status =
            scene::ssbo::ValidateInstanceTransformBatch(config);
        if (status != scene::ssbo::InstanceTransformModeStatus::Ok)
        {
            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 非法批次变换配置: {}",
                      scene::ssbo::GetInstanceTransformModeStatusName(status));
            return UINT32_MAX;
        }

        uint32_t slot_index = UINT32_MAX;
        BatchRecord *record = nullptr;
        if (has_free_slot)
        {
            slot_index = free_batch_slots_[free_batch_slots_.GetCount() - 1];
            free_batch_slots_.Delete(free_batch_slots_.GetCount() - 1, 1);
            record = batches_[slot_index];
        }
        else
        {
            record = batches_.Create();
            slot_index = static_cast<uint32_t>(batches_.GetCount() - 1);
        }
        if (!record)
            return UINT32_MAX;

        if (!record->batch.Configure(config, capacity))
        {
            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] InstanceBatch 配置失败");
            return UINT32_MAX;
        }

        record->name = (debug_name && debug_name[0] != '\0')
                     ? AnsiString(debug_name)
                     : AnsiString("InstanceBatch") + AnsiString::numberOf(slot_index);
        record->primitive = primitive;
        record->enabled = enabled;
        record->active = true;
        record->owner_world = context_;
        record->source_identity = ComponentRow::Identity{};
        record->producer_kind = 0u;
        record->gpu_indirect_binding = GpuIndirectSourceBinding{};
        for (uint32_t k = 0u; k < kPassKindCount; ++k)
            record->gpu_command_slot[k] = UINT32_MAX;
        record->impostor_pbr = false;
        record->texture_array_share = hgl::ResourceHolderShare<TextureAssetTag>();
        record->card_shadow_texture_share = hgl::ResourceHolderShare<TextureAssetTag>();
        for (int k = 0; k < 5; ++k)
        {
            record->impostor_channels[k] = hgl::TextureHandle{};
            record->impostor_channel_shares[k] = hgl::ResourceHolderShare<TextureAssetTag>();
        }
        record->impostor_view_meta_addr = 0u;
        ++shadow_caster_revision_;
        return slot_index;
    }

    const scene::InstanceBatch *InstanceRenderPipeline::GetBatch(uint32_t index) const
    {
        return (index < static_cast<uint32_t>(batches_.GetCount()) && batches_[index]->active)
             ? &batches_[index]->batch : nullptr;
    }

    InstanceRenderPipeline::BatchHandle InstanceRenderPipeline::GetBatchHandle(uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return BatchHandle{};
        BatchHandle handle;
        handle.index = index;
        handle.generation = batches_[index]->slot_generation;
        handle.world = context_;
        return handle;
    }

    bool InstanceRenderPipeline::IsBatchHandleValid(const BatchHandle &handle) const
    {
        return handle.IsValid()
            && handle.world == context_
            && handle.index < static_cast<uint32_t>(batches_.GetCount())
            && batches_[handle.index]->active
            && batches_[handle.index]->owner_world == handle.world
            && batches_[handle.index]->slot_generation == handle.generation;
    }

    bool InstanceRenderPipeline::DestroyBatch(uint32_t index)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (ReadShadowState(record).shadow_only)
        {
            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 拒绝销毁内部 shadow_only 代理批次 {}", index);
            return false;
        }

        scene::BufferManager *manager = buffer_manager_;
        if (!manager && context_)
        {
            if (auto *gc = context_->Environment().GetGraphicsContext())
                manager = gc->GetBufferManager();
        }
        if (!record.batch.ReleaseGPU(manager, "InstanceRenderPipeline DestroyBatch"))
            return false;

        auto delete_hierarchy = [&]() {
            if (!record.hierarchy_state)
                return;
            const int idx = hierarchy_states_.Find(record.hierarchy_state);
            if (idx >= 0)
                hierarchy_states_.DeleteAt(idx);
            record.hierarchy_state = nullptr;
        };
        auto delete_alpha = [&]() {
            if (!record.alpha_sort_state)
                return;
            const int idx = alpha_sort_states_.Find(record.alpha_sort_state);
            if (idx >= 0)
                alpha_sort_states_.DeleteAt(idx);
            record.alpha_sort_state = nullptr;
        };
        auto delete_shadow = [&]() {
            if (!record.shadow_state)
                return;
            const int idx = shadow_states_.Find(record.shadow_state);
            if (idx >= 0)
                shadow_states_.DeleteAt(idx);
            record.shadow_state = nullptr;
        };

        if (manager)
        {
            for (BufferHandle &slot : record.compact_slots)
                if (slot.IsValid())
                {
                    manager->ReleaseDeviceBuffer(slot);
                    slot = BufferHandle{};
                }
            for (BufferHandle &slot : record.material_rows_slots)
                if (slot.IsValid())
                {
                    manager->ReleaseDeviceBuffer(slot);
                    slot = BufferHandle{};
                }
            if (record.shadow_state)
                for (BufferHandle &slot : record.shadow_state->card_shadow_slots)
                    if (slot.IsValid())
                    {
                        manager->ReleaseDeviceBuffer(slot);
                        slot = BufferHandle{};
                    }
            if (record.alpha_sort_state)
                for (BufferHandle &slot : record.alpha_sort_state->alpha_sorted_slots)
                    if (slot.IsValid())
                    {
                        manager->ReleaseDeviceBuffer(slot);
                        slot = BufferHandle{};
                    }
        }
        delete_hierarchy();
        delete_alpha();
        delete_shadow();

        if (auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr)
            if (auto *pool = gc->GetGlobalSSBOBufferRegistry())
                for (uint32_t k = 0u; k < kPassKindCount; ++k)
                    if (record.draw_param_row_id[k] != 0u)
                        pool->ReleaseID(record.draw_param_row_id[k], UINT64_MAX);

        for (uint32_t k = 0u; k < kPassKindCount; ++k)
        {
            record.draw_param_row_id[k] = 0u;
            record.material_rows_slots[k] = BufferHandle{};
            record.material_rows_addr[k] = 0u;
        }
        for (BufferHandle &slot : record.compact_slots)
            slot = BufferHandle{};
        record.name = AnsiString();
        record.frame_slot = 0u;
        record.primitive = InstancePrimitiveType::Square;
        record.texture_array = hgl::TextureHandle{};
        record.texture_array_share = hgl::ResourceHolderShare<TextureAssetTag>();
        record.card_shadow_texture_share = hgl::ResourceHolderShare<TextureAssetTag>();
        record.impostor_pbr = false;
        for (int k = 0; k < 5; ++k)
        {
            record.impostor_channels[k] = hgl::TextureHandle{};
            record.impostor_channel_shares[k] = hgl::ResourceHolderShare<TextureAssetTag>();
        }
        record.impostor_view_meta_addr = 0u;
        record.bindless_texture_handle = 0u;
        record.texture_layer_count = 0u;
        record.texture_unique_id = 0u;
        record.warned_unavailable = false;
        record.warned_layer = false;
        record.warned_shadow_unsupported = false;
        record.warned_reference_camera = false;
        record.draw_ready = false;
        record.enabled = false;
        record.draw_source = scene::InstanceDrawSourceView{};
        record.gpu_indirect_binding = GpuIndirectSourceBinding{};
        for (uint32_t k = 0u; k < kPassKindCount; ++k)
        {
            record.gpu_command_slot[k] = UINT32_MAX;
            record.gpu_command_count[k] = 0u;
            record.gpu_source_generation[k] = 0u;
            record.gpu_source_topology_generation[k] = 0u;
            record.gpu_source_frame_serial[k] = 0u;
        }
        record.coverage_mode = InstanceCoverageMode::Opaque;
        record.batch.Reset();
        record.active = false;
        record.owner_world = nullptr;
        record.source_identity = ComponentRow::Identity{};
        record.producer_kind = 0u;
        ++record.slot_generation;
        free_batch_slots_.Add(index);
        ++shadow_caster_revision_;
        return true;
    }

    InstanceRenderPipeline::BatchHierarchyState &InstanceRenderPipeline::EnsureHierarchyState(BatchRecord &record)
    {
        if (!record.hierarchy_state)
            record.hierarchy_state = hierarchy_states_.Create();
        return *record.hierarchy_state;
    }

    const InstanceRenderPipeline::BatchHierarchyState &InstanceRenderPipeline::ReadHierarchyState(const BatchRecord &record) const
    {
        static const BatchHierarchyState empty{};
        return record.hierarchy_state ? *record.hierarchy_state : empty;
    }

    InstanceRenderPipeline::BatchAlphaSortState &InstanceRenderPipeline::EnsureAlphaSortState(BatchRecord &record)
    {
        if (!record.alpha_sort_state)
            record.alpha_sort_state = alpha_sort_states_.Create();
        return *record.alpha_sort_state;
    }

    const InstanceRenderPipeline::BatchAlphaSortState &InstanceRenderPipeline::ReadAlphaSortState(const BatchRecord &record) const
    {
        static const BatchAlphaSortState empty{};
        return record.alpha_sort_state ? *record.alpha_sort_state : empty;
    }

    InstanceRenderPipeline::BatchShadowState &InstanceRenderPipeline::EnsureShadowState(BatchRecord &record)
    {
        if (!record.shadow_state)
            record.shadow_state = shadow_states_.Create();
        return *record.shadow_state;
    }

    const InstanceRenderPipeline::BatchShadowState &InstanceRenderPipeline::ReadShadowState(const BatchRecord &record) const
    {
        static const BatchShadowState empty{};
        return record.shadow_state ? *record.shadow_state : empty;
    }

    void InstanceRenderPipeline::InvalidateBatchDerivedState(BatchRecord &record)
    {
        record.draw_ready = false;
        if (record.hierarchy_state)
            record.hierarchy_state->hierarchy_attempted = false;
        if (record.batch.GetConfig().mobility == scene::ssbo::InstanceBatchMobility::Static
         && record.shadow_state)
            record.shadow_state->shadow_snapshot = ShadowCasterSnapshot{};
    }

    bool InstanceRenderPipeline::ConfigureBatch(uint32_t index,
                                               const scene::ssbo::InstanceTransformBatchConfig &config,
                                               uint32_t capacity)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (scene::ssbo::ValidateInstanceTransformBatch(config)
            != scene::ssbo::InstanceTransformModeStatus::Ok)
            return false;
        if (config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize
         && ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard)
        {
            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 配置了 SunFacingCard 代理，拒绝重配为 FixedPixelSize", index);
            return false;
        }
        if (!record.batch.Configure(config, capacity))
            return false;
        InvalidateBatchDerivedState(record);
        return true;
    }

    uint32_t InstanceRenderPipeline::AddBatchInstance(uint32_t index,
                                                     const scene::ssbo::InstanceTransformRow &row)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return scene::InstanceBatch::InvalidInstanceIndex;
        BatchRecord &record = *batches_[index];
        const uint32_t instance_index = record.batch.AddInstance(row);
        if (instance_index != scene::InstanceBatch::InvalidInstanceIndex)
            InvalidateBatchDerivedState(record);
        return instance_index;
    }

    bool InstanceRenderPipeline::SetBatchInstance(uint32_t index, uint32_t instance_index,
                                                 const scene::ssbo::InstanceTransformRow &row)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (!record.batch.SetInstance(instance_index, row))
            return false;
        InvalidateBatchDerivedState(record);
        return true;
    }

    void InstanceRenderPipeline::ClearBatch(uint32_t index)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return;
        BatchRecord &record = *batches_[index];
        record.batch.Clear();
        InvalidateBatchDerivedState(record);
    }

    bool InstanceRenderPipeline::ReleaseBatchGPU(uint32_t index, const char *reason)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        scene::BufferManager *manager = buffer_manager_;
        if (!manager && context_)
        {
            if (auto *gc = context_->Environment().GetGraphicsContext())
                manager = gc->GetBufferManager();
        }
        BatchRecord &record = *batches_[index];
        if (!record.batch.ReleaseGPU(manager, reason))
            return false;
        InvalidateBatchDerivedState(record);
        return true;
    }

    InstancePrimitiveType InstanceRenderPipeline::GetBatchPrimitive(uint32_t index) const
    {
        return (index < static_cast<uint32_t>(batches_.GetCount()) && batches_[index]->active)
             ? batches_[index]->primitive : InstancePrimitiveType::Square;
    }

    bool InstanceRenderPipeline::AcquireBatchTextureShare(hgl::TextureHandle handle,
                                                          hgl::ResourceHolderShare<TextureAssetTag> &out_share)
    {
        out_share = hgl::ResourceHolderShare<TextureAssetTag>();
        if (!handle.IsValid())
            return true;

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *tex_mgr = gc ? gc->GetTextureManager() : nullptr;
        if (!tex_mgr)
            return true; // 无纹理管理上下文（纯 CPU/未接线）沿用接线前行为

        if (tex_mgr->AcquireTextureShare(handle, out_share))
            return true;

        MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 纹理份额获取失败 handle={}（批次纹理生命周期证据缺失，拒绝绑定）",
                  handle.Index());
        return false;
    }

    bool InstanceRenderPipeline::SetBatchTextureArray(uint32_t index, hgl::TextureHandle texture)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;

        BatchRecord &record = *batches_[index];
        if (!texture.IsValid()
         && (record.coverage_mode != InstanceCoverageMode::Opaque || ReadShadowState(record).shadow_receive))
        {
            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 仍依赖当前纹理（coverage={}，shadow_receive={}），拒绝清除；请先切换为 Opaque 并关闭阴影接收",
                        index, static_cast<unsigned>(record.coverage_mode),
                        ReadShadowState(record).shadow_receive ? 1 : 0);
            return false;
        }

        hgl::ResourceHolderShare<TextureAssetTag> next_share;
        if (!AcquireBatchTextureShare(texture, next_share))
            return false;

        record.texture_array = texture;
        record.texture_array_share = static_cast<hgl::ResourceHolderShare<TextureAssetTag> &&>(next_share);
        record.bindless_texture_handle = 0u;
        record.texture_layer_count = 0u;
        record.texture_unique_id = 0u;
        record.warned_unavailable = false;
        record.warned_layer = false;
        record.warned_shadow_unsupported = false;
        record.draw_ready = false;
        return true;
    }

    bool InstanceRenderPipeline::SetBatchShadowReceive(uint32_t index, bool enabled)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (enabled && (!record.texture_array.IsValid()
                     || record.coverage_mode == InstanceCoverageMode::AlphaBlend))
            return false;
        EnsureShadowState(record).shadow_receive = enabled;
        return true;
    }

    bool InstanceRenderPipeline::GetBatchShadowReceive(uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        return ReadShadowState(*batches_[index]).shadow_receive;
    }

    bool InstanceRenderPipeline::SetBatchCastShadow(uint32_t index, bool enabled)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (!enabled)
        {
            if (ReadShadowState(record).cast_shadow)
            {
                EnsureShadowState(record).cast_shadow = false;
                EnsureShadowState(record).impostor_shadow = false;
                record.warned_reference_camera = false;
                record.warned_shadow_unsupported = false;
                ++shadow_caster_revision_;
            }
            return true;
        }

        const auto &cfg = record.batch.GetConfig();
        if (!SupportsReferenceViewShadowCasting(cfg)
         || record.coverage_mode == InstanceCoverageMode::AlphaBlend
         || ReadShadowState(record).shadow_only
         || ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::Disabled
         || ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard)
            return false;
        if (!ReadShadowState(record).cast_shadow)
        {
            EnsureShadowState(record).cast_shadow = true;
            EnsureShadowState(record).impostor_shadow = false;
            record.warned_reference_camera = false;
            record.warned_shadow_unsupported = false;
            ++shadow_caster_revision_;
        }
        return true;
    }

    bool InstanceRenderPipeline::GetBatchCastShadow(uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        return ReadShadowState(*batches_[index]).cast_shadow;
    }

    bool InstanceRenderPipeline::SetBatchImpostorShadow(uint32_t index, bool enabled)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (!enabled)
        {
            if (ReadShadowState(record).cast_shadow || !ReadShadowState(record).impostor_shadow_managed)
            {
                EnsureShadowState(record).cast_shadow = false;
                EnsureShadowState(record).impostor_shadow = false;
                EnsureShadowState(record).impostor_shadow_managed = true;
                record.warned_shadow_unsupported = false;
                ++shadow_caster_revision_;
            }
            return true;
        }
        const auto &cfg = record.batch.GetConfig();
        if (cfg.size != scene::ssbo::InstanceSizeMode::World
         || record.primitive != InstancePrimitiveType::Square
         || !record.texture_array.IsValid()
         || (record.coverage_mode != InstanceCoverageMode::Opaque
          && record.coverage_mode != InstanceCoverageMode::AlphaTest))
            return false;
        if (!ReadShadowState(record).cast_shadow || !ReadShadowState(record).impostor_shadow
         || !ReadShadowState(record).impostor_shadow_managed)
        {
            EnsureShadowState(record).cast_shadow = true;
            EnsureShadowState(record).impostor_shadow = true;
            EnsureShadowState(record).impostor_shadow_managed = true;
            record.warned_shadow_unsupported = false;
            ++shadow_caster_revision_;
        }
        return true;
    }

    bool InstanceRenderPipeline::GetBatchImpostorShadow(uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        return ReadShadowState(*batches_[index]).impostor_shadow;
    }

    bool InstanceRenderPipeline::SetBatchShadowProjectionOnly(uint32_t index, bool enabled)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (enabled && ReadShadowState(record).shadow_only)
            return false;
        if (ReadShadowState(record).shadow_projection_only != enabled)
        {
            EnsureShadowState(record).shadow_projection_only = enabled;
            record.draw_ready = false;
        }
        return true;
    }

    bool InstanceRenderPipeline::GetBatchShadowProjectionOnly(uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        return ReadShadowState(*batches_[index]).shadow_projection_only;
    }

    bool InstanceRenderPipeline::SetBatchCoverage(uint32_t index, InstanceCoverageMode mode)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        if (mode != InstanceCoverageMode::Opaque && mode != InstanceCoverageMode::AlphaTest
         && mode != InstanceCoverageMode::Dither && mode != InstanceCoverageMode::AlphaBlend)
            return false;

        BatchRecord &record = *batches_[index];
        if (record.impostor_pbr
         && mode != InstanceCoverageMode::Opaque && mode != InstanceCoverageMode::AlphaTest
         && mode != InstanceCoverageMode::Dither)
            return false;
        if (mode != InstanceCoverageMode::Opaque && !record.texture_array.IsValid())
            return false;
        if (mode == InstanceCoverageMode::AlphaBlend
         && (ReadShadowState(record).cast_shadow || ReadShadowState(record).shadow_receive
          || ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
          || ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::Body))
            return false;
        if (record.coverage_mode == mode)
            return true;
        if (ReadShadowState(record).impostor_shadow && mode != InstanceCoverageMode::Opaque
         && mode != InstanceCoverageMode::AlphaTest)
        {
            EnsureShadowState(record).cast_shadow = false;
            EnsureShadowState(record).impostor_shadow = false;
            EnsureShadowState(record).impostor_shadow_managed = true;
            ++shadow_caster_revision_;
        }
        record.coverage_mode = mode;
        record.draw_ready = false;
        return true;
    }

    InstanceRenderPipeline::InstanceCoverageMode InstanceRenderPipeline::GetBatchCoverage(uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return InstanceCoverageMode::Opaque;
        return batches_[index]->coverage_mode;
    }

    void InstanceRenderPipeline::ClearBatchTextureArray(uint32_t index)
    {
        SetBatchTextureArray(index, hgl::TextureHandle{});
    }

    bool InstanceRenderPipeline::SetBatchImpostorPBR(const uint32_t index,
                                                     hgl::TextureHandle base_color,
                                                     hgl::TextureHandle normal,
                                                     hgl::TextureHandle material,
                                                     hgl::TextureHandle emissive,
                                                     hgl::TextureHandle depth,
                                                     const uint64_t view_meta_addr)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        BatchRecord &record = *batches_[index];
        if (!record.texture_array.IsValid()
         || !base_color.IsValid() || !normal.IsValid() || !material.IsValid() || !emissive.IsValid()
         || view_meta_addr == 0u
         || (record.coverage_mode != InstanceCoverageMode::Opaque
          && record.coverage_mode != InstanceCoverageMode::AlphaTest
          && record.coverage_mode != InstanceCoverageMode::Dither))
            return false;

        const hgl::TextureHandle channel_handles[5] = {base_color, normal, material, emissive, depth};
        hgl::ResourceHolderShare<TextureAssetTag> channel_shares[5];
        for (int k = 0; k < 5; ++k)
            if (!AcquireBatchTextureShare(channel_handles[k], channel_shares[k]))
                return false;

        record.impostor_pbr = true;
        for (int k = 0; k < 5; ++k)
        {
            record.impostor_channels[k] = channel_handles[k];
            record.impostor_channel_shares[k] =
                static_cast<hgl::ResourceHolderShare<TextureAssetTag> &&>(channel_shares[k]);
        }
        record.impostor_view_meta_addr = view_meta_addr;
        record.draw_ready = false;
        return true;
    }

    bool InstanceRenderPipeline::SetBatchImpostorViewMeta(const uint32_t index,
                                                          const uint64_t view_meta_addr)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active
         || !batches_[index]->texture_array.IsValid())
            return false;
        batches_[index]->impostor_view_meta_addr = view_meta_addr;
        batches_[index]->draw_ready = false;
        return true;
    }

    void InstanceRenderPipeline::ClearBatchImpostorPBR(const uint32_t index)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return;
        BatchRecord &record = *batches_[index];
        record.impostor_pbr = false;
        for (int k = 0; k < 5; ++k)
        {
            record.impostor_channels[k] = hgl::TextureHandle{};
            record.impostor_channel_shares[k] = hgl::ResourceHolderShare<TextureAssetTag>();
        }
        record.impostor_view_meta_addr = 0u;
        record.draw_ready = false;
    }

    bool InstanceRenderPipeline::BindBatchGpuIndirectSource(const uint32_t index,
                                                            GPUCullSystem *cull,
                                                            const uint32_t cull_pass,
                                                            const uint32_t entity_index)
    {
        if (!cull || index >= static_cast<uint32_t>(batches_.GetCount())
         || !batches_[index]->active
         || cull_pass >= GPUCullSystem::kArenaPasses
         || entity_index >= scene::kModelExpansionBatchDescCount)
            return false;
        BatchRecord &record = *batches_[index];
        record.gpu_indirect_binding.cull = cull;
        record.gpu_indirect_binding.cull_pass = cull_pass;
        record.gpu_indirect_binding.entity_index = entity_index;
        record.gpu_fallback_hold_serial = 0u;
        record.draw_ready = false;
        return true;
    }

    void InstanceRenderPipeline::ClearBatchGpuIndirectSource(const uint32_t index)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return;
        BatchRecord &record = *batches_[index];
        record.gpu_indirect_binding = GpuIndirectSourceBinding{};
        record.gpu_fallback_hold_serial = 0u;
        for (uint32_t k = 0u; k < kPassKindCount; ++k)
        {
            record.gpu_source_generation[k] = 0u;
            record.gpu_source_topology_generation[k] = 0u;
            record.gpu_source_frame_serial[k] = 0u;
            record.gpu_command_count[k] = 0u;
            record.gpu_command_slot[k] = UINT32_MAX;
            record.gpu_proxy_qualified[k] = false;
            record.prepared_proxy_draw[k] = PreparedProxyDraw{};
        }
        record.draw_ready = false;
    }

    bool InstanceRenderPipeline::GetPreparedProxyDraw(const uint32_t batch_index,
                                                      PreparedProxyDraw &out) const
    {
        out = PreparedProxyDraw{};
        if (batch_index >= static_cast<uint32_t>(batches_.GetCount())
         || !batches_[batch_index]->active)
            return false;
        const BatchRecord &record = *batches_[batch_index];
        for (uint32_t k = 0u; k < kPassKindCount; ++k)
        {
            if (!record.gpu_proxy_qualified[k] || !record.prepared_proxy_draw[k].valid)
                continue;
            out = record.prepared_proxy_draw[k];
            return true;
        }
        return false;
    }

    bool InstanceRenderPipeline::FailProxyRecord(BatchRecord &record, const uint32_t pass_kind,
                                                 const uint64_t frame_serial, const char *reason)
    {
        if (pass_kind < kPassKindCount)
        {
            record.gpu_proxy_qualified[pass_kind] = false;
            record.prepared_proxy_draw[pass_kind] = PreparedProxyDraw{};
        }
        // E5 hold is one logical outer frame, not one RenderFrameCache pass
        // serial: nested CSM/card RenderTo advances frame_serial several times
        // per outer frame, which would expire the fallback before the next
        // main-frame build.
        const uint64_t outer_epoch = context_ ? context_->Runner().GetOuterFrameEpoch() : 0u;
        (void)frame_serial;
        record.gpu_fallback_hold_serial = outer_epoch != 0u
            ? outer_epoch + 1u
            : (context_ ? context_->Runner().FrameCache().frame_serial + 1u : 1u);
        record.draw_ready = false;
        MLogErrorF(ECSInstance,
                   "[InstanceRenderPipeline] 代理录制闭合失败：{}；本帧不提交，下一帧回退纯模型",
                   reason ? reason : "unspecified");
        if (context_)
            context_->Runner().NoteManagedGraphicsRecordFailure(reason);
        return false;
    }

    bool InstanceRenderPipeline::HasBatchGpuIndirectSource(const uint32_t index) const
    {
        return index < static_cast<uint32_t>(batches_.GetCount())
            && batches_[index]->active
            && batches_[index]->gpu_indirect_binding.cull != nullptr;
    }

    bool InstanceRenderPipeline::RecordGpuIndirectBeforeRendering(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if (!cmd || !context_)
            return true;
        const InstancePassContext pass = ResolveInstancePassContext(context_->Runner().PassScope());
        if (pass.pass_kind != kInstancePassColor)
            return true;
        const uint32_t render_frame_serial = context_->Runner().FrameCache().frame_serial;
        for (int i = 0; i < batches_.GetCount(); ++i)
        {
            BatchRecord &record = *batches_[i];
            if (!record.active)
                continue;
            const bool proxy_promised = record.gpu_proxy_qualified[pass.pass_kind];
            const PreparedProxyDraw &prepared = record.prepared_proxy_draw[pass.pass_kind];
            if (!record.enabled || !record.draw_ready
             || record.gpu_indirect_binding.cull == nullptr
             || record.gpu_source_frame_serial[pass.pass_kind] != render_frame_serial
             || record.gpu_source_generation[pass.pass_kind] == 0u
             || record.gpu_source_topology_generation[pass.pass_kind] == 0u
             || record.gpu_command_slot[pass.pass_kind] == UINT32_MAX)
            {
                if (proxy_promised)
                    return FailProxyRecord(record, pass.pass_kind, render_frame_serial,
                                           "pre-render proxy state no longer live");
                continue;
            }
            const scene::InstanceDrawSourceView &draw_source = record.draw_source;
            if (!draw_source.IsIndirectValid()
             || record.gpu_command_count[pass.pass_kind] != draw_source.indirect_command_count
             || (proxy_promised
              && (!prepared.valid || prepared.cull != record.gpu_indirect_binding.cull
               || prepared.cull_pass != pass.pass_kind
               || prepared.command_slot != record.gpu_command_slot[pass.pass_kind]
               || prepared.command_count != draw_source.indirect_command_count
               || prepared.draw_version != draw_source.draw_version
               || prepared.source_generation != draw_source.source_generation
               || prepared.topology_generation != draw_source.topology_generation)))
            {
                if (proxy_promised)
                    return FailProxyRecord(record, pass.pass_kind, render_frame_serial,
                                           "prepared proxy draw version/range mismatch");
                continue;
            }
            scene::InstanceDrawSourceView live_source{};
            if (!ResolveGpuIndirectSource(record, pass.pass_kind, render_frame_serial, live_source)
             || live_source.source_generation != draw_source.source_generation
             || live_source.topology_generation != draw_source.topology_generation
             || live_source.device_address != draw_source.device_address
             || live_source.indirect_address != draw_source.indirect_address
             || live_source.indirect_offset != draw_source.indirect_offset
             || live_source.indirect_command_count != draw_source.indirect_command_count
             || live_source.row_capacity != draw_source.row_capacity)
            {
                if (proxy_promised)
                    return FailProxyRecord(record, pass.pass_kind, render_frame_serial,
                                           "live proxy row/command source changed");
                continue;
            }
            const VkBuffer indirect_vk = buffer_manager_->GetDeviceVkBuffer(draw_source.indirect_buffer);
            const VkBuffer row_vk = buffer_manager_->GetDeviceVkBuffer(draw_source.buffer);
            if (indirect_vk == VK_NULL_HANDLE || row_vk == VK_NULL_HANDLE)
            {
                if (proxy_promised)
                    return FailProxyRecord(record, pass.pass_kind, render_frame_serial,
                                           "proxy indirect/row VkBuffer unavailable");
                continue;
            }
            if (proxy_promised
             && diagnostic_gpu_record_fault_ == GpuIndirectRecordFault::BeforeRenderingUse)
            {
                diagnostic_gpu_record_fault_ = GpuIndirectRecordFault::None;
                return FailProxyRecord(record, pass.pass_kind, render_frame_serial,
                                       "injected before-rendering proxy resource use failure");
            }
            const VkDeviceSize command_span =
                VkDeviceSize(draw_source.indirect_command_count)
                * sizeof(VkDrawMeshTasksIndirectCommandEXT);
            cmd->BufferMemoryBarrier2(
                indirect_vk,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                draw_source.indirect_offset, command_span);
            cmd->BufferMemoryBarrier2(
                row_vk,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT
                    | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
                    | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_ACCESS_2_SHADER_READ_BIT,
                0u, VK_WHOLE_SIZE);
        }
        return true;
    }

    void InstanceRenderPipeline::SetBatchEnabled(uint32_t index, bool enabled)
    {
        if (index < static_cast<uint32_t>(batches_.GetCount()) && batches_[index]->active)
        {
            batches_[index]->enabled = enabled;
        }
    }

    bool InstanceRenderPipeline::SetBatchCardShadowProxy(uint32_t index, const scene::render::CardShadowProxyConfig &config)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        const auto validation = scene::render::ValidateCardShadowProxyConfig(config);
        if (validation == scene::render::CardShadowProxyValidation::Ok
         && index < static_cast<uint32_t>(batches_.GetCount())
         && batches_[index]->coverage_mode == InstanceCoverageMode::AlphaBlend
         && (config.selection == scene::render::CardShadowSelection::SunFacingCard
          || config.selection == scene::render::CardShadowSelection::Body))
        {
            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] AlphaBlend 批次 {} 不支持显式投影/代理阴影", index);
            return false;
        }
        if (validation != scene::render::CardShadowProxyValidation::Ok)
        {
            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 卡片阴影配置无效（validation={}），配置已拒绝",
                        index, static_cast<unsigned>(validation));
            return false;
        }
        if (config.selection == scene::render::CardShadowSelection::SunFacingCard
         && batches_[index]->batch.GetConfig().size != scene::ssbo::InstanceSizeMode::World)
        {
            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 为 FixedPixelSize，拒绝 SunFacingCard 代理阴影",
                        index);
            return false;
        }
        if (config.exclude_self && config.selection == scene::render::CardShadowSelection::SunFacingCard
         && config.texture.IsValid())
        {
            const auto *tex_mgr = context_ && context_->Environment().GetGraphicsContext()
                ? context_->Environment().GetGraphicsContext()->GetTextureManager() : nullptr;
            const scene::TextureAsset *asset = tex_mgr ? tex_mgr->ResolveTextureAsset(config.texture) : nullptr;
            if (!asset || !asset->IsReady())
            {
                MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} exclude_self=true 的卡片纹理尚未就绪；将在资源可用或失败回退时显式报告", index);
            }
        }
        hgl::ResourceHolderShare<TextureAssetTag> card_share;
        if (!AcquireBatchTextureShare(config.texture, card_share))
            return false;

        BatchRecord &record = *batches_[index];
        EnsureShadowState(record).card_shadow_proxy = config;
        record.card_shadow_texture_share =
            static_cast<hgl::ResourceHolderShare<TextureAssetTag> &&>(card_share);
        record.warned_shadow_unsupported = false;
        if (record.batch.GetConfig().mobility == scene::ssbo::InstanceBatchMobility::Static)
            ++shadow_caster_revision_;
        return true;
    }

    bool InstanceRenderPipeline::GetBatchCardShadowProxy(uint32_t index, scene::render::CardShadowProxyConfig &out) const
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return false;
        out = ReadShadowState(*batches_[index]).card_shadow_proxy;
        return true;
    }

    bool InstanceRenderPipeline::SetSmallObjectCulling(const SmallObjectCullingConfig &config)
    {
        return context_
            && context_->RenderData().InstancePolicy().SetSmallObjectCulling(config);
    }

    const InstanceRenderPipeline::SmallObjectCullingConfig &
    InstanceRenderPipeline::GetSmallObjectCulling() const
    {
        static const SmallObjectCullingConfig kDefault{};
        return context_
            ? context_->RenderData().InstancePolicy().GetSmallObjectCulling()
            : kDefault;
    }

    void InstanceRenderPipeline::SetHISMEnabled(const bool enabled)
    {
        if (context_)
            context_->RenderData().InstancePolicy().SetHISMEnabled(enabled);
    }

    bool InstanceRenderPipeline::IsHISMEnabled() const
    {
        return !context_ || context_->RenderData().InstancePolicy().IsHISMEnabled();
    }

    const InstanceRenderPipeline::CullingStats &InstanceRenderPipeline::GetCullingStats() const
    {
        static const CullingStats kEmpty{};
        return context_
            ? context_->RenderData().InstancePolicy().GetCullingStats()
            : kEmpty;
    }

    void InstanceRenderPipeline::ResetCullingStats()
    {
        if (context_)
            context_->RenderData().InstancePolicy().ResetCullingStats();
    }

    void InstanceRenderPipeline::QueryCardShadowCasters(int mobility_filter,
                                                        bool &has_casters,
                                                        bool &resources_ready,
                                                        bool &identities_valid) const
    {
        has_casters = false;
        resources_ready = true;
        identities_valid = true;

        if (!context_)
            return;
        auto *gc = context_->Environment().GetGraphicsContext();
        auto *tex_mgr = gc ? gc->GetTextureManager() : nullptr;
        auto *btm = gc ? gc->GetBindlessTextureManager() : nullptr;

        for (int i = 0; i < batches_.GetCount(); ++i)
        {
            const BatchRecord *record = batches_[i];
            if (!record || !record->active || !record->enabled || record->batch.IsEmpty())
                continue;
            if (!IsCardShadowProxyEligible(*record))
                continue;

            const auto &batch_cfg = record->batch.GetConfig();
            if (mobility_filter >= 0
             && static_cast<int>(batch_cfg.mobility) != mobility_filter)
                continue;

            has_casters = true;
            const auto validation =
                scene::render::ValidateCardShadowProxyConfig(ReadShadowState(*record).card_shadow_proxy);
            if (validation != scene::render::CardShadowProxyValidation::Ok
             || !ReadShadowState(*record).card_shadow_proxy.texture.IsValid()
             || !tex_mgr || !btm || !btm->IsValid())
            {
                resources_ready = false;
                continue;
            }

            const scene::TextureAsset *asset =
                tex_mgr->ResolveTextureAsset(ReadShadowState(*record).card_shadow_proxy.texture);
            auto *array_tex = (asset && asset->IsReady())
                ? dynamic_cast<::hgl::render::vulkan::Texture2DArray *>(asset->GetTexture()) : nullptr;
            if (!array_tex || array_tex->GetLayer() == 0u)
            {
                resources_ready = false;
                continue;
            }

            const uint32_t layers = array_tex->GetLayer();
            const bool override_layer = ReadShadowState(*record).shadow_only
                || !(ReadShadowState(*record).card_shadow_proxy.texture == record->texture_array);
            const bool layer_ok = override_layer
                ? (ReadShadowState(*record).card_shadow_proxy.texture_layer < layers)
                : (record->batch.FindInvalidTextureLayer(layers)
                    == scene::InstanceBatch::InvalidInstanceIndex);
            if (!layer_ok)
            {
                resources_ready = false;
                continue;
            }

            const bool entity_owned = ReadShadowState(*record).shadow_only
                && ReadShadowState(*record).entity_card_owner != scene::render::kInvalidShadowOwnerId;
            const uint32_t count = record->batch.GetInstanceCount();
            for (uint32_t n = 0u; n < count; ++n)
            {
                const scene::render::ShadowOwnerId owner = entity_owned
                    ? ReadShadowState(*record).entity_card_owner
                    : record->batch.GetInstanceShadowOwner(n);
                if (owner == scene::render::kInvalidShadowOwnerId)
                {
                    identities_valid = false;
                    break;
                }
            }
        }
    }

    bool InstanceRenderPipeline::HasPublicCardSelfExclusion() const
    {
        for (int i = 0; i < batches_.GetCount(); ++i)
        {
            const BatchRecord *record = batches_[i];
            if (!record || !record->active || !record->enabled || record->batch.IsEmpty())
                continue;
            const auto &config = ReadShadowState(*record).card_shadow_proxy;
            if (!IsCardShadowProxyEligible(*record) || !config.exclude_self)
                continue;
            if (scene::render::ValidateCardShadowProxyConfig(config)
                == scene::render::CardShadowProxyValidation::Ok)
                return true;
        }
        return false;
    }

    uint64_t InstanceRenderPipeline::GetShadowCasterRevision()
    {
        // Sync component batches and entity card proxies before CSM evaluates
        // static cache invalidation so changes are visible on the same frame.
        SyncComponents();
        entity_card_proxy_sync_.Sync(this, context_);

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        scene::TextureManager *tex_mgr = gc ? gc->GetTextureManager() : nullptr;

        auto same_snapshot = [](const ShadowCasterSnapshot &a, const ShadowCasterSnapshot &b) {
            return a.relevant == b.relevant
                && a.enabled == b.enabled
                && a.data_revision == b.data_revision
                && a.generation == b.generation
                && a.coverage == b.coverage
                && a.texture == b.texture
                && a.texture_ready == b.texture_ready
                && a.texture_unique_id == b.texture_unique_id
                && a.texture_content_revision == b.texture_content_revision
                && a.texture_layer_count == b.texture_layer_count
                && a.shadow_culling_enabled == b.shadow_culling_enabled
                && a.shadow_min_pixels == b.shadow_min_pixels
                && a.reference_camera_signature == b.reference_camera_signature;
        };

        const ::hgl::graph::CameraInfo *reference_camera_info = context_
            ? context_->ResolveActiveCameraInfo() : nullptr;
        const uint64_t reference_camera_signature =
            HashReferenceCameraForShadow(reference_camera_info);

        for (int i = 0; i < batches_.GetCount(); ++i)
        {
            BatchRecord *record = batches_[i];
            if (!record || !record->active)
                continue;

            const scene::InstanceBatch &batch = record->batch;
            ShadowCasterSnapshot current;
            const auto &config = batch.GetConfig();
            const bool card_shadow = IsCardShadowProxyEligible(*record);
            const bool view_dependent_caster = ReadShadowState(*record).cast_shadow
                && SupportsReferenceViewShadowCasting(config)
                && record->coverage_mode != InstanceCoverageMode::AlphaBlend
                && ReadShadowState(*record).card_shadow_proxy.selection != scene::render::CardShadowSelection::Disabled
                && ReadShadowState(*record).card_shadow_proxy.selection != scene::render::CardShadowSelection::SunFacingCard;
            current.relevant = config.mobility == scene::ssbo::InstanceBatchMobility::Static
                            && (SupportsShadowCasting(config) || card_shadow || view_dependent_caster);

            if (current.relevant)
            {
                current.enabled = record->enabled;
                if (current.enabled)
                {
                    current.data_revision = batch.GetDataRevision();
                    current.generation = batch.GetGeneration();
                    current.coverage = card_shadow
                        ? InstanceCoverageMode::AlphaTest : record->coverage_mode;
                    current.texture = card_shadow
                        ? ReadShadowState(*record).card_shadow_proxy.texture : record->texture_array;
                    const auto &culling_config =
                        context_->RenderData().InstancePolicy().GetSmallObjectCulling();
                    current.shadow_culling_enabled =
                        !card_shadow && culling_config.shadow_enabled;
                    current.shadow_min_pixels = current.shadow_culling_enabled
                        ? culling_config.shadow_min_shadow_pixels : 0.0f;
                    current.reference_camera_signature = view_dependent_caster
                        ? reference_camera_signature : 0u;

                    if (current.texture.IsValid() && tex_mgr)
                    {
                        const scene::TextureAsset *asset = tex_mgr->ResolveTextureAsset(current.texture);
                        auto *array_tex = (asset && asset->IsReady())
                            ? dynamic_cast<::hgl::render::vulkan::Texture2DArray *>(asset->GetTexture()) : nullptr;
                        if (array_tex)
                        {
                            const uint32_t layers = array_tex->GetLayer();
                            const bool check_proxy_layer = card_shadow
                                && (ReadShadowState(*record).shadow_only || !(ReadShadowState(*record).card_shadow_proxy.texture == record->texture_array));
                            const bool layer_ok = check_proxy_layer
                                ? (ReadShadowState(*record).card_shadow_proxy.texture_layer < layers)
                                : (batch.FindInvalidTextureLayer(layers) == scene::InstanceBatch::InvalidInstanceIndex);
                            if (layers > 0u && layer_ok)
                            {
                                current.texture_ready = true;
                                current.texture_unique_id = array_tex->GetUniqueID();
                                current.texture_layer_count = layers;
                                current.texture_content_revision = current.coverage == InstanceCoverageMode::Opaque
                                    ? 0u : array_tex->GetContentRevision();
                            }
                        }
                    }
                }
            }

            ShadowCasterSnapshot &seen = EnsureShadowState(*record).shadow_snapshot;
            if (!seen.initialized)
            {
                current.initialized = true;
                seen = current;
                if (current.relevant && current.enabled)
                    ++shadow_caster_revision_;
                continue;
            }

            current.initialized = true;
            if ((seen.relevant || current.relevant) && !same_snapshot(seen, current))
                ++shadow_caster_revision_;
            seen = current;
        }
        return shadow_caster_revision_;
    }

    uint32_t InstanceRenderPipeline::CreateEntityCardProxyBatch(
        const scene::ssbo::InstanceTransformBatchConfig &config,
        const char *name, scene::render::ShadowOwnerId owner)
    {
        const uint32_t index = CreateBatch(config, 1u, name, true, InstancePrimitiveType::Square);
        if (index == UINT32_MAX)
            return UINT32_MAX;
        auto &shadow = EnsureShadowState(*batches_[index]);
        shadow.shadow_only = true;
        shadow.entity_card_owner = owner;
        return index;
    }

    void InstanceRenderPipeline::SetEntityCardProxyOwner(uint32_t index, scene::render::ShadowOwnerId owner)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return;
        auto &shadow = EnsureShadowState(*batches_[index]);
        shadow.shadow_only = true;
        shadow.entity_card_owner = owner;
    }

    void InstanceRenderPipeline::ResetBatchProxyDiagnostics(uint32_t index)
    {
        if (index >= static_cast<uint32_t>(batches_.GetCount()) || !batches_[index]->active)
            return;
        BatchRecord &record = *batches_[index];
        record.warned_shadow_unsupported = false;
        record.warned_reference_camera = false;
        record.draw_ready = false;
    }

    void EntityCardShadowProxySync::Sync(InstanceRenderPipeline *pipeline, ECSContext *context)
    {
        if (!pipeline || !context)
            return;

        for (int i = 0; i < bindings_.GetCount(); ++i)
            bindings_[i].active = false;

        auto same_config = [](const scene::render::CardShadowProxyConfig &a,
                              const scene::render::CardShadowProxyConfig &b) {
            return a.selection == b.selection && a.exclude_self == b.exclude_self
                && a.anchor_local[0] == b.anchor_local[0]
                && a.anchor_local[1] == b.anchor_local[1]
                && a.anchor_local[2] == b.anchor_local[2]
                && a.width == b.width && a.height == b.height
                && a.alpha_cutoff == b.alpha_cutoff
                && a.texture == b.texture && a.texture_layer == b.texture_layer;
        };

        auto sync_binding = [&](Entity *entity, int binding_index) {
            const auto *proxy = entity->GetComponent<ShadowProxy>();
            const scene::render::CardShadowProxyConfig &config = proxy->GetCardShadowProxy();
            const EntityID entity_id = entity->GetEntityID();
            Binding &binding = bindings_[binding_index];
            binding.entity_id = entity_id;
            binding.active = true;
            pipeline->SetEntityCardProxyOwner(binding.batch_index,
                scene::render::MakeShadowOwnerIdFromEntity(entity_id, context->GetShadowOwnerWorldDomain()));

            const bool config_changed = !same_config(binding.config, config);
            if (config_changed)
            {
                if (!(binding.config.texture == config.texture))
                    pipeline->SetBatchTextureArray(binding.batch_index, config.texture);
                scene::render::CardShadowProxyConfig world_card_cfg = config;
                world_card_cfg.anchor_local[0] = 0.0f;
                world_card_cfg.anchor_local[1] = 0.0f;
                world_card_cfg.anchor_local[2] = 0.0f;
                if (!pipeline->SetBatchCardShadowProxy(binding.batch_index, world_card_cfg))
                    return;
                binding.config = config;
            }
            pipeline->SetBatchEnabled(binding.batch_index, true);

            const TransformAccessor tf = context->Spatial().GetTransformByEntity(entity_id);
            const glm::mat4 world = tf.GetWorldMatrix();
            const glm::vec4 anchor_world = world * glm::vec4(
                config.anchor_local[0], config.anchor_local[1], config.anchor_local[2], 1.0f);
            if (!std::isfinite(anchor_world.x) || !std::isfinite(anchor_world.y) || !std::isfinite(anchor_world.z))
                return;

            const uint64_t tf_ver = tf.IsValid() ? tf.GetVersion() : 0u;
            if (!binding.has_row
             || config_changed
             || binding.last_texture_layer != config.texture_layer
             || binding.last_transform_version != tf_ver
             || binding.last_position[0] != anchor_world.x
             || binding.last_position[1] != anchor_world.y
             || binding.last_position[2] != anchor_world.z)
            {
                const scene::InstanceBatch *batch = pipeline->GetBatch(binding.batch_index);
                if (!batch)
                    return;
                scene::ssbo::InstanceTransformRow row;
                row.position[0] = anchor_world.x;
                row.position[1] = anchor_world.y;
                row.position[2] = anchor_world.z;
                row.texture_layer = config.texture_layer;
                if (batch->GetInstanceCount() == 0u)
                    pipeline->AddBatchInstance(binding.batch_index, row);
                else if (!pipeline->SetBatchInstance(binding.batch_index, 0u, row))
                    return;
                binding.last_position[0] = anchor_world.x;
                binding.last_position[1] = anchor_world.y;
                binding.last_position[2] = anchor_world.z;
                binding.last_texture_layer = config.texture_layer;
                binding.last_transform_version = tf_ver;
                binding.has_row = true;
            }
        };

        struct UnmatchedEntityCard
        {
            Entity *entity = nullptr;
            scene::ssbo::InstanceBatchMobility mobility = scene::ssbo::InstanceBatchMobility::Static;
        };
        ValueArray<UnmatchedEntityCard> unmatched_entities;
        context->ForEachAliveEntity([&](Entity *entity) {
            if (!entity)
                return;
            const auto *proxy = entity->GetComponent<ShadowProxy>();
            if (!proxy)
                return;
            const scene::render::CardShadowProxyConfig &config = proxy->GetCardShadowProxy();
            if (scene::render::ResolveCardShadowProjection(
                    proxy->IsCastShadowEnabled(), config).projection
                != scene::render::CardShadowProjection::SunFacingCard)
                return;

            const EntityID entity_id = entity->GetEntityID();
            const TransformAccessor tf = context->Spatial().GetTransformByEntity(entity_id);
            const scene::ssbo::InstanceBatchMobility entity_mobility =
                (tf.IsValid() && tf.IsMovable())
                    ? scene::ssbo::InstanceBatchMobility::Dynamic
                    : scene::ssbo::InstanceBatchMobility::Static;

            int binding_index = -1;
            for (int i = 0; i < bindings_.GetCount(); ++i)
                if (bindings_[i].entity_id == entity_id
                 && bindings_[i].mobility == entity_mobility)
                {
                    binding_index = i;
                    break;
                }
            if (binding_index >= 0)
                sync_binding(entity, binding_index);
            else
                unmatched_entities.Add({ entity, entity_mobility });
        });

        for (int u = 0; u < unmatched_entities.GetCount(); ++u)
        {
            Entity *entity = unmatched_entities[u].entity;
            const scene::ssbo::InstanceBatchMobility entity_mobility = unmatched_entities[u].mobility;
            int binding_index = -1;
            for (int i = 0; i < bindings_.GetCount(); ++i)
                if (!bindings_[i].active
                 && bindings_[i].batch_index != UINT32_MAX
                 && bindings_[i].mobility == entity_mobility)
                {
                    binding_index = i;
                    break;
                }
            if (binding_index >= 0)
            {
                Binding &reused = bindings_[binding_index];
                reused.has_row = false;
                reused.last_position[0] = reused.last_position[1] = reused.last_position[2] = 0.0f;
                reused.last_texture_layer = UINT32_MAX;
                reused.last_transform_version = 0u;
                reused.config = scene::render::CardShadowProxyConfig{};
                pipeline->ResetBatchProxyDiagnostics(reused.batch_index);
            }
            else
            {
                scene::ssbo::InstanceTransformBatchConfig batch_cfg;
                batch_cfg.orientation = scene::ssbo::InstanceOrientationMode::AxisLocked;
                batch_cfg.size = scene::ssbo::InstanceSizeMode::World;
                batch_cfg.mobility = entity_mobility;
                const AnsiString name = AnsiString("EntityCardShadowProxy")
                    + AnsiString::numberOf(pipeline->GetBatchCount());
                const uint32_t new_index = pipeline->CreateEntityCardProxyBatch(
                    batch_cfg, name.c_str(), scene::render::kInvalidShadowOwnerId);
                if (new_index == UINT32_MAX)
                    break;
                Binding binding;
                binding.entity_id = entity->GetEntityID();
                binding.batch_index = new_index;
                binding.mobility = entity_mobility;
                binding_index = bindings_.Add(binding);
                if (binding_index < 0)
                    continue;
            }
            sync_binding(entity, binding_index);
        }

        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding &binding = bindings_[i];
            if (!binding.active && binding.batch_index != UINT32_MAX)
            {
                bool used = false;
                for (int j = 0; j < bindings_.GetCount(); ++j)
                    if (j != i && bindings_[j].active
                     && bindings_[j].batch_index == binding.batch_index)
                        used = true;
                if (!used)
                    pipeline->SetBatchEnabled(binding.batch_index, false);
            }
        }
    }

    namespace
    {
        struct ComponentHostTransform
        {
            glm::vec3 scale{ 1.0f, 1.0f, 1.0f };
            glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
            bool non_uniform = false;
        };

        bool DecomposeComponentHostTransform(const glm::mat4 &world,
                                             ComponentHostTransform &out,
                                             const char *&reason)
        {
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    if (!std::isfinite(world[c][r]))
                    {
                        reason = "invalid host transform: non-finite";
                        return false;
                    }

            const glm::mat3 basis(world);
            const float sx = glm::length(basis[0]);
            const float sy = glm::length(basis[1]);
            const float sz = glm::length(basis[2]);
            if (!(sx > 1e-6f) || !(sy > 1e-6f) || !(sz > 1e-6f)
             || !std::isfinite(sx) || !std::isfinite(sy) || !std::isfinite(sz))
            {
                reason = "invalid host transform: degenerate scale";
                return false;
            }

            const glm::mat3 axes(basis[0] / sx, basis[1] / sy, basis[2] / sz);
            if (glm::determinant(axes) < 0.0f)
            {
                reason = "invalid host transform: mirroring cannot be represented";
                return false;
            }
            const float d01 = glm::abs(glm::dot(axes[0], axes[1]));
            const float d02 = glm::abs(glm::dot(axes[0], axes[2]));
            const float d12 = glm::abs(glm::dot(axes[1], axes[2]));
            if (d01 > 1e-3f || d02 > 1e-3f || d12 > 1e-3f)
            {
                reason = "invalid host transform: shear cannot be represented";
                return false;
            }

            out.rotation = glm::normalize(glm::quat_cast(axes));
            out.scale = glm::vec3(sx, sy, sz);
            const float max_scale = sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz);
            const float min_scale = sx < sy ? (sx < sz ? sx : sz) : (sy < sz ? sy : sz);
            out.non_uniform = (max_scale - min_scale) > 1e-4f * max_scale;
            return true;
        }

        bool ValidateComponentRow(const scene::ssbo::InstanceTransformRow &row,
                                  const scene::ssbo::InstanceTransformBatchConfig &config,
                                  const char *&reason)
        {
            for (int i = 0; i < 3; ++i)
            {
                if (!std::isfinite(row.position[i]) || !std::isfinite(row.scale[i]))
                {
                    reason = "invalid row: non-finite position/scale";
                    return false;
                }
            }
            for (int i = 0; i < 4; ++i)
                if (!std::isfinite(row.rotation[i]))
                {
                    reason = "invalid row: non-finite rotation";
                    return false;
                }
            if (!std::isfinite(row.pixel_size[0]) || !std::isfinite(row.pixel_size[1]))
            {
                reason = "invalid row: non-finite pixel size";
                return false;
            }
            if (row.flags != 0u)
            {
                reason = "invalid row: reserved flags must be zero";
                return false;
            }
            for (int i = 0; i < 3; ++i)
                if (glm::abs(row.scale[i]) <= 1e-6f)
                {
                    reason = "invalid row: degenerate scale";
                    return false;
                }

            if (config.orientation == scene::ssbo::InstanceOrientationMode::World)
            {
                const float len2 = row.rotation[0] * row.rotation[0]
                    + row.rotation[1] * row.rotation[1]
                    + row.rotation[2] * row.rotation[2]
                    + row.rotation[3] * row.rotation[3];
                if (!(len2 > 1e-12f) || !std::isfinite(len2))
                {
                    reason = "invalid row: degenerate rotation";
                    return false;
                }
            }
            if (config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize
             && !scene::ssbo::IsValidInstancePixelSize(row))
            {
                reason = "invalid row: fixed pixel size must be positive";
                return false;
            }
            return true;
        }

        bool TransformComponentRow(const scene::ssbo::InstanceTransformRow &row,
                                   const scene::ssbo::InstanceTransformBatchConfig &config,
                                   const glm::mat4 &host_world,
                                   const ComponentHostTransform &host,
                                   scene::ssbo::InstanceTransformRow &out,
                                   const char *&reason)
        {
            out = row;
            const glm::vec4 world_pos = host_world * glm::vec4(row.position[0], row.position[1], row.position[2], 1.0f);
            if (!std::isfinite(world_pos.x) || !std::isfinite(world_pos.y) || !std::isfinite(world_pos.z))
            {
                reason = "invalid host transform: non-finite row position";
                return false;
            }
            out.position[0] = world_pos.x;
            out.position[1] = world_pos.y;
            out.position[2] = world_pos.z;

            if (config.orientation == scene::ssbo::InstanceOrientationMode::World)
            {
                const glm::quat row_q = glm::normalize(glm::quat(row.rotation[3], row.rotation[0], row.rotation[1], row.rotation[2]));
                if (config.size == scene::ssbo::InstanceSizeMode::World && host.non_uniform)
                {
                    const glm::vec3 axis = glm::axis(row_q);
                    const float angle = glm::angle(row_q);
                    if (std::isfinite(angle) && glm::abs(angle) > 1e-5f
                     && (glm::abs(axis.x) > 1e-3f || glm::abs(axis.y) > 1e-3f || glm::abs(axis.z) > 1e-3f))
                    {
                        reason = "invalid host transform: non-uniform scale with rotated instance yields shear";
                        return false;
                    }
                }
                const glm::quat world_q = glm::normalize(host.rotation * row_q);
                out.rotation[0] = world_q.x;
                out.rotation[1] = world_q.y;
                out.rotation[2] = world_q.z;
                out.rotation[3] = world_q.w;
            }
            else if (config.orientation == scene::ssbo::InstanceOrientationMode::VelocityAligned)
            {
                const glm::vec3 v = glm::rotate(host.rotation, glm::vec3(row.rotation[0], row.rotation[1], row.rotation[2]));
                const float v2 = glm::dot(v, v);
                if (v2 > 1e-12f)
                {
                    const glm::vec3 n = v * glm::inversesqrt(v2);
                    out.rotation[0] = n.x;
                    out.rotation[1] = n.y;
                    out.rotation[2] = n.z;
                    out.rotation[3] = 0.0f;
                }
            }

            if (config.size == scene::ssbo::InstanceSizeMode::World)
            {
                for (int i = 0; i < 3; ++i)
                    out.scale[i] = row.scale[i] * host.scale[i];
            }
            return true;
        }
    }

    void InstanceRenderPipeline::DestroyComponentBatch(ComponentBatchRecord &record)
    {
        if (record.batch_index != UINT32_MAX)
        {
            if (GetBatch(record.batch_index))
            {
                if (!DestroyBatch(record.batch_index))
                    SetBatchEnabled(record.batch_index, false);
            }
            record.batch_index = UINT32_MAX;
        }
        record.published_revision = 0u;
        record.published_count = 0u;
        record.published_capacity = 0u;
        record.presented = false;
        record.cast_shadow_active = false;
        record.host_transform_valid = false;
        record.resolved_texture_uri = AnsiString();
        record.resolved_texture = hgl::TextureHandle{};
        record.published_texture = hgl::TextureHandle{};
    }

    void InstanceRenderPipeline::RevokeComponentBatch(ComponentBatchRecord &record)
    {
        DestroyComponentBatch(record);
        record.permanent_failed = false;
        record.permanent_failed_revision = 0u;
        record.last_status = AnsiString();
    }

    bool InstanceRenderPipeline::ApplyComponentBatch(const InstanceBatchComponent &component,
                                                      ComponentBatchRecord &record,
                                                      AnsiString &out_status,
                                                      bool &out_retryable)
    {
        out_retryable = true;
        const uint32_t count = static_cast<uint32_t>(component.rows.GetCount());
        const uint32_t needed = component.capacity > count ? component.capacity : count;

        if (static_cast<uint32_t>(component.primitive) > static_cast<uint32_t>(InstanceBatchPrimitive::Cube))
        {
            out_status = "invalid primitive";
            out_retryable = false;
            return false;
        }
        const scene::ssbo::InstanceTransformModeStatus mode_status =
            scene::ssbo::ValidateInstanceTransformBatch(component.config);
        if (mode_status != scene::ssbo::InstanceTransformModeStatus::Ok)
        {
            out_status = AnsiString("invalid transform config: ")
                + scene::ssbo::GetInstanceTransformModeStatusName(mode_status);
            out_retryable = false;
            return false;
        }
        if (count == 0u || component.capacity == 0u)
        {
            out_status = "invalid capacity";
            out_retryable = false;
            return false;
        }

        const bool world_size = component.config.size == scene::ssbo::InstanceSizeMode::World;
        const bool has_texture = !component.texture_asset_uri.IsEmpty() || component.texture_handle.IsValid();
        if (component.receive_shadow
         && (!has_texture
          || component.coverage == InstanceBatchCoverage::AlphaBlend))
        {
            out_status = "shadow receive rejected: requires texture and non-AlphaBlend coverage";
            out_retryable = false;
            return false;
        }
        if (component.coverage != InstanceBatchCoverage::Opaque && !has_texture)
        {
            out_status = "masked coverage requires texture URI";
            out_retryable = false;
            return false;
        }
        if (component.coverage == InstanceBatchCoverage::AlphaBlend
         && (component.cast_shadow || component.receive_shadow
          || component.card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
          || component.card_shadow_proxy.selection == scene::render::CardShadowSelection::Body))
        {
            out_status = "AlphaBlend cannot cast/receive or use card shadow";
            out_retryable = false;
            return false;
        }
        if (component.card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
         && !world_size)
        {
            out_status = "card shadow rejected: FixedPixelSize";
            out_retryable = false;
            return false;
        }

        const char *reason = nullptr;
        for (uint32_t i = 0u; i < count; ++i)
            if (!ValidateComponentRow(component.rows[static_cast<int>(i)], component.config, reason))
            {
                out_status = AnsiString("invalid row ") + AnsiString::numberOf(i) + ": " + reason;
                out_retryable = false;
                return false;
            }

        // Resolve texture URI through the existing TextureManager/TextureStreamingSystem
        // path; never hand-assemble arrays in business code.
        hgl::TextureHandle desired_texture{};
        if (!component.texture_asset_uri.IsEmpty())
        {
            auto *gc = context_->Environment().GetGraphicsContext();
            auto *tex_mgr = gc ? gc->GetTextureManager() : nullptr;
            if (!tex_mgr)
            {
                out_status = "texture pending: no graphics context";
                out_retryable = true;
                return false;
            }
            if (record.resolved_texture_uri != component.texture_asset_uri)
            {
                record.resolved_texture_uri = component.texture_asset_uri;
                record.resolved_texture = hgl::TextureHandle{};
            }
            if (!record.resolved_texture.IsValid())
            {
                const OSString os_uri = ToOSString(component.texture_asset_uri.c_str());
                const scene::TextureURI parsed = scene::TextureURI::Parse(os_uri);
                if (!parsed.IsValid())
                {
                    out_status = "invalid texture URI";
                    out_retryable = false;
                    return false;
                }
                const hgl::TextureHandle handle = parsed.IsTextureArray()
                    ? tex_mgr->GetOrCreateTextureArrayAsset(parsed)
                    : tex_mgr->CreateTextureAsset(os_uri, true);
                if (!handle.IsValid())
                {
                    out_status = "texture registration failed";
                    out_retryable = false;
                    return false;
                }
                record.resolved_texture = handle;
            }
            const scene::TextureAsset *asset = tex_mgr->ResolveTextureAsset(record.resolved_texture);
            if (!asset)
            {
                record.resolved_texture = hgl::TextureHandle{};
                out_status = "texture pending: handle unavailable";
                out_retryable = true;
                return false;
            }
            if (asset->GetPayloadState() == hgl::PayloadState::LoadFailed)
            {
                out_status = "texture load failed";
                out_retryable = false;
                return false;
            }
            if (!asset->IsReady())
            {
                out_status = "texture pending";
                out_retryable = true;
                return false;
            }
            desired_texture = record.resolved_texture;
        }
        else if (component.texture_handle.IsValid())
        {
            auto *gc = context_->Environment().GetGraphicsContext();
            auto *tex_mgr = gc ? gc->GetTextureManager() : nullptr;
            if (!tex_mgr)
            {
                out_status = "texture pending: no graphics context";
                out_retryable = true;
                return false;
            }
            const scene::TextureAsset *asset = tex_mgr->ResolveTextureAsset(component.texture_handle);
            if (!asset)
            {
                out_status = "texture handle unavailable";
                out_retryable = true;
                return false;
            }
            if (asset->GetPayloadState() == hgl::PayloadState::LoadFailed)
            {
                out_status = "texture load failed";
                out_retryable = false;
                return false;
            }
            if (!asset->IsReady())
            {
                out_status = "texture pending";
                out_retryable = true;
                return false;
            }
            record.resolved_texture = component.texture_handle;
            desired_texture = component.texture_handle;
        }

        scene::render::CardShadowProxyConfig proxy = component.card_shadow_proxy;
        if (proxy.selection == scene::render::CardShadowSelection::SunFacingCard
         && !proxy.texture.IsValid() && desired_texture.IsValid())
            proxy.texture = desired_texture;
        const auto proxy_validation = scene::render::ValidateCardShadowProxyConfig(proxy);
        if (proxy_validation != scene::render::CardShadowProxyValidation::Ok)
        {
            out_status = "invalid card shadow proxy";
            out_retryable = false;
            return false;
        }

        // Host world transform is applied exactly once.
        glm::mat4 host_world(1.0f);
        ComponentHostTransform host;
        uint64_t host_version = 0ull;
        const TransformAccessor tf = context_->Spatial().GetTransformByEntity(record.identity.entity);
        if (tf.IsValid())
        {
            host_world = tf.GetWorldMatrix();
            host_version = tf.GetVersion();
        }
        if (!DecomposeComponentHostTransform(host_world, host, reason))
        {
            out_status = reason;
            out_retryable = true;
            return false;
        }
        record.host_transform_version = host_version;
        record.host_transform_valid = true;

        component_rows_scratch_.Clear();
        if (!component_rows_scratch_.Resize(static_cast<int>(count)))
        {
            out_status = "row staging unavailable";
            out_retryable = true;
            return false;
        }
        for (uint32_t i = 0u; i < count; ++i)
        {
            if (!TransformComponentRow(component.rows[static_cast<int>(i)], component.config,
                                       host_world, host,
                                       component_rows_scratch_[static_cast<int>(i)], reason))
            {
                out_status = reason;
                out_retryable = true;
                return false;
            }
        }

        InstancePrimitiveType primitive = InstancePrimitiveType::Square;
        if (component.primitive == InstanceBatchPrimitive::Circle) primitive = InstancePrimitiveType::Circle;
        else if (component.primitive == InstanceBatchPrimitive::Cube) primitive = InstancePrimitiveType::Cube;

        InstanceCoverageMode coverage = InstanceCoverageMode::Opaque;
        if (component.coverage == InstanceBatchCoverage::AlphaTest) coverage = InstanceCoverageMode::AlphaTest;
        else if (component.coverage == InstanceBatchCoverage::Dither) coverage = InstanceCoverageMode::Dither;
        else if (component.coverage == InstanceBatchCoverage::AlphaBlend) coverage = InstanceCoverageMode::AlphaBlend;

        const bool shadow_proxy_allows_cast =
            proxy.selection != scene::render::CardShadowSelection::Disabled
            && proxy.selection != scene::render::CardShadowSelection::SunFacingCard;
        const bool ordinary_cast = SupportsShadowCasting(component.config)
            && component.coverage != InstanceBatchCoverage::AlphaBlend
            && shadow_proxy_allows_cast;
        const bool reference_cast = component.cast_shadow
            && SupportsReferenceViewShadowCasting(component.config)
            && component.coverage != InstanceBatchCoverage::AlphaBlend
            && shadow_proxy_allows_cast;

        // In-place update when only rows/properties change on the same slot.
        if (record.batch_index != UINT32_MAX && GetBatch(record.batch_index)
         && record.batch_index < static_cast<uint32_t>(batches_.GetCount())
         && batches_[record.batch_index]->owner_world == context_
         && record.published_texture == desired_texture
         && record.published_capacity >= count)
        {
            const scene::InstanceBatch *existing_batch = GetBatch(record.batch_index);
            const scene::ssbo::InstanceTransformBatchConfig existing_cfg = existing_batch->GetConfig();
            const bool same_cfg =
                existing_cfg.orientation == component.config.orientation
                && existing_cfg.size == component.config.size
                && existing_cfg.mobility == component.config.mobility
                && existing_cfg.reference_extent[0] == component.config.reference_extent[0]
                && existing_cfg.reference_extent[1] == component.config.reference_extent[1];
            const bool same_primitive = GetBatchPrimitive(record.batch_index) == primitive;
            const bool old_alpha = GetBatchCoverage(record.batch_index) == InstanceCoverageMode::AlphaBlend;
            const bool new_alpha = component.coverage == InstanceBatchCoverage::AlphaBlend;
            if (same_cfg && same_primitive && old_alpha == new_alpha
             && existing_batch->GetCapacity() >= needed)
            {
                if (record.published_count != count)
                {
                    ClearBatch(record.batch_index);
                    for (uint32_t i = 0u; i < count; ++i)
                        if (AddBatchInstance(record.batch_index, component_rows_scratch_[static_cast<int>(i)])
                            == scene::InstanceBatch::InvalidInstanceIndex)
                        {
                            out_status = "in-place row upload failed";
                            out_retryable = true;
                            return false;
                        }
                }
                else
                {
                    for (uint32_t i = 0u; i < count; ++i)
                        if (!SetBatchInstance(record.batch_index, i, component_rows_scratch_[static_cast<int>(i)]))
                        {
                            out_status = "in-place row update failed";
                            out_retryable = true;
                            return false;
                        }
                }
                if (!SetBatchCoverage(record.batch_index, coverage))
                {
                    out_status = "in-place coverage rejected";
                    out_retryable = false;
                    return false;
                }
                if (!SetBatchCastShadow(record.batch_index, reference_cast))
                {
                    out_status = "in-place shadow cast rejected";
                    out_retryable = false;
                    return false;
                }
                if (!SetBatchShadowReceive(record.batch_index, component.receive_shadow))
                {
                    out_status = "in-place shadow receive rejected";
                    out_retryable = false;
                    return false;
                }
                if ((proxy.selection != scene::render::CardShadowSelection::Inherit
                  || proxy.exclude_self || proxy.texture.IsValid())
                 && !SetBatchCardShadowProxy(record.batch_index, proxy))
                {
                    out_status = "in-place card shadow proxy rejected";
                    out_retryable = false;
                    return false;
                }
                if (component.card_shadow_only || component.shadow_exclude_self)
                {
                    BatchShadowState &shadow = EnsureShadowState(*batches_[record.batch_index]);
                    if (component.card_shadow_only)
                    {
                        shadow.shadow_only = true;
                        shadow.entity_card_owner = component.entity_card_owner;
                    }
                    if (component.shadow_exclude_self)
                        shadow.shadow_exclude_self = true;
                }
                SetBatchEnabled(record.batch_index, true);
                record.published_revision = component.requested_revision;
                record.published_count = count;
                record.published_capacity = needed;
                record.host_transform_version = host_version;
                record.presented = true;
                record.cast_shadow_active = ordinary_cast || reference_cast;
                record.permanent_failed = false;
                record.permanent_failed_revision = 0u;
                out_status = "ok";
                if (component.cast_shadow && !record.cast_shadow_active)
                    out_status += " (cast shadow rejected by qualification)";
                out_retryable = true;
                return true;
            }
        }

        // Candidate publication: keep the previous complete version intact until
        // the candidate is fully built and configured.
        const uint32_t candidate = CreateBatch(component.config, needed, "ECS.InstanceBatch", false, primitive);
        if (candidate == UINT32_MAX)
        {
            out_status = "gpu batch unavailable";
            out_retryable = true;
            return false;
        }
        batches_[candidate]->owner_world = context_;
        batches_[candidate]->source_identity = record.identity;
        batches_[candidate]->producer_kind = 1u;
        if (component.card_shadow_only || component.shadow_exclude_self)
        {
            BatchShadowState &shadow = EnsureShadowState(*batches_[candidate]);
            if (component.card_shadow_only)
            {
                shadow.shadow_only = true;
                shadow.entity_card_owner = component.entity_card_owner;
            }
            if (component.shadow_exclude_self)
                shadow.shadow_exclude_self = true;
        }

        auto abandon_candidate = [&]() {
            if (GetBatch(candidate))
                DestroyBatch(candidate);
        };

        for (uint32_t i = 0u; i < count; ++i)
        {
            if (AddBatchInstance(candidate, component_rows_scratch_[static_cast<int>(i)])
                == scene::InstanceBatch::InvalidInstanceIndex)
            {
                abandon_candidate();
                out_status = "candidate row upload failed";
                out_retryable = true;
                return false;
            }
        }

        if (desired_texture.IsValid()
         && !SetBatchTextureArray(candidate, desired_texture))
        {
            abandon_candidate();
            out_status = "candidate texture bind failed";
            out_retryable = true;
            return false;
        }

        if (!SetBatchCoverage(candidate, coverage))
        {
            abandon_candidate();
            out_status = "candidate coverage rejected";
            out_retryable = false;
            return false;
        }

        if (reference_cast && !SetBatchCastShadow(candidate, true))
        {
            abandon_candidate();
            out_status = "candidate shadow cast rejected";
            out_retryable = false;
            return false;
        }
        if (component.receive_shadow && !SetBatchShadowReceive(candidate, true))
        {
            abandon_candidate();
            out_status = "candidate shadow receive rejected";
            out_retryable = false;
            return false;
        }
        if ((proxy.selection != scene::render::CardShadowSelection::Inherit
          || proxy.exclude_self || proxy.texture.IsValid())
         && !SetBatchCardShadowProxy(candidate, proxy))
        {
            abandon_candidate();
            out_status = "candidate card shadow proxy rejected";
            out_retryable = false;
            return false;
        }
        SetBatchEnabled(candidate, true);

        if (record.batch_index != UINT32_MAX && GetBatch(record.batch_index))
        {
            if (!DestroyBatch(record.batch_index))
                SetBatchEnabled(record.batch_index, false);
        }
        record.batch_index = candidate;
        record.published_revision = component.requested_revision;
        record.published_count = count;
        record.published_capacity = needed;
        record.published_texture = desired_texture;
        record.presented = true;
        record.cast_shadow_active = ordinary_cast || reference_cast;
        record.permanent_failed = false;
        record.permanent_failed_revision = 0u;
        out_status = "ok";
        if (component.cast_shadow && !record.cast_shadow_active)
            out_status += " (cast shadow rejected by qualification)";
        out_retryable = true;
        return true;
    }

    bool InstanceRenderPipeline::QueryPublishedInstanceShadowOwner(
        const EntityID entity, const uint32_t instance_index,
        scene::render::ShadowOwnerId &out_owner) const
    {
        out_owner = scene::render::kInvalidShadowOwnerId;
        for (int i = 0; i < component_batches_.GetCount(); ++i)
        {
            const ComponentBatchRecord *record = component_batches_[i];
            if (!record || record->identity.entity != entity || record->batch_index == UINT32_MAX)
                continue;
            const scene::InstanceBatch *batch = GetBatch(record->batch_index);
            if (!batch)
                continue;
            const scene::render::ShadowOwnerId owner = batch->GetInstanceShadowOwner(instance_index);
            if (owner == scene::render::kInvalidShadowOwnerId)
                return false;
            out_owner = owner;
            return true;
        }
        return false;
    }

    void InstanceRenderPipeline::SyncComponents()
    {
        if (!context_)
            return;

        for (int i = component_batches_.GetCount() - 1; i >= 0; --i)
        {
            ComponentBatchRecord *record = component_batches_[i];
            if (!record)
                continue;
            if (!context_->IsComponentIdentityCurrent<InstanceBatchComponent>(record->identity))
            {
                DestroyComponentBatch(*record);
                component_batches_.DeleteAt(i);
                continue;
            }
            if (record->batch_index != UINT32_MAX && !GetBatch(record->batch_index))
                DestroyComponentBatch(*record);
        }

        ValueArray<InstanceBatchComponent *> components;
        context_->GetComponents<InstanceBatchComponent>(components);
        for (int ci = 0; ci < components.GetCount(); ++ci)
        {
            InstanceBatchComponent *component = components[ci];
            if (!component || !component->GetOwner())
                continue;
            const ComponentRow::Identity identity = component->GetIdentity(ComponentType::InstanceBatch);
            if (!context_->IsComponentIdentityCurrent<InstanceBatchComponent>(identity))
                continue;

            ComponentBatchRecord *record = nullptr;
            for (int i = 0; i < component_batches_.GetCount(); ++i)
                if (component_batches_[i] && component_batches_[i]->identity == identity)
                { record = component_batches_[i]; break; }
            if (!record)
            {
                record = component_batches_.Create();
                if (!record)
                    continue;
                *record = ComponentBatchRecord{};
                record->identity = identity;
                record->batch_index = UINT32_MAX;
            }

            component->published_revision = record->published_revision;
            component->published_count = record->published_count;
            component->published_capacity = record->published_capacity;
            component->cast_shadow_active = record->cast_shadow_active;
            component->ready = false;
            component->submitted = false;
            component->status_reason = AnsiString();

            if (!component->enabled)
            {
                if (record->batch_index != UINT32_MAX && GetBatch(record->batch_index))
                    SetBatchEnabled(record->batch_index, false);
                record->presented = false;
                component->published_revision = 0u;
                component->published_count = 0u;
                component->published_capacity = 0u;
                component->cast_shadow_active = false;
                component->status_reason = "disabled";
                continue;
            }
            if (component->rows.GetCount() <= 0 || component->capacity == 0u)
            {
                RevokeComponentBatch(*record);
                component->status_reason = component->rows.GetCount() == 0 ? "empty" : "invalid capacity";
                continue;
            }

            const bool visible = context_->Spatial().IsEntityVisible(identity.entity);
            if (!visible)
            {
                if (record->batch_index != UINT32_MAX && GetBatch(record->batch_index))
                    SetBatchEnabled(record->batch_index, false);
                record->presented = false;
                component->ready = record->batch_index != UINT32_MAX && GetBatch(record->batch_index) != nullptr;
                component->status_reason = "hidden";
                continue;
            }

            if (record->permanent_failed && record->permanent_failed_revision != component->requested_revision)
                record->permanent_failed = false;

            const TransformAccessor tf = context_->Spatial().GetTransformByEntity(identity.entity);
            const uint64_t host_version = tf.IsValid() ? tf.GetVersion() : 0ull;
            if (record->host_transform_version != host_version && record->permanent_failed)
                record->permanent_failed = false;

            if (record->permanent_failed
             && record->permanent_failed_revision == component->requested_revision)
            {
                if (record->batch_index != UINT32_MAX && GetBatch(record->batch_index))
                {
                    SetBatchEnabled(record->batch_index, true);
                    record->presented = true;
                    component->ready = true;
                    component->submitted = true;
                }
                component->status_reason = record->last_status;
                continue;
            }

            const bool texture_unchanged =
                record->resolved_texture_uri == component->texture_asset_uri
                && (component->texture_asset_uri.IsEmpty()
                    ? (record->resolved_texture == component->texture_handle)
                    : record->resolved_texture.IsValid());
            if (record->batch_index != UINT32_MAX && GetBatch(record->batch_index)
             && record->published_revision == component->requested_revision
             && record->host_transform_version == host_version
             && texture_unchanged)
            {
                SetBatchEnabled(record->batch_index, true);
                record->presented = true;
                component->published_revision = record->published_revision;
                component->published_count = record->published_count;
                component->published_capacity = record->published_capacity;
                component->cast_shadow_active = record->cast_shadow_active;
                component->ready = true;
                component->submitted = true;
                component->status_reason = record->last_status.IsEmpty() ? AnsiString("ok") : record->last_status;
                continue;
            }

            AnsiString status;
            bool retryable = true;
            const bool published = ApplyComponentBatch(*component, *record, status, retryable);
            record->last_status = status;
            component->published_revision = record->published_revision;
            component->published_count = record->published_count;
            component->published_capacity = record->published_capacity;
            component->cast_shadow_active = record->cast_shadow_active;
            if (published)
            {
                component->ready = true;
                component->submitted = true;
                component->status_reason = status;
            }
            else if (!retryable)
            {
                record->permanent_failed = true;
                record->permanent_failed_revision = component->requested_revision;
                if (record->batch_index != UINT32_MAX && GetBatch(record->batch_index))
                {
                    SetBatchEnabled(record->batch_index, true);
                    record->presented = true;
                    component->ready = true;
                    component->submitted = true;
                }
                component->status_reason = status;
            }
            else
            {
                if (record->batch_index != UINT32_MAX && GetBatch(record->batch_index))
                {
                    SetBatchEnabled(record->batch_index, true);
                    record->presented = true;
                    component->ready = true;
                    component->submitted = true;
                }
                component->status_reason = status;
            }
        }
    }

    void InstanceRenderPipeline::RunBuild()
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementBuild), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementBuild, profile_context);
        if (profile_runtime)
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           static_cast<uint64>(batches_.GetCount()),
                                           reinterpret_cast<uint64_t>(this));

        if (!initialized_ && !Initialize())
            return;

        SyncComponents();
        entity_card_proxy_sync_.Sync(this, context_);
        if (batches_.IsEmpty())
            return;

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!gc || !pool)
            return;

        ::hgl::mtl::MeshDrawCommand *commands = nullptr;
        ::hgl::render::vulkan::GPUBuffer *command_gpu = mesh_draw_commands_ ? mesh_draw_commands_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *binding_gpu = texture_bindings_ ? texture_bindings_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *gpu_segment_command_gpu =
            gpu_segment_commands_ ? gpu_segment_commands_->GetGPUBuffer() : nullptr;
        if (!command_gpu || !binding_gpu || !gpu_segment_command_gpu)
            return;

        auto *rt = context_->Environment().GetRenderTarget();
        ::hgl::render::vulkan::RenderPass *active_pass = rt ? rt->GetRenderPass() : nullptr;
        const RenderPassScopeState &scope = context_->Runner().PassScope();
        const InstancePassContext pass = ResolveInstancePassContext(scope);
        const uint32_t pass_kind = pass.pass_kind;
        const bool shadow_pass = pass.shadow_pass;
        const bool card_layer_pass = pass.card_layer_pass;
        const bool has_reference_camera = shadow_pass && scope.HasReferenceCameraSlot()
            && CameraInfoStorage::IsValidSlot(scope.GetReferenceCameraSlot());
        if (pass_kind == kInstancePassCardLayer2
         && (card_layer_input_owner_handle_ == 0u || !card_layer_input_owner_texture_))
        {
            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 卡片 Layer2 缺少 Layer1 owner 输入，拒绝录制");
            return;
        }
        const uint32_t batch_slots = static_cast<uint32_t>(batches_.GetCount());
        const uint32_t ring_slots = scene::InstanceBatch::kGPURingSlotCount;
        // Camera frame index is a render-target slot and may stay constant for
        // offscreen targets. Use the world frame sequence for ring selection;
        // static batches stay pinned to slot 0, dynamic batches rotate while
        // kGPURingSlotCount remains 1 until multi-in-flight submission sync is proven.
        const uint32_t frame_serial = context_->Runner().FrameCache().frame_serial;
        const uint32_t frame_slot = (frame_serial % ring_slots);
        const uint32_t ring_slot_base = frame_slot * kPassKindCount + pass_kind;
        const VkDeviceSize command_slice_bytes =
            static_cast<VkDeviceSize>(kMaxInstanceBatches) * sizeof(::hgl::mtl::MeshDrawCommand);
        const VkDeviceSize binding_slice_bytes =
            static_cast<VkDeviceSize>(kMaxInstanceBatches) * sizeof(InstanceTextureBindingGpu);
        const VkDeviceSize gpu_segment_command_slice_bytes =
            static_cast<VkDeviceSize>(kMaxGpuSegmentCommands) * sizeof(::hgl::mtl::MeshDrawCommand);
        const VkDeviceSize command_slot_offset =
            static_cast<VkDeviceSize>(ring_slot_base) * command_slice_bytes;
        const VkDeviceSize binding_slot_offset =
            static_cast<VkDeviceSize>(ring_slot_base) * binding_slice_bytes;
        const VkDeviceSize gpu_segment_command_slot_offset =
            static_cast<VkDeviceSize>(ring_slot_base) * gpu_segment_command_slice_bytes;

        commands = static_cast<::hgl::mtl::MeshDrawCommand *>(
            command_gpu->Map(command_slot_offset, command_slice_bytes));
        if (!commands)
            return;
        auto *bindings = static_cast<InstanceTextureBindingGpu *>(
            binding_gpu->Map(binding_slot_offset, binding_slice_bytes));
        if (!bindings)
        {
            command_gpu->Unmap();
            return;
        }
        ::hgl::mtl::MeshDrawCommand *gpu_segment_commands =
            static_cast<::hgl::mtl::MeshDrawCommand *>(
                gpu_segment_command_gpu->Map(gpu_segment_command_slot_offset,
                                             gpu_segment_command_slice_bytes));
        if (!gpu_segment_commands)
        {
            command_gpu->Unmap();
            binding_gpu->Unmap();
            return;
        }
        uint32_t gpu_command_cursor = 0u;
        const uint32_t build_frame_serial = context_->Runner().FrameCache().frame_serial;

        scene::TextureManager *tex_mgr = gc->GetTextureManager();
        ::hgl::render::vulkan::BindlessTextureManager *bindless = gc->GetBindlessTextureManager();
        const auto *camera_info = context_->GetActiveCameraInfo();
        const auto *viewport = rt ? rt->GetViewportInfo() : nullptr;
        InstanceWorldPolicy &world_policy = context_->RenderData().InstancePolicy();
        const auto &culling_config = world_policy.GetSmallObjectCulling();
        auto &culling_stats = world_policy.MutableCullingStats();
        const bool cull_enabled = shadow_pass
            ? culling_config.shadow_enabled
            : (card_layer_pass ? false : culling_config.color_enabled);
        const float min_pixels = shadow_pass
            ? culling_config.shadow_min_shadow_pixels
            : culling_config.color_min_projected_pixels;

        bool any_visible = false;
        for (uint32_t i = 0; i < batch_slots; ++i)
        {
            BatchRecord &record = *batches_[i];
            if (!record.active)
                continue;
            scene::InstanceBatch &batch = record.batch;
            record.draw_ready = false;
            record.frame_slot = frame_slot;
            record.material_rows_addr[pass_kind] = 0u;
            record.gpu_command_slot[pass_kind] = UINT32_MAX;
            record.gpu_command_count[pass_kind] = 0u;
            record.gpu_source_generation[pass_kind] = 0u;
            record.gpu_source_topology_generation[pass_kind] = 0u;
            record.gpu_source_frame_serial[pass_kind] = 0u;
            record.gpu_proxy_qualified[pass_kind] = false;
            record.prepared_proxy_draw[pass_kind] = PreparedProxyDraw{};
            bindings[i] = {};
            const uint64_t outer_epoch = context_->Runner().GetOuterFrameEpoch();
            const bool fallback_hold = record.gpu_fallback_hold_serial != 0u
                && (outer_epoch != 0u
                    ? outer_epoch <= record.gpu_fallback_hold_serial
                    : build_frame_serial <= record.gpu_fallback_hold_serial);
            if (record.gpu_fallback_hold_serial != 0u && !fallback_hold)
                record.gpu_fallback_hold_serial = 0u;
            const bool gpu_indirect = !fallback_hold
                && record.gpu_indirect_binding.cull != nullptr;
            if (!record.enabled || (!gpu_indirect && batch.IsEmpty()))
                continue;
            if (record.impostor_pbr && card_layer_pass)
                continue;
            if (record.coverage_mode == InstanceCoverageMode::AlphaBlend && (shadow_pass || card_layer_pass))
                continue;
            if (ReadShadowState(record).shadow_only && !shadow_pass && !card_layer_pass)
                continue;
            if (ReadShadowState(record).shadow_projection_only && !shadow_pass)
                continue;
            if (card_layer_pass
             && ReadShadowState(record).card_shadow_proxy.selection != scene::render::CardShadowSelection::SunFacingCard)
                continue;

            const bool use_card_shadow = (shadow_pass || card_layer_pass)
                && IsCardShadowProxyEligible(record);
            if ((shadow_pass || card_layer_pass)
             && ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
             && !use_card_shadow)
            {
                if (!record.warned_shadow_unsupported)
                {
                    record.warned_shadow_unsupported = true;
                    MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 的卡片代理为 FixedPixelSize，跳过阴影 pass", i);
                }
                continue;
            }
            if (shadow_pass && use_card_shadow && card_shadow_partition_enabled_)
                continue;
            const scene::ssbo::InstanceTransformBatchConfig &cfg = batch.GetConfig();
            scene::InstanceDrawSourceView gpu_draw_source{};
            if (gpu_indirect)
            {
                if (pass_kind != kInstancePassColor
                 || shadow_pass || card_layer_pass
                 || record.impostor_pbr
                 || record.coverage_mode == InstanceCoverageMode::AlphaBlend
                 || ReadShadowState(record).shadow_receive
                 || ReadShadowState(record).shadow_only
                 || cfg.orientation != scene::ssbo::InstanceOrientationMode::World
                 || cfg.size != scene::ssbo::InstanceSizeMode::World
                 || !ResolveGpuIndirectSource(record, pass_kind, build_frame_serial,
                                               gpu_draw_source))
                    continue;
            }
            if (shadow_pass && !use_card_shadow
             && RequiresReferenceObservationCamera(record, cfg)
             && !has_reference_camera)
            {
                if (!record.warned_reference_camera)
                {
                    record.warned_reference_camera = true;
                    MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 缺少有效的阴影参考观察相机，跳过视图相关 Billboard 投影", i);
                }
                continue;
            }
            if (shadow_pass && !use_card_shadow && RequiresReferenceObservationCamera(record, cfg))
                record.warned_reference_camera = false;
            const InstancePrimitiveType effective_primitive =
                use_card_shadow ? InstancePrimitiveType::Square : record.primitive;
            scene::Geometry *geometry = geometries_[static_cast<uint32_t>(effective_primitive)];
            if (!geometry)
                continue;

            const auto *pos_vab = geometry->GetVertexAttribBuffer(::hgl::render::VertexSemantic::Position);
            const auto *color_vab = geometry->GetVertexAttribBuffer(::hgl::render::VertexSemantic::Color);
            const auto *uv_vab = geometry->GetVertexAttribBuffer(::hgl::render::VertexSemantic::TexCoord);
            if (!pos_vab || !color_vab || !uv_vab)
                continue;

            const hgl::TextureHandle active_texture_handle =
                use_card_shadow ? ReadShadowState(record).card_shadow_proxy.texture : record.texture_array;
            const bool textured = active_texture_handle.IsValid();
            uint32_t texture_handle = 0u;
            uint32_t layer_count = 0u;
            uint32_t impostor_channel_handles[5] = {};
            uint64_t impostor_view_meta_addr = 0u;
            if (textured)
            {
                const scene::TextureAsset *asset = tex_mgr ? tex_mgr->ResolveTextureAsset(active_texture_handle) : nullptr;
                if (!asset || !asset->IsReady())
                {
                    if (!record.warned_unavailable)
                    {
                        record.warned_unavailable = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 的 Texture2DArray 尚未就绪，跳过绘制",
                                    i);
                    }
                    continue;
                }

                auto *array_tex = dynamic_cast<::hgl::render::vulkan::Texture2DArray *>(asset->GetTexture());
                if (!array_tex)
                {
                    if (!record.warned_unavailable)
                    {
                        record.warned_unavailable = true;
                        MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 绑定的纹理不是 Texture2DArray，跳过绘制", i);
                    }
                    continue;
                }

                layer_count = array_tex->GetLayer();
                if (!bindless || !bindless->IsValid())
                    continue;

                texture_handle = bindless->RegisterTexture(array_tex);
                if (texture_handle == 0u || layer_count == 0u)
                {
                    if (!record.warned_unavailable)
                    {
                        record.warned_unavailable = true;
                        MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 的 Texture2DArray 无法注册 bindless 句柄", i);
                    }
                    continue;
                }

                const bool check_proxy_layer = use_card_shadow
                    && (ReadShadowState(record).shadow_only || !(ReadShadowState(record).card_shadow_proxy.texture == record.texture_array));
                if (check_proxy_layer)
                {
                    if (ReadShadowState(record).card_shadow_proxy.texture_layer >= layer_count)
                    {
                        if (!record.warned_layer)
                        {
                            record.warned_layer = true;
                            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 卡片代理 texture_layer={} 超出数组层数 {}，跳过整批绘制",
                                      i, ReadShadowState(record).card_shadow_proxy.texture_layer, layer_count);
                        }
                        continue;
                    }
                }
                else if (!gpu_indirect)
                {
                    const uint32_t invalid_index = batch.FindInvalidTextureLayer(layer_count);
                    if (invalid_index != scene::InstanceBatch::InvalidInstanceIndex)
                    {
                        if (!record.warned_layer)
                        {
                            record.warned_layer = true;
                            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 实例 {} 的 texture_layer={} 超出数组层数 {}，跳过整批绘制",
                                      i, invalid_index,
                                      batch.GetRows()[invalid_index].texture_layer, layer_count);
                        }
                        continue;
                    }
                }

                record.warned_layer = false;
                record.warned_unavailable = false;
                if (!use_card_shadow)
                {
                    record.bindless_texture_handle = texture_handle;
                    record.texture_layer_count = layer_count;
                    record.texture_unique_id = array_tex->GetUniqueID();
                }

                if (record.impostor_pbr && !shadow_pass)
                {
                    bool channels_ready = record.impostor_view_meta_addr != 0u;
                    for (uint32_t k = 0u; k < 5u && channels_ready; ++k)
                    {
                        const hgl::TextureHandle handle = record.impostor_channels[k];
                        if (!handle.IsValid())
                        {
                            if (k == 4u)
                            {
                                impostor_channel_handles[k] = 0u;
                                break;
                            }
                            channels_ready = false;
                            break;
                        }
                        const scene::TextureAsset *channel_asset = tex_mgr ? tex_mgr->ResolveTextureAsset(handle) : nullptr;
                        ::hgl::render::vulkan::Texture2DArray *channel_array = (channel_asset && channel_asset->IsReady())
                            ? dynamic_cast<::hgl::render::vulkan::Texture2DArray *>(channel_asset->GetTexture()) : nullptr;
                        if (!channel_array || channel_array->GetLayer() != layer_count)
                        {
                            channels_ready = false;
                            break;
                        }
                        impostor_channel_handles[k] = bindless->RegisterTexture(channel_array);
                        if (impostor_channel_handles[k] == 0u)
                        {
                            channels_ready = false;
                            break;
                        }
                    }
                    if (!channels_ready)
                    {
                        if (!record.warned_unavailable)
                        {
                            record.warned_unavailable = true;
                            MLogWarningF(ECSInstance, "[InstanceRenderPipeline] 批次 {} 的 Impostor PBR 通道未就绪或层数不一致，跳过绘制", i);
                        }
                        continue;
                    }
                    impostor_view_meta_addr = record.impostor_view_meta_addr;
                }
            }

            scene::InstanceDrawSourceView draw_source{};
            if (gpu_indirect)
            {
                draw_source = gpu_draw_source;
            }
            else
            {
                if (!batch.UploadToGPU(buffer_manager_, record.name.c_str(), frame_slot))
                    continue;
                if (!batch.GetDrawSource(buffer_manager_, frame_slot, draw_source))
                    continue;
            }

            uint64_t draw_addr = draw_source.device_address;
            BufferHandle draw_handle = draw_source.buffer;
            uint32_t draw_count = draw_source.instance_count;
            bool card_shadow = false;
            bool owner_rows_compacted = false;
            const bool alpha_blend = !shadow_pass && !card_layer_pass
                                  && record.coverage_mode == InstanceCoverageMode::AlphaBlend;
            if (!gpu_indirect)
            {
            if (use_card_shadow)
            {
                const auto validation = scene::render::ValidateCardShadowProxyConfig(EnsureShadowState(record).card_shadow_proxy);
                if (validation != scene::render::CardShadowProxyValidation::Ok || !textured)
                {
                    if (!record.warned_shadow_unsupported)
                    {
                        record.warned_shadow_unsupported = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 卡片阴影配置或纹理无效，明确跳过阴影而非回退本体", i);
                    }
                    continue;
                }

                const bool override_layer =
                    EnsureShadowState(record).shadow_only || !(EnsureShadowState(record).card_shadow_proxy.texture == record.texture_array);
                const scene::ssbo::InstanceTransformRow *source_rows = batch.GetRows();
                const uint32_t source_count = batch.GetInstanceCount();
                EnsureShadowState(record).card_shadow_rows.Clear();
                EnsureShadowState(record).card_shadow_rows.Reserve(static_cast<int>(source_count));
                const glm::vec3 anchor_local(EnsureShadowState(record).card_shadow_proxy.anchor_local[0],
                                             EnsureShadowState(record).card_shadow_proxy.anchor_local[1],
                                             EnsureShadowState(record).card_shadow_proxy.anchor_local[2]);
                for (uint32_t n = 0u; n < source_count; ++n)
                {
                    scene::ssbo::InstanceTransformRow row = source_rows[n];
                    const glm::quat rot(row.rotation[3], row.rotation[0], row.rotation[1], row.rotation[2]);
                    const glm::vec3 world_offset = rot * anchor_local;
                    row.position[0] += world_offset.x;
                    row.position[1] += world_offset.y;
                    row.position[2] += world_offset.z;
                    row.rotation[0] = 0.0f;
                    row.rotation[1] = 0.0f;
                    row.rotation[2] = 0.0f;
                    row.rotation[3] = 1.0f;
                    row.scale[0] = EnsureShadowState(record).card_shadow_proxy.width * 0.5f;
                    row.scale[1] = 1.0f;
                    row.scale[2] = EnsureShadowState(record).card_shadow_proxy.height * 0.5f;
                    if (override_layer)
                        row.texture_layer = EnsureShadowState(record).card_shadow_proxy.texture_layer;
                    row.flags = 0u;
                    EnsureShadowState(record).card_shadow_rows.Add(row);
                }

                BufferHandle &slot = EnsureShadowState(record).card_shadow_slots[frame_slot];
                const VkDeviceSize byte_size = static_cast<VkDeviceSize>(source_count)
                                             * sizeof(scene::ssbo::InstanceTransformRow);
                if (!slot.IsValid())
                {
                    const ::hgl::render::vulkan::BufferUsageFlags usage = ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
                                                     | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
                    const AnsiString slot_name = record.name + ".CardShadow.Slot" + AnsiString::numberOf(frame_slot);
                    const ::hgl::render::vulkan::ObjectNameBuilder builder(slot_name.c_str());
                    slot = buffer_manager_->CreateDeviceBuffer(
                        builder, usage,
                        static_cast<VkDeviceSize>(batch.GetCapacity()) * sizeof(scene::ssbo::InstanceTransformRow),
                        nullptr,
                        ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
                }
                if (!slot.IsValid()
                 || !buffer_manager_->WriteDeviceBuffer(
                        slot, EnsureShadowState(record).card_shadow_rows.GetData(), 0u, static_cast<uint32_t>(byte_size)))
                {
                    if (!record.warned_shadow_unsupported)
                    {
                        record.warned_shadow_unsupported = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 卡片阴影缓冲分配或更新失败，跳过阴影", i);
                    }
                    continue;
                }
                draw_handle = slot;
                draw_addr = buffer_manager_->GetDeviceBufferAddressAligned16(slot).Resolve();
                draw_count = source_count;
                card_shadow = true;
            }

            if (!card_shadow && !alpha_blend && cull_enabled
             && InstanceWorldPolicy::SupportsProjectionCulling(cfg)
             && (shadow_pass ? InstanceWorldPolicy::SupportsShadowCasting(cfg)
                             : cfg.orientation == scene::ssbo::InstanceOrientationMode::World)
             && camera_info && viewport)
            {
                if (shadow_pass)
                    ++culling_stats.shadow_passes;
                else
                    ++culling_stats.color_passes;

                glm::vec3 local_min, local_max;
                GetPrimitiveLocalBounds(record.primitive, local_min, local_max);
                compact_rows_.Clear();
                compact_owner_ids_.Clear();
                const scene::ssbo::InstanceTransformRow *rows = batch.GetRows();
                const uint32_t source_count = batch.GetInstanceCount();
                const float viewport_w = static_cast<float>(viewport->GetViewportWidth());
                const float viewport_h = static_cast<float>(viewport->GetViewportHeight());
                auto below_threshold = [&](const scene::render::InstanceWorldBounds &bounds) {
                    float projected_px = 0.0f;
                    return bounds.valid
                        && scene::render::ComputeConservativeProjectedPixelSize(
                               bounds, camera_info->vp, camera_info->projection,
                               viewport_w, viewport_h, projected_px)
                        && projected_px < min_pixels;
                };

                bool hierarchy_ready = false;
                if (world_policy.IsHISMEnabled()
                 && cfg.size == scene::ssbo::InstanceSizeMode::World
                 && cfg.mobility == scene::ssbo::InstanceBatchMobility::Static)
                {
                    const bool need_attempt = !EnsureHierarchyState(record).hierarchy_attempted
                        || EnsureHierarchyState(record).hierarchy_attempt_revision != batch.GetDataRevision()
                        || EnsureHierarchyState(record).hierarchy_attempt_generation != batch.GetGeneration()
                        || EnsureHierarchyState(record).hierarchy_attempt_primitive != static_cast<uint32_t>(record.primitive);
                    if (need_attempt)
                    {
                        const bool had_hierarchy = EnsureHierarchyState(record).hierarchy.IsBuilt();
                        EnsureHierarchyState(record).hierarchy_attempted = true;
                        EnsureHierarchyState(record).hierarchy_attempt_revision = batch.GetDataRevision();
                        EnsureHierarchyState(record).hierarchy_attempt_generation = batch.GetGeneration();
                        EnsureHierarchyState(record).hierarchy_attempt_primitive = static_cast<uint32_t>(record.primitive);
                        if (EnsureHierarchyState(record).hierarchy.Build(rows, source_count, local_min, local_max))
                        {
                            ++culling_stats.hierarchy_builds;
                            if (had_hierarchy)
                                ++culling_stats.hierarchy_rebuilds;
                        }
                        else
                        {
                            EnsureHierarchyState(record).hierarchy.Clear();
                        }
                    }
                    hierarchy_ready = EnsureHierarchyState(record).hierarchy.IsBuilt()
                        && EnsureHierarchyState(record).hierarchy.GetItemCount() == source_count;
                    if (!hierarchy_ready)
                        ++culling_stats.hierarchy_fallbacks;
                }

                if (hierarchy_ready)
                {
                    const auto &nodes = ReadHierarchyState(record).hierarchy.GetNodes();
                    const auto &indices = ReadHierarchyState(record).hierarchy.GetIndices();
                    const auto &item_bounds = ReadHierarchyState(record).hierarchy.GetItemBounds();
                    node_stack_.Clear();
                    node_stack_.Add(0u);
                    while (!node_stack_.IsEmpty())
                    {
                        const uint32_t node_index = node_stack_[node_stack_.GetCount() - 1];
                        node_stack_.Delete(node_stack_.GetCount() - 1, 1);
                        if (node_index >= static_cast<uint32_t>(nodes.GetCount()))
                            continue;
                        const auto &node = nodes[node_index];
                        ++culling_stats.nodes_visited;
                        if (below_threshold(node.bounds))
                        {
                            culling_stats.instances_culled += node.subtree_count;
                            continue;
                        }
                        if (node.leaf)
                        {
                            for (uint32_t k = 0u; k < node.count; ++k)
                            {
                                const uint32_t src = indices[node.first + k];
                                ++culling_stats.leaf_instance_tests;
                                if (below_threshold(item_bounds[src]))
                                {
                                    ++culling_stats.instances_culled;
                                    continue;
                                }
                                compact_rows_.Add(rows[src]);
                                compact_owner_ids_.Add(batch.GetInstanceShadowOwner(src));
                            }
                        }
                        else
                        {
                            node_stack_.Add(node.left);
                            node_stack_.Add(node.right);
                        }
                    }
                }
                else
                {
                    for (uint32_t src = 0u; src < source_count; ++src)
                    {
                        const scene::render::InstanceWorldBounds bounds =
                            scene::render::ComputeWorldBounds(local_min, local_max, rows[src]);
                        ++culling_stats.linear_instance_tests;
                        if (below_threshold(bounds))
                        {
                            ++culling_stats.instances_culled;
                            continue;
                        }
                        compact_rows_.Add(rows[src]);
                        compact_owner_ids_.Add(batch.GetInstanceShadowOwner(src));
                    }
                }
                culling_stats.instances_submitted += static_cast<uint64_t>(compact_rows_.GetCount());
                if (compact_rows_.IsEmpty())
                    continue;

                const uint32_t compact_count = static_cast<uint32_t>(compact_rows_.GetCount());
                if (compact_count != draw_count)
                {
                    BufferHandle &compact = record.compact_slots[frame_slot];
                    if (!compact.IsValid())
                    {
                        const ::hgl::render::vulkan::BufferUsageFlags usage =
                            ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
                            | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
                        compact = buffer_manager_->CreateDeviceBuffer(
                            usage,
                            static_cast<VkDeviceSize>(batch.GetCapacity())
                                * sizeof(scene::ssbo::InstanceTransformRow),
                            nullptr,
                            ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                            ::hgl::render::vulkan::SharingMode::Exclusive);
                    }
                    if (compact.IsValid()
                     && buffer_manager_->WriteDeviceBuffer(
                            compact, compact_rows_.GetData(), 0u,
                            compact_count * static_cast<uint32_t>(sizeof(scene::ssbo::InstanceTransformRow))))
                    {
                        const uint64_t compact_addr =
                            buffer_manager_->GetDeviceBufferAddressAligned16(compact).Resolve();
                        if (compact_addr != 0u)
                        {
                            draw_addr = compact_addr;
                            draw_handle = compact;
                            draw_count = compact_count;
                            owner_rows_compacted = true;
                        }
                    }
                }
            }
            if (alpha_blend)
            {
                if (!camera_info)
                {
                    if (!EnsureAlphaSortState(record).warned_alpha_sort)
                    {
                        EnsureAlphaSortState(record).warned_alpha_sort = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] AlphaBlend 批次 {} 缺少观察相机，跳过透明绘制", i);
                    }
                    continue;
                }
                const uint32_t source_count = batch.GetInstanceCount();
                const scene::ssbo::InstanceTransformRow *rows = batch.GetRows();
                const glm::vec3 camera_position(camera_info->pos.x, camera_info->pos.y, camera_info->pos.z);
                const glm::vec3 raw_view_direction(
                    camera_info->view_line.x, camera_info->view_line.y, camera_info->view_line.z);
                const float view_length_sq = glm::dot(raw_view_direction, raw_view_direction);
                const glm::vec3 view_direction = view_length_sq > 1e-12f
                    ? raw_view_direction * glm::inversesqrt(view_length_sq)
                    : glm::vec3(0.0f, -1.0f, 0.0f);
                alpha_entries_.Clear();
                alpha_entries_.Reserve(static_cast<int>(source_count));
                for (uint32_t source = 0u; source < source_count; ++source)
                {
                    const scene::ssbo::InstanceTransformRow &instance = rows[source];
                    AlphaSortEntry entry;
                    entry.source = source;
                    entry.depth = glm::dot(glm::vec3(instance.position[0], instance.position[1], instance.position[2])
                                           - camera_position, view_direction);
                    alpha_entries_.Add(entry);
                }
                alpha_scratch_.Resize(static_cast<int>(source_count));
                const auto ordered_before = [](const AlphaSortEntry &lhs, const AlphaSortEntry &rhs)
                {
                    return lhs.depth > rhs.depth
                        || (lhs.depth == rhs.depth && lhs.source < rhs.source);
                };
                if (source_count > 0u && alpha_scratch_.GetCount() == static_cast<int>(source_count))
                {
                    AlphaSortEntry *input = alpha_entries_.GetData();
                    AlphaSortEntry *output = alpha_scratch_.GetData();
                    for (uint32_t width = 1u; width < source_count; width <<= 1u)
                    {
                        for (uint32_t left = 0u; left < source_count; left += width * 2u)
                        {
                            const uint32_t middle = left + width < source_count ? left + width : source_count;
                            const uint32_t right = left + width * 2u < source_count ? left + width * 2u : source_count;
                            uint32_t li = left, ri = middle, oi = left;
                            while (li < middle && ri < right)
                                output[oi++] = ordered_before(input[li], input[ri]) ? input[li++] : input[ri++];
                            while (li < middle) output[oi++] = input[li++];
                            while (ri < right) output[oi++] = input[ri++];
                        }
                        AlphaSortEntry *swap = input; input = output; output = swap;
                    }
                    if (input != alpha_entries_.GetData())
                        for (uint32_t k = 0u; k < source_count; ++k)
                            alpha_entries_[k] = input[k];
                }
                alpha_rows_.Clear();
                alpha_rows_.Reserve(static_cast<int>(source_count));
                for (uint32_t k = 0u; k < source_count; ++k)
                    alpha_rows_.Add(rows[alpha_entries_[k].source]);
                BufferHandle &sorted_slot = EnsureAlphaSortState(record).alpha_sorted_slots[frame_slot];
                if (!sorted_slot.IsValid())
                {
                    const ::hgl::render::vulkan::BufferUsageFlags usage = ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
                                                     | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
                    const AnsiString slot_name = record.name + ".AlphaSorted.Slot" + AnsiString::numberOf(frame_slot);
                    const ::hgl::render::vulkan::ObjectNameBuilder builder(slot_name.c_str());
                    sorted_slot = buffer_manager_->CreateDeviceBuffer(
                        builder, usage,
                        static_cast<VkDeviceSize>(batch.GetCapacity()) * sizeof(scene::ssbo::InstanceTransformRow),
                        nullptr, ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
                }
                if (!sorted_slot.IsValid()
                 || !buffer_manager_->WriteDeviceBuffer(
                        sorted_slot, alpha_rows_.GetData(), 0u,
                        source_count * static_cast<uint32_t>(sizeof(scene::ssbo::InstanceTransformRow))))
                {
                    if (!EnsureAlphaSortState(record).warned_alpha_sort)
                    {
                        EnsureAlphaSortState(record).warned_alpha_sort = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] AlphaBlend 批次 {} 排序缓冲写入失败，跳过透明绘制", i);
                    }
                    continue;
                }
                draw_handle = sorted_slot;
                draw_addr = buffer_manager_->GetDeviceBufferAddressAligned16(sorted_slot).Resolve();
                draw_count = source_count;
                EnsureAlphaSortState(record).warned_alpha_sort = false;
            }
            } // !gpu_indirect
            if (gpu_indirect)
                record.draw_source = draw_source;
            else
            {
                record.draw_source.buffer = draw_handle;
                record.draw_source.device_address = draw_addr;
                record.draw_source.instance_count = draw_count;
            }
            record.gpu_source_generation[pass_kind] = draw_source.source_generation;
            record.gpu_source_topology_generation[pass_kind] = draw_source.topology_generation;
            record.gpu_source_frame_serial[pass_kind] = draw_source.frame_serial;

            // Build per-instance material rows carrying stable receiver owners.
            // Rows follow the final draw order (compacted rows keep their
            // source instance identities); card proxy rows preserve batch order.
            // Only shadow-receive color draws and card layers read these rows.
            const bool requires_material_rows = PassRequiresMaterialRows(
                card_layer_pass, shadow_pass, ReadShadowState(record).shadow_receive,
                record.impostor_pbr);
            if (requires_material_rows && !gpu_indirect && draw_count != 0u)
            {
                const uint32_t owner_count = draw_count;
                const bool use_compact_owners = owner_rows_compacted
                    && static_cast<uint32_t>(compact_owner_ids_.GetCount()) == owner_count;
                if (!owner_rows_compacted
                 || static_cast<uint32_t>(compact_owner_ids_.GetCount()) == owner_count)
                {
                    material_rows_.Clear();
                    material_rows_.Reserve(static_cast<int>(owner_count));
                    const bool entity_owned_card = ReadShadowState(record).shadow_only
                        && ReadShadowState(record).entity_card_owner != scene::render::kInvalidShadowOwnerId;
                    for (uint32_t n = 0u; n < owner_count; ++n)
                    {
                        const scene::render::ShadowOwnerId owner = use_compact_owners
                            ? compact_owner_ids_[n]
                            : (entity_owned_card
                                ? ReadShadowState(record).entity_card_owner
                                : batch.GetInstanceShadowOwner(n));
                        const bool public_exclude_self = ReadShadowState(record).shadow_receive
                            && ReadShadowState(record).card_shadow_proxy.exclude_self
                            && ReadShadowState(record).card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
                            && scene::render::ValidateCardShadowProxyConfig(ReadShadowState(record).card_shadow_proxy)
                                == scene::render::CardShadowProxyValidation::Ok;
                        ::hgl::mtl::MaterialInstanceAddresses row{};
                        row.shadow_bias_multiplier = 1.0f;
                        row.shadow_flags = (ReadShadowState(record).shadow_exclude_self || public_exclude_self)
                            ? uint32_t(::hgl::mtl::kMaterialShadowFlagExcludeSelf) : 0u;
                        row.shadow_owner_lo = static_cast<uint32_t>(owner & 0xFFFFFFFFu);
                        row.shadow_owner_hi = static_cast<uint32_t>(owner >> 32u);
                        material_rows_.Add(row);
                    }

                    BufferHandle &mtl_slot = record.material_rows_slots[pass_kind];
                    const ::hgl::render::vulkan::BufferUsageFlags usage =
                        ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
                        | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
                    if (!mtl_slot.IsValid())
                        mtl_slot = buffer_manager_->CreateDeviceBuffer(
                            usage,
                            static_cast<VkDeviceSize>(batch.GetCapacity())
                                * sizeof(::hgl::mtl::MaterialInstanceAddresses),
                            nullptr,
                            ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                            ::hgl::render::vulkan::SharingMode::Exclusive);
                    if (mtl_slot.IsValid()
                     && buffer_manager_->WriteDeviceBuffer(
                            mtl_slot, material_rows_.GetData(), 0u,
                            owner_count * static_cast<uint32_t>(sizeof(::hgl::mtl::MaterialInstanceAddresses))))
                    {
                        record.material_rows_addr[pass_kind] =
                            buffer_manager_->GetDeviceBufferAddressAligned16(mtl_slot).Resolve();
                    }
                }
            }

            const uint64_t pos_addr = device_->GetBufferDeviceAddressAligned16(pos_vab->GetVkBuffer());
            const uint64_t color_addr = device_->GetBufferDeviceAddressAligned16(color_vab->GetVkBuffer());
            const uint64_t uv_addr = device_->GetBufferDeviceAddressAligned16(uv_vab->GetVkBuffer());
            const uint32_t vertex_count = static_cast<uint32_t>(geometry->GetVertexCount());

            ::hgl::mtl::MeshDrawParams row{};
            row.vertex_count = vertex_count;
            row.data_vertex_count = vertex_count;
            row.is_indexed = 0u;
            row.index_count = 0u;
            row.first_instance = 0u;
            row.addr_position = pos_addr;
            row.addr_uv = uv_addr;
            row.addr_color = color_addr;
            row.addr_instance_transforms = draw_addr;
            // Low 3 bits carry orientation enum, bit 3 carries FixedPixelSize.
            // Shader variants are selected by program key; these bits are diagnostic.
            row.instance_transform_flags = (static_cast<uint32_t>(cfg.orientation) & 7u)
                                         | (cfg.size == scene::ssbo::InstanceSizeMode::FixedPixelSize ? 8u : 0u);
            row.instance_reference_extent_x = cfg.reference_extent[0];
            row.instance_reference_extent_y = cfg.reference_extent[1];

            if (record.draw_param_row_id[pass_kind] == 0u)
                record.draw_param_row_id[pass_kind] = pool->Acquire(row);
            else if (!pool->Write(record.draw_param_row_id[pass_kind], row))
                continue;

            if (record.draw_param_row_id[pass_kind] == 0u)
                continue;

            if (gpu_indirect)
            {
                const uint32_t segment_count = draw_source.indirect_command_count;
                if (segment_count == 0u
                 || gpu_command_cursor > kMaxGpuSegmentCommands - segment_count)
                {
                    continue;
                }
                record.gpu_command_slot[pass_kind] = gpu_command_cursor;
                record.gpu_command_count[pass_kind] = segment_count;
                for (uint32_t seg = 0u; seg < segment_count; ++seg)
                {
                    const uint32_t slot = gpu_command_cursor + seg;
                    gpu_segment_commands[slot].geometry_id = record.draw_param_row_id[pass_kind];
                    gpu_segment_commands[slot].first_instance =
                        seg * draw_source.indirect_rows_per_segment;
                }
                gpu_command_cursor += segment_count;
            }

            if (textured)
            {
                bindings[i] = {};
                bindings[i].instance_transforms = draw_addr;
                bindings[i].texture_handle = texture_handle;
                bindings[i].layer_count = layer_count;
                bindings[i].layer1_owner_tex_handle = pass_kind == kInstancePassCardLayer2
                    ? card_layer_input_owner_handle_ : 0u;
                if (record.impostor_pbr && !shadow_pass)
                {
                    bindings[i].base_color_handle = impostor_channel_handles[0];
                    bindings[i].normal_handle = impostor_channel_handles[1];
                    bindings[i].material_handle = impostor_channel_handles[2];
                    bindings[i].emissive_handle = impostor_channel_handles[3];
                    bindings[i].depth_handle = impostor_channel_handles[4];
                    bindings[i].flags = 0u;
                    bindings[i].view_meta_addr = record.impostor_view_meta_addr;
                }
            }

            commands[i].geometry_id = record.draw_param_row_id[pass_kind];
            commands[i].first_instance = 0u;
            if (gpu_indirect
             && (!record.gpu_indirect_binding.cull->PublishModelBatchGpuDrawable(
                    pass_kind,
                    record.gpu_indirect_binding.entity_index,
                    gpu_draw_source.source_generation,
                    gpu_draw_source.draw_version)
              || gpu_draw_source.draw_version == 0u))
                continue;
            if (gpu_indirect)
            {
                PreparedProxyDraw &prepared = record.prepared_proxy_draw[pass_kind];
                prepared = PreparedProxyDraw{};
                prepared.valid = true;
                prepared.cull = record.gpu_indirect_binding.cull;
                prepared.cull_pass = pass_kind;
                prepared.entity_index = record.gpu_indirect_binding.entity_index;
                prepared.command_slot = record.gpu_command_slot[pass_kind];
                prepared.command_count = gpu_draw_source.indirect_command_count;
                prepared.rows_per_segment = gpu_draw_source.indirect_rows_per_segment;
                prepared.draw_version = gpu_draw_source.draw_version;
                prepared.source_generation = gpu_draw_source.source_generation;
                prepared.topology_generation = gpu_draw_source.topology_generation;
                prepared.frame_serial = gpu_draw_source.frame_serial;
                record.gpu_proxy_qualified[pass_kind] = true;
            }
            record.draw_ready = true;
            any_visible = true;
        }
        command_gpu->Unmap();
        binding_gpu->Unmap();
        gpu_segment_command_gpu->Unmap();

        if (!any_visible)
            return;
    }

    void InstanceRenderPipeline::Render(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        RenderManaged(cmd);
    }

    bool InstanceRenderPipeline::RenderChecked(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        return RenderManaged(cmd);
    }

    bool InstanceRenderPipeline::RenderManaged(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementExecute), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementExecute, profile_context);
        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           static_cast<uint64>(batches_.GetCount()),
                                           reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           static_cast<uint64>(batches_.GetCount()),
                                           reinterpret_cast<uint64_t>(this));
        }

        if (!cmd || !initialized_ || batches_.IsEmpty())
            return true;

        auto *rt = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        ::hgl::render::vulkan::RenderPass *active_pass = rt ? rt->GetRenderPass() : nullptr;
        if (!active_pass)
            return true;
        const RenderPassScopeState &scope = context_->Runner().PassScope();
        const InstancePassContext pass = ResolveInstancePassContext(scope);
        const uint32_t pass_kind = pass.pass_kind;
        const bool shadow_pass = pass.shadow_pass;
        const bool card_layer_pass = pass.card_layer_pass;
        const bool shadow_like_pass = pass.shadow_like_pass;
        const uint32_t card_layer_index = pass.card_layer_index;
        if (pass_kind == kInstancePassCardLayer2
         && (card_layer_input_owner_handle_ == 0u || !card_layer_input_owner_texture_))
            return true;
        if (card_layer_pass && active_pass->GetColorCount() == 0)
            return true;
        if (active_pass->GetColorCount() == 0 && !scope.IsOrdinaryShadowPass() && !card_layer_pass)
            return true;

        auto *gc = context_->Environment().GetGraphicsContext();
        if (!gc)
            return true;

        auto *pool = gc->GetGlobalSSBOBufferRegistry();
        if (!pool)
            return true;

        AnsiString impostor_ambient_name;
        if (auto *environment = gc->GetEnvironmentManager())
        {
            const AnsiString &provider = environment->GetAmbientProvider(::hgl::render::kEnvProfileDefault);
            if (!provider.IsEmpty())
                impostor_ambient_name = provider;
        }
        uint32_t impostor_ambient_bits = 0u;
        if (!impostor_ambient_name.IsEmpty())
        {
            hgl::hash::FNV1aHasher64 ambient_hash;
            ambient_hash.AppendBytes(impostor_ambient_name.c_str(), impostor_ambient_name.Length());
            impostor_ambient_bits = (static_cast<uint32_t>(ambient_hash.Result()) & 0x00FFFFFFu) << 8u;
        }
        const char *impostor_ambient_ptr = impostor_ambient_name.IsEmpty()
            ? nullptr : impostor_ambient_name.c_str();

        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        const bool has_reference_camera = shadow_pass && scope.HasReferenceCameraSlot()
            && CameraInfoStorage::IsValidSlot(scope.GetReferenceCameraSlot());
        const uint32_t reference_cam_row = has_reference_camera
            ? CameraInfoStorage::CameraRow(scope.GetReferenceCameraSlot(),
                                           context_->Runner().GetFrameIndex())
            : active_cam_row;
        const uint64_t addr_global = gc->GetGlobalAddressesAddress();
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress();
        ::hgl::render::vulkan::GPUBuffer *command_gpu = mesh_draw_commands_ ? mesh_draw_commands_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *binding_gpu = texture_bindings_ ? texture_bindings_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *gpu_segment_command_gpu =
            gpu_segment_commands_ ? gpu_segment_commands_->GetGPUBuffer() : nullptr;
        if (!command_gpu || !binding_gpu || !gpu_segment_command_gpu)
            return true;
        const uint64_t binding_gpu_addr = device_->GetBufferDeviceAddressAligned16(binding_gpu->GetVkDeviceBuffer());
        const uint32_t render_frame_serial = context_->Runner().FrameCache().frame_serial;

        const uint32_t ring_slots = scene::InstanceBatch::kGPURingSlotCount;
        const uint32_t batch_slots = static_cast<uint32_t>(batches_.GetCount());
        const GpuIndirectRecordFault injected_fault = diagnostic_gpu_record_fault_;
        diagnostic_gpu_record_fault_ = GpuIndirectRecordFault::None;
        for (uint32_t draw_group = 0u; draw_group < 2u; ++draw_group)
        for (uint32_t i = 0; i < batch_slots; ++i)
        {
            BatchRecord &record = *batches_[i];
            if (!record.active)
                continue;
            const bool alpha_blend_group = draw_group == 1u;
            if ((record.coverage_mode == InstanceCoverageMode::AlphaBlend) != alpha_blend_group)
                continue;
            if (alpha_blend_group && shadow_like_pass)
                continue;
            if (ReadShadowState(record).shadow_only && !shadow_like_pass)
                continue;
            if (ReadShadowState(record).shadow_projection_only && !shadow_pass)
                continue;
            const bool proxy_promised = record.gpu_proxy_qualified[pass_kind];
            const bool recorded = [&]() -> bool
            {
            if (!record.enabled || !record.draw_ready || record.draw_param_row_id[pass_kind] == 0u)
                return false;
            const bool indirect_draw = record.draw_source.IsIndirectValid()
                && record.gpu_indirect_binding.cull != nullptr;

            if (proxy_promised)
            {
                const PreparedProxyDraw &prepared = record.prepared_proxy_draw[pass_kind];
                if (!prepared.valid || !indirect_draw
                 || prepared.cull != record.gpu_indirect_binding.cull
                 || prepared.cull_pass != pass_kind
                 || prepared.command_slot != record.gpu_command_slot[pass_kind]
                 || prepared.command_count != record.draw_source.indirect_command_count
                 || prepared.draw_version != record.draw_source.draw_version
                 || prepared.source_generation != record.draw_source.source_generation
                 || prepared.topology_generation != record.draw_source.topology_generation
                 || prepared.frame_serial != render_frame_serial)
                    return false;
            }
            if (!indirect_draw && (record.batch.IsEmpty() || !record.draw_source.IsDirectValid()))
                return false;

            const uint32_t frame_slot = record.frame_slot;
            if (frame_slot >= ring_slots)
                return false;

            // The build step has already resolved the compacted visible row buffer
            // (or the full raw buffer when no instances were removed).
            const scene::InstanceDrawSourceView &draw_source = record.draw_source;
            const BufferHandle instance_handle = draw_source.buffer;
            if (indirect_draw)
            {
                scene::InstanceDrawSourceView live_source{};
                if (pass_kind != kInstancePassColor
                 || record.gpu_source_frame_serial[pass_kind] != render_frame_serial
                 || record.gpu_source_generation[pass_kind] != draw_source.source_generation
                 || record.gpu_source_topology_generation[pass_kind] != draw_source.topology_generation
                 || record.gpu_command_slot[pass_kind] == UINT32_MAX
                 || record.gpu_command_count[pass_kind] != draw_source.indirect_command_count
                 || !ResolveGpuIndirectSource(record, pass_kind, render_frame_serial, live_source)
                 || live_source.source_generation != draw_source.source_generation
                 || live_source.topology_generation != draw_source.topology_generation
                 || live_source.device_address != draw_source.device_address
                 || live_source.indirect_address != draw_source.indirect_address
                 || live_source.indirect_offset != draw_source.indirect_offset
                 || live_source.indirect_command_count != draw_source.indirect_command_count
                 || live_source.row_capacity != draw_source.row_capacity)
                    return false;
            }

            const scene::ssbo::InstanceTransformBatchConfig &cfg = record.batch.GetConfig();
            bool card_shadow = false;
            if (shadow_like_pass)
            {
                const int mobility_filter = context_->Runner().PassScope().GetMobilityFilter();
                if (mobility_filter >= 0 && mobility_filter != static_cast<int>(cfg.mobility))
                    return false;
                const auto selection = ReadShadowState(record).card_shadow_proxy.selection;
                if (selection == scene::render::CardShadowSelection::Disabled)
                    return false;
                if (selection == scene::render::CardShadowSelection::SunFacingCard)
                {
                    if (!IsCardShadowProxyEligible(record))
                    {
                        if (!record.warned_shadow_unsupported)
                        {
                            record.warned_shadow_unsupported = true;
                            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 的卡片代理为 FixedPixelSize，跳过阴影 pass", i);
                        }
                        return false;
                    }
                    if (scene::render::ValidateCardShadowProxyConfig(ReadShadowState(record).card_shadow_proxy)
                            != scene::render::CardShadowProxyValidation::Ok
                     || !ReadShadowState(record).card_shadow_proxy.texture.IsValid())
                    {
                        if (!record.warned_shadow_unsupported)
                        {
                            record.warned_shadow_unsupported = true;
                            MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 卡片阴影配置或纹理无效，已跳过 shadow pass", i);
                        }
                        return false;
                    }
                    card_shadow = true;
                    if (shadow_pass && card_shadow_partition_enabled_)
                        return false;
                }
                else if (card_layer_pass || !IsOrdinaryShadowCandidate(record, cfg))
                {
                    if (!record.warned_shadow_unsupported && !card_layer_pass)
                    {
                        record.warned_shadow_unsupported = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 当前变换模式或显式投影开关不支持阴影，已跳过 shadow pass", i);
                    }
                    return false;
                }
                else if (RequiresReferenceObservationCamera(record, cfg) && !has_reference_camera)
                {
                    if (!record.warned_reference_camera)
                    {
                        record.warned_reference_camera = true;
                        MLogWarningF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 缺少有效的阴影参考观察相机，跳过视图相关 Billboard 投影", i);
                    }
                    return false;
                }
                else if (RequiresReferenceObservationCamera(record, cfg))
                {
                    record.warned_reference_camera = false;
                    record.warned_shadow_unsupported = false;
                }
            }
            const bool textured = card_shadow
                ? ReadShadowState(record).card_shadow_proxy.texture.IsValid()
                : record.texture_array.IsValid();
            scene::Geometry *geometry = geometries_[static_cast<uint32_t>(
                card_shadow ? InstancePrimitiveType::Square : record.primitive)];
            if (!geometry)
                return false;
            const InstanceCoverageMode coverage = record.coverage_mode;
            const uint32_t shader_mode = ResolveShaderMode(record.batch.GetConfig());
            ModeResources *mode = nullptr;
            auto *mat_mgr = gc->GetMaterialManager();
            auto make_program_key = [](uint32_t pass_kind, uint32_t smode,
                                       InstanceCoverageMode cov, bool textured_mode,
                                       uint32_t flags, float cutoff) -> InstanceProgramKey
            {
                InstanceProgramKey key{};
                key.pass_kind = pass_kind;
                key.shader_mode = smode;
                key.coverage = static_cast<uint32_t>(cov);
                key.textured = textured_mode ? 1u : 0u;
                key.flags = flags;
                std::memcpy(&key.alpha_cutoff_bits, &cutoff, sizeof(key.alpha_cutoff_bits));
                return key;
            };

            InstanceProgramKey program_key{};
            if (shadow_pass)
            {
                if (coverage == InstanceCoverageMode::AlphaBlend)
                    return false;
                if (card_shadow)
                {
                    const float cutoff = ReadShadowState(record).card_shadow_proxy.alpha_cutoff;
                    program_key = make_program_key(kInstancePassShadow, 0u,
                                                   InstanceCoverageMode::AlphaTest, true,
                                                   kProgramFlagCardShadow, cutoff);
                    mode = FindOrCreateProgram(program_key);
                    if (!mode->program && !mode->program_attempted)
                    {
                        mode->program_attempted = true;
                        ::hgl::mtl::MaterialBuildRequest request{};
                        if (mat_mgr && BuildInstanceCoverageRequest(
                                true, 0u, InstanceCoverageMode::AlphaTest, request, true, cutoff))
                        {
                            ::hgl::mtl::NormalizeRecipe(request.recipe);
                            mode->recipe_pipeline = true;
                            mode->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, mode->recipe_state);
                            mode->program = mat_mgr->AcquireShaderProgram(request);
                        }
                    }
                    if (!mode->program)
                        return false;
                }
                else if (coverage == InstanceCoverageMode::Opaque)
                {
                    program_key = make_program_key(kInstancePassShadow, shader_mode, coverage,
                                                   textured, 0u, 0.0f);
                    mode = FindOrCreateProgram(program_key);
                    if (!mode->program)
                        return false;
                }
                else
                {
                    if (!textured)
                        return false;
                    program_key = make_program_key(kInstancePassShadow, shader_mode, coverage,
                                                   true, 0u, 0.0f);
                    mode = FindOrCreateProgram(program_key);
                    if (!mode->program)
                        return false;
                }
            }
            else if (card_layer_pass)
            {
                if (!textured || !card_shadow)
                    return false;
                const float cutoff = ReadShadowState(record).card_shadow_proxy.alpha_cutoff;
                program_key = make_program_key(pass_kind, 0u, InstanceCoverageMode::AlphaTest,
                                               true, kProgramFlagCardShadow, cutoff);
                mode = FindOrCreateProgram(program_key);
                if (!mode->program && !mode->program_attempted)
                {
                    mode->program_attempted = true;
                    ::hgl::mtl::MaterialBuildRequest request{};
                    if (mat_mgr && BuildInstanceCardLayerRequest(card_layer_index, cutoff, request))
                    {
                        ::hgl::mtl::NormalizeRecipe(request.recipe);
                        mode->recipe_pipeline = true;
                        mode->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, mode->recipe_state);
                        mode->program = mat_mgr->AcquireShaderProgram(request);
                    }
                }
                if (!mode->program)
                {
                    if (!record.warned_shadow_unsupported)
                    {
                        record.warned_shadow_unsupported = true;
                        MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 卡片 owner 层 {} 写入程序构建失败，跳过绘制",
                                  i, card_layer_index + 1u);
                    }
                    return false;
                }
            }
            else if (record.impostor_pbr)
            {
                if (!textured || shader_mode != 0u
                 || (coverage != InstanceCoverageMode::Opaque
                  && coverage != InstanceCoverageMode::AlphaTest))
                    return false;
                program_key = make_program_key(kInstancePassColor, 0u, coverage, true,
                                               kProgramFlagImpostorPBR | impostor_ambient_bits, 0.0f);
                mode = FindOrCreateProgram(program_key);
                if (!mode->program && !mode->program_attempted)
                {
                    mode->program_attempted = true;
                    ::hgl::mtl::MaterialBuildRequest request{};
                    if (mat_mgr && BuildInstanceImpostorPBRRequest(
                            coverage, request, 0.5f, impostor_ambient_ptr))
                    {
                        mode->recipe_pipeline = true;
                        mode->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, mode->recipe_state);
                        mode->program = mat_mgr->AcquireShaderProgram(request);
                    }
                    if (!mode->program)
                        MLogErrorF(ECSInstance,"[InstanceRenderPipeline] Impostor PBR shader program build failed batch={} coverage={}",
                                   i, static_cast<unsigned>(coverage));
                }
                if (!mode->program)
                    return false;
            }
            else if (ReadShadowState(record).shadow_receive)
            {
                if (!textured || shader_mode >= kTransformModeCount)
                    return false;
                program_key = make_program_key(kInstancePassColor, shader_mode, coverage,
                                               true, kProgramFlagShadowReceive, 0.0f);
                mode = FindOrCreateProgram(program_key);
                if (!mode->program && !mode->program_attempted)
                {
                    mode->program_attempted = true;
                    ::hgl::mtl::MaterialBuildRequest request{};
                    if (mat_mgr && BuildInstanceShadowReceiveRequest(shader_mode, coverage, request))
                    {
                        ::hgl::mtl::NormalizeRecipe(request.recipe);
                        mode->recipe_pipeline = true;
                        mode->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, mode->recipe_state);
                        mode->program = mat_mgr->AcquireShaderProgram(request);
                    }
                    if (!mode->program)
                    {
                        if (!record.warned_shadow_unsupported)
                        {
                            record.warned_shadow_unsupported = true;
                            MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 阴影接变体构建失败，跳过颜色绘制", i);
                        }
                        return false;
                    }
                }
                if (!mode->program)
                    return false;
            }
            else if (coverage == InstanceCoverageMode::AlphaBlend)
            {
                if (!textured || shader_mode >= kTransformModeCount)
                    return false;
                program_key = make_program_key(kInstancePassColor, shader_mode, coverage,
                                               true, 0u, 0.0f);
                mode = FindOrCreateProgram(program_key);
                if (!mode->program && !mode->program_attempted)
                {
                    mode->program_attempted = true;
                    ::hgl::mtl::MaterialBuildRequest request{};
                    if (mat_mgr && BuildInstanceAlphaBlendRequest(shader_mode, pipeline_config_, request))
                    {
                        ::hgl::mtl::NormalizeRecipe(request.recipe);
                        mode->recipe_pipeline = true;
                        mode->recipe_state_valid = TryCaptureRecipePipelineState(request.recipe, mode->recipe_state);
                        mode->program = mat_mgr->AcquireShaderProgram(request);
                    }
                }
                if (!mode->program)
                    return false;
            }
            else if (coverage == InstanceCoverageMode::Opaque || !textured)
            {
                program_key = make_program_key(kInstancePassColor, shader_mode,
                                               InstanceCoverageMode::Opaque, textured, 0u, 0.0f);
                mode = FindOrCreateProgram(program_key);
                if (!mode->program)
                    return false;
            }
            else
            {
                program_key = make_program_key(kInstancePassColor, shader_mode, coverage,
                                               true, 0u, 0.0f);
                mode = FindOrCreateProgram(program_key);
                if (!mode->program && !mode->program_attempted)
                {
                    mode->program_attempted = true;
                    ::hgl::mtl::MaterialBuildRequest request{};
                    if (mat_mgr && BuildInstanceCoverageRequest(false, shader_mode, coverage, request))
                    {
                        ::hgl::mtl::NormalizeRecipe(request.recipe);
                        mode->program = mat_mgr->AcquireShaderProgram(request);
                    }
                }
                if (!mode->program)
                    return false;
            }

            PipelineEntry *pipeline_entry = GetOrCreatePipeline(program_key, *mode, active_pass);
            if (!pipeline_entry)
                return false;
            ::hgl::render::vulkan::ShaderProgram *draw_program = mode->program;
            ::hgl::render::vulkan::Pipeline *draw_pipeline = pipeline_entry->pipeline;
            PipelineHandle draw_pipeline_handle = pipeline_entry->pipeline_handle;
            const ::hgl::mtl::MaterialPipelineConfig *draw_config = mode->recipe_pipeline
                ? &pipeline_entry->resolved_config
                : (program_key.pass_kind == kInstancePassShadow
                    ? &shadow_pipeline_config_ : &pipeline_config_);
            if (!draw_program || !draw_pipeline || !draw_pipeline_handle.IsValid())
                return false;
            if (indirect_draw && proxy_promised
             && injected_fault == GpuIndirectRecordFault::PipelineBinding)
                return false;

            // Evidence gates: pipeline, geometry VertexAttribBuffers, command table, instance buffer, texture binding.
            if (!detail::RecordPipelineReadUse(cmd, draw_pipeline_handle, "instance-pipeline"))
                return false;
            if (!detail::RecordGeometryReadUses(cmd, geometry))
                return false;
            if (indirect_draw)
            {
                if (proxy_promised
                 && injected_fault == GpuIndirectRecordFault::SegmentCommandUse)
                    return false;
                if (!detail::RecordBufferReadUse(cmd, gpu_segment_commands_->GetResourceIdentity(),
                                                 "Instance:gpu_segment_commands"))
                    return false;
            }
            else if (!detail::RecordBufferReadUse(cmd, mesh_draw_commands_->GetResourceIdentity(),
                                                  "Instance:mesh_draw_commands"))
                return false;
            if (textured && !detail::RecordBufferReadUse(cmd, texture_bindings_->GetResourceIdentity(),
                                                         "Instance:texture_binding"))
                return false;

            ::hgl::render::vulkan::BufferBorrow instance_borrow = buffer_manager_->BorrowDeviceBuffer(instance_handle);
            if (!instance_borrow)
                return false;
            auto record_consumer_read = [cmd](const ::hgl::render::vulkan::ResourceIdentity &identity,
                                               const char *what) -> bool
            {
                if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                    return false;
                ::hgl::render::vulkan::ResourceLease lease;
                const ::hgl::render::vulkan::FrameDiag diag = cmd->RecordConsumerReadUse(identity, lease);
                if (!diag.Ok() && diag.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
                {
                    MLogErrorF(ECSInstance,"[InstanceRenderPipeline] {} 消费者用途登记被拒({})",
                               what ? what : "buffer", diag.reason ? diag.reason : "unknown");
                    return false;
                }
                return true;
            };
            ::hgl::render::vulkan::BufferBorrow indirect_borrow;
            if (indirect_draw)
            {
                if (proxy_promised
                 && injected_fault == GpuIndirectRecordFault::IndirectCommandUse)
                    return false;
                indirect_borrow = buffer_manager_->BorrowDeviceBuffer(draw_source.indirect_buffer);
                if (!indirect_borrow
                 || !record_consumer_read(indirect_borrow->GetResourceIdentity(),
                                          "Instance:gpu_indirect_commands"))
                    return false;
            }
            if (indirect_draw)
            {
                if (proxy_promised
                 && injected_fault == GpuIndirectRecordFault::ProxyRowUse)
                    return false;
                if (!record_consumer_read(instance_borrow->GetResourceIdentity(),
                                          "Instance:gpu_proxy_rows"))
                    return false;
            }
            else if (!detail::RecordBufferReadUse(cmd, instance_borrow->GetResourceIdentity(),
                                                  "Instance:transform_buffer"))
                return false;

            const bool requires_material_rows = PassRequiresMaterialRows(
                card_layer_pass, shadow_pass, ReadShadowState(record).shadow_receive,
                record.impostor_pbr);
            if (indirect_draw && requires_material_rows)
                return false;
            if (requires_material_rows
             && (record.material_rows_addr[pass_kind] == 0u
              || !record.material_rows_slots[pass_kind].IsValid()))
            {
                if (!record.warned_shadow_unsupported)
                {
                    record.warned_shadow_unsupported = true;
                    MLogErrorF(ECSInstance,"[InstanceRenderPipeline] 批次 {} 缺少材质 owner 行，跳过绘制", i);
                }
                return false;
            }
            ::hgl::render::vulkan::BufferBorrow material_rows_borrow;
            if (requires_material_rows && record.material_rows_slots[pass_kind].IsValid())
            {
                material_rows_borrow = buffer_manager_->BorrowDeviceBuffer(
                    record.material_rows_slots[pass_kind]);
                if (!material_rows_borrow
                 || !detail::RecordBufferReadUse(cmd, material_rows_borrow->GetResourceIdentity(),
                                                 "Instance:material_owner_rows"))
                    return false;
            }
            if (pass_kind == kInstancePassCardLayer2
             && !RecordShadowAttachmentUse(cmd, card_layer_input_owner_texture_,
                                           ::hgl::render::vulkan::ResourceUsage::Read).Ok())
                return false;

            VkBuffer indirect_vk = VK_NULL_HANDLE;
            if (indirect_draw)
            {
                indirect_vk = buffer_manager_->GetDeviceVkBuffer(draw_source.indirect_buffer);
                if (indirect_vk == VK_NULL_HANDLE)
                    return false;
            }

            cmd->BindPipeline(draw_pipeline);
            cmd->ApplyPipelineState(*draw_config);
            gc->BindGlobalDescriptorSets(cmd, draw_program->GetPipelineLayout());

            const uint64_t ring_row = static_cast<uint64_t>(frame_slot * kPassKindCount + pass_kind) * kMaxInstanceBatches + i;
            const uint64_t texture_binding_addr = textured
                ? binding_gpu_addr + ring_row * sizeof(InstanceTextureBindingGpu)
                : 0ul;
            ::hgl::render::vulkan::GPUBuffer *draw_command_pool = command_gpu;
            VkDeviceSize draw_command_offset = ring_row * sizeof(::hgl::mtl::MeshDrawCommand);
            if (indirect_draw)
            {
                const uint64_t gpu_slot_base =
                    static_cast<uint64_t>(frame_slot * kPassKindCount + pass_kind)
                    * kMaxGpuSegmentCommands;
                draw_command_pool = gpu_segment_command_gpu;
                draw_command_offset =
                    (gpu_slot_base + record.gpu_command_slot[pass_kind])
                    * sizeof(::hgl::mtl::MeshDrawCommand);
            }

            scene::PushRootAddresses(
                cmd, device_, draw_program->GetPipelineLayout(),
                addr_global, addr_world,
                draw_command_pool, nullptr, nullptr, nullptr, texture_binding_addr,
                nullptr, nullptr, nullptr, active_cam_row,
                draw_command_offset,
                0, 0,
                static_cast<uint32_t>(::hgl::shader::contract::DrawPassFlag::EnableMeshletHiz),
                record.material_rows_addr[pass_kind],
                reference_cam_row);

            if (indirect_draw)
            {
                cmd->DrawMeshTasksIndirect(
                    indirect_vk,
                    draw_source.indirect_offset,
                    draw_source.indirect_command_count,
                    sizeof(VkDrawMeshTasksIndirectCommandEXT));
                return true;
            }

            const uint32_t instance_count = draw_source.instance_count;
            if (instance_count == 0u)
                return false;

            // VertexPassthrough topology: up to 192 vertices per workgroup.
            const uint32_t vertex_count = static_cast<uint32_t>(geometry->GetVertexCount());
            const uint32_t groups_x = (vertex_count + 191u) / 192u;
            cmd->DrawMeshTasks(groups_x, instance_count, 1u);
            return true;
            }();
            if (!recorded)
            {
                if (proxy_promised)
                    return FailProxyRecord(record, pass_kind, render_frame_serial,
                                           "post-qualification proxy recording rejected");
                continue;
            }
        }
        return true;
    }

    void InstanceRenderPipeline::Shutdown()
    {
        if (!initialized_ && programs_.IsEmpty())
            return;

        if (device_)
        {
            // Pipeline retirement is owned by RenderPass; wait for GPU completion before
            // releasing geometry/rows/programs to preserve the existing shutdown contract.
            if (!device_->WaitIdle())
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSInstance,"[InstanceRenderPipeline] Shutdown deferred: GPU completion not proven");
                return;
            }
        }

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;

        for (int i = 0; i < batches_.GetCount(); ++i)
        {
            BatchRecord *record = batches_[i];
            if (!record || !record->active)
                continue;

            if (buffer_manager_)
            {
                for (BufferHandle &compact : record->compact_slots)
                {
                    if (!compact.IsValid())
                        continue;
                    buffer_manager_->ReleaseDeviceBuffer(compact);
                    compact = BufferHandle{};
                }
                for (BufferHandle &mtl_slot : record->material_rows_slots)
                {
                    if (!mtl_slot.IsValid())
                        continue;
                    buffer_manager_->ReleaseDeviceBuffer(mtl_slot);
                    mtl_slot = BufferHandle{};
                }
            }
            if (buffer_manager_ && record->batch.HasGPUResource())
                record->batch.ReleaseGPU(buffer_manager_, "InstanceRenderPipeline shutdown");
            if (pool)
            {
                for (uint32_t k = 0u; k < kPassKindCount; ++k)
                    if (record->draw_param_row_id[k] != 0u)
                        pool->ReleaseID(record->draw_param_row_id[k], UINT64_MAX);
            }
        }

        if (buffer_manager_)
        {
            for (int i = 0; i < shadow_states_.GetCount(); ++i)
                if (BatchShadowState *state = shadow_states_[i])
                    for (BufferHandle &slot : state->card_shadow_slots)
                        if (slot.IsValid())
                        {
                            buffer_manager_->ReleaseDeviceBuffer(slot);
                            slot = BufferHandle{};
                        }
            for (int i = 0; i < alpha_sort_states_.GetCount(); ++i)
                if (BatchAlphaSortState *state = alpha_sort_states_[i])
                    for (BufferHandle &slot : state->alpha_sorted_slots)
                        if (slot.IsValid())
                        {
                            buffer_manager_->ReleaseDeviceBuffer(slot);
                            slot = BufferHandle{};
                        }
        }
        shadow_states_.ClearAndDeallocate();
        alpha_sort_states_.ClearAndDeallocate();
        hierarchy_states_.ClearAndDeallocate();
        batches_.ClearAndDeallocate();

        if (mesh_draw_commands_)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(mesh_draw_commands_);
            mesh_draw_commands_ = nullptr;
        }

        if (gpu_segment_commands_)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(gpu_segment_commands_);
            gpu_segment_commands_ = nullptr;
        }

        if (texture_bindings_)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(texture_bindings_);
            texture_bindings_ = nullptr;
        }

        // Runtime geometries are owned by GeometryAssetRegistry and drained by
        // its close sequence after device quiescence; only drop borrowed views.
        for (auto *&geometry : geometries_)
            geometry = nullptr;

        ReleaseModeResources();
        device_ = nullptr;
        buffer_manager_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
    }
}//namespace hgl::ecs

