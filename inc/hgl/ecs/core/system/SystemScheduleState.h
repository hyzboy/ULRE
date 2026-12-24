#pragma once

#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>

namespace hgl::ecs
{
    class SystemScheduleState
    {
    public:
        using DependencyMap = UnorderedMap<size_t, ValueArray<size_t>>;

        struct DomainState
        {
            DependencyMap dependencies;
            bool dirty = false;
        };

    private:
        UnorderedMap<uint32_t, DomainState> domains;
        uint64_t next_insertion_order = 1;

        DomainState &GetOrCreateDomain(const uint32_t domain)
        {
            return domains[domain];
        }

    public:
        const DependencyMap &Dependencies(const uint32_t domain) const
        {
            static const DependencyMap empty_dependencies;
            const DomainState *state = domains.GetValuePointerByKey(domain);
            return state ? state->dependencies : empty_dependencies;
        }

        bool &Dirty(const uint32_t domain) { return GetOrCreateDomain(domain).dirty; }
        uint64_t NextInsertionOrder() { return next_insertion_order++; }

        void RemoveDependencies(const uint32_t domain, const size_t key)
        {
            GetOrCreateDomain(domain).dependencies.DeleteByKey(key);
        }

        void AddDependency(const uint32_t domain, const size_t dependent, const size_t dependency)
        {
            if (dependent == dependency)
                return;
            auto &list = GetOrCreateDomain(domain).dependencies[dependent];
            if (!list.Contains(dependency))
            {
                list.Add(dependency);
                GetOrCreateDomain(domain).dirty = true;
            }
        }

        void ClearDependencies()
        {
            domains.Clear();
        }
    };
}
