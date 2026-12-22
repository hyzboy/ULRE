#pragma once

#include <hgl/mtl/MaterialCoverageContract.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/MaterialStageInterface.h>

namespace hgl::mtl::detail
{
    /// 构建层内部的最终法线策略：由原始定义、已解析请求与覆盖契约共同决定。
    ///
    /// 前向光照按原有法线光照需求处理；深度/阴影只有覆盖评估真正需要
    /// WorldNormal 时才消费法线。装配器与固定片元选项必须共用本结论，
    /// 避免一个阶段剥离需求、另一个阶段仍发射法线宏。
    struct MaterialNormalBuildPolicy
    {
        bool needs_normal = false;
        bool vertex_normal_present = false;
        bool face_normal_fallback = false;
        bool requires_vertex_normal = false;
    };

    inline MaterialNormalBuildPolicy ResolveMaterialNormalBuildPolicy(
        const ResolvedMaterial &definition,
        const MaterialBuildRequest &request,
        const ShaderProgramPurpose purpose,
        const MaterialCoverageContract &coverage) noexcept
    {
        MaterialNormalBuildPolicy policy;

        const bool depth_purpose =
            purpose == ShaderProgramPurpose::DepthOnly
         || purpose == ShaderProgramPurpose::ShadowDepth;

        if (depth_purpose)
        {
            const bool coverage_needs_world_normal =
                coverage.requires_alpha_evaluation
             && (coverage.required_semantics
                 & GetInterStageSemanticMask(InterStageSemantic::WorldNormal)) != 0;
            policy.needs_normal = coverage_needs_world_normal;
        }
        else
        {
            policy.needs_normal = MaterialWantsNormalLighting(definition);
        }

        if (!policy.needs_normal || !request.vertex_input.has_format)
            return policy;

        policy.requires_vertex_normal = MaterialRequiresVertexNormal(definition);

        if (request.vertex_input.HasSemantic(::hgl::render::VertexSemantic::Normal))
            policy.vertex_normal_present = true;
        else
            policy.face_normal_fallback = true;

        return policy;
    }
}//namespace hgl::mtl::detail
