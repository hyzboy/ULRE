#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/line/SimpleLineBuildSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    SimpleLineBuildSystem::SimpleLineBuildSystem(const AnsiString& name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        SetRenderElementType("Line");   ///< 与 Line 组共开关（见 SimpleLineCollectSystem 注释）
    }

    RenderPipelineBase* SimpleLineBuildSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get(SimpleLineRenderPipeline::kName);
    }

    void SimpleLineBuildSystem::OnBuild(RenderPipelineBase* pipeline)
    {
        if (!pipeline)
        {
            MLogWarningF(ECSLine,"[SimpleLineBuildSystem] OnBuild skipped: pipeline is null");
            return;
        }

        pipeline->RunBuild();
    }

}  // namespace hgl::ecs
