#pragma once

#include <functional>
#include <string>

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
    /// Render-target-aware system group installer; owned by the Vulkan render extension.
    using VulkanGroupInstaller = std::function<bool(ECSContext *, ::hgl::vulkan::IRenderTarget *)>;

    void RegisterVulkanGroupInstaller(const std::string &name, VulkanGroupInstaller installer);
    bool EnsureVulkanGroupSystems(const std::string &name, ECSContext *context,
                                  ::hgl::vulkan::IRenderTarget *default_rt);
}
