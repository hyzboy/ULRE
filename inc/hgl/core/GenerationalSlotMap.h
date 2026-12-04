#pragma once

/**
 * GenerationalSlotMap —— 代际槽位表：`ResourceHandle` 的**唯一**安全解析后端。
 *
 * 职责刻意做窄（不掺业务、不碰 GPU、不做延迟释放）：
 *   Acquire  分配槽位并给出句柄（代际 +1）
 *   Resolve  **唯一**的安全解引用入口；任何一项不匹配就返回 nullptr 并计数
 *   Release  让句柄立即失效并把槽位交回空闲表（载荷由调用方处置）
 *   设备代际失效 / 统计快照
 *
 * 为什么 Release 返回载荷，而不是自己 delete：
 * 资源可能仍被上一帧已提交但未完成的 GPU 命令引用。立即析构就是 UAF。
 * 本类型只负责「CPU 侧身份失效」，把「物理回收」留给延迟退役队列（P3-1），
 * 由 `GpuSubmissionToken` 的完成证明决定何时真正释放。
 *
 * 线程契约：**主线程**。渲染侧所有句柄分配/释放都在主线程录制阶段；跨线程读
 * 由遥测快照（P4-1）在帧边界取副本完成。本类型不加锁，避免给热路径塞锁。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`；诊断用 `<hgl/log/Log.h>` 由调用方决定，
 * 本头文件不主动打印（避免在头里拖入日志依赖）。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    template<typename Tag, typename Payload>
    class GenerationalSlotMap
    {
    public:

        using Handle = ResourceHandle<Tag>;

        /// 只读统计快照（供 `ResourceTelemetryLedger` 采集，见 P4-1）
        struct Stats
        {
            uint32 slot_count            = 0;  ///< 已分配的槽位数（含空闲）
            uint32 live_count            = 0;  ///< 当前存活槽位
            uint32 free_count            = 0;  ///< 空闲槽位
            uint64 total_acquired        = 0;  ///< 历史 Acquire 次数
            uint64 total_released        = 0;  ///< 历史 Release 次数
            uint64 stale_resolve_count   = 0;  ///< Resolve 失败次数（代际/存活/类型失配）
            uint64 generation_wrap_count = 0;  ///< 单槽代际回绕次数（20 位）
            uint64 reject_count          = 0;  ///< Acquire/Release 的非法参数被拒次数
        };

    private:

        struct Slot
        {
            Payload *payload   = nullptr;
            uint32   generation= 0;
            bool     alive     = false;
        };

        ValueArray<Slot>    slots;
        ValueArray<uint32>  free_indices;

        uint32 device_generation = 0;

        /// `mutable`：失配拦截计数必须在**只读查询**（`const Resolve`）里也能累加 ——
        /// 探头本身不应改变资源状态，但"被拦下多少次"是必须可见的事实。
        mutable Stats  stats;

    public:

        GenerationalSlotMap() = default;

    public:

        /// 设备重建 / 丢卡：全部既有句柄立即失效（新句柄带新设备代际）。
        void SetDeviceGeneration(const uint32 generation) noexcept
        {
            device_generation = (generation & Handle::DeviceGenerationMask);
        }

        uint32 GetDeviceGeneration() const noexcept { return device_generation; }

        /// 设备代际 +1（仍是同一进程内的表，但所有旧句柄失效）。
        void AdvanceDeviceGeneration() noexcept
        {
            SetDeviceGeneration(device_generation + 1u);
        }

        /**
         * 分配槽位。`payload` 不得为空；重复探测到空载荷时返回无效句柄并计数。
         * 代际在**分配时** +1：释放后尚未复用期间 `alive == false` 已使旧句柄失效，
         * 复用时代际再变一次，确保「释放后旧句柄」与「复用后旧句柄」都不会命中新对象。
         */
        Handle Acquire(Payload *payload)
        {
            if (!payload)
            {
                ++stats.reject_count;
                return Handle();
            }

            uint32 index;

            if (!free_indices.IsEmpty())
            {
                const int last = free_indices.GetCount() - 1;
                index = free_indices[last];
                free_indices.Delete(last);
            }
            else
            {
                const int count = slots.GetCount();

                if (static_cast<uint32>(count) >= Handle::MaxSlotCount)
                {
                    // 不静默回绕：超限必须由调用方显式分片。
                    ++stats.reject_count;
                    return Handle();
                }

                index = static_cast<uint32>(count);

                if (!slots.Resize(count + 1))
                {
                    ++stats.reject_count;
                    return Handle();
                }
            }

            Slot &slot = slots[static_cast<int>(index)];

            // 20 位代际；回绕是**可观测事实**，计数而不是假装不会发生。
            const uint32 next = (slot.generation + 1u) & Handle::GenerationMask;
            if (next == 0u && slot.generation != 0u)
                ++stats.generation_wrap_count;

            slot.generation = next;
            slot.payload    = payload;
            slot.alive      = true;

            ++stats.live_count;
            ++stats.total_acquired;

            return Handle::Make(index, slot.generation, device_generation);
        }

        /**
         * **唯一**安全解引用入口。全部条件满足才返回指针：
         * 句柄有效 && 类型匹配 && 索引在界内 && 槽存活 && 代际一致 && 设备代际一致。
         * 任一不满足 ⇒ nullptr（并计一次 stale_resolve）。
         */
        Payload *Resolve(const Handle handle)
        {
            const Payload *resolved = static_cast<const GenerationalSlotMap *>(this)->Resolve(handle);
            return const_cast<Payload *>(resolved);
        }

        const Payload *Resolve(const Handle handle) const
        {
            if (!ResolveSlot(handle))
            {
                ++stats.stale_resolve_count;
                return nullptr;
            }

            return slots[static_cast<int>(handle.Index())].payload;
        }

        /// 不增加 stale 计数的探测（用于「预期可能已失效」的查询，如每帧剔除）。
        bool IsAlive(const Handle handle) const noexcept
        {
            return ResolveSlot(handle) != nullptr;
        }

        /**
         * 让句柄立即失效，把槽位交回空闲表，并**交出载荷所有权**给调用方。
         * 载荷不会在这里析构 —— 物理回收由延迟退役队列按 GPU 完成证明决定。
         *
         * 返回 nullptr 表示句柄已失效（重复释放 / 陈旧句柄），此时不改变任何槽位。
         */
        Payload *Release(const Handle handle)
        {
            Slot *slot = ResolveSlot(handle);
            if (!slot)
            {
                ++stats.reject_count;
                return nullptr;
            }

            Payload *payload = slot->payload;

            slot->alive   = false;
            slot->payload = nullptr;

            free_indices.Add(handle.Index());

            --stats.live_count;
            ++stats.total_released;

            return payload;
        }

        Stats GetStats() const noexcept
        {
            Stats snapshot = stats;
            snapshot.slot_count = static_cast<uint32>(slots.GetCount());
            snapshot.free_count = static_cast<uint32>(free_indices.GetCount());
            return snapshot;
        }

        /**
         * 由载荷反查句柄（用于「把已有裸指针语义的调用点迁到句柄」时的一次性转换）。
         *
         * 线性扫描：调用点都是创建期/装配期（规模几十到几百），不在每帧热路径。
         * 找不到返回到无效句柄 —— 不做猜测。
         */
        Handle FindHandle(const Payload *payload) const noexcept
        {
            if (!payload)
                return Handle();

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];
                if (slot.alive && slot.payload == payload)
                    return Handle::Make(static_cast<uint32>(i), slot.generation, device_generation);
            }

            return Handle();
        }

        /**
         * 按谓词查找存活槽位（线性）。给「行号 → 句柄」这类反向映射用：
         * 调用点都在创建/装配期，不在每帧热路径。
         */
        template<typename Predicate>
        Handle FindIf(Predicate &&pred) const noexcept
        {
            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];
                if (!slot.alive || !slot.payload)
                    continue;

                if (pred(*slot.payload))
                    return Handle::Make(static_cast<uint32>(i), slot.generation, device_generation);
            }

            return Handle();
        }

        /**
         * 让**全部**句柄立即失效（关闭 / 设备重建）。不交出载荷：调用方按自己的
         * 销毁顺序处置（`TextureAssetTable::ReleaseAll` 就是「先失效、后 delete」）。
         *
         * 统计按「释放」累加，因为从调用方视角这些引用确实终止了。
         */
        void InvalidateAll() noexcept
        {
            for (int i = 0; i < slots.GetCount(); ++i)
            {
                Slot &slot = slots[i];
                if (!slot.alive)
                    continue;

                // 不变量：alive == false 的槽位必然已在 free_indices 里 ⇒ 这里不会重复入表。
                slot.alive   = false;
                slot.payload = nullptr;

                free_indices.Add(static_cast<uint32>(i));

                if (stats.live_count > 0)
                    --stats.live_count;

                ++stats.total_released;
            }
        }

        /// 槽位表的原始容量（供遥测展示；不等于存活数）
        uint32 Capacity() const noexcept { return static_cast<uint32>(slots.GetCount()); }

        /// 仅供关闭流程：清空表并把全部存活载荷交给调用方（按编号顺序）。
        /// 不析构载荷，不重置统计（关闭期统计需要保留）。
        void TakeAllAlive(ValueArray<Payload *> &out) const
        {
            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];
                if (slot.alive && slot.payload)
                    out.Add(slot.payload);
            }
        }

    private:

        Slot *ResolveSlot(const Handle handle) noexcept
        {
            if (!handle.IsValid() || !handle.IsKindOfTag())
                return nullptr;

            if (handle.DeviceGeneration() != device_generation)
                return nullptr;

            const uint32 index = handle.Index();
            if (static_cast<int>(index) >= slots.GetCount())
                return nullptr;

            Slot *slot = &slots[static_cast<int>(index)];

            if (!slot->alive || !slot->payload)
                return nullptr;

            if (slot->generation != handle.Generation())
                return nullptr;

            return slot;
        }

        const Slot *ResolveSlot(const Handle handle) const noexcept
        {
            return const_cast<GenerationalSlotMap *>(this)->ResolveSlot(handle);
        }
    };
}//namespace hgl
