#include <hgl/ecs/render/vulkan/Hierarchy2DGroupInstaller.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/Transform2DSystem.h>
#include <hgl/ecs/support/hierarchy2d/CullAndSort2DSystem.h>
#include <hgl/ecs/support/hierarchy2d/Sprite2DSyncSystem.h>

namespace
{
    template<typename T>
    std::shared_ptr<T> EnsureHierarchy2DSystem(hgl::ecs::ECSContext *ctx)
    {
        if (!ctx)
            return nullptr;

        auto system = ctx->GetSystem<T>();
        if (!system)
            system = ctx->RegisterSystem<T>();

        return system;
    }
}

namespace hgl::ecs
{
    bool InstallHierarchy2DGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget * /*default_rt*/)
    {
        if (!ctx)
            return false;

        auto transform_2d_system = EnsureHierarchy2DSystem<Transform2DSystem>(ctx);
        if (transform_2d_system)
            transform_2d_system->SetWorld(ctx);

        auto cull_sort_2d = EnsureHierarchy2DSystem<CullAndSort2DSystem>(ctx);
        if (cull_sort_2d)
            cull_sort_2d->SetWorld(ctx);

        auto sprite_sync = EnsureHierarchy2DSystem<Sprite2DSyncSystem>(ctx);
        if (sprite_sync)
            sprite_sync->SetWorld(ctx);

        return true;
    }
}
