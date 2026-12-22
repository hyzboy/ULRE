#pragma once

#include <hgl/type/Smart.h>

namespace hgl::ecs
{
    class ECSCoreContext;
    class JoltPhysicsSystem;

    /// Explicitly opt this world into Jolt physics. Repeated calls return the existing instance.
    std::shared_ptr<JoltPhysicsSystem> InstallJoltPhysics(ECSCoreContext *context);
}
