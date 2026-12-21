#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKSemaphore.h>
#include<hgl/render/vulkan/VKSubmissionFaults.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/VKQueryCapabilities.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/render/vulkan/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/VKSyncTrace.h>
#endif
#include<hgl/type/Smart.h>
#include<hgl/sync/Atomic.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstdint>
#include<cstdlib>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

namespace
{
    hgl::atom_uint64 next_queue_instance_id{1};
}

Queue::Queue(const DeviceRuntimeState *attr,VkQueue q,Fence **fl,const uint32_t fc)
{
    dev_attr=attr;
    device=attr?attr->device:VK_NULL_HANDLE;
    queue=q;
    tracker=attr?attr->submission_tracker:nullptr;
    ring_registered=false;

    instance_id=next_queue_instance_id++;
    device_generation=attr?attr->device_generation:0;
    device_lost=false;
    device_lost_submit_reported=false;
    fence_list=fl;
    fence_count=fc;

    // fence 环所有权移交 tracker：移交后本类不再持有、也不在析构里删除在飞 fence。
    if(tracker!=nullptr && q!=VK_NULL_HANDLE && fc>0 && fl!=nullptr)
    {
        if(tracker->RegisterRing(instance_id,q,fc,fl))
        {
            fence_list=nullptr;
            ring_registered=true;
        }
        else
        {
            LogErrorF("[QUEUE] Queue RegisterRing failed - instance={} fence_count={}",
                     (unsigned long long)instance_id,fc);
        }
    }
    else
    {
        LogErrorF("[QUEUE] Queue has no submission tracker ring - instance={} tracker={:p} queue={:p} fence_count={}, submissions will be rejected",
                 (unsigned long long)instance_id,(void*)tracker,(void*)q,fc);
    }
}

uint32 Queue::GetTimestampValidBits() const
{
    if (!dev_attr || !dev_attr->physical_device || queue == VK_NULL_HANDLE)
        return 0u;

    uint32_t family_index = dev_attr->graphics_family_index;
    if (dev_attr->transfer_queue && queue == dev_attr->transfer_queue &&
        queue != dev_attr->graphics_queue)
        family_index = dev_attr->transfer_family_index;

    const VkQueueFamilyPropertiesList &families = dev_attr->physical_device->GetQueueFamilyProperties();
    if (family_index >= static_cast<uint32_t>(families.GetCount()))
        return 0u;
    const VkQueueFamilyProperties &family = families[static_cast<int>(family_index)];
    return QueueFamilyTimestampUsable(family.timestampValidBits, family.queueFlags)
               ? family.timestampValidBits : 0u;
}

Queue::~Queue()
{
#if ULRE_ENABLE_PROFILING
    if(GpuQueryProfiler *profiler=GpuQueryProfiler::GetActive())
        profiler->ForgetSubmitQueue(this);
#endif
    LogDebugF("Queue::~Queue() - fence_count={} instance={} registered={}",
             fence_count,(unsigned long long)instance_id,ring_registered?1:0);

    // 只注销身份，不删除 fence：仍在飞（或仍被证据引用）的记录与 fence 由 tracker 保活，
    // 直至环回收或设备销毁（R1 核心修复：析构删除在飞 fence 的悬空访问）。
    if(ring_registered && tracker!=nullptr)
        tracker->UnregisterRing(instance_id);

    // 仅未成功移交 tracker 的兜底路径才会走到这里（正常路径 fence_list 已为 nullptr）。
    SAFE_CLEAR_OBJECT_ARRAY_OBJECT(fence_list,fence_count)
    LogDebugF("Queue::~Queue() - Complete");
}

bool Queue::WaitQueue()
{
    if(device_lost)
        return false;

    if(queue==VK_NULL_HANDLE)
    {
        LogErrorF("[QUEUE] WaitQueue called with null queue");
        return false;
    }

    if(tracker==nullptr)
        LogWarningF("[QUEUE] WaitQueue without submission tracker: queue calls are not serialized queue={:p}",(void*)queue);

    // R1-3 物理队列同步域：submit / present / queue wait 是同一个 VkQueue 上的
    // external-synchronization 对象，必须互斥。域锁**只**允许被本函数这类
    // 「按队列序列化的排空操作」跨无界等待持有；tracker 状态锁绝不跨（§4.1）。
    //
    // 死锁论证：持有域锁等待期间同域（同一 VkQueue）的新提交会被阻塞。这不构成
    // 新的死锁类——VkQueue 按提交顺序执行，若已入队的工作依赖一次「尚未提交」的
    // 同队列提交（信号量无人 signal），那么无论有没有这把锁，本次等待本就不会返回。
    // 跨域（不同 VkQueue）的依赖不受影响，因为那是另一把锁。
    QueueSyncGuard guard(tracker,queue);

    VkResult result=vkQueueWaitIdle(queue);
    if(result!=VK_SUCCESS)
    {
        if(result==VK_ERROR_DEVICE_LOST)
            device_lost=true;
        LogErrorF("[QUEUE] vkQueueWaitIdle failed queue={:p} result={}",
                 (void*)queue,static_cast<int>(result));
        return false;
    }

    return true;
}

bool Queue::WaitQueueBounded(const uint64_t time_out_ns)
{
    if(device_lost)
        return false;

    if(queue==VK_NULL_HANDLE)
    {
        LogErrorF("[QUEUE] WaitQueueBounded called with null queue");
        return false;
    }

    // 没有 token 证据（未注册环/无 tracker）时，"完成"只能由队列自身给出：
    // 这是唯一可用的证据，且调用方已显式选择有界入口，退回时如实记录。
    if(!ring_registered || tracker==nullptr)
    {
        LogWarningF("[QUEUE] WaitQueueBounded without token evidence: falling back to queue wait queue={:p}",
                   (void*)queue);
        return WaitQueue();
    }

    const uint64_t target = tracker->GetSubmitCount(instance_id);
    if(target == 0)
        return true;    // 尚未提交任何工作：没有需要等待的在飞

    // 用「最后一条已提交记录」的 token 作为排空凭据。环被后续提交复用时，
    // tracker 的环复用证明会把它判为已完成（复用前已确认旧信号）。
    GpuSubmissionToken token;
    token.queue_instance   = instance_id;
    token.device_generation= device_generation;
    token.submit_serial    = target;
    token.fence_index      = tracker->GetLastSubmittedFenceIndex(instance_id);
    token.submitted        = 1;

    const SubmissionQueryResult result = tracker->WaitToken(token,time_out_ns);
    if(result == SubmissionQueryResult::Complete)
        return true;

    if(result == SubmissionQueryResult::DeviceLost)
        device_lost = true;

    LogErrorF("[QUEUE] WaitQueueBounded not proven complete queue={:p} serial={} result={}",
             (void*)queue,static_cast<unsigned long long>(target),static_cast<int>(result));
    return false;
}

VkResult Queue::Present(const VkPresentInfoKHR *pi)
{
    if(device_lost)
        return VK_ERROR_DEVICE_LOST;

    // R1-3：present 与 submit/queue wait 同域（同一个 VkQueue）。
    if(tracker==nullptr)
        LogWarningF("[QUEUE] Present without submission tracker: queue calls are not serialized queue={:p}",(void*)queue);

    QueueSyncGuard guard(tracker,queue);

    VkResult result=vkQueuePresentKHR(queue,pi);
    if(result==VK_ERROR_DEVICE_LOST)
        device_lost=true;

#if ULRE_ENABLE_DEBUG_BRIDGE
    SyncTrace::OnBoundary(SyncBoundaryKind::Present,result==VK_SUCCESS);
#endif
    return result;
}

bool Queue::WaitLastSubmitFence(const bool wait_all,uint64_t time_out)
{
    // wait_all 对单 fence 等待无意义，保留参数以维持既有调用契约。
    (void)wait_all;

    if(device_lost)
        return false;

    // 环未注册 ⇒ 本 wrapper 从未成功提交过任何工作（Submit 已 fail closed），无 fence 可等。
    if(!ring_registered || tracker==nullptr)
        return true;

    const uint64_t serial=tracker->GetSubmitCount(instance_id);

    if(serial==0)
        return true;

    const uint32_t slot=tracker->GetLastSubmittedFenceIndex(instance_id);
    Fence *fence_object=tracker->GetRingFence(instance_id,slot);

    if(fence_object==nullptr)
    {
        LogErrorF("[FENCE] WaitLastSubmit has invalid fence slot={} fence_count={}",slot,fence_count);
        return false;
    }

    // 经 tracker 等待：与槽位复用（vkResetFences）互斥，避免「查询与 reset 竞态」（§4.1）。
    const VkResult result=tracker->WaitFenceSlot(instance_id,slot,time_out);

    if(result!=VK_SUCCESS)
    {
        if(result==VK_ERROR_DEVICE_LOST)
            device_lost=true;
        LogWarningF("[FENCE] WaitLastSubmit FAILED res={} fence={:p} slot={} submit={} queue={:p} timeout_ns={}",
                   static_cast<int>(result),(void*)(VkFence)*fence_object,slot,
                   static_cast<unsigned long long>(serial),(void*)queue,
                   static_cast<unsigned long long>(time_out));
        return(false);
    }

    // 已确认信号 ⇒ 让 tracker 固化该记录的完成事实（失败无害：环复用证明仍成立）。
    GpuSubmissionToken token;
    token.queue_instance=instance_id;
    token.device_generation=device_generation;
    token.submit_serial=serial;
    token.fence_index=slot;
    token.submitted=1;
    tracker->WaitToken(token,0);

    return(true);
}

bool Queue::WaitFenceAt(const uint32_t fence_index,const uint64_t time_out)
{
    if(device_lost)
        return false;

    if(!ring_registered || tracker==nullptr)
    {
        LogErrorF("[FENCE] WaitFenceAt called without a registered submission ring slot={} fence_count={} queue={:p}",
                 fence_index,fence_count,(void*)queue);
        return false;
    }

    const SubmissionQueryResult result=tracker->WaitSlot(instance_id,fence_index,time_out);

    if(result==SubmissionQueryResult::Complete)
        return true;

    if(result==SubmissionQueryResult::Pending)
    {
        // timeout=0 是「非阻塞轮询」约定（见 VKQueue.h）：VK_TIMEOUT/VK_NOT_READY 只表示
        // 「尚未完成」，是轮询的正常答案而非失败。此前每次都告警，使 GPU 查询回收路径
        // （VKQueryProfiler::IsSubmissionComplete）每帧刷屏，掩盖真正的硬错误。
        if(time_out==0)
            return false;

        Fence *fence_object=tracker->GetRingFence(instance_id,fence_index);

        LogWarningF("[FENCE] WaitFenceAt FAILED res={} fence={:p} slot={} submit={} queue={:p} timeout_ns={}",
                   static_cast<int>(VK_TIMEOUT),(void*)(fence_object?(VkFence)*fence_object:VK_NULL_HANDLE),
                   fence_index,(unsigned long long)tracker->GetSubmitCount(instance_id),(void*)queue,
                   static_cast<unsigned long long>(time_out));
        return false;
    }

    if(result==SubmissionQueryResult::DeviceLost)
    {
        device_lost=true;
        return false;
    }

    LogErrorF("[FENCE] WaitFenceAt invalid slot={} fence_count={} queue={:p}",
             fence_index,fence_count,(void*)queue);
    return false;
}

bool Queue::IsLastSubmitComplete() const
{
    if(!ring_registered || tracker==nullptr)
        return true;

    const uint64_t serial=tracker->GetSubmitCount(instance_id);

    if(serial==0)
        return true;

    const uint32_t slot=tracker->GetLastSubmittedFenceIndex(instance_id);

    GpuSubmissionToken token;
    token.queue_instance=instance_id;
    token.device_generation=device_generation;
    token.submit_serial=serial;
    token.fence_index=slot;
    token.submitted=1;

    const SubmissionQueryResult result=tracker->QueryToken(token);

    if(result!=SubmissionQueryResult::Complete && result!=SubmissionQueryResult::Pending)
        MLogErrorF(Vulkan,"[FENCE] IsLastSubmitComplete failed result={} slot={} submit={} queue={:p}",
                  static_cast<int>(result),slot,
                  static_cast<unsigned long long>(serial),(void*)queue);

    return result==SubmissionQueryResult::Complete;
}

bool Queue::IsSubmissionComplete(const GpuSubmissionToken &token) const
{
    if (!token.IsValid())
        return false;
    if (token.queue_instance != instance_id || token.device_generation != device_generation)
        return false;
    if (!ring_registered || tracker==nullptr)
        return false;

    return tracker->QueryToken(token)==SubmissionQueryResult::Complete;
}

bool Queue::WaitSubmissionComplete(const GpuSubmissionToken &token, const uint64_t time_out)
{
    if (!token.IsValid() || device_lost)
        return false;
    if (token.queue_instance != instance_id || token.device_generation != device_generation)
        return false;
    if (!ring_registered || tracker==nullptr)
        return false;

    return tracker->WaitToken(token,time_out)==SubmissionQueryResult::Complete;
}

bool Queue::IsSubmissionComplete(const uint64_t submit_serial,const uint32_t fence_index) const
{
    if(device_lost || !submit_serial)
        return false;
    if(!ring_registered || tracker==nullptr)
        return false;

    const uint32_t fc=tracker->GetFenceCount(instance_id);
    const uint64_t sc=tracker->GetSubmitCount(instance_id);

    if(fc==0 || submit_serial>sc)
        return false;
    if((submit_serial-1)%fc != fence_index)
        return false;

    // 槽位已被后续成功提交复用时，tracker 的环复用证明给出 true（Submit 复用前等待并
    // 确认了旧信号 ⇒ 旧提交必完成），与既有语义一致。
    GpuSubmissionToken token;
    token.queue_instance=instance_id;
    token.device_generation=device_generation;
    token.submit_serial=submit_serial;
    token.fence_index=fence_index;
    token.submitted=1;

    return tracker->QueryToken(token)==SubmissionQueryResult::Complete;
}

uint32_t Queue::GetCurrentFenceIndex() const
{
    return (ring_registered && tracker!=nullptr)?tracker->GetCurrentFenceIndex(instance_id):0u;
}

uint32_t Queue::GetLastSubmittedFenceIndex() const
{
    return (ring_registered && tracker!=nullptr)?tracker->GetLastSubmittedFenceIndex(instance_id):0u;
}

uint64_t Queue::GetSubmitCount() const
{
    return (ring_registered && tracker!=nullptr)?tracker->GetSubmitCount(instance_id):0ull;
}

uint64_t Queue::GetProvenCompletedSerial() const
{
    return (ring_registered && tracker!=nullptr)?tracker->GetProvenCompletedSerial(instance_id):0ull;
}

uint32_t Queue::GetFenceCount() const
{
    return (ring_registered && tracker!=nullptr)?tracker->GetFenceCount(instance_id):fence_count;
}

SubmitResult Queue::SubmitDetailed(const VkCommandBuffer *cmd_buf,const uint32_t cb_count,
                                         const SemaphoreSubmit *waits,const uint32_t wait_count,
                                         const SemaphoreSubmit *signals,const uint32_t signal_count)
{
    // R1-D：裸 VkCommandBuffer 入口仍须检查受管命令缓冲的录制失效状态。
    for(uint32_t i=0;i<cb_count;++i)
    {
        const char *reason=nullptr;
        if(IsManagedCommandBufferPoisoned(cmd_buf?cmd_buf[i]:VK_NULL_HANDLE,&reason))
        {
            LogErrorF("[QUEUE] Submit aborted: managed raw command buffer poisoned index={}/{} reason={}",
                     i,cb_count,reason?reason:"");
            return SubmitResult::NotSubmitted(instance_id,"recording-poisoned");
        }
    }
    const bool sync_trace_enabled=ULRE_DEBUG_ON(VkSync);

    if(device_lost)
    {
        if(!device_lost_submit_reported)
        {
            device_lost_submit_reported=true;
            LogErrorF("[QUEUE] Submit blocked after VK_ERROR_DEVICE_LOST queue={:p} submit={}",
                     (void*)queue,static_cast<unsigned long long>(GetSubmitCount()+1));
        }
        // device lost 后驱动调用被前置拦截 ⇒ 确定性「未提交」
        return SubmitResult::NotSubmitted(instance_id,"device-lost");
    }

    if(!cmd_buf||cb_count==0||!queue||!device
       ||(wait_count>0&&!waits)||(signal_count>0&&!signals))
    {
        LogErrorF("[QUEUE] Submit rejected invalid arguments queue={:p} cmd_count={} wait_count={} signal_count={} fence_count={}",
                 (void*)queue,cb_count,wait_count,signal_count,fence_count);
        return SubmitResult::NotSubmitted(instance_id,"invalid-arguments");
    }

    // 设备关闭已关闭新提交准入：必须在预留 fence 槽之前拒绝。仅靠 tracker
    // 关闭不够——tracker 到 DestroyDevice 才终结，晚于静默点与资源退休。
    //
    // 准入必须是一个**窗口租约**而不是一次布尔检查：关闭线程会先封门，再在
    // 可重试的 DrainSubmitted 阶段等待本窗口退出。否则「检查通过 → 关闭完成 →
    // 旧提交进入驱动」会让静默证明与退休建立在未包含该提交的证据上。
    if(dev_attr && !dev_attr->BeginSubmitAdmission())
    {
        if(!closure_submit_reported)
        {
            closure_submit_reported=true;
            LogErrorF("[QUEUE] Submit blocked: device admissions closed queue={:p} submit={}",
                     (void*)queue,static_cast<unsigned long long>(GetSubmitCount()+1));
        }
        return SubmitResult::NotSubmitted(instance_id,"device-admissions-closed");
    }

    struct SubmitAdmissionGuard
    {
        const DeviceRuntimeState *attr = nullptr;

        ~SubmitAdmissionGuard()
        {
            if(attr)
                attr->EndSubmitAdmission();
        }
    } submit_admission_guard{dev_attr};

    // R1-1 三段式（预留 → 驱动提交 → 绑定/中止）：预留失败必须在触碰驱动之前返回，
    // 因此不产生 token、不占用 fence 槽、不推进任何计数（冻结/环满时 fail closed）。
    if(!ring_registered || tracker==nullptr)
    {
        LogErrorF("[QUEUE] Submit rejected: submission ring not registered queue={:p} fence_count={}",
                 (void*)queue,fence_count);
        return SubmitResult::NotSubmitted(instance_id,"ring-unregistered");
    }

    uint64_t submit_serial=0;
    uint32_t fence_slot=0;

    if(!tracker->ReserveSubmission(instance_id,&submit_serial,&fence_slot))
    {
        LogErrorF("[QUEUE] Submit rejected: submission ring unavailable (frozen/closed/full) queue={:p} fence_count={} submit={}",
                 (void*)queue,fence_count,
                 static_cast<unsigned long long>(tracker->GetSubmitCount(instance_id)+1));
        // 预留失败：驱动调用未发生，也没占用 fence 槽 ⇒ 确定性「未提交」
        return SubmitResult::NotSubmitted(instance_id,"ring-unavailable");
    }

    for(uint32_t i=0;i<cb_count;i++)
    {
        if(cmd_buf[i]==VK_NULL_HANDLE)
        {
            LogErrorF("[QUEUE] Submit rejected null command buffer index={}/{} queue={:p}",
                     i,cb_count,(void*)queue);
            tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);
            return SubmitResult::NotSubmitted(instance_id,"null-command-buffer");
        }
    }

    constexpr uint32_t STACK_SEM_COUNT = 16;

    VkSemaphoreSubmitInfo stack_wait_infos[STACK_SEM_COUNT];
    VkSemaphoreSubmitInfo stack_signal_infos[STACK_SEM_COUNT];
    AutoDeleteArray<VkSemaphoreSubmitInfo> heap_wait_infos;
    AutoDeleteArray<VkSemaphoreSubmitInfo> heap_signal_infos;

    VkSemaphoreSubmitInfo *wait_infos = stack_wait_infos;
    if(wait_count > STACK_SEM_COUNT)
        wait_infos = heap_wait_infos.alloc(wait_count);

    // 等待列表：逐项拷贝（按信号量类型决定 value —— 二进制必须 0）
    uint32_t real_wait_count = 0;
    for(uint32_t i=0;i<wait_count;i++)
    {
        if(!waits[i].semaphore)
            continue;

        VkSemaphoreSubmitInfo &info = wait_infos[real_wait_count++];

        info.sType      =VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        info.pNext      =nullptr;
        info.semaphore  =*waits[i].semaphore;
        info.value      =waits[i].semaphore->IsTimeline()?waits[i].value:0;
        info.stageMask  =waits[i].stage_mask;
        info.deviceIndex=0;
    }

    VkSemaphoreSubmitInfo *signal_infos = stack_signal_infos;
    if(signal_count > STACK_SEM_COUNT)
        signal_infos = heap_signal_infos.alloc(signal_count);

    // 信号列表（A1：离屏提交恒 signal，主帧提交等它）
    uint32_t real_signal_count = 0;
    for(uint32_t i=0;i<signal_count;i++)
    {
        if(!signals[i].semaphore)
            continue;

        VkSemaphoreSubmitInfo &info = signal_infos[real_signal_count++];

        info.sType      =VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        info.pNext      =nullptr;
        info.semaphore  =*signals[i].semaphore;
        info.value      =signals[i].semaphore->IsTimeline()?signals[i].value:0;
        info.stageMask  =signals[i].stage_mask;
        info.deviceIndex=0;
    }

    constexpr uint32_t STACK_CB_COUNT = 8;
    VkCommandBufferSubmitInfo stack_cb_infos[STACK_CB_COUNT];
    AutoDeleteArray<VkCommandBufferSubmitInfo> heap_cb_infos;
    VkCommandBufferSubmitInfo *cb_infos = stack_cb_infos;

    if(cb_count > STACK_CB_COUNT)
    {
        cb_infos = heap_cb_infos.alloc(cb_count);
    }

    for(uint32_t i=0;i<cb_count;i++)
    {
        cb_infos[i].sType           =VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cb_infos[i].pNext           =nullptr;
        cb_infos[i].commandBuffer   =cmd_buf[i];
        cb_infos[i].deviceMask      =0;
    }

    VkSubmitInfo2 submit_info2{};
    submit_info2.sType                      =VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit_info2.pNext                      =nullptr;
    submit_info2.flags                      =0;
    submit_info2.waitSemaphoreInfoCount     =real_wait_count;
    submit_info2.pWaitSemaphoreInfos        =real_wait_count>0?wait_infos:nullptr;
    submit_info2.commandBufferInfoCount     =cb_count;
    submit_info2.pCommandBufferInfos        =cb_infos;
    submit_info2.signalSemaphoreInfoCount   =real_signal_count;
    submit_info2.pSignalSemaphoreInfos      =real_signal_count>0?signal_infos:nullptr;

    // 槽位与序号由 tracker 预留给出（不再自持游标）。fence 对象本身由 tracker 保活。
    Fence *fence_object=tracker->GetRingFence(instance_id,fence_slot);

    if(fence_object==nullptr)
    {
        LogErrorF("[FENCE] Submit has invalid fence slot={} fence_count={} queue={:p}",
                 fence_slot,fence_count,(void*)queue);
        tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);
        return SubmitResult::NotSubmitted(instance_id,"invalid-fence-slot");
    }

    VkFence fence=*fence_object;
    if(fence==VK_NULL_HANDLE)
    {
        LogErrorF("[FENCE] Submit has null fence handle slot={} queue={:p}",
                 fence_slot,(void*)queue);
        tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);
        return SubmitResult::NotSubmitted(instance_id,"null-fence-handle");
    }

    // 槽位复用：整段「取状态 → 有限等待 → Reset → 清 queue_submitted」由 tracker 在该环的
    // fence_lock 内原子完成（§4.1「禁止查询与 reset 竞态」：其它线程的 GetStatus/Wait 不会
    // 与 Reset 同时命中同一个 VkFence）。此处不做域锁/状态锁持有，等待预算固定 1 秒。
    const VkResult recycle=tracker->RecycleFenceSlot(instance_id,fence_slot,HGL_NANO_SEC_PER_SEC);

    if(recycle!=VK_SUCCESS)
    {
        if(recycle==VK_ERROR_DEVICE_LOST)
            device_lost=true;

        // 注意：LogXxx 宏自带结尾分号，if/else 的两个分支必须加花括号，否则会产生
        // 「空语句 + illegal else」编译错误（C2181）。
        if(recycle==VK_ERROR_INITIALIZATION_FAILED)
        {
            LogErrorF("[FENCE] Submit fence slot unavailable slot={} fence_count={} queue={:p}",
                     fence_slot,fence_count,(void*)queue);
        }
        else
        {
            LogErrorF("[FENCE] Submit cannot reuse fence slot={} fence={:p} result={} next_submit={} queue={:p}",
                     fence_slot,(void*)fence,static_cast<int>(recycle),
                     static_cast<unsigned long long>(submit_serial),(void*)queue);
        }

        tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);
        // 槽位复用失败发生在 vkQueueSubmit2 之前 ⇒ 驱动调用确定未发生
        return SubmitResult::NotSubmitted(instance_id,"fence-slot-recycle-failed");
    }

    // R3-E 注入点②：驱动提交失败 / 结果不可判定。位置在预留与 fence 槽回收之后、
    // 真实 vkQueueSubmit2 之前 ⇒ 不产生真实 GPU 工作，也不会留下「已在飞却未
    // MarkFenceSubmitted」的 fence。从事务视角这与「驱动返回错误、可能已部分入队」
    // 完全一致：调用方必须按 Failed/Unknown 保守处理，绝不当作 NotSubmitted。
    if(SubmissionFaults::Consume(kSubmissionFaultSubmitDriverFail))
    {
        tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);
        LogErrorF("[QUEUE] Submit injected driver failure queue={:p} submit={} (injected-driver-fail)",
                 (void*)queue,static_cast<unsigned long long>(submit_serial));
        return SubmitResult::Failed(instance_id,"injected-driver-fail");
    }

    if(SubmissionFaults::Consume(kSubmissionFaultSubmitUnknown))
    {
        tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);
        LogErrorF("[QUEUE] Submit injected undecidable result queue={:p} submit={} (injected-unknown)",
                 (void*)queue,static_cast<unsigned long long>(submit_serial));
        return SubmitResult::Unknown(instance_id,"injected-unknown");
    }

    // C4-A：token 只在本次调用成功的瞬间由 CommitSubmission 写入；
    // 失败路径绝不能把上一次的 token 交出去。
    GpuSubmissionToken new_token;
    new_token.Reset();
    bool binding_failed=false;

    VkResult result;
    {
        // 同一物理 VkQueue 的串行化域：vkQueueSubmit2 与 Present / WaitQueue 互斥（§4.1，
        // 多个 wrapper 共享 graphics 队列时尤其重要）。域锁内不再取状态锁。
        QueueSyncGuard guard(tracker,queue);

        if(dev_attr&&dev_attr->queue_submit2)
            result=dev_attr->queue_submit2(queue,1,&submit_info2,fence);
        else
            result=vkQueueSubmit2(queue,1,&submit_info2,fence);
    }

    if(result==VK_SUCCESS)
    {
        // fence 已归 tracker 所有，标记「在飞」也经由 tracker（环 fence_lock 内）。
        tracker->MarkFenceSubmitted(instance_id,fence_slot);

        // 提交已成功 ⇒ 绑定必须成功（不分配内存、环已预留）。失败只可能是内部一致性
        // 缺陷：此时驱动侧提交已发生（不可撤回、不可当作未提交），token 又无法证明，
        // 因此判 Unknown，让上层按「未知提交」冻结事务，绝不判为 Submitted/NotSubmitted。
        if(!tracker->CommitSubmission(instance_id,submit_serial,fence_slot,&new_token))
        {
            device_lost=true;
            LogErrorF("[QUEUE] CommitSubmission FAILED after successful vkQueueSubmit2 queue={:p} slot={} submit={}",
                     (void*)queue,fence_slot,static_cast<unsigned long long>(submit_serial));
            new_token.Reset();
            binding_failed=true;
        }
    }
    else
    {
        tracker->AbandonSubmission(instance_id,submit_serial,fence_slot);

        if(result==VK_ERROR_DEVICE_LOST)
            device_lost=true;
        LogErrorF("[QUEUE] vkQueueSubmit2 failed result={} queue={:p} fence={:p} fence_slot={} submit={} cmd_count={} wait_count={} signal_count={}",
                 static_cast<int>(result),(void*)queue,(void*)fence,fence_slot,
                 static_cast<unsigned long long>(submit_serial),cb_count,real_wait_count,real_signal_count);
    }

    // Enable with channels.vksync = true in ULRE_DEBUG.toml to capture successful submit dependencies.
    // On failure, always dump the same data so the first error remains actionable.
#if ULRE_ENABLE_DEBUG_BRIDGE
    SyncTrace::OnSubmit(submit_serial,result==VK_SUCCESS);
#endif

    if(sync_trace_enabled||result!=VK_SUCCESS)
    {
        LogInfoF("[QUEUE][SYNC] submit={} result={} queue={:p} fence={:p} fence_slot={} cmd_count={} wait_count={} signal_count={}",
                static_cast<unsigned long long>(submit_serial),
                static_cast<int>(result),(void*)queue,(void*)fence,fence_slot,
                cb_count,real_wait_count,real_signal_count);

        for(uint32_t i=0;i<cb_count;i++)
            LogInfoF("[QUEUE][SYNC]   cmd[{}]={:p}",i,(void*)cmd_buf[i]);

        uint32_t wait_info_index=0;
        for(uint32_t i=0;i<wait_count;i++)
        {
            if(!waits[i].semaphore)
                continue;

            const VkSemaphoreSubmitInfo &info=wait_infos[wait_info_index++];
            LogInfoF("[QUEUE][SYNC]   wait[{}] semaphore={:p} type={} value={} stage=0x{:x}",
                    wait_info_index-1,(void*)info.semaphore,
                    waits[i].semaphore->IsTimeline()?"timeline":"binary",
                    static_cast<unsigned long long>(info.value),
                    static_cast<unsigned long long>(info.stageMask));
        }

        uint32_t signal_info_index=0;
        for(uint32_t i=0;i<signal_count;i++)
        {
            if(!signals[i].semaphore)
                continue;

            const VkSemaphoreSubmitInfo &info=signal_infos[signal_info_index++];
            LogInfoF("[QUEUE][SYNC]   signal[{}] semaphore={:p} type={} value={} stage=0x{:x}",
                    signal_info_index-1,(void*)info.semaphore,
                    signals[i].semaphore->IsTimeline()?"timeline":"binary",
                    static_cast<unsigned long long>(info.value),
                    static_cast<unsigned long long>(info.stageMask));
        }
    }

    if(result==VK_SUCCESS)
    {
        if(binding_failed)
        {
            // 驱动已接受提交，但跟踪器绑定失败 ⇒ 不可判定（绝非"未提交"）
            return SubmitResult::Unknown(instance_id,"commit-binding-failed");
        }
#if ULRE_ENABLE_PROFILING
        if(GpuQueryProfiler *profiler=GpuQueryProfiler::GetActive())
            for(uint32_t i=0;i<cb_count;++i)
                profiler->CommandBufferSubmitted(cmd_buf[i],this,new_token);
#endif
        return SubmitResult::Success(new_token,instance_id);
    }

    // 驱动调用已发生且返回错误：可能已部分入队，禁止按"未提交"回滚
    return SubmitResult::Failed(instance_id,"vkqueuesubmit2-failed");
}

bool Queue::Submit(const VkCommandBuffer *cmd_buf,const uint32_t cb_count,
                         const SemaphoreSubmit *waits,const uint32_t wait_count,
                         const SemaphoreSubmit *signals,const uint32_t signal_count,
                         GpuSubmissionToken *out_token)
{
    // C4-A：失败路径绝不能留下上一次的 token。
    if (out_token)
        out_token->Reset();

    const SubmitResult result=SubmitDetailed(cmd_buf,cb_count,waits,wait_count,signals,signal_count);

    // 语义等价于旧的 result==VK_SUCCESS：驱动调用成功即返回 true 并交出成对 token。
    // 唯一被收紧的路径是「驱动成功但跟踪器绑定失败」的内部一致性缺陷（旧实现返回 true
    // 却交出空 token）；现在按 false 处理，与该路径同时置位的 device_lost 一致。
    if (result.IsSubmitted() && out_token)
        *out_token = result.token;

    return result.IsSubmitted();
}

SubmitResult Queue::SubmitDetailed(CommandBuffer *cmd_buf,
                                         const SemaphoreSubmit *waits,const uint32_t wait_count,
                                         const SemaphoreSubmit *signals,const uint32_t signal_count)
{
    if(!cmd_buf)
        return SubmitResult::NotSubmitted(instance_id,"null-command-buffer-object");

    return SubmitDetailed(&cmd_buf,1,waits,wait_count,signals,signal_count);
}

SubmitResult Queue::SubmitDetailed(CommandBuffer *const *cmd_bufs,const uint32_t cb_count,
                                         const SemaphoreSubmit *waits,const uint32_t wait_count,
                                         const SemaphoreSubmit *signals,const uint32_t signal_count)
{
    if(!cmd_bufs||cb_count==0)
        return SubmitResult::NotSubmitted(instance_id,"null-command-buffer-object");

    // Keep device-close admission for the complete UseSet transaction, not only
    // the nested raw Vk submit. A close racing after driver return must wait until
    // Commit/Cancel/MarkUnknown has settled every command unit.
    if(dev_attr && !dev_attr->BeginSubmitAdmission())
        return SubmitResult::NotSubmitted(instance_id,"device-admissions-closed");

    struct SubmitTransactionGuard
    {
        const DeviceRuntimeState *attr = nullptr;

        ~SubmitTransactionGuard()
        {
            if(attr)
                attr->EndSubmitAdmission();
        }
    } submit_transaction_guard{dev_attr};

    // ── 驱动前：录制失效门（整批先检，含零用途命令单元）─────────────────
    for(uint32_t i=0;i<cb_count;i++)
    {
        if(!cmd_bufs[i])
            return SubmitResult::NotSubmitted(instance_id,"null-command-buffer-object");

        if(cmd_bufs[i]->IsRecordingPoisoned())
        {
            const char *const reason=cmd_bufs[i]->GetUseSet().GetUsePoisonReason();
            LogErrorF("[QUEUE] Submit aborted: recording poisoned index={}/{} cmd={:p} reason={}",
                     i,cb_count,(void*)(VkCommandBuffer)*cmd_bufs[i],reason?reason:"");
            return SubmitResult::NotSubmitted(instance_id,"recording-poisoned");
        }
    }

    // ── 驱动前：收口录制 ────────────────────────────────────────────────
    for(uint32_t i=0;i<cb_count;i++)
    {
        if(cmd_bufs[i]->IsBegin())
        {
            if(!cmd_bufs[i]->End())
            {
                LogErrorF("[QUEUE] Submit aborted: command buffer end failed index={}/{} cmd={:p} queue={:p}",
                         i,cb_count,(void*)(VkCommandBuffer)*cmd_bufs[i],(void*)queue);
                return SubmitResult::NotSubmitted(instance_id,"end-command-buffer-failed");
            }
            if(cmd_bufs[i]->IsRecordingPoisoned())
                return SubmitResult::NotSubmitted(instance_id,"recording-poisoned");
        }
        else if(cmd_bufs[i]->IsRecordingPoisoned())
            return SubmitResult::NotSubmitted(instance_id,"recording-poisoned");
    }

    // ── 驱动前：共享证据预留（全有或全无）────────────────────────────────
    //
    // 只有「确实登记了用途」或「已进入关闭协议」的命令单元才参与门禁；
    // 尚未接入用途登记的空录制命令单元不进 UseSetSubmitGroup（避免阻塞连续 Begin
    // 或在故障注入时永久冻结复用命令缓冲），但若已进入 Recorded 态则记录下来，
    // 提交成功后即刻收口，防止 UseSetAuditRecorded 永久滞留。
    ResourceUseSet *active_sets[kResourceUseSetMaxGroup];
    uint32_t active_count=0;
    CommandBuffer *empty_recorded[kResourceUseSetMaxGroup];
    uint32_t empty_recorded_count=0;

    for(uint32_t i=0;i<cb_count;i++)
    {
        ResourceUseSet &us=cmd_bufs[i]->GetUseSet();
        if(us.GetActiveUseCount()==0u && !us.IsClosing())
        {
            if(us.GetState()==ResourceUseSetState::Recorded &&
               empty_recorded_count<kResourceUseSetMaxGroup)
            {
                empty_recorded[empty_recorded_count++]=cmd_bufs[i];
            }
            continue;
        }

        if(active_count>=kResourceUseSetMaxGroup)
        {
            LogErrorF("[QUEUE] Submit rejected before driver: too many active use-sets queue={:p} count={} max={}",
                     (void*)queue,cb_count,kResourceUseSetMaxGroup);
            return SubmitResult::NotSubmitted(instance_id,"group-capacity-exhausted");
        }
        active_sets[active_count++]=&us;
    }

    UseSetSubmitGroup group;
    if(active_count>0)
    {
        const FrameDiag gd=group.Prepare(active_sets,active_count);
        if(!gd.Ok())
        {
            LogErrorF("[QUEUE] Submit rejected before driver: use-set group queue={:p} reason={}",
                     (void*)queue,gd.reason);
            return SubmitResult::NotSubmitted(instance_id,gd.reason);
        }
    }

    // ── 驱动调用（唯一一次）─────────────────────────────────────────────
    constexpr uint32_t STACK_CMD_COUNT=kResourceUseSetMaxGroup;
    VkCommandBuffer stack_cmds[STACK_CMD_COUNT];
    AutoDeleteArray<VkCommandBuffer> heap_cmds;
    VkCommandBuffer *vk_cmds=stack_cmds;

    if(cb_count>STACK_CMD_COUNT)
        vk_cmds=heap_cmds.alloc(cb_count);

    for(uint32_t i=0;i<cb_count;i++)
        vk_cmds[i]=*cmd_bufs[i];

    const SubmitResult result=SubmitDetailed(vk_cmds,cb_count,waits,wait_count,signals,signal_count);

    if(submit_handoff_barrier_for_testing_)
        submit_handoff_barrier_for_testing_(submit_handoff_barrier_user_);

    // ── 驱动后：零分配交接，按真实结果三态分派 ───────────────────────────
    if(active_count>0)
    {
        if(result.IsSubmitted())
            group.Commit(result.token);
        else if(result.IsDeterministicNotSubmitted())
            group.Cancel(result.reason);
        else
            group.MarkUnknown(result.reason);
    }

    if(result.IsSubmitted())
    {
        for(uint32_t i=0;i<empty_recorded_count;i++)
        {
            ResourceUseSet &us=empty_recorded[i]->GetUseSet();
            if(us.GetState()==ResourceUseSetState::Recorded &&
               us.RequestDiscard("empty-submit").Ok())
            {
                (void)us.ConfirmDiscard(empty_recorded[i]->GetUseOwner(),"empty-submit");
            }
        }
    }

    return result;
}

bool Queue::Submit(CommandBuffer *cmd_buf,
                         const SemaphoreSubmit *waits,const uint32_t wait_count,
                         const SemaphoreSubmit *signals,const uint32_t signal_count,
                         GpuSubmissionToken *out_token)
{
    if(out_token)
        out_token->Reset();

    const SubmitResult result=SubmitDetailed(cmd_buf,waits,wait_count,signals,signal_count);

    if (result.IsSubmitted() && out_token)
        *out_token = result.token;

    return result.IsSubmitted();
}
}//namespace hgl::render::vulkan
