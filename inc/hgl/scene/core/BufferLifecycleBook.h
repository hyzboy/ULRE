#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * BufferLifecycleBook —— Buffer 托管生命周期的**退休意图权威**（薄外观）。
 *
 * 记录表、闭入快照、图关闭票据、份额/依赖判定与泵动顺序的**唯一实现**已收敛到
 * `hgl::ResourceLifecycleCore<Tag>`（`inc/hgl/core/ResourceLifecycleCore.h`）。
 * 本文件只保留 Buffer 侧的既有公开名，避免各管理器各自复制一套状态机。
 *
 * 语义（不变）：
 *   · `Reserve()` 在任何登记之前预留容量，`Register(handle)` 紧贴提交完成、
 *     在句柄交付给调用方之前建立记录（失败 ⇒ 当场回滚，不交付）；
 *   · `RequestRetirement()` 只改状态，不再分配 —— 业务对象析构时不会因满表丢责任；
 *   · 受理（Closing）立即阻止新份额与新依赖；已有消费者的份额仍可完成并归还；
 *   · `Pump()` 依次检查份额、依赖者，再调用执行器；`Retired`/`Stale` 才移除记录；
 *   · 本类**不拥有载荷、不销毁载荷**，物理销毁仍只由 `ResourceRetirementRing` 执行。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/Smart.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceLifecycleCore.h>

namespace hgl::scene
{
    /// 退休请求的受理结论。`Accepted` 不等于身份失效，更不等于物理销毁。
    using BufferLifecycleAccept = LifecycleAccept;

    /// 执行器结论：`Retired` / `Waiting` / `Stale`（`RejectedStale` 为 `Stale` 别名）。
    using BufferLifecycleExecute = LifecycleExecute;

    /// 一轮泵动的归因。
    using BufferLifecycleReport = LifecycleReport;

    /// 执行器与份额来源（与统一协调器同一份定义）。
    using BufferLifecycleDriver = LifecycleDriver<BufferTag>;

    inline const char *GetBufferLifecycleAcceptName(const BufferLifecycleAccept status) noexcept
    {
        return GetLifecycleAcceptName(status);
    }

    inline const char *GetBufferLifecycleExecuteName(const BufferLifecycleExecute status) noexcept
    {
        return GetLifecycleExecuteName(status);
    }

    /// Buffer 侧累计统计（由统一协调器的累计统计投影，字段与历史保持一致）。
    struct BufferLifecycleStats
    {
        uint64 registered          = 0;
        uint64 accepted            = 0;
        uint64 already_accepted    = 0;
        uint64 rejected            = 0;
        uint64 pumps               = 0;
        uint64 retired             = 0;
        uint64 stale_removed       = 0;
        uint64 waited_shares       = 0;
        uint64 waited_dependencies = 0;
        uint64 waited_unknown      = 0;
        uint64 waited_evidence     = 0;
        uint64 close_marks         = 0;
        uint64 forgotten           = 0;
        uint32 live                = 0;
        uint32 pending             = 0;
        uint32 peak_live           = 0;
    };

    class BufferLifecycleBook : public ResourceLifecycleCore<BufferTag>
    {
    public:

        using Base   = ResourceLifecycleCore<BufferTag>;
        using Handle = ResourceHandle<BufferTag>;

        BufferLifecycleStats GetStats() const noexcept
        {
            const LifecycleStats core = GetCoreStats();

            BufferLifecycleStats out;

            out.registered          = core.registered;
            out.accepted            = core.accepted;
            out.already_accepted    = core.already_pending;
            out.rejected            = core.rejected_invalid + core.rejected_capacity +
                                      core.rejected_other;
            out.pumps               = core.pump_rounds;
            out.retired             = core.retired;
            out.stale_removed       = core.stale_removed;
            out.waited_shares       = core.waited_shares;
            out.waited_dependencies = core.waited_dependencies;
            out.waited_unknown      = core.waited_unknown;
            out.waited_evidence     = core.waited_evidence;
            out.close_marks         = core.close_marks;
            out.forgotten           = core.forgotten;
            out.live                = core.live;
            out.pending             = core.pending;
            out.peak_live           = core.peak_live;

            return out;
        }
    };
}//namespace hgl::scene
