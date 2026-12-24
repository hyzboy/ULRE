#include <hgl/ecs/core/system/SystemRegistry.h>
#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/core/system/SystemOrderPlanner.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <typeinfo>

namespace hgl::ecs
{
    void SystemRegistry::SortDomain(const SystemDomainKey domain)
    {
        const uint32_t key = domain.Value();
        DomainState &state = GetOrCreateDomain(domain);
        SortSystemList(state.order, schedule.Dependencies(key),
                       schedule.Dirty(key), "Domain");
    }

    void SystemRegistry::SortSystemList(NonTrivialValueArray<OrderedSystem>& order_list,
                                        const SystemScheduleState::DependencyMap& dependencies,
                                        bool& dirty_flag,
                                        const char* label)
    {
        if (!dirty_flag)
            return;

        if (order_list.IsEmpty())
        {
            dirty_flag = false;
            return;
        }

        SystemOrderPlanner planner;
        for (const auto& entry : order_list)
            planner.AddSystem(entry.key, entry.phase, entry.group_id, entry.insertion_order);

        for (const auto& pair : dependencies)
        {
            for (const size_t dependency_key : pair.second)
            {
                const auto result = planner.AddDependency(pair.first, dependency_key);
                #ifdef _DEBUG
                if (result == SystemOrderPlanner::DependencyResult::MissingDependency)
                    MLogWarningF(ECSCore,"[SystemRegistry::SortSystemList] {} dependency missing for key {} -> {}",
                                label, pair.first, dependency_key);
                #else
                (void)result;
                #endif
            }
        }

        ValueArray<int> indices;
        const bool acyclic = planner.Build(indices);
        NonTrivialValueArray<OrderedSystem> sorted;
        sorted.Reserve(order_list.GetCount());
        for (const int index : indices)
            sorted.Append(order_list[index]);
        order_list = std::move(sorted);
        if (!acyclic)
            MLogWarningF(ECSCore,"[SystemRegistry::SortSystemList] {} system dependencies contain a cycle. Falling back to phase/group/insertion order.", label);

        dirty_flag = false;
    }

    SystemRegistry::OrderedSystem* SystemRegistry::FindOrderedSystem(NonTrivialValueArray<OrderedSystem>& list, size_t key)
    {
        for (auto& entry : list)
        {
            if (entry.key == key)
                return &entry;
        }

        return nullptr;
    }

    void SystemRegistry::AddOrUpdate(size_t key, const std::shared_ptr<System>& system)
    {
        if (!system)
            return;

        if (context)
            context->ConfigureSystem(system.get());

        // 调度域分类的唯一权威 = 系统自己的 SystemSchedule.domain。
        const SystemSchedule &system_schedule = system->GetSchedule();
        const SystemDomainKey domain_key = system_schedule.domain;
        const uint32_t domain_id = domain_key.Value();
        const int effective_phase = system_schedule.order;

        DomainState &domain_state = GetOrCreateDomain(domain_key);
        auto &order_list = domain_state.order;

        // ── 同键替换：旧实例必须先从所有域摘除并 Shutdown ──
        // 旧实例可能因调度域变化落在另一个域，所有域的映射和有序列表都要摘。
        std::shared_ptr<System> old_system;
        for (auto &pair : domains)
        {
            DomainState &state = pair.second;
            if (auto* slot = state.systems.GetValuePointerByKey(key))
            {
                old_system = *slot;
                state.systems.DeleteByKey(key);
            }

            for (int i = 0; i < state.order.GetCount();)
            {
                if (state.order[i].key == key)
                {
                    state.order.DeleteElementsAtPosition(i);
                    schedule.Dirty(pair.first) = true;
                    continue;
                }
                ++i;
            }
        }

        if (old_system && old_system != system)
        {
            MLogDebugF(ECSCore,"[SystemRegistry] replacing system key={}: shutting down previous instance {}",
                      key, typeid(*old_system).name());
            old_system->Shutdown();
        }

        domain_state.systems[key] = system;
        bool &dirty_flag = schedule.Dirty(domain_id);

        const AnsiString& element_type = system->GetRenderElementType();
        const SystemGroupKey group_key = ElementTypeGroupKey(element_type);
        if (!element_type.IsEmpty())
        {
            auto& systems_list = systems_by_element_type[element_type];

            if (!group_key.IsNone())
            {
                if (NonTrivialValueArray<std::shared_ptr<System>> *snapshot = group_systems.GetValuePointerByKey(group_key.Value()))
                    snapshot->Clear();
            }
            // 2026-10-11（§1 S1）：按**键**摘旧实例。原写法 `*it == system` 是"同一实例"比较 ⇒
            // `RegisterSystem<T>()` 再注册（替换同类型系统）时，列表里没有任何元素等于**新**实例，
            // 于是**旧实例永远留在列表里**；`SetSystemGroupEnabled` 从该列表重建快照
            // ⇒ 快照同时挂着新旧两个实例，组开关会去开关一个"已不在 sys_map 里"的僵尸实例
            // （`PhaseGraph` 取该列表算组的相位区间时也会把僵尸算进去）。
            // 键 = `typeid(T).hash_code()`（见 `Context::RegisterSystem`）⇒ 同类型即同键，
            // 按类型比较等价于按键比较。
            for (int i = 0; i < systems_list.GetCount();)
            {
                const auto& candidate = systems_list[i];
                if (!candidate || typeid(*candidate) == typeid(*system))
                {
                    systems_list.DeleteElementsAtPosition(i);
                    continue;
                }
                ++i;
            }

            systems_list.Append(system);
        }

        const int group_id = group_key.Value();

        if (auto* entry = FindOrderedSystem(order_list, key))
        {
            entry->system = system;
            entry->phase = effective_phase;
            entry->group_id = group_id;
            dirty_flag = true;
        }
        else
        {
            OrderedSystem new_entry;
            new_entry.key = key;
            new_entry.phase = effective_phase;
            new_entry.group_id = group_id;
            new_entry.insertion_order = schedule.NextInsertionOrder();
            new_entry.system = system;
            order_list.Append(new_entry);
            dirty_flag = true;
        }

        schedule.RemoveDependencies(domain_id, key);

        const auto& deps_decl = system->GetDependencies();
        for (const auto& dep_type : deps_decl)
        {
            size_t dep_key = dep_type.hash_code();
            schedule.AddDependency(domain_id, key, dep_key);
        }
        if (context && context->IsActive())
        {
            system->Initialize();
        }
    }

    std::shared_ptr<System> SystemRegistry::Find(size_t key) const
    {
        for (const auto &pair : domains)
        {
            if (const auto* slot = pair.second.systems.GetValuePointerByKey(key))
                return *slot;
        }
        return nullptr;
    }

    void SystemRegistry::SetGroupEnabled(SystemGroupKey group, bool enabled)
    {
        if (group.IsNone())
            return;

        NonTrivialValueArray<std::shared_ptr<System>> *existing = group_systems.GetValuePointerByKey(group.Value());
        if (existing && !existing->IsEmpty())
        {
            for (auto& system : *existing)
                if (system)
                    system->SetEnabled(enabled);

            return;
        }

        NonTrivialValueArray<std::shared_ptr<System>> rebuilt;
        for (auto &pair : systems_by_element_type)
        {
            if (ElementTypeGroupKey(pair.first) != group)
                continue;

            for (const auto& system : pair.second)
            {
                if (system)
                {
                    rebuilt.Append(system);
                    system->SetEnabled(enabled);
                }
            }
        }

        if (!rebuilt.IsEmpty())
            group_systems[group.Value()] = std::move(rebuilt);
    }

    void SystemRegistry::ShutdownSystems()
    {
        ValueArray<uint32_t> domain_keys;
        if (FindDomain(kDefaultSystemDomain))
            domain_keys.Add(kDefaultSystemDomain.Value());
        for (const auto &pair : domains)
        {
            if (pair.first != kDefaultSystemDomain.Value())
                domain_keys.Add(pair.first);
        }

        for (const uint32_t domain_id : domain_keys)
            SortDomain(SystemDomainKey(domain_id));

        for (const uint32_t domain_id : domain_keys)
        {
            DomainState *state = domains.GetValuePointerByKey(domain_id);
            if (!state)
                continue;

            for (auto& entry : state->order)
                if (entry.system)
                    entry.system->Shutdown();
            state->order.Clear();
        }

        for (auto &pair : domains)
            pair.second.systems.Clear();
    }
}
