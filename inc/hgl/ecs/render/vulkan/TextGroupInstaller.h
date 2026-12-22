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

        bool InstallTextGroup(ECSContext *ctx, render::vulkan::IRenderTarget *default_rt);
    }
}
