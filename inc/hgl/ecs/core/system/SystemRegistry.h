#pragma once

#include<hgl/ecs/core/system/System.h>
#include<hgl/ecs/core/system/SystemScheduleState.h>
#include <hgl/ecs/core/system/SystemGroupActivity.h>
#include<hgl/type/NonTrivialValueArray.h>
#include<hgl/type/String.h>
#include<hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    class ECSCoreContext;
    class ECSContext;

    /**
     * 系统注册与执行顺序注册表（世界私有）。
     *
     * 持有：系统实例共享所有权（按通用调度域分类）、渲染元素类型索引、
     * 按组系统快照、每域有序执行列表，以及每域依赖/脏标记/插入序号调度状态。
     * 世界仍是总入口：注册/查询/组开关经 ECSContext 转发，本注册表不提供绕过世界的旁路。
     *
     * 分类权威 = 系统自身 SystemSchedule.domain；同 key 替换必须先把旧实例从所有域摘除
     * 并 Shutdown（见 AddOrUpdate）。具体渲染相位由渲染层映射到域和顺序号。
     */
    class SystemRegistry
    {
    public:
        struct OrderedSystem
        {
            size_t key = 0;
            int phase = 0;          // domain order number (render mapping preserves ExecutionPhase values)
            int group_id = 0;       // generic group key value（同顺序号内按组分层排序）
            uint64_t insertion_order = 0;  // 用于稳定排序
            std::shared_ptr<System> system;
        };

    private:
        struct DomainState
        {
            hgl::UnorderedMap<size_t, std::shared_ptr<System>> systems;
            NonTrivialValueArray<OrderedSystem> order;
        };

        ECSCoreContext *context = nullptr;    ///< 非拥有回指：世界以成员持有本注册表，生命周期更长

        // 每域独立持有系统映射、有序执行列表、依赖与脏标记。
        hgl::UnorderedMap<uint32_t, DomainState> domains;

        // 按渲染元素类型存储的系统（**一次性注册路径**仍按名字：组定义/安装器/管线）。
        // 内部无序存储；唯一有序消费者（ECSContext::GetAllRenderElementTypes）在世界边界
        // 按名字排序，保持旧 std::map 的遍历（组注册）顺序。
        hgl::UnorderedMap<AnsiString, NonTrivialValueArray<std::shared_ptr<System>>> systems_by_element_type;

        /// 按组系统快照（使启用/禁用走 O(1) 数组；注册系统时失效，下次启用时重建）
        hgl::UnorderedMap<uint32_t, NonTrivialValueArray<std::shared_ptr<System>>> group_systems;
        hgl::UnorderedMap<AnsiString, SystemGroupKey> element_type_groups;
        SystemGroupActivity group_activity;

        // 调度状态：每域依赖图 + 脏标记；插入序号保持全局唯一
        SystemScheduleState schedule;

        DomainState &GetOrCreateDomain(const SystemDomainKey domain)
        {
            return domains[domain.Value()];
        }

        const DomainState *FindDomain(const SystemDomainKey domain) const
        {
            return domains.GetValuePointerByKey(domain.Value());
        }

        SystemGroupKey ElementTypeGroupKey(const AnsiString &element_type) const
        {
            const SystemGroupKey *slot = element_type_groups.GetValuePointerByKey(element_type);
            return slot ? *slot : SystemGroupKey{};
        }

        void SortSystemList(NonTrivialValueArray<OrderedSystem>& order_list,
                            const SystemScheduleState::DependencyMap& dependencies,
                            bool& dirty_flag,
                            const char* label);
        static OrderedSystem* FindOrderedSystem(NonTrivialValueArray<OrderedSystem>& list, size_t key);

    public:
        explicit SystemRegistry(ECSCoreContext *ctx = nullptr)
            : context(ctx)
        {
        }

        void SetContext(ECSCoreContext *ctx) { context = ctx; }
        ECSCoreContext *GetContext() const { return context; }

        /// 注册或替换（key = typeid hash）。同 key 替换：先从所有域映射与执行列表摘旧并 Shutdown，
        /// 再让新实例进入映射/元素索引/执行列表并重建依赖；世界 active 时立即 Initialize。
        void AddOrUpdate(size_t key, const std::shared_ptr<System>& system);

        /// 按 key 在所有调度域查找；找不到返回 nullptr
        std::shared_ptr<System> Find(size_t key) const;

        /// 对指定域按依赖/顺序/组/插入序号稳定排序（按需重建）。
        void SortDomain(SystemDomainKey domain);

        /// 指定域的有序视图（不存在时返回空数组，不修改注册表）。
        const NonTrivialValueArray<OrderedSystem> &DomainOrder(const SystemDomainKey domain) const
        {
            static const NonTrivialValueArray<OrderedSystem> empty_order;
            const DomainState *state = FindDomain(domain);
            return state ? state->order : empty_order;
        }

        /// 遍历指定域的有序系统（仅测试/调度消费者使用的可变视图）。
        NonTrivialValueArray<OrderedSystem>& MutableDomainOrder(const SystemDomainKey domain)
        {
            return GetOrCreateDomain(domain).order;
        }

        /// 元素类型索引查找（不插入）；不存在返回 nullptr
        const NonTrivialValueArray<std::shared_ptr<System>>* FindByElementType(const AnsiString& element_type) const
        {
            return systems_by_element_type.GetValuePointerByKey(element_type);
        }

        /// 遍历全部元素类型名（无序；需要有序输出的调用方自行排序）
        template<typename Fn>
        void ForEachElementType(Fn&& fn) const
        {
            for (const auto& pair : systems_by_element_type)
                fn(pair.first);
        }

        /// 绑定元素类型名到通用组键（策略层注册；Core 不解析具体组名）。
        void BindElementTypeToSystemGroup(const AnsiString &element_type, SystemGroupKey group)
        {
            if (element_type.IsEmpty())
                return;

            if (group.IsNone())
            {
                if (const SystemGroupKey *old = element_type_groups.GetValuePointerByKey(element_type))
                {
                    if (NonTrivialValueArray<std::shared_ptr<System>> *snapshot = group_systems.GetValuePointerByKey(old->Value()))
                        snapshot->Clear();
                }
                element_type_groups.DeleteByKey(element_type);
                return;
            }

            element_type_groups[element_type] = group;

            if (NonTrivialValueArray<std::shared_ptr<System>> *snapshot = group_systems.GetValuePointerByKey(group.Value()))
                snapshot->Clear();
        }

        /// 启用/禁用组内所有系统：有快照走快照，否则从元素索引重建
        void SetGroupEnabled(SystemGroupKey group, bool enabled);

        /// 清空按组系统快照
        void ClearGroupSnapshots()
        {
            group_systems.Clear();
        }

        void AddGroupActivity(SystemGroupKey group) { group_activity.Add(group); }
        bool RemoveGroupActivity(SystemGroupKey group) { return group_activity.Remove(group); }

        bool IsSystemGroupInstalled(SystemGroupKey group) const
        {
            return !group.IsNone() && group_activity.IsInstalled(group);
        }

        void MarkSystemGroupInstalled(SystemGroupKey group)
        {
            if (!group.IsNone())
                group_activity.MarkInstalled(group);
        }

        void ResetComponentDrivenGroups()
        {
            group_activity.Reset();
            ClearGroupSnapshots();
        }

        /// 清所有域的系统映射与执行列表（系统共享引用在此释放；元素索引/快照仍持引用）
        void ClearRegistrations()
        {
            for (auto &pair : domains)
            {
                pair.second.systems.Clear();
                pair.second.order.Clear();
            }
        }

        void ClearElementIndex() { systems_by_element_type.Clear(); }
        void ClearDependencies() { schedule.ClearDependencies(); }

        /// Visit every registered system instance once, default domain first (then other domains)
        /// and unordered-map order within each domain, including disabled systems. Used by layer
        /// extensions without exposing backend capabilities in Core.
        template<typename Fn>
        void ForEachRegisteredSystem(Fn &&fn)
        {
            if (const DomainState *default_domain = FindDomain(kDefaultSystemDomain))
            {
                for (auto &entry : default_domain->systems)
                    if (entry.second)
                        fn(entry.second.get());
            }

            for (auto &pair : domains)
            {
                if (pair.first == kDefaultSystemDomain.Value())
                    continue;
                for (auto &entry : pair.second.systems)
                    if (entry.second)
                        fn(entry.second.get());
            }
        }

        /// Shutdown 的 active 路径：按域（默认域优先）排序 → 逐域条目 Shutdown 并清列表 →
        /// 清所有域映射。不清元素索引/依赖/快照（与旧世界 Shutdown 行为一致）。
        void ShutdownSystems();
    };
}
