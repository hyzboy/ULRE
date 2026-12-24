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

        bool InstallLineGroup(ECSContext *ctx, vulkan::IRenderTarget *default_rt);
    }
}
