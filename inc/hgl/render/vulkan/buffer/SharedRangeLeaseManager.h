#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeProofRegistry.h>

namespace hgl::render::vulkan
{
    class ArenaRangePool;
    class Device;

    /**
     * 共享范围租约（sc-lease）。Building/Published 阶段事务方持有本结构
     * （含强句柄，挡证据回收）；Retire 受理后必须丢弃全部副本，台账只留
     * 单调代际号观察收敛 —— 持句柄会挡回收（external_alive）。
     * 若调用方直接丢弃本结构而未调 Retire/Abort，句柄析构会驱动台账状态变化，
     * 下一次 ReclaimConverged 依据台账对账回收对应记录（见管理器契约）。
     * 行区间经 pool->RowCPU(first) 写入；Bind 走 handle（录制时登记逻辑+物理用途）。
     */
    struct SharedRangeLease
    {
        ArenaRangePool   *pool       = nullptr;
        uint32_t          first      = ArenaRangePool::InvalidRowID;
        uint32_t          count      = 0;
        uint64_t          generation = 0;
        SharedRangeHandle handle;

        bool IsValid() const { return pool && generation != 0 && handle.IsValid(); }
    };

    struct SharedRangeLeaseStats
    {
        uint32_t building_leases   = 0;   ///< 构建期（未发布）租约
        uint32_t published_leases  = 0;   ///< 已发布租约（可绑定）
        uint32_t retiring_leases   = 0;   ///< 已关闸，等真实提交证据收敛
        uint32_t quarantined_leases = 0;  ///< 证据 Unknown/覆盖丢失 ⇒ 永不复用
        uint64_t acquisitions      = 0;
        uint64_t acquisition_failures = 0;
        uint64_t exhausted_requests = 0;  ///< 空间耗尽拒绝（区分碎片/总量不足）
        uint64_t publishes         = 0;
        uint64_t publish_failures  = 0;
        uint64_t aborts            = 0;   ///< 未暴露构建期整段回滚
        uint64_t retires           = 0;   ///< 关闸受理数
        uint64_t recycled_leases   = 0;   ///< NotFound 确证后归还的租约数
        uint64_t recycled_rows     = 0;
        uint64_t quarantined_rows  = 0;   ///< 隔离行累计（永不复用，仅终局归还）
        uint64_t pump_reclaimed_rows = 0; ///< 最近一次 ReclaimConverged 归还行数
        uint64_t forced_finalize_rows = 0;///< 终局（已证明静默）强制归还行数
    };

    /**
     * 设备级共享范围租约管理器（sc-lease）。
     *
     * 组合「连续区间分配（ArenaRangePool）+ 提交证据台账（SharedRangeProofRegistry）」：
     *  - Acquire：先整段分配连续行区间（未暴露），再登记证明台账构建期条目并回读
     *    单调代际号；任何一步失败整段回滚（ReleaseRangeProven），不产生部分状态。
     *  - Publish：CommitRange + 台账 Publish（发放逻辑身份）；失败自动 Abort 回滚。
     *  - Abort：仅限从未暴露（未 Publish）的构建期租约，整段原子归还。
     *  - Retire：按代际关闸并丢弃句柄；此后条目只由真实用途证据收敛。
     *  - ReclaimConverged：台账 Collect 之后调用；先按台账状态对账租约记录
     *    （句柄被直接丢弃时的隐式退休/隐式回滚），再回收已确证收敛的区间：
     *    QueryState==NotFound ⇒ ReleaseRangeProven 归还连续空间。Quarantined ⇒
     *    永不复用、计数上报。预算含 active+building+retiring；耗尽时 Acquire
     *    失败并给出 requested/available/retire_pressure 诊断，等待回收后重试
     *    —— 不原地覆盖、不忙等、不提前回收。
     *  - Finalize：仅在设备静默已证明（或设备丢失终局）后调用，强制归还全部
     *    台账区间（含隔离区）。设备丢失时不再触碰宿主映射（跳过清零）。
     *
     * 管理器不拥有池与台账；跨世界回收泵由 GraphicsContext 驱动。
     */
    class SharedRangeLeaseManager
    {
        struct PoolRecord
        {
            ArenaRangePool  *pool = nullptr;
            ResourceIdentity physical_identity;
            VkBuffer         vk_buffer = VK_NULL_HANDLE;
            uint64_t         gpu_base  = 0;
            uint32_t         row_bytes = 0;
            bool             coverage_declared = false;
        };

        struct LeaseRecord
        {
            bool     used = false;
            uint32_t pool_index = 0;
            uint32_t first = 0;
            uint32_t count = 0;
            uint64_t generation = 0;
            bool     published = false;
            bool     retiring  = false;
            bool     quarantined = false;
        };

        Device                    *device_ = nullptr;
        SharedRangeProofRegistry  *proof_  = nullptr;
        bool                       closing_ = false;
        bool                       finalized_ = false;
        ValueArray<PoolRecord>     pools_;
        ValueArray<LeaseRecord>    leases_;
        SharedRangeLeaseStats      stats_;

        LeaseRecord *FindLease(uint64_t generation);
        bool RollbackLease(LeaseRecord &lease, bool clear_bytes);

    public:
        SharedRangeLeaseManager() = default;

        SharedRangeLeaseManager(const SharedRangeLeaseManager &) = delete;
        SharedRangeLeaseManager &operator=(const SharedRangeLeaseManager &) = delete;

        bool Init(Device *device, SharedRangeProofRegistry *proof);
        bool IsReady() const { return proof_ != nullptr && !finalized_; }

        /// 登记一个连续区间池（池须已 Create 就绪）。物理身份完整覆盖由本管理器声明。
        bool RegisterPool(ArenaRangePool *pool, const AnsiString &debug_name);

        /// 整段分配 + 构建期登记。失败返回无效租约；耗尽时日志给出碎片/压力诊断。
        SharedRangeLease Acquire(ArenaRangePool *pool, uint32_t count, const AnsiString &debug_name);
        /// 发布（CommitRange + 逻辑身份发放）。失败自动整段回滚。
        bool Publish(SharedRangeLease &lease);
        /// 未暴露构建期回滚（幂等失败：已发布/已退休返回 false）。
        bool Abort(SharedRangeLease &lease);
        /// 关闸受理：丢弃句柄、转纯代际追踪；收敛由 ReclaimConverged 回收。
        bool Retire(SharedRangeLease &lease);

        /// 台账 Collect 之后回收一次：先对账（句柄直接丢弃 ⇒ 隐式退休/隐式回滚），
        /// 再回收 NotFound 确证收敛的区间；隔离 ⇒ 永不复用。返回本次归还行数。
        /// 不得在未先推进台账 Collect 前调用（否则可能把已投放用途的隐式退休
        /// 误判为可立即回收；台账状态是唯一判据）。
        uint32_t ReclaimConverged();

        void BeginClose();
        bool IsClosing() const { return closing_; }
        /// 台账中仍未归还的租约数（关闭阻塞诊断）。
        uint32_t GetOutstandingCount() const;
        /// 终局强制归还（设备静默已证明/设备丢失）。device_lost 时跳过宿主清零。
        void Finalize(bool device_lost);

        SharedRangeLeaseStats GetStats() const;
    };
}//namespace hgl::render::vulkan