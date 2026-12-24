#include <hgl/ecs/support/render/GeometryBindingAdapter.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

namespace hgl::ecs
{
    GeometryBindingAdapter::GeometryBindingAdapter(ECSContext *owner)
        : context(owner)
    {
    }

    GeometryBindingAdapter::~GeometryBindingAdapter()
    {
        Clear();
    }

    hgl::scene::PrimitiveAssetRegistry *GeometryBindingAdapter::GetRegistry() const
    {
        if (test_registry)
            return test_registry;

        if (!context)
            return nullptr;

        auto *gc = context->Environment().GetGraphicsContext();
        return gc ? gc->GetPrimitiveAssetRegistry() : nullptr;
    }

    hgl::PrimitiveHandle GeometryBindingAdapter::BindRegistry(
        const EntityID entity_id,
        const hgl::PrimitiveHandle requested)
    {
        if (!entity_id.IsValid())
            return hgl::PrimitiveHandle();

        hgl::PrimitiveHandle accepted = requested;
        hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> next_share;
        auto *registry = GetRegistry();

        if (registry && requested.IsValid()
         && !registry->AcquireShare(requested, next_share))
        {
            MLogErrorF(ECSCore,"[GeometryBindingAdapter] 图元份额获取失败，拒绝建立绑定（已受理退休或身份失效）");
            accepted = hgl::PrimitiveHandle();
        }

        // Drop the previous entry first; its share is released once by its destructor.
        entries.DeleteByKey(entity_id);

        if (accepted.IsValid())
        {
            SharedPtr<Entry> entry(new Entry);
            entry->handle = accepted;
            entry->share = std::move(next_share);
            if (!entries.Add(entity_id, entry))
            {
                MLogErrorF(ECSCore,"[GeometryBindingAdapter] 绑定表分配失败，撤销本次绑定");
                return hgl::PrimitiveHandle();
            }
        }

        NotifyBindingChanged(entity_id);
        return accepted;
    }

    hgl::PrimitiveHandle GeometryBindingAdapter::ResolveHandle(
        const hgl::scene::PrimitiveAsset *asset) const
    {
        if (!asset)
            return hgl::PrimitiveHandle();

        auto *registry = GetRegistry();
        return registry ? registry->HandleOf(asset) : hgl::PrimitiveHandle();
    }

    void GeometryBindingAdapter::BindInline(const EntityID entity_id,
                                            const hgl::scene::PrimitiveAsset *asset)
    {
        (void)asset;
        if (!entity_id.IsValid())
            return;

        entries.DeleteByKey(entity_id);
        NotifyBindingChanged(entity_id);
    }

    bool GeometryBindingAdapter::HasShare(const EntityID entity_id,
                                          const hgl::PrimitiveHandle handle) const
    {
        if (!entity_id.IsValid() || !handle.IsValid())
            return false;

        const SharedPtr<Entry> *entry = entries.GetValuePointerByKey(entity_id);
        return entry && *entry
            && (*entry)->handle == handle
            && (*entry)->share.IsValid();
    }

    bool GeometryBindingAdapter::HasBinding(const EntityID entity_id) const
    {
        if (!entity_id.IsValid())
            return false;
        const SharedPtr<Entry> *entry = entries.GetValuePointerByKey(entity_id);
        return entry && *entry;
    }

    void GeometryBindingAdapter::ReleaseBinding(const EntityID entity_id,
                                                const bool mark_topology)
    {
        if (!entity_id.IsValid())
            return;

        entries.DeleteByKey(entity_id);
        if (mark_topology && context)
            context->MarkTopologyChanged(TopologyChange::GeometryBinding);
    }

    GeometryBindingAdapter::PrimitiveAssetView GeometryBindingAdapter::Borrow(
        const EntityID entity_id,
        const hgl::PrimitiveHandle handle,
        const hgl::scene::PrimitiveAsset *inline_asset) const
    {
        if (!handle.IsValid())
            return PrimitiveAssetView(inline_asset);

        auto *registry = GetRegistry();
        if (!registry || !entity_id.IsValid())
            return PrimitiveAssetView();

        const SharedPtr<Entry> *entry = entries.GetValuePointerByKey(entity_id);
        if (!entry || !*entry || (*entry)->handle != handle)
            return PrimitiveAssetView();

        return PrimitiveAssetView(
            registry->BorrowPrimitiveForShare(handle, (*entry)->share));
    }

    bool GeometryBindingAdapter::AcquireShare(
        const EntityID entity_id,
        const hgl::PrimitiveHandle handle,
        hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> &out_share) const
    {
        (void)entity_id;
        if (!handle.IsValid())
            return false;

        auto *registry = GetRegistry();
        return registry && registry->AcquireShare(handle, out_share);
    }

    void GeometryBindingAdapter::NotifyBindingChanged(const EntityID entity_id)
    {
        if (!context || !entity_id.IsValid())
            return;

        context->RenderData().InvalidateEntityRuntimePipeline(entity_id);
        if (MaterialData *material_data = context->RenderData().GetMaterialData(entity_id))
            material_data->BumpAuthoredGeneration();
        context->MarkTopologyChanged(TopologyChange::GeometryBinding);
    }

    void GeometryBindingAdapter::Clear()
    {
        entries.Clear();
    }
}//namespace hgl::ecs
