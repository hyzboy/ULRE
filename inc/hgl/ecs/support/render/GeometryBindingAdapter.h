#pragma once

#include <hgl/core/EntityID.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/type/Smart.h>
#include <hgl/type/UnorderedMap.h>

#include <cstdint>
#include <utility>

namespace hgl::scene
{
    class PrimitiveAssetRegistry;
}

namespace hgl::ecs
{
    class ECSContext;
    struct GeometryBindingAdapterTestAccess;

    /**
     * Per-world execution adapter for GeometryData registry bindings.
     * Owns consumer shares, transient registry borrows and binding invalidation;
     * GeometryData only stores authoring identity/variant facts.
     */
    class GeometryBindingAdapter
    {
    public:
        class PrimitiveAssetView
        {
            hgl::ResourceBorrow<hgl::PrimitiveAssetTag, hgl::scene::PrimitiveAsset> borrow;
            const hgl::scene::PrimitiveAsset *inline_asset = nullptr;

        public:
            PrimitiveAssetView() = default;

            explicit PrimitiveAssetView(hgl::ResourceBorrow<hgl::PrimitiveAssetTag, hgl::scene::PrimitiveAsset> &&lease)
                : borrow(std::move(lease)) {}

            explicit PrimitiveAssetView(const hgl::scene::PrimitiveAsset *asset)
                : inline_asset(asset) {}

            PrimitiveAssetView(const PrimitiveAssetView &) = delete;
            PrimitiveAssetView &operator=(const PrimitiveAssetView &) = delete;

            PrimitiveAssetView(PrimitiveAssetView &&other) noexcept
                : borrow(std::move(other.borrow)), inline_asset(other.inline_asset)
            {
                other.inline_asset = nullptr;
            }

            PrimitiveAssetView &operator=(PrimitiveAssetView &&other) noexcept
            {
                if (this != &other)
                {
                    borrow = std::move(other.borrow);
                    inline_asset = other.inline_asset;
                    other.inline_asset = nullptr;
                }
                return *this;
            }

            const hgl::scene::PrimitiveAsset *Get() const
            {
                return borrow.Get() ? borrow.Get() : inline_asset;
            }

            explicit operator bool() const { return Get() != nullptr; }
            const hgl::scene::PrimitiveAsset *operator->() const { return Get(); }
        };

    private:
        struct Entry
        {
            hgl::PrimitiveHandle handle;
            hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> share;
        };

        ECSContext *context = nullptr;
        hgl::scene::PrimitiveAssetRegistry *test_registry = nullptr;
        hgl::UnorderedMap<EntityID, hgl::SharedPtr<Entry>> entries;

        hgl::scene::PrimitiveAssetRegistry *GetRegistry() const;

        friend struct GeometryBindingAdapterTestAccess;

    public:
        explicit GeometryBindingAdapter(ECSContext *owner = nullptr);
        ~GeometryBindingAdapter();

        GeometryBindingAdapter(const GeometryBindingAdapter &) = delete;
        GeometryBindingAdapter &operator=(const GeometryBindingAdapter &) = delete;

        void SetContext(ECSContext *owner) { context = owner; }

        /// Resolve/acquire/release registry share for an entity binding change.
        /// Returns the accepted handle (invalid if acquisition failed).
        hgl::PrimitiveHandle BindRegistry(EntityID entity_id,
                                          hgl::PrimitiveHandle requested);

        /// Upgrade a pointer only when it is owned by the live primitive registry.
        /// Unregistered assets stay caller-owned inline sources.
        hgl::PrimitiveHandle ResolveHandle(const hgl::scene::PrimitiveAsset *asset) const;

        /// Switch an entity to a caller-owned inline asset (or null to unbind),
        /// releasing any previous registry share and notifying binding invalidation.
        void BindInline(EntityID entity_id, const hgl::scene::PrimitiveAsset *asset);

        bool HasShare(EntityID entity_id, hgl::PrimitiveHandle handle) const;
        bool HasBinding(EntityID entity_id) const;
        uint32_t GetBindingCount() const { return static_cast<uint32_t>(entries.GetCount()); }

        /// Release a registry binding exactly once; optional topology invalidation for detach.
        void ReleaseBinding(EntityID entity_id, bool mark_topology);

        PrimitiveAssetView Borrow(EntityID entity_id,
                                  hgl::PrimitiveHandle handle,
                                  const hgl::scene::PrimitiveAsset *inline_asset) const;

        bool AcquireShare(EntityID entity_id,
                          hgl::PrimitiveHandle handle,
                          hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> &out_share) const;

        /// Shared binding invalidation: pipeline slot, material authoring generation, topology.
        void NotifyBindingChanged(EntityID entity_id);

        void Clear();
    };
}//namespace hgl::ecs
