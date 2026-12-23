#pragma once

namespace hgl::ecs
{
    class Entity;

    /// Result of applying the current CPU collision proxy to a backend.
    /// Removed is success for an empty/disabled proxy; failures must retain the
    /// previous valid backend body and must not advance the published revision.
    enum class CollisionProxyApplyResult : uint8_t
    {
        Applied = 0,
        Removed,
        NotInitialized,
        InvalidProxy,
        UnsupportedTransform,
        ShapeCreationFailed,
        BodyCreationFailed,
    };

    inline bool IsCollisionProxyApplySuccess(const CollisionProxyApplyResult result) noexcept
    {
        return result == CollisionProxyApplyResult::Applied || result == CollisionProxyApplyResult::Removed;
    }

    inline const char *GetCollisionProxyApplyResultName(const CollisionProxyApplyResult result) noexcept
    {
        switch (result)
        {
        case CollisionProxyApplyResult::Applied: return "Applied";
        case CollisionProxyApplyResult::Removed: return "Removed";
        case CollisionProxyApplyResult::NotInitialized: return "NotInitialized";
        case CollisionProxyApplyResult::InvalidProxy: return "InvalidProxy";
        case CollisionProxyApplyResult::UnsupportedTransform: return "UnsupportedTransform";
        case CollisionProxyApplyResult::ShapeCreationFailed: return "ShapeCreationFailed";
        case CollisionProxyApplyResult::BodyCreationFailed: return "BodyCreationFailed";
        }
        return "Unknown";
    }

    /// Optional physics-side refresh hook invoked after a collision proxy changes.
    class ICollisionProxySink
    {
    public:
        virtual ~ICollisionProxySink() = default;
        virtual CollisionProxyApplyResult OnCollisionProxyUpdated(Entity *entity) = 0;
    };
}
