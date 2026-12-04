#pragma once

/**
 * ResourceRegistryTransaction —— 注册表登记的事务化边界（rh2-registry-commit）。
 *
 * 一次「创建并登记资源」包含多个可失败的准备步骤：名字索引容量、槽表空闲槽、
 * 依赖边容量。旧实现按顺序逐个调用，中途失败就留下半个对象：名字已占、句柄已发、
 * 边已加，却没有完整资源。
 *
 * 本类型把顺序固定成：
 *
 *   Prepare（全部可失败点都在这里，失败即逆序回滚，不留名字/槽/边）
 *     ① 名字索引（含在途同名）
 *     ② 槽位索引 + 控制块 + 代际 + 拥有授权/设备准入
 *     ③ 全部依赖边的合法性/策略/成环预检 + 容量预留
 *   Commit（不分配，只把已预留的槽、边、名字接上）
 *     ① 槽位 → ② 依赖边 → ③ 名字
 *
 * 约束：
 *   · 同一名字重复 Prepare 被拒（**在途预留也算占用**，不会产生两份拥有关系）；
 *   · 取消/回滚必须让名字、槽位预留与边容量全部归还；
 *   · Commit 不调用任何可能抛异常的容器写入（容量已预留），也不做准入判断；
 *     唯一例外是 Prepare 与 Commit 之间域被关闭/设备换代 —— 那是生命周期否决，
 *     此时就地取消并返回无效句柄，同样不留残留。
 *
 * 尚未确立命名策略的注册表走 `PrepareUnnamed`：两阶段保证完全一致，只是不占名字
 * 索引。命名策略与其余类型的接入由 R4 的 owner 步骤决定。
 *
 * 本类型不持有载荷所有权：载荷由 `ManagedResource` 等拥有者保管，Prepare 失败时
 * 拥有权原样留在调用方。
 */

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/type/String.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/CoreType.h>

namespace hgl
{
    /// 登记准备阶段的失败原因。
    enum class RegistryPrepareResult : uint8
    {
        Ok = 0,
        InvalidArgument,     ///< 空名字 / 空载荷 / 已提交
        DuplicateName,       ///< 名字已被占用
        NameCapacity,        ///< 名字索引容量不足
        SlotCapacity,        ///< 槽表空闲槽/推迟表容量不足
        EdgeCapacity,        ///< 依赖边容量不足（含图已关闭）
        NotAdmitted,         ///< 拥有授权已失效 / 设备代际不符：本次不可登记
    };

    /**
     * 名字 → 资源身份 的索引。名字由本索引复制保存，不引用调用方缓冲区。
     *
     * 容量有限且可注入失败，用于验证「准备失败不留名字」。
     */
    class ResourceNameDirectory
    {
    public:

        struct NameEntry
        {
            AnsiString name;
            ResourceRef ref;
            bool       used    = false;   ///< 已提交、对 Find 可见
            bool       pending = false;   ///< 已预留、尚未提交
        };

    private:

        ManagedArray<NameEntry> entries;
        bool                    inject_capacity_failure = false;

    public:

        ResourceNameDirectory() = default;
        ~ResourceNameDirectory() { entries.Clear(); }

        ResourceNameDirectory(const ResourceNameDirectory &) = delete;
        ResourceNameDirectory &operator=(const ResourceNameDirectory &) = delete;

        /// 测试专用：让下一次 Reserve 因容量失败。
        void SetCapacityFailureForTesting(const bool enabled) noexcept
        {
            inject_capacity_failure = enabled;
        }

        uint32 Count() const noexcept
        {
            uint32 count = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i] && entries[i]->used)
                    ++count;

            return count;
        }

        bool Find(const char *name, ResourceRef &out) const noexcept
        {
            if (!name || !*name)
                return false;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i] && entries[i]->used && entries[i]->name == name)
                {
                    out = entries[i]->ref;
                    return true;
                }

            return false;
        }

        /**
         * 预留一个名字槽。成功返回索引，但**不**让名字可见（Find 仍查不到）。
         *
         * 失败原因：名字为空、名字已存在（**含另一笔在途事务已预留的同名**）、
         * 容量不足（可注入）。pending 也算占用，否则两笔事务能各自 Prepare 同名
         * 再各自 Commit，最终一个名字对应两个拥有者。
         */
        RegistryPrepareResult Reserve(const char *name, uint32 &out_index) noexcept
        {
            out_index = 0;

            if (!name || !*name)
                return RegistryPrepareResult::InvalidArgument;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i] && (entries[i]->used || entries[i]->pending)
                    && entries[i]->name == name)
                    return RegistryPrepareResult::DuplicateName;

            if (inject_capacity_failure)
                return RegistryPrepareResult::NameCapacity;

            // 先找已回收的槽位；没有则新建。
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                NameEntry *entry = entries[i];

                if (!entry || entry->used || entry->pending)
                    continue;

                entry->name    = AnsiString(name);
                entry->ref     = ResourceRef();
                entry->pending = true;

                out_index = static_cast<uint32>(i);
                return RegistryPrepareResult::Ok;
            }

            // 托管容器自己分配并登记，避免「裸 new + Add」造成所有权入口分叉。
            NameEntry *entry = entries.Create();
            if (!entry)
                return RegistryPrepareResult::NameCapacity;

            entry->name    = AnsiString(name);
            entry->pending = true;

            out_index = static_cast<uint32>(entries.GetCount() - 1);
            return RegistryPrepareResult::Ok;
        }

        /// 提交预留：不分配（名字已在 Reserve 时写入）。重复身份会被拒。
        bool Commit(const uint32 index, const ResourceRef ref) noexcept
        {
            if (static_cast<int>(index) >= entries.GetCount())
                return false;

            NameEntry *entry = entries[static_cast<int>(index)];

            if (!entry || !entry->pending || entry->used || entry->name.IsEmpty())
                return false;

            entry->ref     = ref;
            entry->used    = true;
            entry->pending = false;
            return true;
        }

        /// 取消预留或移除已提交条目。
        void Cancel(const uint32 index) noexcept
        {
            if (static_cast<int>(index) >= entries.GetCount())
                return;

            NameEntry *entry = entries[static_cast<int>(index)];
            if (!entry)
                return;

            entry->name    = AnsiString();
            entry->ref     = ResourceRef();
            entry->used    = false;
            entry->pending = false;
        }

        /// 按名字移除（返回是否移除成功）。
        bool Erase(const char *name) noexcept
        {
            if (!name || !*name)
                return false;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                NameEntry *entry = entries[i];

                if (entry && entry->used && entry->name == name)
                {
                    Cancel(static_cast<uint32>(i));
                    return true;
                }
            }

            return false;
        }
    };

    /**
     * 一次登记事务：名字 + 槽位/控制块/拥有授权 + 全部依赖边都先预留，再统一提交。
     *
     * Prepare 顺序：名字 → 槽 → 边；任一步失败按**逆序**回滚已做的准备。
     * Commit 顺序：槽 → 边 → 名字，三步都不分配；只有生命周期否决（域关闭/
     * 设备换代）会让它返回无效句柄，此时同样不留残留。
     */
    template<typename Tag, typename Payload>
    class ResourceRegistryTransaction
    {
    public:

        using Map  = GenerationalSlotMap<Tag, Payload>;
        using Handle = ResourceHandle<Tag>;

    private:

        Map *                     slot_map = nullptr;
        ResourceNameDirectory *   names    = nullptr;
        ResourceDependencyGraph * graph    = nullptr;

        typename Map::RegistrationReservation slot_reservation;

        ResourceRef dependent;

        const ResourceDependencySpec *deps = nullptr;
        uint32 dep_count = 0;

        uint32   name_index = 0;
        bool     name_reserved = false;
        bool     slot_reserved = false;
        bool     edges_reserved = false;
        bool     committed = false;

        Payload *payload = nullptr;

    public:

        ResourceRegistryTransaction() = default;

        ResourceRegistryTransaction(const ResourceRegistryTransaction &) = delete;
        ResourceRegistryTransaction &operator=(const ResourceRegistryTransaction &) = delete;

        /**
         * 准备一次具名登记。所有可失败点都在这里；任一失败即回滚已做的准备。
         *
         * @param owned_payload 载荷仍由调用方拥有；本事务不接管，也不销毁。
         * @param dependencies  被依赖方必须已经存活；依赖方身份由本次预留给出。
         */
        RegistryPrepareResult Prepare(Map &map,
                                      ResourceNameDirectory &name_directory,
                                      const char *name,
                                      Payload *owned_payload,
                                      ResourceDependencyGraph *optional_graph = nullptr,
                                      const ResourceDependencySpec *dependencies = nullptr,
                                      const uint32 dependency_count = 0)
        {
            return PrepareInternal(map, &name_directory, name, owned_payload,
                                   optional_graph, dependencies, dependency_count);
        }

        /**
         * 准备一次**无名**登记：供尚未确立命名策略的注册表使用。
         *
         * 槽位/控制块/拥有授权/依赖边的两阶段保证与具名路径完全一致，只是不占
         * 名字索引。命名策略（以及其余类型的接入）由 R4 的 owner 步骤决定 ——
         * 在这里强行给所有注册表套名字目录会改变它们既有的去重与 Clear 语义。
         */
        RegistryPrepareResult PrepareUnnamed(Map &map,
                                             Payload *owned_payload,
                                             ResourceDependencyGraph *optional_graph = nullptr,
                                             const ResourceDependencySpec *dependencies = nullptr,
                                             const uint32 dependency_count = 0)
        {
            return PrepareInternal(map, nullptr, nullptr, owned_payload,
                                   optional_graph, dependencies, dependency_count);
        }

        /// 提交：不分配。返回有效句柄；无效表示顺序错误或生命周期否决（已回滚）。
        Handle Commit()
        {
            if (committed || !slot_map || !slot_reserved)
                return Handle();

            // ① 槽位：唯一可能因生命周期否决而失败的一步，放在最前，
            //    失败时边与名字都还没接上，回滚无需撤销任何东西。
            const Handle handle = slot_map->CommitRegistration(slot_reservation);
            if (!handle.IsValid())
            {
                Abort();
                return Handle();
            }

            // ② 依赖边：容量已在 Prepare 备好，此处不扩容。
            if (edges_reserved && graph)
            {
                if (graph->CommitEdgesForRegistration(dependent, deps, dep_count) < 0)
                {
                    slot_map->Release(handle);
                    Abort();
                    return Handle();
                }
            }

            // ③ 名字：不分配（名字串已在 Reserve 时写入）。
            if (name_reserved && names)
            {
                if (!names->Commit(name_index, ResourceRef::Of(handle)))
                {
                    if (edges_reserved && graph)
                        graph->RemoveAllAsDependent(dependent);

                    slot_map->Release(handle);
                    Abort();
                    return Handle();
                }
            }

            committed = true;
            return handle;
        }

        /// 回滚：名字、槽位预留全部归还；边只是预留过容量，无需撤销。
        void Abort() noexcept
        {
            if (name_reserved && names)
                names->Cancel(name_index);

            if (slot_reserved && slot_map)
                slot_map->CancelRegistration(slot_reservation);

            name_index     = 0;
            name_reserved  = false;
            slot_reserved  = false;
            edges_reserved = false;
            slot_reservation = typename Map::RegistrationReservation();
            dependent      = ResourceRef();
            deps           = nullptr;
            dep_count      = 0;
            slot_map       = nullptr;
            names          = nullptr;
            graph          = nullptr;
            payload        = nullptr;
        }

        bool IsCommitted() const noexcept { return committed; }

        /// 本次预留给出的（尚未提交的）依赖方身份；Prepare 成功后才有意义。
        ResourceRef GetDependentRef() const noexcept { return dependent; }

    private:

        RegistryPrepareResult PrepareInternal(Map &map,
                                              ResourceNameDirectory *name_directory,
                                              const char *name,
                                              Payload *owned_payload,
                                              ResourceDependencyGraph *optional_graph,
                                              const ResourceDependencySpec *dependencies,
                                              const uint32 dependency_count)
        {
            if (committed || !owned_payload)
                return RegistryPrepareResult::InvalidArgument;

            // 名字与名字目录必须成对给出：只给其一属于调用方顺序错误。
            if (name_directory)
            {
                if (!name || !*name)
                    return RegistryPrepareResult::InvalidArgument;
            }
            else if (name)
            {
                return RegistryPrepareResult::InvalidArgument;
            }

            if (dependency_count != 0 && (!optional_graph || !dependencies))
                return RegistryPrepareResult::InvalidArgument;

            // 清理上一次未提交的准备。
            Abort();

            slot_map  = &map;
            names     = name_directory;
            graph     = optional_graph;
            payload   = owned_payload;
            deps      = dependencies;
            dep_count = dependency_count;

            // ① 名字（含在途同名）先占，避免后来者白做槽位预留。
            if (names)
            {
                const RegistryPrepareResult result = names->Reserve(name, name_index);
                if (result != RegistryPrepareResult::Ok)
                {
                    Abort();
                    return result;
                }

                name_reserved = true;
            }

            // ② 槽位 + 控制块 + 代际 + 拥有授权/设备准入：真实占下，提交只翻标志。
            slot_reservation = map.ReserveRegistration(owned_payload);
            if (!slot_reservation.valid)
            {
                const bool vetoed = slot_reservation.admission_failed;
                Abort();
                return vetoed ? RegistryPrepareResult::NotAdmitted
                              : RegistryPrepareResult::SlotCapacity;
            }

            slot_reserved = true;
            dependent = ResourceRef::Of(map.ReservationIdentity(slot_reservation));

            // ③ 全部依赖边：逐条合法性/策略/成环预检 + 一次性容量预留，不产生边。
            if (graph)
            {
                if (!graph->ReserveEdgesForRegistration(dependent, deps, dep_count))
                {
                    Abort();
                    return RegistryPrepareResult::EdgeCapacity;
                }

                edges_reserved = (dep_count != 0);
            }

            return RegistryPrepareResult::Ok;
        }
    };
}//namespace hgl
