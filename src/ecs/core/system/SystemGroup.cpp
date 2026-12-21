#include <hgl/ecs/core/system/SystemGroup.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <algorithm>

namespace hgl
{
    namespace ecs
    {
        // Static instance initialization
        SystemGroupRegistry* SystemGroupRegistry::instance = nullptr;

        SystemGroupRegistry& SystemGroupRegistry::Get()
        {
            if (!instance)
                instance = new SystemGroupRegistry();
            return *instance;
        }

        void SystemGroupRegistry::RegisterGroup(const SystemGroup& group)
        {
            if (group.name.empty())
            {
                MLogWarningF(ECSCore,"[SystemGroup] Attempting to register group with empty name");
                return;
            }

            auto it = groups.find(group.name);
            if (it != groups.end())
            {
                MLogDebugF(ECSCore,"[SystemGroup] Overwriting existing group: {} (phases {}-{}) -> ({}-{})",
                         group.name.c_str(),
                         static_cast<int>(it->second.startPhase),
                         static_cast<int>(it->second.endPhase),
                         static_cast<int>(group.startPhase),
                         static_cast<int>(group.endPhase));
            }
            else
            {
                MLogDebugF(ECSCore,"[SystemGroup] Registering new group: {} (phases {}-{})",
                         group.name.c_str(),
                         static_cast<int>(group.startPhase),
                         static_cast<int>(group.endPhase));
            }

            groups[group.name] = group;
        }

        void SystemGroupRegistry::RegisterGroupInstaller(const std::string& name, GroupInstaller installer)
        {
            if (name.empty() || !installer)
                return;

            installers[name] = std::move(installer);
        }

        bool SystemGroupRegistry::EnsureGroupSystems(const std::string& name, ECSContext* context, hgl::render::vulkan::IRenderTarget* default_rt)
        {
            auto it = installers.find(name);
            if (it == installers.end())
                return false;

            return it->second(context, default_rt);
        }

        std::vector<SystemGroup> SystemGroupRegistry::GetAllGroups() const
        {
            std::vector<SystemGroup> result;
            for (const auto& [name, group] : groups)
            {
                result.push_back(group);
            }
            // Sort by startPhase for consistent ordering
            std::sort(result.begin(), result.end(),
                     [](const SystemGroup& a, const SystemGroup& b)
                     { return a.startPhase < b.startPhase; });
            return result;
        }

        const SystemGroup* SystemGroupRegistry::GetGroup(const std::string& name) const
        {
            auto it = groups.find(name);
            if (it == groups.end())
                return nullptr;
            return &it->second;
        }

        void SystemGroupRegistry::DebugPrint() const
        {
            MLogInfoF(ECSCore,"[SystemGroup] === SystemGroup Registry ===");
            MLogInfoF(ECSCore,"[SystemGroup] Total groups: {}", groups.size());

            for (const auto& [name, group] : groups)
            {
                MLogInfoF(ECSCore,"[SystemGroup]   {:<12} [{:3} - {:3}]",
                         name.c_str(),
                         static_cast<int>(group.startPhase),
                         static_cast<int>(group.endPhase));
            }

            MLogInfoF(ECSCore,"[SystemGroup] ===================================");
        }

    } // namespace ecs
} // namespace hgl
