#pragma once

namespace hgl
{
    namespace render::vulkan
    {
        class IRenderTarget;
    }

    namespace ecs
    {
        class ECSContext;

        bool InstallHierarchy2DGroup(ECSContext *ctx, render::vulkan::IRenderTarget *default_rt);
    }
}
