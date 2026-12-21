#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/primitive/PrimitiveSortSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    PrimitiveSortSystem::PrimitiveSortSystem(const std::string& name)
        : SortSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderCollect);
        SetRenderElementType("Primitive");
    }

    RenderPipelineBase* PrimitiveSortSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Primitive");
    }

    void PrimitiveSortSystem::OnSort(RenderPipelineBase* pipeline)
    {
        pipeline->RunSort();
    }
}
