#include<hgl/render/vulkan/SyncObjectLedger.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    AnsiString SyncObjectLedger::CloseReport::ToString() const
    {
        AnsiString result("sync objects left: fences=");

        result += AnsiString::numberOf(fences_left);
        result += AnsiString(" semaphores=");
        result += AnsiString::numberOf(semaphores_left);
        result += AnsiString(" rejected(in_flight=");
        result += AnsiString::numberOf(rejected_in_flight);
        result += AnsiString(" unproven=");
        result += AnsiString::numberOf(rejected_unproven);
        result += AnsiString(")");

        return result;
    }

    SyncObjectLedger::SyncObjectLedger()
    {
        // 两张表各自一份注册域：同类不同表必须互相不可命中（R1 口径），
        // 与 RenderPass / RenderPassManager 的「每表一域」一致。
        fences.BindDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)));
        semaphores.BindDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)));
    }

    SyncObjectLedger::~SyncObjectLedger() = default;

    SyncFenceHandle SyncObjectLedger::AcquireFence(Fence *fence)
    {
        if (!fence)
            return SyncFenceHandle();

        // 幂等：同一对象重复登记不得换身份（否则「谁是谁」会随登记次数漂移）。
        const SyncFenceHandle existing = fences.FindHandle(fence);

        if (existing.IsValid())
            return existing;

        const SyncFenceHandle handle = fences.Acquire(fence);

        if (handle.IsValid())
        {
            ++stats.registered_fences;
            stats.live_fences = fences.GetStats().live_count;
        }

        return handle;
    }

    SyncSemaphoreHandle SyncObjectLedger::AcquireSemaphore(Semaphore *semaphore)
    {
        if (!semaphore)
            return SyncSemaphoreHandle();

        const SyncSemaphoreHandle existing = semaphores.FindHandle(semaphore);

        if (existing.IsValid())
            return existing;

        const SyncSemaphoreHandle handle = semaphores.Acquire(semaphore);

        if (handle.IsValid())
        {
            ++stats.registered_sems;
            stats.live_semaphores = semaphores.GetStats().live_count;
        }

        return handle;
    }

    SyncRetireVerdict SyncObjectLedger::QueryFence(const SyncFenceHandle &handle) const
    {
        if (!handle.IsValid())
            return SyncRetireVerdict::Stale;

        const Fence *const fence = fences.PeekForDiagnostics(handle);

        if (!fence)
            return SyncRetireVerdict::Stale;

        // 只信驱动：`vkGetFenceStatus` 回答「已 signal 吗」，不依赖任何本地簿记。
        // VK_SUCCESS = 已 signal（可销毁）；VK_NOT_READY = 仍在飞；其余（设备丢失等）
        // 一律按「未证明」处理 —— 在无法判定的设备上销毁同步对象只会换一种崩法。
        const VkResult status = fence->GetStatus();

        if (status == VK_SUCCESS)
            return SyncRetireVerdict::Ready;

        if (status == VK_NOT_READY)
            return SyncRetireVerdict::InFlight;

        return SyncRetireVerdict::InFlight;
    }

    SyncRetireVerdict SyncObjectLedger::QuerySemaphore(const SyncSemaphoreHandle &handle,
                                                       const uint64 proven_value,
                                                       const bool externally_proven,
                                                       const bool waiters_drained,
                                                       const bool device_lost_finalized) const
    {
        if (!handle.IsValid())
            return SyncRetireVerdict::Stale;

        const Semaphore *const semaphore = semaphores.PeekForDiagnostics(handle);

        if (!semaphore)
            return SyncRetireVerdict::Stale;

        // 完成证据（已 WaitIdle）：比计数更强，直接放行。
        if (externally_proven)
            return SyncRetireVerdict::Ready;

        // 终结证据（设备丢失）：命令已被终结、不可能再完成。这是**另一种**结论，
        // 与"正常静默"分开传入，避免把设备丢失当成一次成功的完成证明。
        if (device_lost_finalized)
            return SyncRetireVerdict::Ready;

        if (!semaphore->IsTimeline())
        {
            // 二进制信号量没有可查询计数（Vulkan 不提供）：只能由调用方担保完成。
            // 未担保 ⇒ Unproven（不是 InFlight）：等待也不会自动变好，需要外部证据。
            return SyncRetireVerdict::Unproven;
        }

        // R1-b：计数只说明「信号已发生」，**不**说明「等待它的提交已结束」。
        // 上传 lane 会被主帧提交等待，计数到达时等待方可能仍在执行；没有等待者
        // 收敛担保就不判 Ready（等下去也不会自动变好，因此不是 InFlight）。
        if (!waiters_drained)
            return SyncRetireVerdict::Unproven;

        uint64 current = 0;

        if (semaphore->GetCounterValue(current) != VK_SUCCESS)
            return SyncRetireVerdict::InFlight;

        // 只要求「达到调用方声明的值」：未声明（0）时退化为「至少已到达已提交值」，
        // 即要求 `current >= GetValue()`（GetValue 是最近一次提交成功时记下的信号值）。
        const uint64 required = (proven_value != 0) ? proven_value : semaphore->GetValue();

        return (current >= required) ? SyncRetireVerdict::Ready : SyncRetireVerdict::InFlight;
    }

    bool SyncObjectLedger::RetireFence(const SyncFenceHandle &handle, Fence *&out_fence)
    {
        out_fence = nullptr;

        switch (QueryFence(handle))
        {
            case SyncRetireVerdict::Ready:
                break;

            case SyncRetireVerdict::InFlight:
                ++stats.rejected_in_flight;
                return false;

            case SyncRetireVerdict::Stale:
            default:
                ++stats.rejected_stale;
                return false;
        }

        Fence *payload = nullptr;

        switch (fences.ReleaseSlot(handle, payload))
        {
            case FenceSlotMap::ReleaseResult::Released:
            case FenceSlotMap::ReleaseResult::DeferredUses:
                // DeferredUses：身份已失效，载荷等借用归还后由表交出。本簿不使用借用，
                // 因此该分支实际不会出现；仍按「已受理」处理，绝不重复交出一份。
                out_fence = payload;
                ++stats.retired_fences;
                stats.live_fences = fences.GetStats().live_count;
                return true;

            default:
                ++stats.rejected_stale;
                return false;
        }
    }

    bool SyncObjectLedger::RetireSemaphore(const SyncSemaphoreHandle &handle, Semaphore *&out_semaphore,
                                           const uint64 proven_value, const bool externally_proven,
                                           const bool waiters_drained, const bool device_lost_finalized)
    {
        out_semaphore = nullptr;

        switch (QuerySemaphore(handle, proven_value, externally_proven,
                               waiters_drained, device_lost_finalized))
        {
            case SyncRetireVerdict::Ready:
                break;

            case SyncRetireVerdict::InFlight:
                ++stats.rejected_in_flight;
                return false;

            case SyncRetireVerdict::Unproven:
                ++stats.rejected_unproven;
                return false;

            case SyncRetireVerdict::Stale:
            default:
                ++stats.rejected_stale;
                return false;
        }

        Semaphore *payload = nullptr;

        switch (semaphores.ReleaseSlot(handle, payload))
        {
            case SemaphoreSlotMap::ReleaseResult::Released:
            case SemaphoreSlotMap::ReleaseResult::DeferredUses:
                out_semaphore = payload;
                ++stats.retired_sems;
                stats.live_semaphores = semaphores.GetStats().live_count;
                return true;

            default:
                ++stats.rejected_stale;
                return false;
        }
    }

    uint32 SyncObjectLedger::LiveFenceCount() const
    {
        return static_cast<uint32>(fences.GetStats().live_count);
    }

    uint32 SyncObjectLedger::LiveSemaphoreCount() const
    {
        return static_cast<uint32>(semaphores.GetStats().live_count);
    }

    SyncObjectLedger::CloseReport SyncObjectLedger::Close()
    {
        CloseReport report;

        report.fences_left       = LiveFenceCount();
        report.semaphores_left   = LiveSemaphoreCount();
        report.rejected_in_flight = stats.rejected_in_flight;
        report.rejected_unproven  = stats.rejected_unproven;
        report.ok                = (report.fences_left == 0 && report.semaphores_left == 0);

        // 只让身份失效，**不销毁载荷**：所有权归调用方，且未迁移的持有者仍会自行 delete。
        // 这里若 take-alive 再丢数组，会把「调用方已删」的指针也一并当成自己的责任。
        fences.InvalidateAll();
        semaphores.InvalidateAll();

        stats.live_fences     = 0;
        stats.live_semaphores = 0;

        if (!report.ok)
            MLogWarningF(Vulkan,"[SyncObjectLedger] 关闭时仍有未收敛的同步对象：{}", report.ToString().c_str());

        return report;
    }
}//namespace hgl::render::vulkan
