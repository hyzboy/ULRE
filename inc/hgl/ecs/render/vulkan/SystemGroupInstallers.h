#pragma once

#include <functional>
#include <string>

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
    /// Render-target-aware system group installer; owned by the Vulkan render extension.
    using VulkanGroupInstaller = std::function<bool(ECSContext *, ::hgl::render::vulkan::IRenderTarget *)>;

    void RegisterVulkanGroupInstaller(const std::string &name, VulkanGroupInstaller installer);
    bool EnsureVulkanGroupSystems(const std::string &name, ECSContext *context,
                                  ::hgl::render::vulkan::IRenderTarget *default_rt);
}
