#pragma once

#include <hgl/ecs/core/entity/ComponentRow.h>

namespace hgl::ecs
{
    /// Receives the old world-local mount identity when a component row is removed.
    /// The callback runs after the row is no longer current, with only the captured
    /// identity value; it must not retain the old component pointer.
    ///
    /// A consumer that cannot immediately queue retirement must keep the old record
    /// owned itself and return false.  The world still notifies every other observer.
    class ComponentMountObserver
    {
    public:
        virtual ~ComponentMountObserver() = default;
        virtual bool OnComponentMountInvalidated(const ComponentRow::Identity &identity) = 0;
    };
}
