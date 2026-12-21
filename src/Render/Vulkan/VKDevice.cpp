#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKSemaphore.h>
#include<hgl/render/vulkan/VKFence.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKSubmissionFaults.h>
#include<hgl/render/vulkan/VKRenderTargetData.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include "ReadbackRetirement.h"
#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include<hgl/render/vulkan/pipeline/VKPipelineResolver.h>
#include<hgl/render/vulkan/VKObjectName.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemoryPool.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/render/vulkan/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/DebugSnapshotGPU.h>
#include<hgl/render/vulkan/DebugBridgeHook.h>
#endif
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/type/Smart.h>
#include<hgl/time/Time.h>
#include<hgl/utf.h>
#include <algorithm>
#include <functional>
#include <thread>
#include <utility>
#include <cstdint>
#include <unordered_map>
#include <string>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
namespace
{
    std::unordered_map<VkDevice, Device *> g_device_map;

    // 按**值**摘除条目：DestroyDevice 阶段成功后 attr->device 已被清空，
    // 以句柄为键的 erase 会失效并在表里留下指向已析构包装器的假阳性条目
    //（B-2 的活动设备计数与 FromDevice 都依赖本表准确）。
    void EraseDeviceMapEntry(Device *dev)
    {
        for(auto it = g_device_map.begin(); it != g_device_map.end(); )
        {
            if(it->second == dev) it = g_device_map.erase(it);
            else ++it;
        }
    }

    void BuildDebugNames(const AnsiString &name, std::string &buffer_name, std::string &memory_name)
    {
        const std::string base = name.c_str();
        const std::string token = ":Buffer:";

        const size_t pos = base.find(token);
        if (pos != std::string::npos)
        {
            buffer_name = base;
            memory_name = base;
            memory_name.replace(pos, token.size(), ":Memory:");
            return;
        }

        const std::string buffer_suffix = ":Buffer";
        const std::string memory_suffix = ":Memory";
        if (base.size() >= buffer_suffix.size() &&
            base.compare(base.size() - buffer_suffix.size(), buffer_suffix.size(), buffer_suffix) == 0)
        {
            buffer_name = base;
            memory_name = base.substr(0, base.size() - buffer_suffix.size()) + ":Memory";
            return;
        }

        if (base.size() >= memory_suffix.size() &&
            base.compare(base.size() - memory_suffix.size(), memory_suffix.size(), memory_suffix) == 0)
        {
            memory_name = base;
            buffer_name = base.substr(0, base.size() - memory_suffix.size()) + ":Buffer";
            return;
        }

        buffer_name = base + ":Buffer";
        memory_name = base + ":Memory";
    }
}

Device::Device(DeviceRuntimeState *da)
{
    attr=da;

    // 本设备以堆对象拥有属性：引用计数归零时才真正析构（见 ~Device）。
    if(attr)
        attr->MarkHeapOwned();

    if(attr && attr->device)
    {
        g_device_map[attr->device] = this;
        memory_pool = new DeviceMemoryPool(this);
    }
}

Device::~Device()
{
    // R2-C：仍有贡献者挂账 = 依赖树在设备之后才析构（或被关闭失败后泄漏），
    // 它们的 GPU 依赖对象从未被退休。这是 §3.1 次序被违反的事实，必须显式记。
    if(close_contributors.GetCount()>0)
    {
        for(IDeviceCloseContributor *c:close_contributors)
        {
            if(c)
                MLogErrorF(Vulkan,"[CLOSE] contributor still registered at device destruction: {}",
                          c->CloseContributorName());
        }

        MLogErrorF(Vulkan,"[CLOSE] device destroyed before {} dependent tree(s) retired (last status={})",
                  GetCloseContributorCount(),static_cast<int>(close_report_.status));
    }

    // 设备/属性析构兜底：先在门内做一次**非阻塞**排空。仍有 acquire 窗口或
    // 访问租约时，连 attr 本身都不能销毁：调用者可能正持有 attr 的门/索引，
    // 销毁它会让「控制块还活着」变成一句空话（`this` 已经悬垂）。
    // 因此这里整组保留并如实报告，绝不把「只泄漏索引」当成保活。
    const bool use_index_quiescent = (attr==nullptr) || attr->ShutdownUseIndex(0.0);

    if(!use_index_quiescent)
    {
        MLogErrorF(Vulkan,"[CLOSE] Device 析构时用途索引未排空（gen={} leases={} in_flight={}）：保留依赖、tracker、VkDevice 与 DeviceRuntimeState，不做任何部分拆除",
                  static_cast<unsigned long long>(attr?attr->device_generation:0ull),
                  attr->UseIndexAccessCount(),attr->UseIndexInFlightQueries());

        // 包装器本身已经被析构：设备表必须立刻摘掉，否则 FromDevice 会返回
        // 指向已释放包装器的悬垂指针（attr/VkDevice 被刻意保活时尤其危险）。
        // 被保留的 attr 以后若再进 CloseVkObjects，命令池 UntrackObject 会因
        // 找不到 owner 而跳过 —— 只影响泄漏归因，不影响 Vk 调用安全。
        EraseDeviceMapEntry(this);
        return;
    }

    // R2-B：原先写死在析构里的依赖销毁块，改为幂等的关闭阶段（CloseDestroyDependents）。
    // 未经 Close() 就析构的宿主在此被记为错误 —— 析构只作兜底，不承担仲裁
    // （§5 护栏：析构不得作为安全机制；仲裁的唯一入口是 Device::Close()）。
    if(!dependents_destroyed)
    {
        if(!close_report_.IsTerminalSuccess())
        {
            MLogErrorF(Vulkan,"[CLOSE] Device destroyed without a successful Close() (gen={}): dependents and Vk teardown degrade to destructor fallback",
                      static_cast<unsigned long long>(attr?attr->device_generation:0ull));
        }

        DeviceCloseReport dep;
        CloseDestroyDependents(dep);
    }

    // 兜底路径下 FromDevice 在摘表后无法再定位 owner，因此必须在摘表前回收显存池。
    if(memory_pool)
    {
        memory_pool->Shutdown();
        delete memory_pool;
        memory_pool=nullptr;
    }

    // 兜底路径（从未 Close() 就析构）在此摘表；已 Close 成功的设备早在 DestroyDevice
    // 阶段就摘掉了，这里只是幂等地扫一遍。
    EraseDeviceMapEntry(this);

    // 未经 Close() 的设备也必须真正拆除 Vk 上下文：此前只归还属性寿命引用，
    // 而 `ReleaseLifetime` 在 `vk_closed==false` 时拒绝析构，结果 tracker、
    // VkDevice 与属性全部泄漏。这里在**本线程**（设备所有者线程，Vk 调用的
    // 合法线程）做一次非阻塞兜底拆除；仍有人持租约/在飞查询时会整体保留。
    if(!attr->vk_closed)
    {
        DeviceCloseReport fallback;

        if(!attr->CloseVkObjects(fallback,true,0.0))
            MLogErrorF(Vulkan,"[CLOSE] Device 析构兜底拆除未完成（gen={}）：{}",
                      static_cast<unsigned long long>(attr->device_generation),
                      fallback.reason.IsEmpty()?"unknown":fallback.reason.c_str());
    }

    // 在设备销毁前，输出所有未销毁的对象以检测泄漏
    LogInfoF("\n=== Device Destructor Called ===");

    DumpTrackedObjects();

    LogInfoF("=== End Device Destructor ===");

    // 归还主人引用：仍有 `DeviceRuntimeLease` 令牌时属性对象继续存活（Vk 上下文
    // 已在关闭阶段拆除），最后一个令牌归还时才析构。这样「读到门指针、尚未进入
    // 索引准入」的访问者不会踩到已释放的属性对象。
    if(attr)
    {
        DeviceRuntimeState *const releasing=attr;
        attr=nullptr;
        releasing->ReleaseLifetime();
    }
}

Device *Device::FromDevice(VkDevice device)
{
    auto it = g_device_map.find(device);
    return it == g_device_map.end() ? nullptr : it->second;
}

/* B-2（R2-F）：活动设备枚举。与 FromDevice 读同一张无锁映射表，故同样只在主线程调用
 * （设备创建/销毁与 Close 都在主线程）。用途是把「有宿主没走完仲裁」变成可断言的事实，
 * 而不是靠「大家都记得调 Close」的约定。 */
uint32_t Device::GetLiveDeviceCount()
{
    return static_cast<uint32_t>(g_device_map.size());
}

uint32_t Device::CountUnclosedLiveDevices()
{
    uint32_t unclosed = 0;
    for(auto &kv:g_device_map)
    {
        if(kv.second && !kv.second->IsDeviceClosed())
            ++unclosed;
    }

    return unclosed;
}

uint32_t Device::ReportUnclosedLiveDevices(const char *tag)
{
    uint32_t unclosed = 0;
    for(auto &kv:g_device_map)
    {
        Device *dev = kv.second;
        if(!dev || dev->IsDeviceClosed()) continue;

        ++unclosed;
        MLogErrorF(Vulkan,"[CLOSE] live device never reached a terminal Close (caller={}): vk={} gen={} {}",
                  tag?tag:"?",
                  static_cast<unsigned long long>((uint64_t)(size_t)kv.first),
                  static_cast<unsigned long long>(dev->attr?dev->attr->device_generation:0ull),
                  dev->GetCloseReport().ToString().c_str());
    }

    if(unclosed==0)
        MLogInfoF(Vulkan,"[CLOSE] no unclosed live device (caller={})", tag?tag:"?");

    return unclosed;
}

/* ══ R2-B：设备关闭仲裁（方案 A §4.4 / §4.6）══════════════════════════════
 *
 * 阶段实现只负责「做一件事并如实上报」；顺序、重试、判定与终态归属全部由
 * RunDeviceCloseStateMachine() 决定（见 VKDeviceClose.cpp）。
 * 任何 Vk 拆除动作都位于 DestroyDevice 阶段之后，闸门未过时一次都不会发生。
 */
namespace
{
    /// 把仲裁器需要的动作转调回 Device 的真实设备实现。
    class VulkanDeviceCloseHooks final : public IDeviceCloseHooks
    {
        Device *dev;

    public:

        explicit VulkanDeviceCloseHooks(Device *d):dev(d) {}

        bool StopAdmissions     (DeviceCloseReport &io) override { return dev->CloseStopAdmissions(io); }
        bool StopProducers      (DeviceCloseReport &io) override { return dev->CloseStopProducers(io); }
        bool ResolveRecorded    (DeviceCloseReport &io) override { return dev->CloseResolveRecorded(io); }
        bool DrainSubmitted     (const DeviceClosePolicy &p,DeviceCloseReport &io) override
                                 { return dev->CloseDrainSubmitted(p,io); }
        bool DrainSubmitAdmissions(const DeviceClosePolicy &p,DeviceCloseReport &io) override
                                 { return dev->CloseDrainSubmitAdmissions(p,io); }
        bool Quiesce            (DeviceCloseReport &io) override { return dev->CloseQuiesce(io); }
        bool RetireResources    (DeviceCloseReport &io) override { return dev->CloseRetireResources(io); }
        bool CloseDomains       (DeviceCloseReport &io) override { return dev->CloseCloseDomains(io); }
        bool SealUseIndex       (const DeviceClosePolicy &p,DeviceCloseReport &io) override
                                 { return dev->CloseSealUseIndex(p,io); }
        bool DrainUseIndex      (const DeviceClosePolicy &p,DeviceCloseReport &io) override
                                 { return dev->CloseDrainUseIndex(p,io); }
        bool GateAlreadyDrained () const override { return dev->IsUseIndexGatePrepared(); }
        bool QuiesceStillProven  () const override { return dev->IsQuiesceProven(); }
        bool DestroyDependents  (DeviceCloseReport &io) override { return dev->CloseDestroyDependents(io); }
        bool DestroyDevice      (DeviceCloseReport &io) override { return dev->CloseDestroyDevice(io); }
        bool DestroyDeviceOnLost(DeviceCloseReport &io) override { return dev->CloseDestroyDeviceOnLost(io); }

        bool IsDeviceLost       () const override { return dev->IsDeviceLost(); }
        void SampleResidual     (DeviceCloseReport &io) const override { dev->CloseSampleResidual(io); }
    };
}//namespace

void Device::NotifyDeviceLost(VkResult res)
{
    // 幂等：只记首次事实，避免每次失败的队列调用都把日志刷满。
    if(device_lost_flag.exchange(true))
        return;

    MLogErrorF(Vulkan,"[CLOSE] device lost (gen={} vk={}): subsequent Close() takes the DeviceLostFinalized exit",
              static_cast<unsigned long long>(attr?attr->device_generation:0ull),
              static_cast<int>(res));

    if(attr && attr->submission_tracker)
        attr->submission_tracker->MarkAllDeviceLost();
}

bool Device::IsDeviceLost() const
{
    if(device_lost_flag.load())
        return true;

    if(!attr || !attr->submission_tracker)
        return false;

    // tracker 侧证据：存在位于「已判丢失环」上的记录，说明设备已不可能再给出完成证明。
    // 这样即使丢失只由 fence 观测路径（而非设备级 WaitIdle）发现，Close() 也能选中
    // DeviceLostFinalized 终态出口，而不是永远停在 Blocked。只读采样，不改变状态。
    ShutdownBlockage blockage;
    attr->submission_tracker->CanClose(&blockage);
    return blockage.device_lost_records != 0u;
}

void Device::RegisterCloseContributor(IDeviceCloseContributor *c)
{
    if(!c)
        return;

    if(close_contributors.Contains(c))
        return;

    close_contributors.Add(c);
    MLogVerboseF(Vulkan,"[CLOSE] contributor registered: {} (total={})",
                c->CloseContributorName(),GetCloseContributorCount());
}

void Device::UnregisterCloseContributor(IDeviceCloseContributor *c)
{
    if(!c)
        return;

    if(close_contributors.Remove(c))
    {
        MLogVerboseF(Vulkan,"[CLOSE] contributor unregistered: {} (remaining={})",
                    c->CloseContributorName(),GetCloseContributorCount());
    }
}

DeviceRetireVerdict Device::SampleRetireVerdict() const
{
    ShutdownBlockage blockage;
    const bool tracker_present = (attr!=nullptr) && (attr->submission_tracker!=nullptr);

    if(tracker_present)
        attr->submission_tracker->CanClose(&blockage);

    if(attr && attr->vk_closed)
    {
        // Vk 设备已销毁：此时再释放 GPU 依赖对象是未定义行为，必须拒绝并让调用方保活。
        DeviceRetireVerdict verdict = EvaluateDeviceRetire(blockage,true,tracker_present,false,false);
        verdict.can_retire = false;
        verdict.status     = DeviceCloseStatus::Error;
        verdict.reason     = "Vk device already destroyed: GPU-dependent cleanup no longer possible";
        return verdict;
    }

    return EvaluateDeviceRetire(blockage,attr!=nullptr,tracker_present,
                               IsDeviceLost(),quiesce_proven_flag.load());
}

bool Device::AdmissionsAllowed(const char *what)
{
    if(admissions_open_flag.load())
        return true;

    refused_admissions.fetch_add(1);
    MLogVerboseF(Vulkan,"[CLOSE] admission refused by device: {} (refused={})",
                what?what:"<unnamed>",GetRefusedAdmissionCount());
    return false;
}

bool Device::CloseStopAdmissions(DeviceCloseReport &io){
    (void)io;
    admissions_open_flag.store(false);

    // 队列提交同样属于「新准入」：只关资源层闸门而放任提交窗口，会让静默
    // 证明在退休前被新提交作废（或更糟：GPU 正在触碰已退休对象）。
    // 只封门不等待；等待在可重试的 DrainSubmitted 阶段完成。
    if(attr)
        attr->CloseSubmitAdmission();

    // 事实记录：本阶段只关闭「设备侧」准入位。上下文/资源层的新建闸门在 R2-C/R2-D 接入，
    // 因此这里不能声称「已无任何新建可能」，只能声称设备侧位已落下。
    MLogVerboseF(Vulkan,"[CLOSE] StopAdmissions: device-side admissions closed (gen={})",
                static_cast<unsigned long long>(attr?attr->device_generation:0ull));
    return true;
}

bool Device::CloseStopProducers(DeviceCloseReport &io)
{
    // R2-C：生产者归依赖树自己停。逐个贡献者调用并如实上报，失败即整阶段失败
    // （状态机因此判 Error/Blocked，不会越过闸门去销毁）。
    for(IDeviceCloseContributor *c:close_contributors)
    {
        if(!c)
            continue;

        AnsiString reason;
        if(!c->ContributorStopProducers(reason))
        {
            io.reason = AnsiString("producer stop refused by ") +
                        AnsiString(c->CloseContributorName()) +
                        AnsiString(": ") + (reason.IsEmpty()?AnsiString("unspecified"):reason);
            MLogWarningF(Vulkan,"[CLOSE] StopProducers: {}", io.reason.c_str());
            return false;
        }
    }

    // 设备层自身不拥有生产者线程池；这里留 tracker 的域与 raw 队列操作计数作为残留证据。
    CloseSampleResidual(io);
    return true;
}

bool Device::CloseResolveRecorded(DeviceCloseReport &io)
{
    // 已录制未提交的命令缓冲归属上层（GeometryAsset / Meshlet / 上下文），
    // 设备层无法判定其语义；R2-B 只保证「不越过 tracker 的 Reserved 记录」——
    // 那部分由 DestroyDevice 阶段的 TryBeginShutdown() 硬闸拦下。

    // rh9-dispatch-lifecycle：本阶段**不代为 ConfirmDiscard**。设备层没有首录制者身份，
    // 替持有者丢弃已录制内容会把「未提交」伪装成「已收敛」。这里只做两件如实的事：
    //   1) 把派发窗残余普查进 io.resource_blockage（recording_units / recorded_units）；
    //   2) 有残余就留一条可读日志，让静默点前的 Blocked 有归因。
    // 残余不为 0 时本阶段仍返回 true：返回 false 会经 FailStage(blocked_allowed=false)
    // 变成 Error，而「外部持有者尚未解除占用」的正确语义是 Blocked，由静默点前的
    // BlocksBeforeQuiesce() 闸门给出。
    {
        const int64_t rec = ::hgl::render::vulkan::UseSetAuditRecording();
        const int64_t rdy = ::hgl::render::vulkan::UseSetAuditRecorded();
        if(rec>0 || rdy>0)
            MLogInfoF(Vulkan,"[CLOSE] ResolveRecorded: 派发窗未收敛 recording={} recorded={}",
                     static_cast<long long>(rec),static_cast<long long>(rdy));
    }

    // R2-E（N7）：本阶段另需把「GPU 已完成但尚未被观察」的记录落到 Complete。
    // 完成证明不会自己出现：关闭期已无新提交，环复用证明随之失效，必须显式发起 fence/探针观察。
    if(attr && attr->submission_tracker)
    {
        const uint32_t resolved = attr->submission_tracker->ResolveSubmittedRecords();

        if(resolved != 0u)
            MLogVerboseF(Vulkan,"[CLOSE] ResolveRecorded: {} 条提交已证明完成", resolved);
    }

    CloseSampleResidual(io);
    return true;
}

bool Device::CloseDrainSubmitted(const DeviceClosePolicy &policy,DeviceCloseReport &io)
{
    // 单一总预算（`DeviceClosePolicy::drain_timeout_ns` 是**本阶段**的预算，不是
    // 「每一小步各自一份」）：提交准入窗口等待与 tracker 轮询共享同一个单调
    // deadline，否则「先等满准入窗口、再重新起算轮询」会让本阶段最坏耗时翻倍。
    // 时钟用 `GetMonotonicUs()`：系统时间回拨不会延长或缩短等待。
    const uint64_t budget_us   = (policy.drain_timeout_ns/1000ull)
                               + ((policy.drain_timeout_ns%1000ull)?1ull:0ull);
    const uint64_t deadline_us = hgl::GetMonotonicUs()+budget_us;

    auto remaining_us = [deadline_us]() -> uint64_t
    {
        const uint64_t now = hgl::GetMonotonicUs();
        return (now>=deadline_us)?0ull:(deadline_us-now);
    };

    uint64_t admission_wait_us = 0ull;

    if(attr && attr->IsSubmitAdmissionClosed())
    {
        const uint64_t wait_begin_us = hgl::GetMonotonicUs();
        const bool     drained       = attr->WaitSubmitAdmitters(
                                           static_cast<double>(remaining_us()) /
                                           static_cast<double>(1000000ull));

        admission_wait_us = hgl::GetMonotonicUs()-wait_begin_us;

        if(!drained)
        {
            io.reason = AnsiString("submit admission windows still in flight (uncommitted submissions), budget=") +
                        AnsiString::numberOf(budget_us) + AnsiString("us waited=") +
                        AnsiString::numberOf(admission_wait_us) + AnsiString("us");
            MLogWarningF(Vulkan,"[CLOSE] DrainSubmitted: {}",io.reason.c_str());
            return false;
        }
    }

    if(!attr || !attr->submission_tracker)
        return true;

    // 有界轮询：设备层没有「强制推进退休」的手段（Vk 等待无超时语义，见 §3.3-5），
    // 只能给其他线程的退休循环一个有限窗口；预算耗尽即返回 false -> Blocked。
    const uint64_t step_us = (policy.retry_sleep_us!=0ull)?policy.retry_sleep_us:1ull;

    uint32_t resolved_total = 0u;

    for(;;)
    {
        // 每轮先「观察」再判定：轮询本身不产生完成证明（N7）。
        resolved_total += attr->submission_tracker->ResolveSubmittedRecords();

        if(attr->submission_tracker->CanClose(&io.blockage))
        {
            if(resolved_total!=0u)
                MLogVerboseF(Vulkan,"[CLOSE] DrainSubmitted: 轮询中证明完成 {} 条", resolved_total);
            return true;
        }

        const uint64_t remain_us = remaining_us();
        if(remain_us==0ull)
            break;

        const uint64_t sleep_us = (remain_us<step_us)?remain_us:step_us;
        SleepSecond(static_cast<PreciseTime>(sleep_us)/static_cast<PreciseTime>(1000000ull));
    }

    io.reason = AnsiString("submission drain budget exhausted (") +
                AnsiString::numberOf(budget_us) + AnsiString("us, admission_wait=") +
                AnsiString::numberOf(admission_wait_us) + AnsiString("us), unproven=") +
                AnsiString::numberOf(io.blockage.unproven_submitted) +
                AnsiString(" reserved=") + AnsiString::numberOf(io.blockage.unresolved_reserved) +
                AnsiString(" leases=") + AnsiString::numberOf(io.blockage.outstanding_leases) +
                AnsiString(" resolved=") + AnsiString::numberOf(resolved_total) +
                AnsiString(" blocking_rings=") + AnsiString::numberOf(io.blockage.blocking_rings) +
                AnsiString(" first_ring=") + AnsiString::numberOf(io.blockage.first_blocking_ring_id) +
                AnsiString(" first_queue=") + AnsiString::numberOf(io.blockage.first_blocking_queue);
    return false;
}

bool Device::CloseDrainSubmitAdmissions(const DeviceClosePolicy &policy,DeviceCloseReport &io)
{
    if(!attr)
        return true;

    if(!attr->IsSubmitAdmissionClosed())
        attr->CloseSubmitAdmission();

    const double budget = static_cast<double>(policy.drain_timeout_ns) /
                          static_cast<double>(1000000000ull);

    if(attr->WaitSubmitAdmitters(budget))
        return true;

    io.reason = "submit admission windows still in flight after device loss";
    MLogWarningF(Vulkan,"[CLOSE] DrainSubmitAdmissions: {}",io.reason.c_str());
    return false;
}

bool Device::CloseQuiesce(DeviceCloseReport &io)
{
    if(admissions_open_flag.load() ||
       (attr && (!attr->IsSubmitAdmissionClosed() || !attr->IsSubmitAdmissionDrained())))
    {
        io.reason = "quiesce requires closed device admission and drained CPU submit windows";
        MLogWarningF(Vulkan,"[CLOSE] Quiesce refused: {}",io.reason.c_str());
        return false;
    }

    if(!attr || attr->device==VK_NULL_HANDLE)
    {
        // 没有活着的 VkDevice：无东西可静默，视为满足（后续阶段同样会跳过 Vk 调用）。
        io.reason = "no live VkDevice; quiesce trivially satisfied";
        if(attr)
            attr->quiesce_epoch.store(attr->submit_epoch.load());
        quiesce_proven_flag.store(true);
        return true;
    }

    const bool inject_device_lost =
        SubmissionFaults::Consume(kSubmissionFaultQuiesceDeviceLost);

    // 同一证明窗口内已静默：不重复等待。测试注入仍强制走设备丢失出口，
    // 从而可覆盖宿主在该阶段收到 VK_ERROR_DEVICE_LOST 的恢复逻辑。
    if(IsQuiesceProven() && !inject_device_lost)
    {
        io.reason = "device already quiesced in the current submission epoch";
        return true;
    }

    // 全生命周期唯一的设备级静默点：走到这里 tracker 证据已可判定（闸门已过）。
    // 先取提交纪元再等待：等待期间/之后发生的任何提交都会让纪元不相等，
    // 从而不会把「未被本次等待覆盖的提交」算进证明里。
    const uint64_t epoch_before_wait = attr->submit_epoch.load();
    const VkResult res = inject_device_lost ? VK_ERROR_DEVICE_LOST
                                            : vkDeviceWaitIdle(attr->device);
    io.vk_result = res;

    if(res==VK_ERROR_DEVICE_LOST)
    {
        NotifyDeviceLost(res);
        io.reason = "vkDeviceWaitIdle returned VK_ERROR_DEVICE_LOST";
        return false;
    }

    if(res!=VK_SUCCESS)
    {
        io.reason = AnsiString("vkDeviceWaitIdle failed: vk=") + AnsiString::numberOf(static_cast<int>(res));
        return false;
    }

    // 单调事实位：贡献者据此判定「静默已过」，不必（也不能）重新采样 tracker ——
    // 静默不会清空 tracker 记录，重新采样必然把退休阶段永久堵死。
    // 同时记录当前提交纪元：静默之后若仍有新提交，证明立即失效。
    attr->quiesce_epoch.store(epoch_before_wait);
    quiesce_proven_flag.store(true);
    return true;
}

bool Device::CloseRetireResources(DeviceCloseReport &io)
{
    // R2-C：资源退休由依赖树执行（它们才知道自己持有哪些 GPU 依赖对象）。
    // 闸门已由 DrainSubmitted + Quiesce 保证，因此这里不再重复判定，只做调用与如实上报。
    //
    // N6（R2-E 发现并修）：必须按**逆注册序（LIFO）**退休。注册序天然是「先基座、后依赖」
    //（GraphicsContext::Initialize 早于 ECSContext::Initialize），而依赖方向恰好相反——
    // ECSContext 借 GraphicsContext 的 BufferManager 与资产树。正序遍历会让基座先退休、
    // 依赖方还在借它。宿主显式驱动时（AppFramework::Close）各层已自行注销、表为空；
    // 本路径是「宿主没驱动」时的兜底，所以次序必须自己对。
    // CloseStopProducers 无方向要求（停生产者与依赖方向无关），保持正序。
    //
    // 取「最后一个」而不是缓存索引遍历：贡献者在退休过程中会把自己注销掉（表会缩短），
    // 任何基于下标的遍历都会在回调后悬空。失败时**不摘**该贡献者，让重试还能驱动它。
    while(close_contributors.GetCount() > 0u)
    {
        const int n = static_cast<int>(close_contributors.GetCount());
        IDeviceCloseContributor **data = close_contributors.GetData();
        IDeviceCloseContributor *c = (data && n > 0) ? data[n - 1] : nullptr;
        if(!c)
        {
            close_contributors.Clear();
            break;
        }

        AnsiString reason;
        if(!c->ContributorRetireResources(reason))
        {
            io.reason = AnsiString("retire refused by ") +
                        AnsiString(c->CloseContributorName()) +
                        AnsiString(": ") + (reason.IsEmpty()?AnsiString("unspecified"):reason);
            MLogWarningF(Vulkan,"[CLOSE] RetireResources: {}（贡献者留在表内，可重试）", io.reason.c_str());
            return false;
        }

        // R3-E 清域：紧随本贡献者退休成功之后、注销之前驱动。此刻指针仍在表内，
        // 生命周期无新风险；依赖方向仍是逆注册序（依赖者先清域，基底后清域）。
        // 放在这里而不是独立遍历，是因为退休成功的贡献者会被摘出表，
        // 之后再遍历就再也找不到它们了。
        ResourceCloseBlockage occ;
        AnsiString domain_reason;
        if(!c->ContributorCloseDomains(occ,domain_reason))
        {
            io.resource_blockage.Accumulate(occ);
            io.reason = AnsiString("domain close refused by ") +
                        AnsiString(c->CloseContributorName()) +
                        AnsiString(": ") + (domain_reason.IsEmpty()?AnsiString("unspecified"):domain_reason);
            MLogWarningF(Vulkan,"[CLOSE] CloseDomains: {}（贡献者留在表内，可重试）", io.reason.c_str());
            return false;
        }
        io.resource_blockage.Accumulate(occ);

        if(c->RequiresPostSealDestruction())
        {
            if(!post_seal_contributors.Contains(c))
                post_seal_contributors.Add(c);
        }

        // A staged contributor is retained separately until SealUseIndex;
        // ordinary contributors may unregister themselves during retirement.
        close_contributors.Remove(c);
    }

    CloseSampleResidual(io);

    resources_retired = true;

    // 过静默点后仍留有记录并不等于泄漏：tracker 会自行回收 fence 槽位与记录。
    // 因此这里只留证据、不设闸门（真正的资源退休已由上面的贡献者执行）。
    // 但「留存」必须逐条归因，不能靠静默成功推断：AuditRecords 给出终态分布，
    // 只有不可归因项或在租证据才是真问题。
    if(io.records_left!=0u || io.leases_left!=0u)
    {
        const SubmissionTracker::RecordAudit audit=
            attr->submission_tracker->AuditRecords();

        if(audit.AllAccounted())
        {
            MLogInfoF(Vulkan,"[CLOSE] residual after quiesce 已逐条归因: records={} (complete={} provable={} abandoned={}) leases=0 rings={} untracked={}",
                     audit.total,audit.complete,audit.provable,audit.abandoned,io.rings_left,
                     static_cast<unsigned long long>(io.untracked_ops));
        }
        else
        {
            MLogWarningF(Vulkan,"[CLOSE] residual after quiesce 未收口: records={} unaccounted={} (reserved={} unproven={}) leases={} rings={} untracked={}",
                        audit.total,audit.unaccounted,audit.reserved,audit.unproven,audit.leases,
                        io.rings_left,static_cast<unsigned long long>(io.untracked_ops));
        }
    }

    return true;
}

bool Device::CloseCloseDomains(DeviceCloseReport &io)
{
    // 清域的设备级判定。各贡献者已在 RetireResources 里逐个准入关闭自己的域，
    // 这里重新普查并做纯函数裁决，让「清域」成为可上报的独立阶段，而不是退休的
    // 隐式副作用。已过静默点 ⇒ 失败由状态机判 Error（不得退回 Blocked）。
    CloseSampleResidual(io);

    const DomainCloseVerdict verdict =
        EvaluateDomainClose(io.resource_blockage,IsQuiesceProven(),IsDeviceLost());

    if(verdict.can_close)
    {
        domains_closed = true;
        return true;
    }

    io.device_lost = verdict.device_lost;
    io.reason      = verdict.reason;
    MLogWarningF(Vulkan,"[CLOSE] CloseDomains: {}",io.reason.c_str());
    return false;
}

bool Device::CloseSealUseIndex(const DeviceClosePolicy &policy,DeviceCloseReport &io)
{
    if(!attr)
    {
        io.reason = "no DeviceRuntimeState: no retirement access to seal";
        return true;
    }

    // **不能**把「门已关闭」当成「已排空」：封门开始后即使超时也保持关闭，
    // 重试必须继续排空在飞访问。否则第一次超时后的立即重试会误报成功，
    // 依赖树在访问者仍在飞时被销毁。
    const double budget = static_cast<double>(policy.use_index_timeout_ns) /
                          static_cast<double>(1000000000ull);

    if(attr->CloseUseIndexRetirement(budget))
        return true;

    io.use_index_leases    = attr->UseIndexAccessCount();
    io.use_index_in_flight = attr->UseIndexInFlightQueries();

    io.reason = AnsiString("retirement access not drained: leases=") +
                AnsiString::numberOf(io.use_index_leases) +
                AnsiString(" in_flight=") + AnsiString::numberOf(io.use_index_in_flight);

    MLogWarningF(Vulkan,"[CLOSE] SealUseIndex: {}（依赖树与设备保留，可重试）",io.reason.c_str());
    return false;
}

DeviceCloseReport Device::SealRetirementAccess(const DeviceClosePolicy &policy)
{
    DeviceCloseReport report;

    if(attr)
        report.device_identity = attr->device_generation;

    report.resources_retired = resources_retired;
    report.domains_closed    = domains_closed;
    report.stage             = DeviceCloseStage::SealUseIndex;

    if(CloseSealUseIndex(policy,report))
    {
        report.status = DeviceCloseStatus::RetirementSealed;
        report.use_index_retirement_closed = true;
        report.use_index_gate_drained      = use_index_gate_done_;

        if(report.reason.IsEmpty())
            report.reason = "retirement access sealed: no further evidence access admitted";
    }
    else
    {
        report.status = DeviceCloseStatus::Blocked;
    }

    return report;
}

bool Device::CloseDrainUseIndex(const DeviceClosePolicy &policy,DeviceCloseReport &io)
{
    if(!attr)
    {
        io.reason = "no DeviceRuntimeState: no use index to drain";
        return true;
    }

    const double budget = static_cast<double>(policy.use_index_timeout_ns) /
                          static_cast<double>(1000000000ull);

    if(attr->ShutdownUseIndex(budget))
        return true;

    // 失败没有任何不可逆副作用：索引、tracker、依赖与 VkDevice 全部保留。
    // 因此这是 post-quiesce 唯一允许退回 Blocked（可重试）的阶段。
    io.use_index_leases    = attr->UseIndexAccessCount();
    io.use_index_in_flight = attr->UseIndexInFlightQueries();

    io.reason = AnsiString("use-index not drained: leases=") +
                AnsiString::numberOf(io.use_index_leases) +
                AnsiString(" in_flight=") +
                AnsiString::numberOf(io.use_index_in_flight);

    MLogWarningF(Vulkan,"[CLOSE] DrainUseIndex: {}（依赖树与设备保留，可重试）",io.reason.c_str());
    return false;
}

bool Device::CloseDestroyDependents(DeviceCloseReport &io)
{
    if(dependents_destroyed)
        return true;                                        // 幂等：析构兜底时可安全重入

    if(attr && attr->HasUseIndex() && !attr->IsUseIndexRetirementSealed())
    {
        io.reason = "contributors cannot be destroyed before retirement access is sealed";
        return false;
    }

    while(post_seal_contributors.GetCount() > 0u)
    {
        const int n = static_cast<int>(post_seal_contributors.GetCount());
        IDeviceCloseContributor **data = post_seal_contributors.GetData();
        IDeviceCloseContributor *c = (data && n > 0) ? data[n - 1] : nullptr;
        if(!c)
        {
            io.reason = "post-seal contributor table contains an empty entry";
            return false;
        }

        AnsiString reason;
        if(!c->ContributorDestroyDependents(reason))
        {
            io.reason = AnsiString("post-seal dependent destruction refused by ") +
                        AnsiString(c->CloseContributorName()) + ": " +
                        (reason.IsEmpty()?AnsiString("unspecified"):reason);
            return false;
        }

        post_seal_contributors.Remove(c);
    }

    while(close_contributors.GetCount() > 0u)
    {
        const int n = static_cast<int>(close_contributors.GetCount());
        IDeviceCloseContributor **data = close_contributors.GetData();
        IDeviceCloseContributor *c = (data && n > 0) ? data[n - 1] : nullptr;
        if(!c)
        {
            close_contributors.Clear();
            break;
        }

        AnsiString reason;
        if(!c->ContributorDestroyDependents(reason))
        {
            io.reason = AnsiString("dependent destruction refused by ") +
                        AnsiString(c->CloseContributorName()) + ": " +
                        (reason.IsEmpty()?AnsiString("unspecified"):reason);
            return false;
        }

        close_contributors.Remove(c);
    }

#if ULRE_ENABLE_DEBUG_BRIDGE
    StopDebugBridge();
#endif

#if ULRE_ENABLE_PROFILING
    // QueryPool 句柄依赖 VkDevice：必须先于 attr（含 vkDestroyDevice）销毁
    GpuQueryProfiler::DestroyActive();
#endif

#if ULRE_ENABLE_DEBUG_BRIDGE
    // P2：设备销毁前排空快照 staging（完成证明/队列空闲证明；BufferOwner 析构
    // 无条件 vkDestroyBuffer，staging 绝不能活过 VkDevice）。
    DebugSnapshotGPU::Shutdown();
#endif

    // 设备级缓存的管线依赖 VkDevice：同样必须早于 vkDestroyDevice 释放。
    PipelineResolver::ClearCacheForDevice(this);

    // L3-1a：读回退休账本属于本设备。只有静默已证明或设备丢失时才允许丢弃
    // Failed/Unknown 的在飞残局；否则账本与 wrapper 一起保留并让关闭失败（可重试），
    // 绝不把「调用过关闭」当成已证明安全。
    {
        MutexLock lock(&readback_queue_mutex);

        if(readback_retirement)
        {
            if(!IsQuiesceProven() && !IsDeviceLost())
            {
                io.reason = AnsiString("readback retirement entries retained: device quiesce not proven and device not lost (pending=")
                          + AnsiString::numberOf(readback_retirement->Count()) + ")";
                return false;
            }

            readback_retirement->DiscardAll();
            delete readback_retirement;
            readback_retirement = nullptr;
        }

        delete readback_queue;
        readback_queue = nullptr;
    }

    (void)io;
    dependents_destroyed = true;
    return true;
}

bool Device::CloseDestroyDevice(DeviceCloseReport &io)
{
    if(!attr)
    {
        io.reason = "no DeviceRuntimeState to destroy";
        return true;
    }

    // force_tracker=false：tracker 未过可重试闸时不得销毁任何 Vk 句柄（§3.3-3）。
    // 索引排空已由 DrainUseIndex 阶段完成；这里传 0.0 只做一次非阻塞复核，
    // 不做第二次隐藏等待（设备丢失终态出口走 CloseDestroyDeviceOnLost）。
    if(!attr->CloseVkObjects(io,false,0.0))
        return false;

    if(memory_pool)
    {
        delete memory_pool;
        memory_pool=nullptr;
    }

    // VkDevice 已不存在：摘表必须在这里发生，否则句柄键在 attr->device 清空后无法再定位。
    EraseDeviceMapEntry(this);
    return true;
}

bool Device::CloseDestroyDeviceOnLost(DeviceCloseReport &io)
{
    if(!attr)
    {
        io.reason = "no DeviceRuntimeState to destroy";
        return true;
    }

    // 丢失设备不再可能完成任何在飞工作：vkDestroyDevice 对丢失设备仍是合法调用，
    // 因此允许强制关闭 tracker。用途索引已在终态出口的 DrainUseIndex 排空；
    // 这里传 0.0 只做非阻塞复核 —— 若仍有访问者，返回 false 让状态机保留上下文，
    // 绝不部分拆除。
    if(!attr->CloseVkObjects(io,true,0.0))
        return false;

    if(memory_pool)
    {
        delete memory_pool;
        memory_pool=nullptr;
    }

    EraseDeviceMapEntry(this);
    return true;
}

void Device::CloseSampleResidual(DeviceCloseReport &io) const
{
    // R3-E：资源句柄域一侧的占用普查。与 tracker 无关，因此两条分支都要采。
    // 只读、正序（普查与依赖方向无关）；贡献者未实现该钩子时按「无资源域」计。
    io.resource_blockage = ResourceCloseBlockage();
    {
        const int n = static_cast<int>(close_contributors.GetCount());
        IDeviceCloseContributor *const *data = close_contributors.GetData();
        for(int i=0;i<n;++i)
        {
            if(!data || !data[i])
                continue;
            ResourceCloseBlockage occ;
            data[i]->ContributorSampleResources(occ);
            io.resource_blockage.Accumulate(occ);
        }
    }

    // rh9-dispatch-lifecycle：命令单元派发窗的进程级普查。贡献者只看得见自己域内的
    // 句柄占用，看不见「正在录制 / 已录制未提交」的命令单元；这两类都是外部持有者占用，
    // 必须在静默点之前如实阻塞，否则设备会在命令单元仍持有资源时判 Closed。
    // 放在贡献者累加之后、tracker 早退分支之前 ⇒ 两条分支都覆盖。
    {
        const int64_t rec = ::hgl::render::vulkan::UseSetAuditRecording();
        const int64_t rdy = ::hgl::render::vulkan::UseSetAuditRecorded();
        io.resource_blockage.recording_units += (rec>0)?static_cast<uint32_t>(rec):0u;
        io.resource_blockage.recorded_units  += (rdy>0)?static_cast<uint32_t>(rdy):0u;
    }

    if(!attr || !attr->submission_tracker)
    {
        io.blockage = ShutdownBlockage();
        io.rings_left = io.domains_left = io.records_left = io.leases_left = 0u;
        io.untracked_ops = 0ull;

        // tracker 不存在（早期失败路径）时，事务侧计数仍要给出可读值：此时若有残余，
        // 说明 RT 未经 Clear() 就被丢弃，同样是审计事实。
        io.resource_refs     = ::hgl::render::vulkan::RenderTargetData::GetAuditResourceRefs();
        io.resource_discards = ::hgl::render::vulkan::RenderTargetData::GetAuditPendingDiscards();
        io.resource_live_tx  = ::hgl::render::vulkan::RenderTargetData::GetAuditLiveTransactions();
        return;
    }

    attr->submission_tracker->CanClose(&io.blockage);   // 只读采样，不改变任何状态
    io.rings_left    = attr->submission_tracker->GetRegisteredRingCount();
    io.domains_left  = attr->submission_tracker->GetDomainCount();
    io.records_left  = attr->submission_tracker->GetRecordCount();
    io.leases_left   = attr->submission_tracker->GetOutstandingLeaseCount();
    io.untracked_ops = attr->submission_tracker->GetUntrackedQueueOpCount();

    // R3-C：帧提交事务的残余（进程级计数，见 VKRenderTargetData.cpp）。离屏 RT 的
    // 生命周期属于 world/场景层，关停顺序上先于设备关闭 ⇒ 正常应为 0/0。
    io.resource_refs     = ::hgl::render::vulkan::RenderTargetData::GetAuditResourceRefs();
    io.resource_discards = ::hgl::render::vulkan::RenderTargetData::GetAuditPendingDiscards();
    io.resource_live_tx  = ::hgl::render::vulkan::RenderTargetData::GetAuditLiveTransactions();
}

DeviceCloseReport Device::Close(const DeviceClosePolicy &policy)
{
    if(close_report_.IsTerminalSuccess())
    {
        // 可重入：已达终态就复用同一份审计结果，绝不重复推进阶段。
        MLogVerboseF(Vulkan,"[CLOSE] already finalized (gen={}): {}",
                    static_cast<unsigned long long>(close_report_.device_identity),
                    close_report_.ToString().c_str());
        return close_report_;
    }

    if(!attr)
    {
        close_report_.status = DeviceCloseStatus::Error;
        close_report_.stage  = DeviceCloseStage::None;
        close_report_.reason = "Device has no DeviceRuntimeState";
        return close_report_;
    }

    close_report_ = DeviceCloseReport();
    close_report_.device_identity      = attr->device_generation;
    close_report_.resources_retired    = resources_retired;
    close_report_.domains_closed       = domains_closed;
    close_report_.dependents_destroyed = dependents_destroyed;
    close_report_.use_index_gate_drained      = use_index_gate_done_;
    close_report_.use_index_retirement_closed = attr->IsUseIndexRetirementSealed();

    VulkanDeviceCloseHooks hooks(this);
    RunDeviceCloseStateMachine(hooks,policy,close_report_);

    // 状态机只看到本次调用；把这些事实留在设备上，下一次重试继续如实报告。
    resources_retired    = close_report_.resources_retired;
    domains_closed       = close_report_.domains_closed;
    dependents_destroyed = close_report_.dependents_destroyed;
    use_index_gate_done_ = close_report_.use_index_gate_drained;
    return close_report_;
}

DeviceCloseReport Device::PrepareCloseGate(const DeviceClosePolicy &policy)
{
    DeviceCloseReport report;

    if(!attr)
    {
        report.status = DeviceCloseStatus::Error;
        report.stage  = DeviceCloseStage::None;
        report.reason = "Device has no DeviceRuntimeState";
        return report;
    }

    if(use_index_gate_done_)
    {
        report.status = DeviceCloseStatus::GatePrepared;
        report.stage  = DeviceCloseStage::DrainUseIndex;
        report.use_index_gate_drained = true;
        report.reason = "gate already prepared";
        return report;
    }

    report.device_identity      = attr->device_generation;
    report.resources_retired    = resources_retired;
    report.domains_closed       = domains_closed;
    report.dependents_destroyed = dependents_destroyed;

    DeviceClosePolicy gate_policy = policy;
    gate_policy.prepare_gate_only = true;

    VulkanDeviceCloseHooks hooks(this);
    RunDeviceCloseStateMachine(hooks,gate_policy,report);

    use_index_gate_done_ = report.use_index_gate_drained;

    return report;
}

void Device::RegisterGPUBuffer(GPUBuffer *buf)
{
    if (!buf)
        return;
    gpu_buffer_registry.push_back(buf);
}

void Device::UnregisterGPUBuffer(GPUBuffer *buf)
{
    if (!buf)
        return;
    auto it = std::find(gpu_buffer_registry.begin(), gpu_buffer_registry.end(), buf);
    if (it != gpu_buffer_registry.end())
        gpu_buffer_registry.erase(it);
}

void Device::TrackObject(VkObjectType type, uint64_t handle, const ObjectNameBuilder &name, const std::source_location &loc)
{
    if (!handle)
        return;

    ObjectDebugRecord record;
    record.name = name.ToString();  // 只在需要时转换为字符串
    record.file = loc.file_name();
    record.function = loc.function_name();
    record.line = loc.line();
    record.stack_depth = 0;         //旧ObjectTracker已移除，栈信息暂不采集

//#ifdef _DEBUG
//    // 详细日志：记录对象创建
//    LogDebugF("[CREATE] Object tracked");
//#endif//_DEBUG

    ObjectKey key{type, handle};
    auto it = tracked_objects.find(key);
    if (it != tracked_objects.end())
    {
        if (!record.name.IsEmpty())
            it->second.name = record.name;

        if (it->second.file.empty())
            it->second = std::move(record);
    }
    else
    {
        tracked_objects.emplace(key, std::move(record));
    }

#ifdef _DEBUG
    if (attr && attr->debug_utils,type!=VK_OBJECT_TYPE_UNKNOWN)
    {
        attr->debug_utils->SetName(type, handle, name.ToString().c_str());
    }
#endif//_DEBUG
}

void Device::TrackObjectWithoutLocation(VkObjectType type, uint64_t handle, const ObjectNameBuilder &name)
{
    if (!handle)
        return;

    ObjectKey key{type, handle};
    auto it = tracked_objects.find(key);
    if (it != tracked_objects.end())
    {
        if (it->second.name.IsEmpty())
            it->second.name = name.ToString();  // 只在需要时转换为字符串
        return;
    }

    ObjectDebugRecord record;
    record.name = name.ToString();
    record.file = "";
    record.function = "";
    record.line = 0;
    record.stack_depth = 0;         //旧ObjectTracker已移除，栈信息暂不采集

    tracked_objects.emplace(key, std::move(record));
}

void Device::UntrackObject(VkObjectType type, uint64_t handle)
{
    if (!handle)
        return;

    ObjectKey key{type, handle};
    auto it = tracked_objects.find(key);

#ifdef _DEBUG
    if (it == tracked_objects.end())
    {
        // 必须带上身份：否则「未登记」与「重复销毁」无法区分，也无法归因到具体对象。
        LogWarningF("[DESTROY-WARNING] {} 0x{:x} 未在追踪表中（从未登记或已注销，需逐条归因）",
                   ToString(type), static_cast<unsigned long long>(handle));
    }
#endif//_DEBUG

    tracked_objects.erase(key);
}

void Device::DumpTrackedObjects() const
{
    if (tracked_objects.empty())
    {
        MLogInfoF(Vulkan,"No live objects at device destruction");
        return;
    }

    MLogWarningF(Vulkan,"{} objects still alive at device destruction", (unsigned long)tracked_objects.size());

    // 按类型分类统计
    std::map<VkObjectType, int> type_counts;
    for (const auto &entry : tracked_objects)
    {
        type_counts[entry.first.type]++;
    }

    // 输出各类型统计
    for (const auto &tc : type_counts)
    {
        const char *type_name = "UNKNOWN";
        if (tc.first == VK_OBJECT_TYPE_BUFFER) type_name = "VkBuffer";
        else if (tc.first == VK_OBJECT_TYPE_IMAGE) type_name = "VkImage";
        else if (tc.first == VK_OBJECT_TYPE_DEVICE_MEMORY) type_name = "VkDeviceMemory";
        else if (tc.first == VK_OBJECT_TYPE_IMAGE_VIEW) type_name = "VkImageView";
        else if (tc.first == VK_OBJECT_TYPE_SAMPLER) type_name = "VkSampler";
        else if (tc.first == VK_OBJECT_TYPE_FRAMEBUFFER) type_name = "VkFramebuffer";
        else if (tc.first == VK_OBJECT_TYPE_RENDER_PASS) type_name = "VkRenderPass";
        else if (tc.first == VK_OBJECT_TYPE_PIPELINE) type_name = "VkPipeline";
        else if (tc.first == VK_OBJECT_TYPE_PIPELINE_LAYOUT) type_name = "VkPipelineLayout";
        else if (tc.first == VK_OBJECT_TYPE_DESCRIPTOR_SET) type_name = "VkDescriptorSet";
        else if (tc.first == VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT) type_name = "VkDescriptorSetLayout";

        MLogWarningF(Vulkan,"  {}: {}", type_name, tc.second);
    }

    // 输出详细泄漏信息
    for (const auto &entry : tracked_objects)
    {
        const ObjectKey &key = entry.first;
        const ObjectDebugRecord &record = entry.second;

        // 归因：泄漏条目必须能指回创建点。没有 file:line 时只能看到通用对象名
        // （如 `TransferSrcBuffer`），无法区分哪个 CreateBuffer 调用漏了释放。
        MLogWarningF(Vulkan,"[LEAK] Type: 0x{:x} Handle: 0x{:x} Name: {} CreateAt: {}({})",
                    (unsigned int)key.type,
                    (unsigned long long)key.handle,
                    record.name.c_str(),
                    record.file.empty() ? "<unknown>" : record.file.c_str(),
                    (unsigned int)record.line);
    }

}

void Device::TrackBuffer(BufferOwner *buf, const ObjectNameBuilder &name, const std::source_location &loc)
{
    if (!buf)
        return;

    TrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)buf->GetBuffer(), name.Append(ObjectTypeTag::VKBuffer), loc);
}

void Device::TrackTexture(Texture *tex, const ObjectNameBuilder &name, const std::source_location &loc)
{
    if (!tex)
        return;

    TrackObject(VK_OBJECT_TYPE_IMAGE, (uint64_t)(uintptr_t)tex->GetImage(), name.Append(ObjectTypeTag::VKImage), loc);
    TrackObject(VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)(uintptr_t)tex->GetVulkanImageView(), name.Append(ObjectTypeTag::VKImageView), loc);
}

bool Device::WaitIdle() const
{
    const VkResult res = WaitIdleResult();
    return res == VK_SUCCESS || res == VK_ERROR_DEVICE_LOST;
}

VkResult Device::WaitIdleResult() const
{
    if (!attr || attr->device == VK_NULL_HANDLE)
    {
        MLogErrorF(Vulkan,"Device::WaitIdle invalid device (attr={:p} device={:p})",
                  (void *)attr,
                  attr ? (void *)attr->device : nullptr);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // 覆盖计数：设备级 wait idle 覆盖全部**已追踪**提交环。这里的数字用于对照
    // 「有多少 wrapper 走了追踪路径」与仍绕过 tracker 的 raw 队列调用（R1-D 收敛）。
    const uint32_t tracked_rings = attr->submission_tracker?attr->submission_tracker->GetRegisteredRingCount():0u;
    const uint32_t domains       = attr->submission_tracker?attr->submission_tracker->GetDomainCount():0u;
    const uint32_t outstanding   = attr->submission_tracker?attr->submission_tracker->GetRecordCount():0u;
    const uint64_t untracked_ops = attr->submission_tracker?attr->submission_tracker->GetUntrackedQueueOpCount():0ull;

    const VkResult res = vkDeviceWaitIdle(attr->device);
    if (res == VK_SUCCESS)
    {
        // 默认静默，仅 vksync 通道打开时输出；untracked_ops 是同域但未进 tracker
        // 记录的 raw 队列操作数（R1-4 迁移覆盖度证据）。
        if (ULRE_DEBUG_ON(VkSync))
        {
            MLogInfoF(Vulkan,"[DEVICE] WaitIdle OK device={:p} tracked_rings={} domains={} outstanding_records={} untracked_ops={}",
                     (void *)attr->device, tracked_rings, domains, outstanding,
                     static_cast<unsigned long long>(untracked_ops));
        }
        return VK_SUCCESS;
    }

    // R2-B：设备丢失必须被记成设备级事实，而不是只留在一条错误日志里。
    // Close() 依赖这一位选择 DeviceLostFinalized 终态出口（不再等待不可能的证明）。
    // 本方法签名是 const（被大量只读调用点使用），因此这里用 const_cast 落原子位；
    // 该调用只更新丢失标志与 tracker，不触碰任何对象生命周期。
    if (res == VK_ERROR_DEVICE_LOST)
        const_cast<Device*>(this)->NotifyDeviceLost(res);

    const auto tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
    MLogErrorF(Vulkan,"Device::WaitIdle failed res={} device={:p} thread={} tracked_rings={} domains={} outstanding_records={} untracked_ops={}",
              static_cast<int>(res),
              (void *)attr->device,
              static_cast<unsigned long long>(tid),
              tracked_rings, domains, outstanding,
              static_cast<unsigned long long>(untracked_ops));
    return res;
}

VkCommandBuffer Device::CreateCommandBuffer(VkCommandPool pool, const AnsiString &name)
{
    if(!pool)
        return(VK_NULL_HANDLE);

    CommandBufferAllocateInfo cmd;

    cmd.commandPool         =pool;
    cmd.level               =VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd.commandBufferCount  =1;

    VkCommandBuffer cmd_buf;

    VkResult res=vkAllocateCommandBuffers(attr->device,&cmd,&cmd_buf);

    if(res!=VK_SUCCESS)
        return(VK_NULL_HANDLE);

#ifdef _DEBUG
    if(attr->debug_utils)
        attr->debug_utils->SetCommandBuffer(cmd_buf,name);
#endif//_DEBUG

    return cmd_buf;
}

VkCommandBuffer Device::CreateCommandBuffer(const AnsiString &name)
{
    return CreateCommandBuffer(attr->cmd_pool, name);
}

RenderCmdBuffer *Device::CreateRenderCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc)
{
    VkCommandBuffer cb=CreateCommandBuffer(name.ToString());

    if(cb==VK_NULL_HANDLE)return(nullptr);

    RenderCmdBuffer *result = new RenderCmdBuffer(attr,cb);
    if (result)
    {
        result->SetUseLabel(name.ToString());
        TrackObject(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)(uintptr_t)cb, name.Append(ObjectTypeTag::VKRenderCommandBuffer), loc);
    }
    return result;
}

TextureCmdBuffer *Device::CreateTextureCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc)
{
    VkCommandBuffer cb=CreateCommandBuffer(name.ToString());

    if(cb==VK_NULL_HANDLE)return(nullptr);

    TextureCmdBuffer *result = new TextureCmdBuffer(attr,cb,attr->cmd_pool);
    if (result)
    {
        result->SetUseLabel(name.ToString());
        TrackObject(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)(uintptr_t)cb, name.Append(ObjectTypeTag::VKTextureCommandBuffer), loc);
    }
    return result;
}

TextureCmdBuffer *Device::CreateTransferTextureCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc)
{
    VkCommandPool pool = attr->transfer_cmd_pool ? attr->transfer_cmd_pool : attr->cmd_pool;
    VkCommandBuffer cb = CreateCommandBuffer(pool, name.ToString());

    if(cb == VK_NULL_HANDLE) return nullptr;

    TextureCmdBuffer *result = new TextureCmdBuffer(attr, cb, pool);
    if (result)
    {
        result->SetUseLabel(name.ToString());
        TrackObject(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)(uintptr_t)cb, name.Append(ObjectTypeTag::VKTextureCommandBuffer), loc);
    }
    return result;
}

ComputeCmdBuffer *Device::CreateComputeCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc)
{
    VkCommandBuffer cb=CreateCommandBuffer(name.ToString());

    if(cb==VK_NULL_HANDLE)return(nullptr);

    ComputeCmdBuffer *result = new ComputeCmdBuffer(attr,cb);
    if (result)
    {
        result->SetUseLabel(name.ToString());
        TrackObject(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)(uintptr_t)cb, name.Append(ObjectTypeTag::VKComputeCommandBuffer), loc);
    }
    return result;
}

/**
 * 创建栅栏
 * @param create_signaled 是否创建初始信号
 */
Fence *Device::CreateFence(const ObjectNameBuilder &name, bool create_signaled, const std::source_location &loc)
{
    FenceCreateInfo fenceInfo(create_signaled?VK_FENCE_CREATE_SIGNALED_BIT:0);

    VkFence fence;

    if(vkCreateFence(attr->device, &fenceInfo, nullptr, &fence)!=VK_SUCCESS)
        return(nullptr);

    TrackObject(VK_OBJECT_TYPE_FENCE, (uint64_t)(uintptr_t)fence, name.Append(ObjectTypeTag::VKFence), loc);

    const AnsiString fence_name =
        name.Append(ObjectTypeTag::VKFence).ToString();
    AutoDelete<Fence> result(
        new Fence(attr->device, fence, ToOSString(fence_name.c_str())));

    if (!result->Init())
    {
        MLogErrorF(Vulkan,"[Device] Fence object initialization failed: {}",
                  fence_name.c_str());
        return nullptr;
    }

    return result.Finish();
}

Fence *Device::CreateFence(bool create_signaled, const std::source_location &loc)
{
    return CreateFence(ObjectNameBuilder("Fence"), create_signaled, loc);
}

Semaphore *Device::CreateGPUSemaphore(const ObjectNameBuilder &name, const std::source_location &loc)
{
    SemaphoreCreateInfo SemaphoreCreateInfo;

    VkSemaphore sem;

    if(vkCreateSemaphore(attr->device, &SemaphoreCreateInfo, nullptr, &sem)!=VK_SUCCESS)
        return(nullptr);

    Semaphore *result = new Semaphore(attr->device, sem);
    if (result)
        TrackObject(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)(uintptr_t)sem, name.Append(ObjectTypeTag::VKSemaphore), loc);
    return result;
}

Semaphore *Device::CreateTimelineSemaphore(const ObjectNameBuilder &name,const uint64_t initial_value,const std::source_location &loc)
{
    VkSemaphoreTypeCreateInfo type_info{};
    type_info.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    type_info.pNext         = nullptr;
    type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    type_info.initialValue  = initial_value;

    VkSemaphoreCreateInfo create_info{};
    create_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    create_info.pNext = &type_info;
    create_info.flags = 0;

    VkSemaphore sem;

    if(vkCreateSemaphore(attr->device, &create_info, nullptr, &sem)!=VK_SUCCESS)
        return(nullptr);

    Semaphore *result = new Semaphore(attr->device, sem, SemaphoreType::Timeline, initial_value);
    if (result)
        TrackObject(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)(uintptr_t)sem, name.Append(ObjectTypeTag::VKSemaphore), loc);
    return result;
}

Queue *Device::CreateQueue(const ObjectNameBuilder &name, const uint32_t fence_count, const bool create_signaled, const std::source_location &loc)
{
    if(fence_count<=0)return(nullptr);

    // R1-1：fence 环与提交记录一律由设备的 SubmissionTracker 托管。
    // 无 tracker ⇒ wrapper 无法证明任何提交完成，直接拒绝创建（fail closed）。
    if(attr==nullptr || attr->submission_tracker==nullptr)
    {
        MLogErrorF(Vulkan,"[QUEUE] CreateQueue 失败：设备无提交追踪器 fence_count={}",fence_count);
        return nullptr;
    }

    Fence **fence_list=new Fence *[fence_count];

    const AnsiString base_name=name.ToString();
    for(uint32_t i=0;i<fence_count;i++)
    {
        const AnsiString fence_name=base_name+AnsiString(":Fence[")+AnsiString::numberOf(i)+AnsiString("]");
        fence_list[i]=CreateFence(ObjectNameBuilder(fence_name),create_signaled,loc);

        if(fence_list[i]==nullptr)
        {
            // 环必须完整：槽位缺失会让该槽的提交永久失败并泄漏已创建的 fence。
            for(uint32_t k=0;k<i;k++)
                delete fence_list[k];
            delete[] fence_list;
            MLogErrorF(Vulkan,"[QUEUE] CreateQueue 失败：Fence[{}] 创建失败",i);
            return nullptr;
        }
    }

    Queue *result = new Queue(attr, attr->graphics_queue, fence_list, fence_count);
    // Note: We don't track VkQueue because it's retrieved via vkGetDeviceQueue and
    // is implicitly destroyed when VkDevice is destroyed. Multiple Queue C++ wrappers
    // may share the same VkQueue handle.
    return result;
}

Queue *Device::CreateTransferQueue(const ObjectNameBuilder &name, const uint32_t fence_count, const bool create_signaled, const std::source_location &loc)
{
    if(fence_count<=0)return(nullptr);

    if(attr==nullptr || attr->submission_tracker==nullptr)
    {
        MLogErrorF(Vulkan,"[QUEUE] CreateTransferQueue 失败：设备无提交追踪器 fence_count={}",fence_count);
        return nullptr;
    }

    Fence **fence_list=new Fence *[fence_count];

    const AnsiString base_name=name.ToString();
    for(uint32_t i=0;i<fence_count;i++)
    {
        const AnsiString fence_name=base_name+AnsiString(":Fence[")+AnsiString::numberOf(i)+AnsiString("]");
        fence_list[i]=CreateFence(ObjectNameBuilder(fence_name),create_signaled,loc);

        if(fence_list[i]==nullptr)
        {
            for(uint32_t k=0;k<i;k++)
                delete fence_list[k];
            delete[] fence_list;
            MLogErrorF(Vulkan,"[QUEUE] CreateTransferQueue 失败：Fence[{}] 创建失败",i);
            return nullptr;
        }
    }

    VkQueue q = attr->transfer_queue ? attr->transfer_queue : attr->graphics_queue;
    Queue *result = new Queue(attr, q, fence_list, fence_count);
    return result;
}

Queue *Device::GetReadbackQueue(const std::source_location &loc)
{
    // 双检锁：读回路径低频（帧外），首个调用者承担创建成本，之后是无锁快路径的慢路径。
    if(readback_queue)
        return readback_queue;

    MutexLock lock(&readback_queue_mutex);
    if(readback_queue)
        return readback_queue;

    // 环容量取 kMaxRetiredReadbacks(8)+批量在途 1+同步读回并发余量 ⇒ 16。
    // 环满时 Queue::Submit 在复用前有界等待旧槽，不会无限阻塞。
    readback_queue = CreateQueue(ObjectNameBuilder(AnsiString("ReadbackQueue")), 16, false, loc);
    if(!readback_queue)
        MLogErrorF(Vulkan,"[QUEUE] 读回托管队列创建失败：读回路径将 fail closed");

    return readback_queue;
}

ReadbackRetirementBook *Device::GetReadbackRetirementBook()
{
    // 双检锁与读回 wrapper 共用互斥：两者在关闭路径上必须按固定顺序拆除。
    if(readback_retirement)
        return readback_retirement;

    MutexLock lock(&readback_queue_mutex);
    if(readback_retirement)
        return readback_retirement;

    readback_retirement = new ReadbackRetirementBook();
    return readback_retirement;
}

uint32_t Device::HarvestAllReadbackRetirements()
{
    uint32_t released = 0;
    for(const auto &it : g_device_map)
    {
        ReadbackRetirementBook *book = it.second ? it.second->readback_retirement : nullptr;
        if(book)
            released += book->Harvest();
    }
    return released;
}

uint32_t Device::GetReadbackRetirementCount()
{
    return readback_retirement ? readback_retirement->Count() : 0u;
}

uint32_t Device::CountAllReadbackRetirements()
{
    uint32_t total = 0;
    for(const auto &it : g_device_map)
    {
        ReadbackRetirementBook *book = it.second ? it.second->readback_retirement : nullptr;
        if(book)
            total += book->Count();
    }
    return total;
}

ComputePipeline *Device::CreateComputePipeline(const AnsiString &name, VkShaderModule shader_module, VkPipelineLayout pipeline_layout, const bool owns_pipeline_layout)
{
    VkComputePipelineCreateInfo compute_pipeline_info = {};
    compute_pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    compute_pipeline_info.layout = pipeline_layout;

    if (IsDescriptorBufferActive())
        compute_pipeline_info.flags |= VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;

    compute_pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    compute_pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    compute_pipeline_info.stage.module = shader_module;
    compute_pipeline_info.stage.pName = "main";

    VkPipeline pipeline;
    if (vkCreateComputePipelines(attr->device, attr->pipeline_cache, 1, &compute_pipeline_info, nullptr, &pipeline) != VK_SUCCESS)
    {
        LogError(name + " create compute pipeline failed!");
        return nullptr;
    }

#ifdef _DEBUG
    if(attr->debug_utils)
        attr->debug_utils->SetPipeline(pipeline, name);
#endif//_DEBUG

    return new ComputePipeline(name, attr->device, pipeline, pipeline_layout, owns_pipeline_layout);
}

}//namespace hgl::render::vulkan
