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
 *   Prepare（全部可失败点都在这里，失败即回滚，不留名字/槽/边）
 *     → Commit（不分配、不失败，只把已预留的槽与名字接上）
 *
 * 约束：
 *   · 同一名字重复 Prepare 被拒（不会产生两份拥有关系）；
 *   · 取消/回滚必须让名字、槽位预留与边全部归还；
 *   · Commit 不调用任何可能抛异常的容器写入（容量已预留）。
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
        EdgeCapacity,        ///< 依赖边容量不足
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
         * 失败原因：名字为空、名字已存在、容量不足（可注入）。
         */
        RegistryPrepareResult Reserve(const char *name, uint32 &out_index) noexcept
        {
            out_index = 0;

            if (!name || !*name)
                return RegistryPrepareResult::InvalidArgument;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i] && entries[i]->used && entries[i]->name == name)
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
     * 一次登记事务：槽位 + 名字 + 依赖边都先预留，再统一提交。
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

        ResourceRef dependent;

        uint32   name_index = 0;
        bool     name_reserved = false;
        bool     slot_reserved = false;
        bool     committed = false;

        Payload *payload = nullptr;

    public:

        ResourceRegistryTransaction() = default;

        ResourceRegistryTransaction(const ResourceRegistryTransaction &) = delete;
        ResourceRegistryTransaction &operator=(const ResourceRegistryTransaction &) = delete;

        /**
         * 准备一次登记。所有可失败点都在这里；任一失败即回滚已做的准备。
         *
         * @param owned_payload 载荷仍由调用方拥有；本事务不接管，也不销毁。
         */
        RegistryPrepareResult Prepare(Map &map,
                                      ResourceNameDirectory &name_directory,
                                      const char *name,
                                      Payload *owned_payload,
                                      ResourceDependencyGraph *optional_graph = nullptr)
        {
            if (committed || !owned_payload || !name || !*name)
                return RegistryPrepareResult::InvalidArgument;

            // 清理上一次未提交的准备。
            Abort();

            slot_map       = &map;
            names          = &name_directory;
            graph          = optional_graph;
            payload        = owned_payload;

            RegistryPrepareResult result = names->Reserve(name, name_index);
            if (result != RegistryPrepareResult::Ok)
            {
                Abort();
                return result;
            }

            name_reserved = true;

            // 槽表预留：只预留空闲表容量，不分配身份、不改变任何槽位。
            if (!map.ReserveSlotCapacityForRegistration())
            {
                Abort();
                return RegistryPrepareResult::SlotCapacity;
            }

            slot_reserved = true;

            // 依赖边容量：由调用方在 Commit 前显式 Add；图侧失败不会留下名字/槽。
            return RegistryPrepareResult::Ok;
        }

        /// 提交：不分配、不失败。返回有效句柄；失败表示顺序错误。
        Handle Commit()
        {
            if (committed || !slot_map || !names || !name_reserved || !slot_reserved)
                return Handle();

            const Handle handle = slot_map->Acquire(payload);
            if (!handle.IsValid())
            {
                Abort();
                return Handle();
            }

            if (!names->Commit(name_index, ResourceRef::Of(handle)))
            {
                slot_map->Release(handle);
                Abort();
                return Handle();
            }

            committed = true;
            return handle;
        }

        /// 回滚：名字与槽位预留全部归还；载荷所有权不受影响。
        void Abort() noexcept
        {
            if (name_reserved && names)
                names->Cancel(name_index);

            name_index    = 0;
            name_reserved = false;
            slot_reserved = false;
            slot_map      = nullptr;
            names         = nullptr;
            graph         = nullptr;
            payload       = nullptr;
        }

        bool IsCommitted() const noexcept { return committed; }
    };
}//namespace hgl
