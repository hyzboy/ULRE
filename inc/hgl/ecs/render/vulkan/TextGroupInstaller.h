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

        bool InstallTextGroup(ECSContext *ctx, vulkan::IRenderTarget *default_rt);
    }
}
