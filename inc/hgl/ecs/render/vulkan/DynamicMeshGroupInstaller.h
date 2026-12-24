#pragma once

namespace hgl::ecs
{
    class ECSContext;
}

namespace hgl::vulkan
{
    class IRenderTarget;
}

namespace hgl::ecs
{
    /// Installs the dynamic mesh pipeline and its thin build/draw proxies without enabling other render groups.
    bool InstallDynamicMeshGroup(ECSContext *ctx, ::hgl::vulkan::IRenderTarget *default_rt);
}
