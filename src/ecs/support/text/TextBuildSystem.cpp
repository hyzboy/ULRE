#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/text/TextBuildSystem.h>
#include <hgl/ecs/support/text/TextCollectSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    TextBuildSystem::TextBuildSystem(const std::string& name)
        : BuildSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        SetRenderElementType("Text");
    }

    RenderPipelineBase* TextBuildSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Text");
    }

    void TextBuildSystem::OnBuild(RenderPipelineBase* pipeline)
    {
        pipeline->RunBuild();
    }

}  // namespace hgl::ecs
