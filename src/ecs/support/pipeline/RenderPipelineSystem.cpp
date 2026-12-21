#include <hgl/ecs/support/pipeline/RenderPipelineSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    RenderPipelineBase* RenderPipelineSystem::GetValidatedPipeline(ECSContext* context)
    {
        if (!IsEnabled() || !context)
            return nullptr;

        return GetPipeline(context);
    }

    // ─────────────────────────────────────────────────────────────
    // CollectSystem
    // ─────────────────────────────────────────────────────────────
    void CollectSystem::Update(float dt)
    {
        auto pipeline = GetValidatedPipeline(context);
        if (!pipeline)
            return;

        OnCollect(pipeline);
    }

    // ─────────────────────────────────────────────────────────────
    // CullSystem
    // ─────────────────────────────────────────────────────────────
    void CullSystem::Update(float dt)
    {
        auto pipeline = GetValidatedPipeline(context);
        if (!pipeline)
            return;

        OnCull(pipeline);
    }

    // ─────────────────────────────────────────────────────────────
    // SortSystem
    // ─────────────────────────────────────────────────────────────
    void SortSystem::Update(float dt)
    {
        auto pipeline = GetValidatedPipeline(context);
        if (!pipeline)
            return;

        OnSort(pipeline);
    }

    // ─────────────────────────────────────────────────────────────
    // BuildSystem
    // ─────────────────────────────────────────────────────────────
    void BuildSystem::Update(float dt)
    {
        auto pipeline = GetValidatedPipeline(context);
        if (!pipeline)
            return;

        OnBuild(pipeline);
    }

    // ─────────────────────────────────────────────────────────────
    // SyncSystem
    // ─────────────────────────────────────────────────────────────
    void SyncSystem::Update(float dt)
    {
        auto pipeline = GetValidatedPipeline(context);
        if (!pipeline)
            return;

        OnSync(pipeline);
    }

    // ─────────────────────────────────────────────────────────────
    // RenderPipelineDrawSystem
    // ─────────────────────────────────────────────────────────────
    void RenderPipelineDrawSystem::RenderOverlayReplay(hgl::render::vulkan::RenderCmdBuffer *cmd, float dt)
    {
        RenderCommand(cmd,dt);
    }

    void RenderPipelineDrawSystem::RenderCommand(hgl::render::vulkan::RenderCmdBuffer* cmd, float dt)
    {
        auto pipeline = GetValidatedPipeline(context);
        if (!pipeline)
            return;

        OnRender(pipeline, cmd);
    }

}  // namespace hgl::ecs
