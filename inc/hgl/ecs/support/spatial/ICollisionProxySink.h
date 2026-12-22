#pragma once

namespace hgl::ecs
{
    class Entity;

    /// Optional physics-side refresh hook invoked after a collision proxy changes.
    class ICollisionProxySink
    {
    public:
        virtual ~ICollisionProxySink() = default;
        virtual void OnCollisionProxyUpdated(Entity *entity) = 0;
    };
}
