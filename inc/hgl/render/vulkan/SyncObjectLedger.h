#pragma once

/**
 * 原生同步对象（`Fence` / `Semaphore`）的托管身份与退役准入（c17-native-sync-objects）。
 *
 * ── 为什么需要这一层 ────────────────────────────────────────────────────────────
 * `VKFence.h` / `VKSemaphore.h` 是纯 RAII 包装：只有 `TrackObject`/`UntrackObject`
 * （**泄漏可见性**），没有身份、没有借用、没有「现在能不能销毁」的判据。
 * 因此在飞提交仍引用某个 fence/semaphore 时销毁它，只能靠「调用方记得先等」
 * 这条**约定**兜住 —— 一旦某条路径忘了等，就是 UAF，而泄漏计数器什么也看不见。
 *
 * 本簿补的正是这三件事：
 *   1. 身份：指针复用后旧身份解析必然失败（代际），悬垂引用可被检测；
 *   2. 判据：`Fence` 问驱动「已 signal 吗」，timeline `Semaphore` 问计数是否到达，
 *      二进制 `Semaphore` 无查询接口 ⇒ 必须由调用方给出完成证明，否则判 `Unproven`；
 *   3. 关闭报告：`Close()` 报出仍未收敛的条目（fail-closed：不替调用方删载荷）。
 *
 * ── 边界（不得越界使用）────────────────────────────────────────────────────────
 * · 本簿**不拥有**载荷：`Retire*` 交出指针，销毁仍由调用方做；
 * · 与 `SyncResourceTag`（`SyncResourceRegistry` 的 CPU 规划身份）**不同**：
 *   那个回答「这是哪一次同步登记」，本簿回答「这个 GPU 对象是谁」；
 * · 未登记的同步对象不受本簿约束 —— 迁移是逐持有者进行的，未迁移者保持接线前行为。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/VKFence.h>
#include <hgl/render/vulkan/VKSemaphore.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    using SyncFenceHandle     = ResourceHandle<FenceTag>;
    using SyncSemaphoreHandle = ResourceHandle<SemaphoreTag>;

    /// 退役准入结论。`Ready` 才允许销毁；其余三者都必须保留载荷。
    enum class SyncRetireVerdict : uint8
    {
        Stale    = 0,   ///< 身份无效/已失效：不是「可以销毁」，而是「问错了对象」
        Ready    = 1,   ///< 完成已证明：允许销毁
        InFlight = 2,   ///< 驱动说仍在飞：必须等待
        Unproven = 3,   ///< 无查询接口且调用方未给出完成证明：必须等待
    };

    inline const char * GetSyncRetireVerdictName(const SyncRetireVerdict verdict) noexcept
    {
        switch (verdict)
        {
            case SyncRetireVerdict::Stale:    return "Stale";
            case SyncRetireVerdict::Ready:    return "Ready";
            case SyncRetireVerdict::InFlight: return "InFlight";
            case SyncRetireVerdict::Unproven: return "Unproven";
        }
        return "Stale";
    }

    struct SyncObjectLedgerStats
    {
        uint32 live_fences       = 0;
        uint32 live_semaphores   = 0;
        uint64 registered_fences = 0;
        uint64 registered_sems   = 0;
        uint64 retired_fences    = 0;
        uint64 retired_sems      = 0;
        uint64 rejected_in_flight = 0;   ///< 驱动说仍在飞而下令销毁的次数
        uint64 rejected_unproven  = 0;   ///< 无查询接口且无完成证明的次数
        uint64 rejected_stale     = 0;   ///< 身份无效/已失效的次数
    };

    /**
     * 原生同步对象的身份表 + 退役准入。
     *
     * 线程契约：与槽表一致 —— 只在持有者线程使用；不提供跨线程登记。
     */
    class SyncObjectLedger
    {
    public:

        struct CloseReport
        {
            uint32 fences_left      = 0;
            uint32 semaphores_left  = 0;
            uint64 rejected_in_flight = 0;
            uint64 rejected_unproven  = 0;
            bool   ok               = true;   ///< 无残留才为 true

            AnsiString ToString() const;
        };

    private:

        using FenceSlotMap     = GenerationalSlotMap<FenceTag,Fence>;
        using SemaphoreSlotMap = GenerationalSlotMap<SemaphoreTag,Semaphore>;

        /// 声明序即析构序：两个槽表互不依赖，顺序无关；但都必须在任何使用之前绑定域。
        FenceSlotMap     fences;
        SemaphoreSlotMap semaphores;

        SyncObjectLedgerStats stats;

        SyncObjectLedger(const SyncObjectLedger &) = delete;
        SyncObjectLedger &operator=(const SyncObjectLedger &) = delete;

    public:

        SyncObjectLedger();
        ~SyncObjectLedger();

        /// 为既有对象发放身份。同一对象重复登记返回同一身份（幂等）。
        SyncFenceHandle     AcquireFence(Fence *fence);
        SyncSemaphoreHandle AcquireSemaphore(Semaphore *semaphore);

        /// 只查询，不改变任何状态。
        SyncRetireVerdict QueryFence(const SyncFenceHandle &handle) const;

        /**
         * @param proven_value      timeline：必须达到的信号值（0 = 只要求「与已提交值一致」）
         * @param externally_proven 调用方担保「已无批次引用它」（如已 `WaitIdle`）。
         *        该担保比计数更强，对二进制与 timeline 一律放行。
         * @param waiters_drained  调用方担保「所有等待该信号量的提交已结束」。
         *        **R1-b**：timeline 计数到达只说明信号已发生，不说明等待方已完成；
         *        没有这份担保一律 `Unproven`（等待不会自动变好）。
         * @param device_lost_finalized 设备已按终结策略处置（命令被终结、不可能再完成）。
         *        这是**终结**证据，与 `externally_proven` 的**完成**证据分开记录，
         *        仅用于设备丢失路径，不得当作正常静默的等价物。
         */
        SyncRetireVerdict QuerySemaphore(const SyncSemaphoreHandle &handle,
                                         uint64 proven_value = 0,
                                         bool externally_proven = false,
                                         bool waiters_drained = false,
                                         bool device_lost_finalized = false) const;

        /**
         * 受理退役：`Ready` 才受理。身份立即失效并交出载荷（含借用推迟路径）。
         *
         * @return false = 未受理，**什么都没变**（身份仍有效、载荷不被交出）
         */
        bool RetireFence(const SyncFenceHandle &handle, Fence *&out_fence);
        bool RetireSemaphore(const SyncSemaphoreHandle &handle, Semaphore *&out_semaphore,
                             uint64 proven_value = 0, bool externally_proven = false,
                             bool waiters_drained = false, bool device_lost_finalized = false);

        const SyncObjectLedgerStats &GetStats() const { return stats; }

        uint32 LiveFenceCount() const;
        uint32 LiveSemaphoreCount() const;

        /// 关闭：报出仍未收敛的条目并让全部身份失效（**不销毁载荷**，所有权归调用方）。
        CloseReport Close();
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
