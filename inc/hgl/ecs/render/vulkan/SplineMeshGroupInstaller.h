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

        bool InstallSplineMeshGroup(ECSContext *ctx, vulkan::IRenderTarget *default_rt);
    }
}
