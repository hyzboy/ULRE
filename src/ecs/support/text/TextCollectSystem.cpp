#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/text/TextCollectSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>

namespace hgl::ecs
{
    TextCollectSystem::TextCollectSystem(const std::string& name)
        : CollectSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderCollect);
        SetRenderElementType("Text");
        AddDependency<RenderCollectSystem>();
    }

    RenderPipelineBase* TextCollectSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Text");
    }

    void TextCollectSystem::OnCollect(RenderPipelineBase* pipeline)
    {
        pipeline->RunCollect();
    }

}  // namespace hgl::ecs
