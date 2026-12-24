#pragma once

namespace hgl
{
    namespace vulkan
    {
        class IRenderTarget;
    }

    namespace ecs
    {
        class ECSContext;

        bool InstallHierarchy2DGroup(ECSContext *ctx, vulkan::IRenderTarget *default_rt);
    }
}
