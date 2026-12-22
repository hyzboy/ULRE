#pragma once

#include <hgl/core/EntityID.h>
#include <hgl/render/planning/RenderPassRoute.h>
#include <hgl/render/planning/RenderPassSlot.h>
#include <hgl/mtl/CanonicalShaderContract.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialVertexFacts.h>
#include <hgl/render/contracts/PrimitiveType.h>

#include <cstdint>

namespace hgl::ecs
{
    using EntityID = ::hgl::EntityID;

    namespace pass_prepare
    {
        inline constexpr uint32_t kInvalidMaterialSelectionGroup = 0xFFFFFFFFu;
        inline constexpr uint32_t kInvalidMaterialSelectionRow = 0xFFFFFFFFu;

        enum class MaterialSelectionSubject : uint8_t
        {
            Primitive = 0,
            TemplateGroup = 1,
        };

        enum class MaterialSelectionFailure : uint8_t
        {
            None = 0,
            MissingMaterialSource,
            MissingTemplateBinding,
            MissingTemplateGroup,
            MissingMaterialRuntimeRow,
            MissingEffectiveRecipe,
            RecipeBuildFailed,
            GeometryErrorFallback,
            TextureErrorFallback,
            ProgramResolutionFailed,
            PipelineResolutionFailed,
        };

        struct MaterialSelectionCoverageInputFacts
        {
            bool normalized = false;
            bool alpha_test = false;
            bool dither = false;
            float alpha_cutoff = 0.5f;
            bool has_alpha_test = false;
            bool has_dither = false;
            bool has_alpha_cutoff = false;
        };

        struct MaterialSelectionFactInputs
        {
            EntityID entity_id{};
            MaterialSelectionSubject subject = MaterialSelectionSubject::Primitive;
            bool template_carrier = false;
            uint32_t template_id = 0u;
            uint32_t group_index = kInvalidMaterialSelectionGroup;

            bool material_source_present = false;
            uint32_t material_id = 0u;
            uint32_t texture_id = 0u;
            uint32_t runtime_row_id = kInvalidMaterialSelectionRow;
            bool runtime_row_present = false;
            uint32_t material_authored_generation = 0u;
            uint64_t recipe_hash = 0u;
            uint64_t effective_recipe_hash = 0u;
            ::hgl::mtl::MaterialErrorKind fallback_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;

            ::hgl::render::PrimitiveType primitive_type =
                ::hgl::render::PrimitiveType::Triangles;
            ::hgl::mtl::MaterialVertexInputFacts vertex_input{};
            bool use_meshlet_task_pipeline = false;
            bool complement_dither = false;

            RenderPassRoute pass_route = RenderPassRoute::Color;
            bool shadow_pass = false;
            ::hgl::mtl::ShaderProgramPurpose program_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            ::hgl::mtl::ShaderProgramPurpose runtime_row_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            MaterialSelectionCoverageInputFacts coverage{};

            uint32_t materialization_epoch = 0u;
            uint64_t ambient_provider_hash = 0u;
            bool ambient_provider_valid = false;
            bool geometry_resource_pending = false;
            bool material_resource_pending = false;
            bool program_ready = false;
            MaterialSelectionFailure failure = MaterialSelectionFailure::None;
        };

        struct MaterialSelectionFacts
        {
            EntityID entity_id{};
            MaterialSelectionSubject subject = MaterialSelectionSubject::Primitive;
            bool template_carrier = false;
            uint32_t template_id = 0u;
            uint32_t group_index = kInvalidMaterialSelectionGroup;

            bool material_source_present = false;
            uint32_t material_id = 0u;
            uint32_t texture_id = 0u;
            uint32_t runtime_row_id = kInvalidMaterialSelectionRow;
            bool runtime_row_present = false;
            uint32_t material_authored_generation = 0u;
            uint64_t recipe_hash = 0u;
            uint64_t effective_recipe_hash = 0u;
            bool effective_recipe_ready = false;
            ::hgl::mtl::MaterialErrorKind fallback_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;

            ::hgl::render::PrimitiveType primitive_type =
                ::hgl::render::PrimitiveType::Triangles;
            ::hgl::mtl::MaterialVertexInputFacts vertex_input{};
            bool has_vertex_format = false;
            bool has_vertex_normal = false;
            bool has_texcoord = false;
            uint64_t vertex_input_hash = 0u;
            bool use_meshlet_task_pipeline = false;
            bool complement_dither = false;

            RenderPassRoute pass_route = RenderPassRoute::Color;
            bool shadow_pass = false;
            uint32_t pass_index = RenderPassSlot::Main;
            ::hgl::mtl::ShaderProgramPurpose program_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            ::hgl::mtl::ShaderProgramPurpose runtime_row_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            MaterialSelectionCoverageInputFacts coverage{};

            uint32_t materialization_epoch = 0u;
            uint64_t ambient_provider_hash = 0u;
            bool ambient_provider_valid = false;
            bool geometry_resource_pending = false;
            bool material_resource_pending = false;
            bool program_ready = false;
            MaterialSelectionFailure failure = MaterialSelectionFailure::None;
        };

        struct MaterialSelectionRequestFacts
        {
            EntityID entity_id{};
            MaterialSelectionSubject subject = MaterialSelectionSubject::Primitive;
            bool template_carrier = false;
            uint32_t template_id = 0u;
            uint32_t group_index = kInvalidMaterialSelectionGroup;

            bool material_source_present = false;
            uint32_t material_id = 0u;
            uint32_t texture_id = 0u;
            uint32_t runtime_row_id = kInvalidMaterialSelectionRow;
            uint32_t material_authored_generation = 0u;
            uint64_t recipe_hash = 0u;
            uint64_t effective_recipe_hash = 0u;
            ::hgl::mtl::MaterialErrorKind fallback_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;

            ::hgl::render::PrimitiveType primitive_type =
                ::hgl::render::PrimitiveType::Triangles;
            ::hgl::mtl::MaterialVertexInputFacts vertex_input{};
            bool use_meshlet_task_pipeline = false;
            bool complement_dither = false;

            RenderPassRoute pass_route = RenderPassRoute::Color;
            bool shadow_pass = false;
            uint32_t pass_index = RenderPassSlot::Main;
            ::hgl::mtl::ShaderProgramPurpose program_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            ::hgl::mtl::ShaderProgramPurpose runtime_row_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            MaterialSelectionCoverageInputFacts coverage{};

            uint32_t materialization_epoch = 0u;
            uint64_t ambient_provider_hash = 0u;
            bool ambient_provider_valid = false;
            bool geometry_resource_pending = false;
            bool material_resource_pending = false;
            bool program_ready = false;
            MaterialSelectionFailure failure = MaterialSelectionFailure::None;
        };

        inline MaterialSelectionCoverageInputFacts ProjectMaterialCoverageInputFacts(
            const ::hgl::mtl::MaterialRecipe &recipe) noexcept
        {
            MaterialSelectionCoverageInputFacts out{};
            ::hgl::mtl::ResolvedMaterialRenderState state{};
            if (::hgl::mtl::TryGetNormalizedRecipeRenderState(recipe, state))
            {
                out.normalized = true;
                out.alpha_test = state.alpha_test;
                out.dither = state.dither;
                out.alpha_cutoff = state.alpha_cutoff;
                out.has_alpha_test = true;
                out.has_dither = true;
                out.has_alpha_cutoff = true;
                return out;
            }

            const auto &overrides = recipe.render_state_overrides;
            out.has_alpha_test = overrides.has_alpha_test;
            out.alpha_test = overrides.has_alpha_test && overrides.alpha_test;
            out.has_dither = overrides.has_dither;
            out.dither = overrides.has_dither && overrides.dither;
            out.has_alpha_cutoff = overrides.has_alpha_cutoff;
            out.alpha_cutoff = overrides.has_alpha_cutoff
                ? overrides.alpha_cutoff : 0.5f;
            return out;
        }

        inline MaterialSelectionFacts ProjectMaterialSelectionFacts(
            const MaterialSelectionFactInputs &inputs) noexcept
        {
            MaterialSelectionFacts out{};
            out.entity_id = inputs.entity_id;
            out.subject = inputs.subject;
            out.template_carrier = inputs.template_carrier;
            out.template_id = inputs.template_id;
            out.group_index = inputs.group_index;

            out.material_source_present = inputs.material_source_present;
            out.material_id = inputs.material_id;
            out.texture_id = inputs.texture_id;
            out.runtime_row_id = inputs.runtime_row_id;
            out.runtime_row_present = inputs.runtime_row_present;
            out.material_authored_generation =
                inputs.material_authored_generation;
            out.recipe_hash = inputs.recipe_hash;
            out.effective_recipe_hash = inputs.effective_recipe_hash;
            out.effective_recipe_ready = inputs.effective_recipe_hash != 0u;
            out.fallback_error_kind = inputs.fallback_error_kind;

            out.primitive_type = inputs.primitive_type;
            out.vertex_input = inputs.vertex_input;
            out.has_vertex_format = inputs.vertex_input.has_format;
            out.has_vertex_normal = inputs.vertex_input.HasSemantic(
                ::hgl::render::VertexSemantic::Normal);
            out.has_texcoord = inputs.vertex_input.HasSemantic(
                ::hgl::render::VertexSemantic::TexCoord);
            out.vertex_input_hash = inputs.vertex_input.GetVertexInputHash();
            out.use_meshlet_task_pipeline = inputs.use_meshlet_task_pipeline;
            out.complement_dither = inputs.complement_dither;

            out.pass_route = inputs.pass_route;
            out.shadow_pass = inputs.shadow_pass;
            out.pass_index = inputs.shadow_pass
                ? RenderPassSlot::Shadow : RenderPassSlot::Main;
            out.program_purpose = inputs.program_purpose;
            out.runtime_row_purpose = inputs.runtime_row_purpose;
            out.coverage = inputs.coverage;

            out.materialization_epoch = inputs.materialization_epoch;
            out.ambient_provider_hash = inputs.ambient_provider_hash;
            out.ambient_provider_valid = inputs.ambient_provider_valid;
            out.geometry_resource_pending = inputs.geometry_resource_pending;
            out.material_resource_pending = inputs.material_resource_pending;
            out.program_ready = inputs.program_ready;
            out.failure = inputs.failure;
            return out;
        }

        inline MaterialSelectionRequestFacts ProjectMaterialSelectionRequestFacts(
            const MaterialSelectionFacts &facts) noexcept
        {
            MaterialSelectionRequestFacts out{};
            out.entity_id = facts.entity_id;
            out.subject = facts.subject;
            out.template_carrier = facts.template_carrier;
            out.template_id = facts.template_id;
            out.group_index = facts.group_index;

            out.material_source_present = facts.material_source_present;
            out.material_id = facts.material_id;
            out.texture_id = facts.texture_id;
            out.runtime_row_id = facts.runtime_row_id;
            out.material_authored_generation =
                facts.material_authored_generation;
            out.recipe_hash = facts.recipe_hash;
            out.effective_recipe_hash = facts.effective_recipe_hash;
            out.fallback_error_kind = facts.fallback_error_kind;

            out.primitive_type = facts.primitive_type;
            out.vertex_input = facts.vertex_input;
            out.use_meshlet_task_pipeline = facts.use_meshlet_task_pipeline;
            out.complement_dither = facts.complement_dither;

            out.pass_route = facts.pass_route;
            out.shadow_pass = facts.shadow_pass;
            out.pass_index = facts.pass_index;
            out.program_purpose = facts.program_purpose;
            out.runtime_row_purpose = facts.runtime_row_purpose;
            out.coverage = facts.coverage;

            out.materialization_epoch = facts.materialization_epoch;
            out.ambient_provider_hash = facts.ambient_provider_hash;
            out.ambient_provider_valid = facts.ambient_provider_valid;
            out.geometry_resource_pending = facts.geometry_resource_pending;
            out.material_resource_pending = facts.material_resource_pending;
            out.program_ready = facts.program_ready;
            out.failure = facts.failure;
            return out;
        }
    }//namespace pass_prepare
}//namespace hgl::ecs
