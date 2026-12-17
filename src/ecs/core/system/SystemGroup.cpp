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
                MLogWarning(ECSCore, "[SystemGroup] Attempting to register group with empty name");
                return;
            }

            auto it = groups.find(group.name);
            if (it != groups.end())
            {
                MLogDebug(ECSCore, "[SystemGroup] Overwriting existing group: %s (phases %d-%d) -> (%d-%d)",
                         group.name.c_str(),
                         static_cast<int>(it->second.startPhase),
                         static_cast<int>(it->second.endPhase),
                         static_cast<int>(group.startPhase),
                         static_cast<int>(group.endPhase));
            }
            else
            {
                MLogDebug(ECSCore, "[SystemGroup] Registering new group: %s (phases %d-%d)",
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

        bool SystemGroupRegistry::EnsureGroupSystems(const std::string& name, ECSContext* context, hgl::vk::IRenderTarget* default_rt)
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
            MLogInfo(ECSCore, "[SystemGroup] === SystemGroup Registry ===");
            MLogInfo(ECSCore, "[SystemGroup] Total groups: %zu", groups.size());

            for (const auto& [name, group] : groups)
            {
                MLogInfo(ECSCore, "[SystemGroup]   %-12s [%3d - %3d]",
                         name.c_str(),
                         static_cast<int>(group.startPhase),
                         static_cast<int>(group.endPhase));
            }

            MLogInfo(ECSCore, "[SystemGroup] ===================================");
        }

    } // namespace ecs
} // namespace hgl
