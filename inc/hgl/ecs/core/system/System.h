#pragma once

#include<hgl/ecs/core/entity/Object.h>
#include<hgl/ecs/core/system/SystemSchedule.h>
#include<hgl/log/Log.h>
#include<vector>
#include<typeindex>
#include<memory>

namespace hgl
{
    namespace ecs
    {
        class ECSCoreContext;

        /**
         * Base class for all systems
         * Systems handle specific types of logic and processing
         */
        class System : public Object
        {
        protected:

            OBJECT_LOGGER

            SystemSchedule schedule;
            std::vector<std::type_index> dependencies; // Type IDs of systems this depends on
            ECSCoreContext *core_context = nullptr;
            bool enabled = true;
            AnsiString render_element_type;  // Render element type (e.g., "Primitive", "Text", "SkySphere")

        public:

            explicit System(const char* name) : Object(name) {}
            explicit System(const AnsiString& name = "System");
            explicit System(const std::string& name) : Object(name) {}
            virtual ~System() = default;

        public:

            /// Initialize the system
            virtual void Initialize() {}

            /// Shut down the system
            virtual void Shutdown() {}

            /// Update the system (called once per frame)
            virtual void Update(float deltaTime) {}

            void SetEnabled(bool value) { enabled = value; }
            bool IsEnabled() const { return enabled; }

            /// Set render element type (e.g., "Primitive", "Text", "SkySphere")
            void SetRenderElementType(const AnsiString& type) { render_element_type = type; }
            const AnsiString& GetRenderElementType() const { return render_element_type; }

            /// Generic scheduling description (domain + order + optional group key).
            const SystemSchedule &GetSchedule() const { return schedule; }
            void SetSchedule(const SystemSchedule &value) { schedule = value; }

            /// Get dependencies (systems that must run before this one)
            const std::vector<std::type_index>& GetDependencies() const { return dependencies; }

            ECSCoreContext *GetCoreContext() const { return core_context; }

            /// Set the core context during system registration.
            void SetCoreContext(ECSCoreContext *ctx) { core_context = ctx; }

        protected:

            /// Set execution order from a layer-provided phase enum via ADL-resolved MakeSystemSchedule(phase).
            template<typename Phase>
            void SetExecutionPhase(const Phase phase)
            {
                SetSchedule(MakeSystemSchedule(phase));
            }

            /// Add a dependency to another system type
            template<typename T>
            void AddDependency()
            {
                dependencies.push_back(std::type_index(typeid(T)));
            }

        };
    }//namespace ecs
}//namespace hgl
