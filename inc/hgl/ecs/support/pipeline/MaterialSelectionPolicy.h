#pragma once

#include <hgl/ecs/support/pipeline/MaterialSelectionFacts.h>
#include <hgl/ecs/core/RenderPassScopeState.h>
#include <hgl/mtl/CanonicalShaderContract.h>
#include <hgl/mtl/MaterialRecipe.h>

#include <cstdint>

namespace hgl::ecs
{
    namespace pass_prepare
    {
        enum class MaterialFallbackAction : uint8_t
        {
            KeepRecipe = 0,
            UseRecipeFallback,
            BuildFallbackRecipe,
            RejectRecipe,
        };

        enum class MaterialFallbackReason : uint8_t
        {
            None = 0,
            RecipeDeclared,
            RequiredTextureTerminalFailure,
            GeometryMismatch,
            MissingMaterialSource,
            RecipeBuildRejected,
            FallbackRecipeBuildRejected,
        };

        struct MaterialFallbackPolicyInputs
        {
            bool recipe_build_succeeded = false;
            ::hgl::mtl::MaterialErrorKind recipe_fallback_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;
            bool fallback_material_required = false;
            bool has_material_source = false;
            bool terminal_required_texture_failure = false;
            ::hgl::mtl::MaterialErrorKind geometry_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;
        };

        struct MaterialFallbackDecision
        {
            MaterialFallbackAction action = MaterialFallbackAction::RejectRecipe;
            ::hgl::mtl::MaterialErrorKind fallback_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;
            MaterialFallbackReason reason = MaterialFallbackReason::None;
            bool attach_marker = false;
            bool count_fallback_build = false;
        };

        inline bool IsGeometryMaterialErrorKind(
            const ::hgl::mtl::MaterialErrorKind kind) noexcept
        {
            return kind == ::hgl::mtl::MaterialErrorKind::MissingVertexNormal
                || kind == ::hgl::mtl::MaterialErrorKind::MissingTextureUV;
        }

        inline MaterialFallbackDecision SelectMaterialFallbackDecision(
            const MaterialFallbackPolicyInputs &inputs) noexcept
        {
            MaterialFallbackDecision out{};

            if (!inputs.recipe_build_succeeded)
            {
                if (!inputs.fallback_material_required)
                {
                    out.action = MaterialFallbackAction::RejectRecipe;
                    out.reason = MaterialFallbackReason::RecipeBuildRejected;
                    return out;
                }

                const ::hgl::mtl::MaterialErrorKind kind =
                    ::hgl::mtl::ClassifyMaterialErrorKind(
                        inputs.has_material_source);
                if (kind == ::hgl::mtl::MaterialErrorKind::None)
                {
                    out.action = MaterialFallbackAction::RejectRecipe;
                    out.reason = MaterialFallbackReason::RecipeBuildRejected;
                    return out;
                }

                out.action = MaterialFallbackAction::BuildFallbackRecipe;
                out.fallback_error_kind = kind;
                out.reason = MaterialFallbackReason::MissingMaterialSource;
                out.attach_marker = true;
                out.count_fallback_build = true;
                return out;
            }

            if (inputs.recipe_fallback_error_kind
                != ::hgl::mtl::MaterialErrorKind::None)
            {
                out.action = MaterialFallbackAction::UseRecipeFallback;
                out.fallback_error_kind = inputs.recipe_fallback_error_kind;
                out.reason = IsGeometryMaterialErrorKind(
                        inputs.recipe_fallback_error_kind)
                    ? MaterialFallbackReason::GeometryMismatch
                    : MaterialFallbackReason::RecipeDeclared;
                out.attach_marker = true;
                out.count_fallback_build = true;
                return out;
            }

            if (inputs.terminal_required_texture_failure)
            {
                out.action = MaterialFallbackAction::BuildFallbackRecipe;
                out.fallback_error_kind =
                    ::hgl::mtl::MaterialErrorKind::MissingTextureResource;
                out.reason =
                    MaterialFallbackReason::RequiredTextureTerminalFailure;
                out.attach_marker = true;
                out.count_fallback_build = true;
                return out;
            }

            if (inputs.geometry_error_kind
                != ::hgl::mtl::MaterialErrorKind::None)
            {
                out.action = MaterialFallbackAction::BuildFallbackRecipe;
                out.fallback_error_kind = inputs.geometry_error_kind;
                out.reason = MaterialFallbackReason::GeometryMismatch;
                out.attach_marker = true;
                out.count_fallback_build = true;
                return out;
            }

            out.action = MaterialFallbackAction::KeepRecipe;
            out.reason = MaterialFallbackReason::None;
            return out;
        }

        enum class MaterialSelectionReason : uint8_t
        {
            None = 0,
            ForwardColor,
            DepthPurpose,
            ShadowPass,
            TemplateGroupForward,
            ComplementDither,
            RecipeDeclaredFallback,
            RequiredTextureTerminalFailure,
            GeometryMismatch,
            MissingMaterialSource,
            RecipeRejected,
            ProgramRejected,
        };

        struct MaterialProgramSelectionInputs
        {
            MaterialSelectionFacts facts{};
            bool shadow_pass = false;
            ::hgl::mtl::ShaderProgramPurpose forward_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            bool complement_dither = false;
            bool template_group = false;
        };

        struct MaterialProgramSelectionDecision
        {
            MaterialSelectionRequestFacts request{};
            ::hgl::mtl::ShaderProgramPurpose program_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            ::hgl::mtl::ShaderProgramPurpose runtime_row_purpose =
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            bool shadow_pass = false;
            bool use_forward_variant = true;
            bool use_shadow_variant = false;
            bool requires_fallback_material = false;
            bool use_fallback_material = false;
            ::hgl::mtl::MaterialErrorKind fallback_error_kind =
                ::hgl::mtl::MaterialErrorKind::None;
            MaterialFallbackReason fallback_reason = MaterialFallbackReason::None;
            MaterialSelectionReason reason = MaterialSelectionReason::None;
            bool selectable = true;
        };

        inline MaterialFallbackReason ClassifySelectedFallbackReason(
            const ::hgl::mtl::MaterialErrorKind kind) noexcept
        {
            if (kind == ::hgl::mtl::MaterialErrorKind::MissingMaterialSource)
                return MaterialFallbackReason::MissingMaterialSource;
            if (kind == ::hgl::mtl::MaterialErrorKind::MissingTextureResource)
                return MaterialFallbackReason::RequiredTextureTerminalFailure;
            if (IsGeometryMaterialErrorKind(kind))
                return MaterialFallbackReason::GeometryMismatch;
            return MaterialFallbackReason::RecipeDeclared;
        }

        inline MaterialProgramSelectionDecision SelectMaterialProgramSelection(
            const MaterialProgramSelectionInputs &inputs) noexcept
        {
            const MaterialSelectionFacts &facts = inputs.facts;
            MaterialProgramSelectionDecision out{};

            out.program_purpose = inputs.shadow_pass
                ? ::hgl::mtl::ShaderProgramPurpose::ShadowDepth
                : inputs.forward_purpose;
            out.runtime_row_purpose = inputs.forward_purpose;
            out.shadow_pass = inputs.shadow_pass;
            out.use_forward_variant = !inputs.shadow_pass;
            out.use_shadow_variant = inputs.shadow_pass;

            out.request = ProjectMaterialSelectionRequestFacts(facts);
            out.request.shadow_pass = inputs.shadow_pass;
            out.request.pass_index = inputs.shadow_pass
                ? RenderPassSlot::Shadow : RenderPassSlot::Main;
            out.request.program_purpose = out.program_purpose;
            out.request.runtime_row_purpose = out.runtime_row_purpose;
            out.request.complement_dither =
                inputs.complement_dither || facts.complement_dither;

            out.fallback_error_kind = facts.fallback_error_kind;
            out.use_fallback_material =
                facts.fallback_error_kind != ::hgl::mtl::MaterialErrorKind::None;
            out.requires_fallback_material =
                out.use_fallback_material || !facts.material_source_present;
            if (out.use_fallback_material)
                out.fallback_reason =
                    ClassifySelectedFallbackReason(facts.fallback_error_kind);

            if (facts.failure == MaterialSelectionFailure::RecipeBuildFailed)
            {
                out.selectable = false;
                out.reason = MaterialSelectionReason::RecipeRejected;
                return out;
            }
            if (facts.failure == MaterialSelectionFailure::ProgramResolutionFailed
             || facts.failure == MaterialSelectionFailure::PipelineResolutionFailed)
            {
                out.selectable = false;
                out.reason = MaterialSelectionReason::ProgramRejected;
                return out;
            }

            if (out.use_fallback_material)
            {
                switch (out.fallback_reason)
                {
                case MaterialFallbackReason::MissingMaterialSource:
                    out.reason = MaterialSelectionReason::MissingMaterialSource;
                    break;
                case MaterialFallbackReason::RequiredTextureTerminalFailure:
                    out.reason = MaterialSelectionReason::RequiredTextureTerminalFailure;
                    break;
                case MaterialFallbackReason::GeometryMismatch:
                    out.reason = MaterialSelectionReason::GeometryMismatch;
                    break;
                default:
                    out.reason = MaterialSelectionReason::RecipeDeclaredFallback;
                    break;
                }
                return out;
            }

            if (!facts.material_source_present)
            {
                out.reason = MaterialSelectionReason::MissingMaterialSource;
                return out;
            }

            if (out.request.complement_dither)
            {
                out.reason = MaterialSelectionReason::ComplementDither;
                return out;
            }

            if (inputs.shadow_pass)
            {
                out.reason = MaterialSelectionReason::ShadowPass;
                return out;
            }

            if (out.program_purpose
                == ::hgl::mtl::ShaderProgramPurpose::DepthOnly)
            {
                out.reason = MaterialSelectionReason::DepthPurpose;
                return out;
            }

            if (inputs.template_group
             || facts.subject == MaterialSelectionSubject::TemplateGroup)
            {
                out.reason = MaterialSelectionReason::TemplateGroupForward;
                return out;
            }

            out.reason = MaterialSelectionReason::ForwardColor;
            return out;
        }
    }//namespace pass_prepare
}//namespace hgl::ecs
