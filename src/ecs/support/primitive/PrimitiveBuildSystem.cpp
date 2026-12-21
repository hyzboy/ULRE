#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/primitive/PrimitiveBuildSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    PrimitiveBuildSystem::PrimitiveBuildSystem(const std::string& name)
        : BuildSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        SetRenderElementType("Primitive");
    }

    RenderPipelineBase* PrimitiveBuildSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Primitive");
    }

    void PrimitiveBuildSystem::OnBuild(RenderPipelineBase* pipeline)
    {
        pipeline->RunBuild();
    }
}
