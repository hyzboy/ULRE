#pragma once

/**
 * ResourceRetireBook —— 可靠待退休请求（薄外观）。
 *
 * 记录表、闭入快照、图关闭票据与泵动顺序的**唯一实现**已收敛到
 * `hgl::ResourceLifecycleCore<Tag>`（`inc/hgl/core/ResourceLifecycleCore.h`）。
 * 本文件只保留通用的公开名与孤儿责任语义，供字体等非 Buffer 资源使用。
 *
 * 受理 = 记录已可靠保存 + 该身份进入 Closing（禁止新持有者与新依赖）
 * 释放 = 执行器在依赖解除且证据到位后恰好成功一次
 *
 * `reservation` 表示调用方随责任转入一份台账容量凭据；记录被真正移除时归还，
 * 簿先析构时由台账消费。重复受理时若已有记录持有**不同**凭据，说明同一责任
 * 出现两个承接者 —— 按冲突处理，不静默丢弃任何一份。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceLifecycleCore.h>

namespace hgl
{
    /// 受理结论（与统一协调器同一份定义）。
    using RetireAcceptStatus = LifecycleAccept;

    /// 执行结论（与统一协调器同一份定义）。
    using RetireExecuteStatus = LifecycleExecute;

    inline const char * GetRetireAcceptStatusName(const RetireAcceptStatus status) noexcept
    {
        return GetLifecycleAcceptName(status);
    }

    inline const char * GetRetireExecuteStatusName(const RetireExecuteStatus status) noexcept
    {
        return GetLifecycleExecuteName(status);
    }

    /// 单条泵动结果（供诊断）。
    enum class RetireAdvanceStatus : uint8
    {
        WaitingDependents = 0,   ///< 仍有依赖者/租约
        WaitingEvidence,         ///< 依赖已清，执行器仍缺证据
        Retired,                 ///< 本次恰好执行一次
        RejectedStale,           ///< 身份已消亡，记录已移除
    };

    /**
     * 待退休记录簿（薄外观）。
     *
     * 执行器用函数指针 + `void *` 上下文：不引入 `std::function`，也不把管理器
     * 类型固化进基础组件。执行器必须在当前帧取得真实凭据，并显式返回
     * `Retired / Waiting / RejectedStale`，不能用布尔值压平「仍缺证据」。
     */
    template<typename Tag>
    class ResourceRetireBook : public ResourceLifecycleCore<Tag>
    {
    public:

        using Base      = ResourceLifecycleCore<Tag>;
        using Handle    = ResourceHandle<Tag>;
        using ExecuteFn = typename Base::ExecuteFn;
        using Driver    = typename Base::Driver;

        static constexpr uint32 kDefaultCapacity = Base::kDefaultCapacity;

        struct Stats
        {
            uint32 pending            = 0;   ///< 当前待退休记录数
            uint32 peak_pending       = 0;
            uint32 waiting_dependents = 0;   ///< 最近一次泵动中因依赖阻塞的记录数
            uint32 waiting_evidence   = 0;   ///< 最近一次泵动中因证据不足保留的记录数
            uint32 waiting_unknown    = 0;   ///< 无法判定依赖（未绑定图/快照失效）而保留的记录数
            uint64 accepted           = 0;
            uint64 already_pending    = 0;
            uint64 context_conflicts  = 0;   ///< 同一身份不同 user/owner 的冲突次数
            uint64 rejected_invalid   = 0;
            uint64 rejected_capacity  = 0;
            uint64 executed           = 0;
            uint64 stale_removed      = 0;
            uint64 pump_rounds        = 0;
        };

        struct Record
        {
            Handle handle;
            void  *user = nullptr;
        };

        ResourceRetireBook() = default;

        explicit ResourceRetireBook(ResourceDependencyGraph &graph)
        {
            Bind(graph);
        }

        ~ResourceRetireBook()
        {
            // 只在能证明图仍在世时清账：图先亡时无法撤销准入，保留关闭即 fail-closed。
            if (this->GraphProvenAlive())
                this->Clear();
        }

        ResourceRetireBook(const ResourceRetireBook &) = delete;
        ResourceRetireBook &operator=(const ResourceRetireBook &) = delete;

        /// 绑定依赖图（兼容入口）。
        bool Bind(ResourceDependencyGraph &dependency_graph) noexcept
        {
            return Base::Bind(dependency_graph);
        }

        /// 绑定管理域（兼容入口）。
        bool BindDomain(const uint64 domain) noexcept
        {
            return Base::BindDomain(domain);
        }

        /// 泵动全部待退休记录（每条最多处理一次），返回本次真正执行成功的条数。
        uint32 Pump(void *owner, ExecuteFn execute)
        {
            if (!execute)
                return 0;

            Driver driver;
            driver.owner   = owner;
            driver.execute = execute;

            return Base::Pump(driver).retired;
        }

        /// 诊断：记录表指针（仅拥有者线程、无并发写时可用；见核心类说明）。
        using Entry = typename Base::Entry;

        const ValueArray<Entry> *GetRecords() const noexcept
        {
            return this->GetEntriesForDiagnostics();
        }

        Stats GetStats() const noexcept
        {
            const LifecycleStats core = this->GetCoreStats();

            Stats snapshot;

            snapshot.pending            = core.pending;
            snapshot.peak_pending       = core.peak_pending;
            snapshot.waiting_dependents = core.waiting_dependents;
            snapshot.waiting_evidence   = core.waiting_evidence;
            snapshot.waiting_unknown    = core.waiting_unknown;
            snapshot.accepted           = core.accepted;
            snapshot.already_pending    = core.already_pending;
            snapshot.context_conflicts  = core.context_conflicts;
            snapshot.rejected_invalid   = core.rejected_invalid;
            snapshot.rejected_capacity  = core.rejected_capacity;
            snapshot.executed           = core.retired;
            snapshot.stale_removed      = core.stale_removed;
            snapshot.pump_rounds        = core.pump_rounds;

            return snapshot;
        }
    };
}//namespace hgl
