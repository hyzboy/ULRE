#pragma once

namespace hgl::ecs
{
    class ECSContext;
}

namespace hgl::render::vulkan
{
    class IRenderTarget;
}

namespace hgl::ecs
{
    /// Installs the dynamic mesh pipeline and its thin build/draw proxies without enabling other render groups.
    bool InstallDynamicMeshGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget *default_rt);
}
