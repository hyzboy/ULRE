#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/primitive/PrimitiveCullSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    PrimitiveCullSystem::PrimitiveCullSystem(const std::string& name)
        : CullSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderCollect);
        SetRenderElementType("Primitive");
    }

    RenderPipelineBase* PrimitiveCullSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Primitive");
    }

    void PrimitiveCullSystem::OnCull(RenderPipelineBase* pipeline)
    {
        pipeline->RunCull();
    }
}
