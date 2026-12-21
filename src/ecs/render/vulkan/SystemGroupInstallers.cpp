#include <hgl/ecs/render/vulkan/SystemGroupInstallers.h>

#include <map>

namespace hgl::ecs
{
    namespace
    {
        std::map<std::string, VulkanGroupInstaller> &InstallerTable()
        {
            static std::map<std::string, VulkanGroupInstaller> installers;
            return installers;
        }
    }

    void RegisterVulkanGroupInstaller(const std::string &name, VulkanGroupInstaller installer)
    {
        if (name.empty() || !installer)
            return;

        InstallerTable()[name] = std::move(installer);
    }

    bool EnsureVulkanGroupSystems(const std::string &name, ECSContext *context,
                                  ::hgl::render::vulkan::IRenderTarget *default_rt)
    {
        auto &installers = InstallerTable();
        auto it = installers.find(name);
        if (it == installers.end())
            return false;

        return it->second(context, default_rt);
    }
}
