#include <hgl/ecs/systems/tick/JoltPhysicsInstall.h>
#include <hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include <hgl/ecs/core/ECSCoreContext.h>

namespace hgl::ecs
{
    std::shared_ptr<JoltPhysicsSystem> InstallJoltPhysics(ECSCoreContext *context)
    {
        if (!context)
            return nullptr;

        std::shared_ptr<JoltPhysicsSystem> physics = context->GetSystem<JoltPhysicsSystem>();
        if (!physics)
        {
            std::shared_ptr<JoltPhysicsSystem> candidate = std::make_shared<JoltPhysicsSystem>();
            if (!candidate)
                return nullptr;

            physics = context->RegisterSystem(candidate);
            if (!physics || context->GetSystem<JoltPhysicsSystem>() != physics)
                return nullptr;
        }

        physics->Initialize();
        return physics;
    }
}
