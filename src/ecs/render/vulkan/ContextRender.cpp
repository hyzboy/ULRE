#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/render/WorldRenderRunner.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ModelRefComponent.h>
#include <hgl/ecs/components/Sprite2DComponent.h>
#include <hgl/core/ResourceReferenceSnapshot.h>

namespace hgl::ecs
{
    void ECSContext::OnSwapchainTargetChanged(::hgl::render::vulkan::IRenderTarget *target)
    {
        render_runner.OnSwapchainTargetChanged(target);
    }

    void ECSContext::OnRenderTargetResized(::hgl::render::vulkan::IRenderTarget *target, uint32 width, uint32 height)
    {
        render_runner.OnRenderTargetResized(target, width, height);
    }

    bool ECSContext::RenderTo(const TargetPassRequest &req)
    {
        return render_runner.RenderTo(req);
    }

    bool ECSContext::RenderTo(::hgl::render::vulkan::IRenderTarget *rt, const hgl::Color4f &clear, float deltaTime, CullMode cull_mode)
    {
        return render_runner.RenderTo(rt, clear, deltaTime, cull_mode);
    }

    void ECSContext::OnResize(const VkExtent2D &extent)
    {
        render_runner.OnResize(extent);
    }

    void ECSContext::Render(float deltaTime, const std::function<void(float)> &pre_render)
    {
        auto &topology = render_runner.GetMainFrameTopology();
        auto &cache = render_runner.GetAdaptivePhaseGraphCache();
        auto *graphics_context = Environment().GetGraphicsContext();
        topology.BeginFrame(graphics_context ? graphics_context->GetGlobalSSBOBufferRegistry() : nullptr);

        if (cache.IsDirty())
        {
            SceneStats stats = GatherSceneStats(this);
            const uint64_t current_hash = stats.GetHash();

            if (cache.NeedsRebuild(current_hash))
                cache.Store(current_hash, CreateAdaptivePhaseGraph(this, stats));

            cache.MarkClean();
        }

        Render(deltaTime, cache.Graph(), pre_render);
    }

    void ECSContext::RunSystemUpdate(System *system, float deltaTime)
    {
        render_runner.RunSystemUpdate(system, deltaTime);
    }

    void ECSContext::PublishEntityReferenceSnapshot()
    {
        ResourceReferenceBook &book = GetResourceReferenceBook();

        if (reference_world_id == 0)
        {
            reference_world_id = book.AllocateWorld();

            // 簿满：拒绝数已记账，本世界这一帧不发布，也不冒名顶替别的世界号。
            if (reference_world_id == 0)
                return;
        }

        ValueArray<ResourceReferenceSite> sites;
        bool complete = true;

        ForEachAliveEntity([this, &sites, &complete](const Entity *entity)
        {
            if (!entity)
                return;

            const EntityID id = entity->GetEntityID();
            const uint64 holder = MakeResourceHolderId(id.index, id.generation);

            auto note = [this, &sites, &complete, holder](const ResourceRef &ref, const char *site)
            {
                // 空句柄是「没握东西」，不是悬垂，不占快照名额。
                if (!ref.IsValid())
                    return;

                if (sites.GetCount() >= ResourceReferenceBook::kMaxSitesPerWorld)
                {
                    complete = false;
                    return;
                }

                ResourceReferenceSite entry;
                entry.ref    = ref;
                entry.world  = reference_world_id;
                entry.holder = holder;
                entry.site   = site;
                sites.Add(entry);
            };

            if (const GPUModelRefComponent *gpu_model = entity->GetComponent<GPUModelRefComponent>())
                note(ResourceRef::Of(gpu_model->GetTemplateHandle()), "GPUModelRefComponent.template_handle");

            if (const GeometryData *geometry = entity->GetComponent<GeometryData>())
                note(ResourceRef::Of(geometry->GetPrimitiveHandle()), "GeometryData.primitive_handle");

            if (const ModelRefComponent *model = entity->GetComponent<ModelRefComponent>())
                note(ResourceRef::Of(model->asset_handle), "ModelRefComponent.asset_handle");

            if (const Sprite2DComponent *sprite = entity->GetComponent<Sprite2DComponent>())
                note(ResourceRef::Of(sprite->GetTextureHandle()), "Sprite2DComponent.texture_handle");
        });

        book.Publish(reference_world_id, sites, complete);
    }

    void ECSContext::RetireEntityReferenceSnapshot()
    {
        if (reference_world_id == 0)
            return;

        GetResourceReferenceBook().Retire(reference_world_id);
        reference_world_id = 0;
    }

} // namespace hgl::ecs