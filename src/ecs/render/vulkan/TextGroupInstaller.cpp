#include <hgl/ecs/render/vulkan/TextGroupInstaller.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/ecs/support/text/TextCollectSystem.h>
#include <hgl/ecs/support/text/TextBuildSystem.h>
#include <hgl/ecs/support/text/TextSyncSystem.h>
#include <hgl/ecs/support/text/TextRenderSystem.h>
#include <hgl/ecs/support/text/TextOverlayRenderSystem.h>
#include <hgl/type/Smart.h>

namespace hgl::ecs
{
    bool InstallTextGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget * /*default_rt*/)
    {
        if (!ctx)
            return false;

        auto text_pipeline = std::make_unique<TextRenderPipeline>();
        text_pipeline->SetWorld(ctx);
        text_pipeline->SetRenderContext(ctx->Environment().GetRenderContext());
        ctx->PipelineRegistry().Register("Text", text_pipeline.release());
        ctx->RegisterSystem<TextCollectSystem>();
        ctx->RegisterSystem<TextBuildSystem>();
        ctx->RegisterSystem<TextSyncSystem>();
        ctx->RegisterSystem<TextRenderSystem>();
        ctx->RegisterSystem<TextOverlayRenderSystem>();

        return true;
    }
}
