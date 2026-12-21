#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/text/TextRenderSystem.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/ecs/support/text/TextSyncSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderSystem.h>
#include <hgl/ecs/systems/render/buffer/RenderBufferUploadSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/mtl/RenderLayer.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    TextRenderSystem::TextRenderSystem(const std::string& name)
        : RenderPipelineDrawSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderUI2D);
        SetRenderElementType("Text");
        AddDependency<PrimitiveRenderSystem>();
    }

    RenderPipelineBase* TextRenderSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Text");
    }

    void TextRenderSystem::OnRender(RenderPipelineBase* pipeline, hgl::render::vulkan::RenderCmdBuffer* cmd)
    {
        static_cast<TextRenderPipeline*>(pipeline)->RenderLayer(
            cmd, hgl::mtl::RenderLayer::UI2D);
    }

}  // namespace hgl::ecs
