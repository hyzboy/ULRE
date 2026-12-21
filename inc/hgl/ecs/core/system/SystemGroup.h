#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include <hgl/ecs/core/system/System.h>
#include <string>
#include <vector>
#include <map>
#include <memory>

namespace hgl
{
    namespace ecs
    {
        /**
         * SystemGroup - A named group of systems that execute in a phase range
         * Allows dynamic enable/disable of entire system groups based on scene/runtime content
         */
        struct SystemGroup
        {
            /// Unique name identifying this group (e.g., "Primitive", "Text", "Line")
            std::string name;

            /// Starting ExecutionPhase for this group
            ExecutionPhase startPhase;

            /// Ending ExecutionPhase for this group (inclusive)
            ExecutionPhase endPhase;

            SystemGroup() = default;

            SystemGroup(const std::string& n, ExecutionPhase start, ExecutionPhase end)
                : name(n), startPhase(start), endPhase(end) {}
        };

        /**
         * Global registry for system group definitions (name + phase range).
         * Render-target-aware installers live in the ECS.Render.Vulkan render extension.
         * Group enablement is per-world and derived from SceneStats by the phase graph.
         */
        class SystemGroupRegistry
        {
        private:
            /// Static singleton instance
            static SystemGroupRegistry* instance;

            /// Map from group name to group definition
            std::map<std::string, SystemGroup> groups;

            SystemGroupRegistry() = default;

        public:
            /// Get singleton instance
            static SystemGroupRegistry& Get();

            /// Register a new system group
            /// If a group with the same name exists, it will be overwritten
            void RegisterGroup(const SystemGroup& group);

            /// Get all registered groups
            std::vector<SystemGroup> GetAllGroups() const;

            /// Get a specific group by name (returns nullptr if not found)
            const SystemGroup* GetGroup(const std::string& name) const;

            /// Print group registry info for debugging
            void DebugPrint() const;
        };

    } // namespace ecs
} // namespace hgl
