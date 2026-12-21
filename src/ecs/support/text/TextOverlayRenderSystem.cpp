#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/text/TextOverlayRenderSystem.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/mtl/RenderLayer.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    TextOverlayRenderSystem::TextOverlayRenderSystem(const std::string& name)
        : RenderPipelineDrawSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderOverlay);
        SetRenderElementType("Text");
    }

    RenderPipelineBase* TextOverlayRenderSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Text");
    }

    void TextOverlayRenderSystem::OnRender(RenderPipelineBase* pipeline, hgl::render::vulkan::RenderCmdBuffer* cmd)
    {
        static_cast<TextRenderPipeline*>(pipeline)->RenderLayer(
            cmd, hgl::mtl::RenderLayer::Overlay);
    }

}  // namespace hgl::ecs
