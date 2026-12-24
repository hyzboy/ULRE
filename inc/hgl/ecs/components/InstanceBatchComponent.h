#pragma once

#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/CardShadowProxyContract.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

namespace hgl::ecs
{
    /// Built-in 2D instance primitive shapes sharing the same transform/data path.
    enum class InstancePrimitiveType : uint8_t
    {
        Square = 0, ///< Local XZ unit quad [-1,1] x [-1,1], +Y front.
        Circle = 1, ///< Local XZ unit disc, radius 1, +Y front (64 segments).
        Cube = 2,   ///< Local cube [-1,1]^3, +Y front; 3D model shape validation primitive.
        Count
    };

    enum class InstanceBatchPrimitive : uint8_t { Square = 0, Circle, Cube };
    enum class InstanceBatchCoverage : uint8_t { Opaque = 0, AlphaTest, Dither, AlphaBlend };

    /// Formal description of one heterogeneous instanced draw batch. One entity owns
    /// all rows; rows are CPU-only and are never Vulkan resources or pipeline slots.
    struct InstanceBatchComponent : public ComponentRow
    {
        InstanceBatchPrimitive primitive = InstanceBatchPrimitive::Square;
        InstanceBatchCoverage coverage = InstanceBatchCoverage::Opaque;
        scene::ssbo::InstanceTransformBatchConfig config;
        AnsiString texture_asset_uri;
        hgl::TextureHandle texture_handle{};
        bool enabled = true;
        bool cast_shadow = false;
        bool receive_shadow = false;
        bool shadow_exclude_self = false;
        bool card_shadow_only = false;
        scene::render::ShadowOwnerId entity_card_owner = scene::render::kInvalidShadowOwnerId;
        scene::render::CardShadowProxyConfig card_shadow_proxy;

        ValueArray<scene::ssbo::InstanceTransformRow> rows;
        uint32_t capacity = 0u;
        uint32_t requested_revision = 0u;
        uint32_t published_revision = 0u;
        uint32_t published_count = 0u;
        uint32_t published_capacity = 0u;
        bool cast_shadow_active = false;
        bool ready = false;
        bool submitted = false;
        AnsiString status_reason;

        void MarkDirty() { ++requested_revision; }
        void SetConfig(const InstanceBatchPrimitive value) { if (primitive != value) { primitive = value; MarkDirty(); } }
        void SetCoverage(const InstanceBatchCoverage value) { if (coverage != value) { coverage = value; MarkDirty(); } }
        void SetTransformConfig(const scene::ssbo::InstanceTransformBatchConfig &value)
        {
            config = value;
            MarkDirty();
        }
        void SetTexture(const AnsiString &uri) { if (texture_asset_uri != uri) { texture_asset_uri = uri; texture_handle = hgl::TextureHandle{}; MarkDirty(); } }
        void SetTextureHandle(const hgl::TextureHandle &handle)
        {
            if (!(texture_handle == handle) || !texture_asset_uri.IsEmpty())
            {
                texture_asset_uri.Clear();
                texture_handle = handle;
                MarkDirty();
            }
        }
        void SetCapacity(const uint32_t value) { if (capacity != value) { capacity = value; MarkDirty(); } }
        void SetEnabled(const bool value) { if (enabled != value) enabled = value; }
        void SetShadow(const bool cast, const bool receive)
        {
            if (cast_shadow != cast || receive_shadow != receive)
            {
                cast_shadow = cast;
                receive_shadow = receive;
                MarkDirty();
            }
        }
        void SetCardShadowProxy(const scene::render::CardShadowProxyConfig &value)
        {
            card_shadow_proxy = value;
            MarkDirty();
        }
        void SetShadowExcludeSelf(const bool value)
        {
            if (shadow_exclude_self != value)
            {
                shadow_exclude_self = value;
                MarkDirty();
            }
        }
        void SetEntityCardShadowOwner(const scene::render::ShadowOwnerId owner)
        {
            if (entity_card_owner != owner || !card_shadow_only)
            {
                entity_card_owner = owner;
                card_shadow_only = true;
                MarkDirty();
            }
        }
        void SetRows(const scene::ssbo::InstanceTransformRow *source, const uint32_t count)
        {
            rows.ClearAndDeallocate();
            if (source && count)
                rows.Add(source, static_cast<int>(count));
            if (capacity < static_cast<uint32_t>(rows.GetCount()))
                capacity = static_cast<uint32_t>(rows.GetCount());
            MarkDirty();
        }
        int AddRow(const scene::ssbo::InstanceTransformRow &row)
        {
            const int index = rows.Add(row);
            if (index < 0)
                return -1;
            if (capacity < static_cast<uint32_t>(rows.GetCount()))
                capacity = static_cast<uint32_t>(rows.GetCount());
            MarkDirty();
            return index;
        }
        bool SetRow(const uint32_t index, const scene::ssbo::InstanceTransformRow &row)
        {
            if (index >= static_cast<uint32_t>(rows.GetCount()))
                return false;
            rows[index] = row;
            MarkDirty();
            return true;
        }
        void ClearRows() { rows.ClearAndDeallocate(); MarkDirty(); }
    };

    template<> struct ComponentTypeOf<InstanceBatchComponent>
    { static constexpr ComponentType value = ComponentType::InstanceBatch; };

    /// A pure CPU description preset; it creates the same component, not another batch path.
    inline InstanceBatchComponent MakeBillboardPreset(const scene::ssbo::InstanceOrientationMode orientation,
                                                       const scene::ssbo::InstanceSizeMode size,
                                                       const InstanceBatchCoverage coverage = InstanceBatchCoverage::AlphaTest)
    {
        InstanceBatchComponent component;
        component.primitive = InstanceBatchPrimitive::Square;
        component.coverage = coverage;
        component.config.orientation = orientation;
        component.config.size = size;
        component.config.mobility = scene::ssbo::InstanceBatchMobility::Dynamic;
        component.cast_shadow = size == scene::ssbo::InstanceSizeMode::World;
        return component;
    }
}
