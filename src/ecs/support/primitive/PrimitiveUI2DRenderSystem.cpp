#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/primitive/PrimitiveUI2DRenderSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    PrimitiveUI2DRenderSystem::PrimitiveUI2DRenderSystem(const std::string& name)
        : RenderPipelineDrawSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderUI2D);
        SetRenderElementType("Primitive");
    }

    RenderPipelineBase* PrimitiveUI2DRenderSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Primitive");
    }

    void PrimitiveUI2DRenderSystem::OnRender(RenderPipelineBase* /*pipeline*/, hgl::render::vulkan::RenderCmdBuffer* cmdBuffer)
    {
        PrimitiveRenderSystem::RenderBatches(context, cmdBuffer, hgl::mtl::RenderLayer::UI2D);
    }
}
