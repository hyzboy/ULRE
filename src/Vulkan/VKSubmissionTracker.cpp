#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/vk/VKFence.h>

namespace hgl::graph{

/* ============================================================================
 * SubmissionRing / QueueDomain —— 定义在实现文件内，头文件只前向声明。
 * ==========================================================================*/

struct SubmissionRing
{
    uint64_t    ring_id             = 0;    ///< 提交环进程唯一身份（DeviceQueue::instance_id）
    VkQueue     vk_queue            = (VkQueue)0;
    uint32_t    fence_count         = 0;    ///< fence 环槽位数（>=1）
    uint64_t    submit_count        = 0;    ///< 成功提交总数（只在 CommitSubmission 推进）
    uint32_t    current_fence       = 0;    ///< 下一次提交将占用的槽位
    uint32_t    last_submitted_fence= 0;
    uint64_t    next_epoch          = 1;    ///< 记录槽复用代数
    uint64_t    reserved_serial     = 0;    ///< 0 = 无未绑定预留
    uint32_t    reserved_slot       = 0;
    int         head                = 0;    ///< records[0,head) 已逻辑回收
    bool        wrapper_registered  = false;
    bool        frozen              = false;///< 序号逼近回绕，fail-closed
    bool        device_lost         = false;

    Fence     **fences              = nullptr;  ///< 移交所有权的 fence 环（可为空 = 仅外部探针）

    hgl::ValueArray<SubmissionRecord> records;
};

struct QueueDomain
{
    VkQueue queue = (VkQueue)0;
    Mutex   mutex;
};

/* ============================================================================
 * SubmissionEvidence
 * ==========================================================================*/

SubmissionEvidence::~SubmissionEvidence()
{
    if(tracker!=nullptr)
    {
        tracker->ReleaseEvidence(ring_id,serial,epoch);
        tracker=nullptr;
    }
}

SubmissionEvidence::SubmissionEvidence(const SubmissionEvidence &other)
    :tracker(other.tracker)
    ,ring_id(other.ring_id)
    ,serial(other.serial)
    ,epoch(other.epoch)
    ,token(other.token)
{
    if(tracker!=nullptr)
        tracker->AcquireExtraLease(ring_id,serial,epoch);
}

SubmissionEvidence & SubmissionEvidence::operator=(const SubmissionEvidence &other)
{
    if(this==&other)
        return *this;

    if(tracker!=nullptr)
        tracker->ReleaseEvidence(ring_id,serial,epoch);

    tracker=other.tracker;
    ring_id=other.ring_id;
    serial=other.serial;
    epoch=other.epoch;
    token=other.token;

    if(tracker!=nullptr)
        tracker->AcquireExtraLease(ring_id,serial,epoch);

    return *this;
}

SubmissionEvidence::SubmissionEvidence(SubmissionEvidence &&other) noexcept
    :tracker(other.tracker)
    ,ring_id(other.ring_id)
    ,serial(other.serial)
    ,epoch(other.epoch)
    ,token(other.token)
{
    other.tracker=nullptr;
    other.ring_id=0;
    other.serial=0;
    other.epoch=0;
    other.token=GpuSubmissionToken();
}

SubmissionEvidence & SubmissionEvidence::operator=(SubmissionEvidence &&other) noexcept
{
    if(this==&other)
        return *this;

    if(tracker!=nullptr)
        tracker->ReleaseEvidence(ring_id,serial,epoch);

    tracker=other.tracker;
    ring_id=other.ring_id;
    serial=other.serial;
    epoch=other.epoch;
    token=other.token;

    other.tracker=nullptr;
    other.ring_id=0;
    other.serial=0;
    other.epoch=0;
    other.token=GpuSubmissionToken();

    return *this;
}

const GpuSubmissionToken & SubmissionEvidence::GetToken() const
{
    return token;
}

SubmissionQueryResult SubmissionEvidence::Query() const
{
    if(tracker==nullptr)
        return SubmissionQueryResult::Error;

    return tracker->QueryToken(token);
}

SubmissionQueryResult SubmissionEvidence::Wait(const uint64_t timeout_ns)
{
    if(tracker==nullptr)
        return SubmissionQueryResult::Error;

    return tracker->WaitToken(token,timeout_ns);
}

void SubmissionEvidence::Release()
{
    if(tracker!=nullptr)
    {
        tracker->ReleaseEvidence(ring_id,serial,epoch);
        tracker=nullptr;
        ring_id=0;
        serial=0;
        epoch=0;
        token=GpuSubmissionToken();
    }
}

/* ============================================================================
 * QueueSyncGuard
 * ==========================================================================*/

QueueSyncGuard::QueueSyncGuard(SubmissionTracker *tracker_,VkQueue queue)
    :tracker(tracker_)
    ,mutex(nullptr)
    ,held(false)
{
    if(tracker==nullptr || queue==(VkQueue)0)
        return;

    mutex=tracker->GetQueueSyncMutex(queue);
    if(mutex!=nullptr)
    {
        mutex->Lock();
        held=true;
    }
}

QueueSyncGuard::~QueueSyncGuard()
{
    Unlock();
}

bool QueueSyncGuard::TryLock(const double timeout_seconds)
{
    if(held)
        return true;

    if(mutex==nullptr)
        return false;

    held=mutex->WaitLock(timeout_seconds);
    return held;
}

void QueueSyncGuard::Unlock()
{
    if(held && mutex!=nullptr)
        mutex->Unlock();

    held=false;
}

/* ============================================================================
 * SubmissionTracker
 * ==========================================================================*/

SubmissionTracker::SubmissionTracker(const uint64_t device_generation_,const uint32_t max_records_per_ring_,
                                     const uint64_t serial_freeze_limit_)
    :device_generation(device_generation_)
    ,serial_freeze_limit(serial_freeze_limit_<1u?1u:serial_freeze_limit_)
    ,max_records_per_ring(max_records_per_ring_<1u?1u:max_records_per_ring_)
    ,probe(nullptr)
    ,closed(false)
    ,total_reservations(0)
    ,rejected_reservations(0)
    ,wrap_reported(false)
{
}

SubmissionTracker::~SubmissionTracker()
{
    uint32_t leaks=0;

    {
        MutexLock lock(&state_lock);

        leaks=GetOutstandingLeaseCountLocked();

        for(int i=0;i<rings.GetCount();++i)
        {
            SubmissionRing *ring=rings[i];

            // fence 环由 tracker 托管（移交所有权），必须在 VkDevice 销毁前释放。
            if(ring->fences!=nullptr)
            {
                for(uint32_t f=0;f<ring->fence_count;++f)
                {
                    if(ring->fences[f]!=nullptr)
                        delete ring->fences[f];
                }

                delete[] ring->fences;
                ring->fences=nullptr;
            }

            delete ring;
        }

        rings.ClearAndDeallocate();

        for(int i=0;i<domains.GetCount();++i)
            delete domains[i];

        domains.ClearAndDeallocate();
    }

    if(leaks!=0u)
        LogWarning(u8"tracker 销毁时仍有 %u 个未释放证据租约（租约生命周期必须短于 tracker）",leaks);
}

void SubmissionTracker::SetProbe(ISubmissionProbe *probe_)
{
    MutexLock lock(&state_lock);

    probe=probe_;
}

SubmissionRing * SubmissionTracker::FindRing(const uint64_t ring_id) const
{
    for(int i=0;i<rings.GetCount();++i)
    {
        if(rings[i]->ring_id==ring_id)
            return rings[i];
    }

    return nullptr;
}

QueueDomain * SubmissionTracker::FindDomain(const VkQueue queue) const
{
    for(int i=0;i<domains.GetCount();++i)
    {
        if(domains[i]->queue==queue)
            return domains[i];
    }

    return nullptr;
}

bool SubmissionTracker::IsProvableCompleteLocked(const SubmissionRing &ring,const SubmissionRecord &record) const
{
    if(record.state==SubmissionRecordState::Complete)
        return true;

    if(record.state!=SubmissionRecordState::Submitted)
        return false;

    // 后续提交已绕过该槽位 ⇒ 旧 fence 必然被等待过 ⇒ 可证明完成（无需探针）。
    return (ring.submit_count>=record.token.submit_serial) &&
           ((ring.submit_count-record.token.submit_serial)>=ring.fence_count);
}

SubmissionQueryResult SubmissionTracker::EvaluateLocked(const SubmissionRing &ring,const SubmissionRecord &record) const
{
    if(record.state==SubmissionRecordState::Abandoned)
        return SubmissionQueryResult::Error;

    if(record.state==SubmissionRecordState::Reserved)
        return SubmissionQueryResult::Error;     // 预留未绑定：不可能完成

    if(ring.device_lost)
        return SubmissionQueryResult::DeviceLost;

    if(IsProvableCompleteLocked(ring,record))
        return SubmissionQueryResult::Complete;

    return SubmissionQueryResult::Pending;       // 需由探针判定
}

bool SubmissionTracker::RecycleRingHead(SubmissionRing &ring)
{
    for(;;)
    {
        if(ring.records.GetCount()-ring.head<(int)max_records_per_ring)
            return true;

        if(ring.head>=ring.records.GetCount())
            return true;

        const SubmissionRecord &front=ring.records[ring.head];

        if(front.lease_count!=0u)
            return false;                        // 仍被持有：拒绝预留（fail-closed）

        // Abandoned 记录从未到达 GPU，立即可回收；其余必须有环复用证明。
        if(front.state!=SubmissionRecordState::Abandoned &&
           !IsProvableCompleteLocked(ring,front))
            return false;                        // 无法证明完成：拒绝预留（fail-closed）

        ++ring.head;

        if(ring.head>=32 || (ring.head*2)>=ring.records.GetCount())
        {
            ring.records.Delete(0,ring.head);
            ring.head=0;
        }
    }
}

bool SubmissionTracker::RegisterRing(const uint64_t ring_id,const VkQueue vk_queue,const uint32_t fence_count,
                                    Fence ** fences)
{
    if(ring_id==0u || vk_queue==(VkQueue)0 || fence_count==0u)
    {
        LogError(u8"RegisterRing 参数非法：ring_id=%llu vk_queue=%llu fence_count=%u",
                 (unsigned long long)ring_id,(unsigned long long)(size_t)vk_queue,fence_count);
        return false;
    }

    if(fences!=nullptr)
    {
        for(uint32_t f=0;f<fence_count;++f)
        {
            if(fences[f]==nullptr)
            {
                LogWarning(u8"提交环 %llu 的 fence 槽位 %u 为空，该槽位的完成只能由外部探针判定",
                           (unsigned long long)ring_id,f);
            }
        }
    }

    MutexLock lock(&state_lock);

    if(closed)
        return false;

    if(FindRing(ring_id)!=nullptr)
    {
        LogError(u8"提交环 %llu 重复注册", (unsigned long long)ring_id);
        return false;
    }

    SubmissionRing *ring=new SubmissionRing();

    ring->ring_id=ring_id;
    ring->vk_queue=vk_queue;
    ring->fence_count=fence_count;
    ring->fences=fences;
    ring->wrapper_registered=true;
    ring->records.Reserve((int)(max_records_per_ring+8u));

    rings.Add(ring);

    return true;
}

bool SubmissionTracker::UnregisterRing(const uint64_t ring_id)
{
    MutexLock lock(&state_lock);

    SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr)
        return false;

    ring->wrapper_registered=false;
    ring->vk_queue=(VkQueue)0;

    // 记录与 fence 环必须继续存活，直到全部可判定/可回收为止。
    return true;
}

bool SubmissionTracker::IsRingRegistered(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return (ring!=nullptr) && ring->wrapper_registered;
}

bool SubmissionTracker::HasRing(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    return FindRing(ring_id)!=nullptr;
}

uint32_t SubmissionTracker::GetRingCount() const
{
    MutexLock lock(&state_lock);

    return (uint32_t)rings.GetCount();
}

bool SubmissionTracker::ReserveSubmission(uint64_t ring_id,uint64_t *out_serial,uint32_t *out_slot)
{
    if(out_serial!=nullptr)
        *out_serial=0;
    if(out_slot!=nullptr)
        *out_slot=0;

    if(out_serial==nullptr || out_slot==nullptr)
        return false;

    MutexLock lock(&state_lock);

    ++total_reservations;

    SubmissionRing *ring=FindRing(ring_id);

    if(closed || ring==nullptr || ring->frozen || ring->device_lost || !ring->wrapper_registered)
    {
        ++rejected_reservations;
        return false;
    }

    if(ring->reserved_serial!=0u)
    {
        // 同一环同时只允许一个未绑定预留：调用方漏了 Commit/Abandon。
        ++rejected_reservations;
        LogError(u8"提交环 %llu 存在未绑定的预留（serial=%llu），拒绝新提交",
                 (unsigned long long)ring_id,(unsigned long long)ring->reserved_serial);
        return false;
    }

    // 序号逼近回绕：环冻结并永久拒绝提交（fail-closed）。
    if(ring->submit_count>=serial_freeze_limit)
    {
        ring->frozen=true;

        if(not wrap_reported)
        {
            wrap_reported=true;
            LogError(u8"submit_serial 逼近回绕，提交环 %llu 已冻结", (unsigned long long)ring_id);
        }

        ++rejected_reservations;
        return false;
    }

    if(not RecycleRingHead(*ring))
    {
        ++rejected_reservations;
        LogWarning(u8"提交环 %llu 记录已满且队首仍被持有，拒绝提交（fail-closed）",(unsigned long long)ring_id);
        return false;
    }

    SubmissionRecord record;

    record.token.queue_instance   = ring->ring_id;
    record.token.device_generation= device_generation;
    record.token.submit_serial    = ring->submit_count+1u;
    record.token.fence_index      = ring->current_fence;
    record.token.submitted        = 0u;      // Commit 时置 1
    record.epoch                  = ring->next_epoch++;
    record.lease_count            = 0u;
    record.state                  = SubmissionRecordState::Reserved;

    ring->records.Add(record);

    ring->reserved_serial=record.token.submit_serial;
    ring->reserved_slot =record.token.fence_index;

    *out_serial=record.token.submit_serial;
    *out_slot =record.token.fence_index;

    return true;
}

bool SubmissionTracker::CommitSubmission(const uint64_t ring_id,const uint64_t serial,const uint32_t slot,
                                         GpuSubmissionToken *out_token)
{
    if(out_token!=nullptr)
        out_token->Reset();

    MutexLock lock(&state_lock);

    SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr || serial==0u || ring->reserved_serial!=serial || ring->reserved_slot!=slot)
    {
        LogError(u8"CommitSubmission 预留不匹配：ring=%llu serial=%llu slot=%u",
                 (unsigned long long)ring_id,(unsigned long long)serial,slot);
        return false;
    }

    const int index=ring->records.GetCount()-1;

    if(index<0)
    {
        LogError(u8"CommitSubmission 找不到预留记录：ring=%llu",(unsigned long long)ring_id);
        ring->reserved_serial=0;
        return false;
    }

    SubmissionRecord &record=ring->records[index];

    if(record.state!=SubmissionRecordState::Reserved || record.token.submit_serial!=serial)
    {
        LogError(u8"CommitSubmission 记录状态异常：ring=%llu serial=%llu state=%d",
                 (unsigned long long)ring_id,(unsigned long long)serial,(int)record.state);
        ring->reserved_serial=0;
        return false;
    }

    record.state=SubmissionRecordState::Submitted;
    record.token.submitted=1u;

    ring->last_submitted_fence=slot;
    ring->reserved_serial=0;

    if(++ring->submit_count==0u)
        ring->frozen=true;

    if(++ring->current_fence==ring->fence_count)
        ring->current_fence=0;

    if(out_token!=nullptr)
        *out_token=record.token;

    return true;
}

void SubmissionTracker::AbandonSubmission(const uint64_t ring_id,const uint64_t serial,const uint32_t slot)
{
    MutexLock lock(&state_lock);

    SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr)
        return;

    if(ring->reserved_serial==serial && ring->reserved_slot==slot)
    {
        const int index=ring->records.GetCount()-1;

        if(index>=0 && ring->records[index].token.submit_serial==serial)
            ring->records[index].state=SubmissionRecordState::Abandoned;

        ring->reserved_serial=0;
        return;
    }

    for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
    {
        if(ring->records[i].token.submit_serial==serial)
        {
            ring->records[i].state=SubmissionRecordState::Abandoned;
            return;
        }
    }
}

bool SubmissionTracker::AcquireEvidence(const GpuSubmissionToken &token,SubmissionEvidence *out)
{
    if(out!=nullptr)
        out->Release();

    if(out==nullptr || closed || not token.IsValid())
        return false;

    MutexLock lock(&state_lock);

    if(token.device_generation!=device_generation)
        return false;

    SubmissionRing *ring=FindRing(token.queue_instance);

    if(ring==nullptr)
        return false;

    // 设备丢失的环不再发放新租约：既有租约仍可查询到 DeviceLost。
    if(ring->device_lost)
        return false;

    if(token.fence_index>=ring->fence_count || token.submit_serial>ring->submit_count)
        return false;

    if(((token.submit_serial-1u)%ring->fence_count)!=token.fence_index)
        return false;

    for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
    {
        SubmissionRecord &record=ring->records[i];

        if(record.token.submit_serial!=token.submit_serial)
            continue;

        if(record.state==SubmissionRecordState::Abandoned || record.state==SubmissionRecordState::Reserved)
            return false;

        ++record.lease_count;

        out->tracker=this;
        out->ring_id=ring->ring_id;
        out->serial=record.token.submit_serial;
        out->epoch=record.epoch;
        out->token=record.token;

        return true;
    }

    return false;   // 记录已回收：不猜测
}

void SubmissionTracker::AcquireExtraLease(const uint64_t ring_id,const uint64_t serial,const uint64_t epoch)
{
    MutexLock lock(&state_lock);

    SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr)
        return;

    for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
    {
        if(ring->records[i].token.submit_serial==serial && ring->records[i].epoch==epoch)
        {
            ++ring->records[i].lease_count;
            return;
        }
    }
}

void SubmissionTracker::ReleaseEvidence(const uint64_t ring_id,const uint64_t serial,const uint64_t epoch)
{
    MutexLock lock(&state_lock);

    SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr)
        return;

    for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
    {
        SubmissionRecord &record=ring->records[i];

        if(record.token.submit_serial!=serial || record.epoch!=epoch)
            continue;

        if(record.lease_count>0u)
            --record.lease_count;

        return;
    }
}

SubmissionQueryResult SubmissionTracker::QueryToken(const GpuSubmissionToken &token) const
{
    SubmissionRecord snapshot;
    SubmissionQueryResult verdict;
    bool probe_needed=false;
    Fence * slot_fence=nullptr;

    {
        MutexLock lock(&state_lock);

        if(closed)
            return SubmissionQueryResult::Error;

        if(not token.IsValid() || token.device_generation!=device_generation)
            return SubmissionQueryResult::Invalid;

        const SubmissionRing *ring=FindRing(token.queue_instance);

        if(ring==nullptr)
            return SubmissionQueryResult::Invalid;

        if(token.fence_index>=ring->fence_count || token.submit_serial>ring->submit_count)
            return SubmissionQueryResult::Invalid;

        if(((token.submit_serial-1u)%ring->fence_count)!=token.fence_index)
            return SubmissionQueryResult::Invalid;

        bool found=false;

        for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
        {
            if(ring->records[i].token.submit_serial==token.submit_serial)
            {
                snapshot=ring->records[i];
                found=true;
                break;
            }
        }

        if(not found)
            return SubmissionQueryResult::Invalid;   // 记录已回收

        if(ring->fences!=nullptr)
            slot_fence=ring->fences[token.fence_index];

        verdict=EvaluateLocked(*ring,snapshot);
        probe_needed=(verdict==SubmissionQueryResult::Pending);
    }

    if(not probe_needed)
        return verdict;

    ISubmissionProbe *local_probe;

    {
        MutexLock lock(&state_lock);
        local_probe=probe;
    }

    SubmissionQueryResult backend;

    if(local_probe!=nullptr)
    {
        backend=local_probe->Probe(snapshot);
    }
    else if(slot_fence!=nullptr)
    {
        // 默认后端：直接查该槽位 fence（锁外调用，永不等待）。
        const VkResult status=slot_fence->GetStatus();

        if(status==VK_SUCCESS)
            backend=SubmissionQueryResult::Complete;
        else if(status==VK_NOT_READY)
            backend=SubmissionQueryResult::Pending;
        else if(status==VK_ERROR_DEVICE_LOST)
            backend=SubmissionQueryResult::DeviceLost;
        else
        {
            GLogError(u8"提交环 %llu 槽位 %u 的 fence 状态查询失败 res=%d",
                     (unsigned long long)token.queue_instance,(unsigned)token.fence_index,
                     static_cast<int>(status));
            backend=SubmissionQueryResult::Error;
        }
    }
    else
    {
        // 既无外部探针也无 fence 环 ⇒ 只能依赖环复用证明；证明不成立时不得声称完成。
        backend=SubmissionQueryResult::Pending;
    }

    if(backend==SubmissionQueryResult::Complete || backend==SubmissionQueryResult::DeviceLost)
    {
        MutexLock lock(&state_lock);

        SubmissionRing *ring=FindRing(token.queue_instance);

        if(ring!=nullptr)
        {
            if(backend==SubmissionQueryResult::DeviceLost)
            {
                // 设备丢失是不可逆事实：整环标记，之后的查询一律返回 DeviceLost。
                ring->device_lost=true;
            }
            else
            {
                for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
                {
                    if(ring->records[i].token.submit_serial==token.submit_serial)
                    {
                        ring->records[i].state=SubmissionRecordState::Complete;
                        break;
                    }
                }
            }
        }
    }

    return backend;
}

SubmissionQueryResult SubmissionTracker::WaitToken(const GpuSubmissionToken &token,const uint64_t timeout_ns) const
{
    const SubmissionQueryResult fast=QueryToken(token);

    if(fast!=SubmissionQueryResult::Pending)
        return fast;

    ISubmissionProbe *local_probe=nullptr;
    SubmissionRecord snapshot;
    Fence * slot_fence=nullptr;

    {
        MutexLock lock(&state_lock);

        local_probe=probe;

        SubmissionRing *ring=FindRing(token.queue_instance);

        if(ring==nullptr)
            return SubmissionQueryResult::Invalid;

        if(token.fence_index>=ring->fence_count)
            return SubmissionQueryResult::Invalid;

        if(ring->fences!=nullptr)
            slot_fence=ring->fences[token.fence_index];

        bool found=false;

        for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
        {
            if(ring->records[i].token.submit_serial==token.submit_serial)
            {
                snapshot=ring->records[i];
                found=true;
                break;
            }
        }

        if(not found)
            return SubmissionQueryResult::Invalid;
    }

    if(local_probe==nullptr)
    {
        // 无外部探针 ⇒ 用移交的 fence 环做有限等待（仍在锁外调用 Vk）。
        if(slot_fence==nullptr)
            return SubmissionQueryResult::Pending;

        const VkResult status=slot_fence->Wait(timeout_ns);

        if(status==VK_TIMEOUT||status==VK_NOT_READY)
            return SubmissionQueryResult::Pending;

        if(status==VK_ERROR_DEVICE_LOST)
        {
            MutexLock lock(&state_lock);

            SubmissionRing *ring=FindRing(token.queue_instance);

            if(ring!=nullptr)
                ring->device_lost=true;

            return SubmissionQueryResult::DeviceLost;
        }

        if(status!=VK_SUCCESS)
        {
            GLogError(u8"提交环 %llu 槽位 %u 的 fence 等待失败 res=%d",
                     (unsigned long long)token.queue_instance,(unsigned)token.fence_index,
                     static_cast<int>(status));
            return SubmissionQueryResult::Error;
        }

        // fence 已信号 ⇒ 固化完成事实（槽位复用前必然等待过旧信号，判定单向且幂等）。
        {
            MutexLock lock(&state_lock);

            SubmissionRing *ring=FindRing(token.queue_instance);

            if(ring!=nullptr)
            {
                for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
                {
                    if(ring->records[i].token.submit_serial==token.submit_serial)
                    {
                        ring->records[i].state=SubmissionRecordState::Complete;
                        break;
                    }
                }
            }
        }

        return SubmissionQueryResult::Complete;
    }
    else
    {
        const SubmissionQueryResult backend=local_probe->Wait(snapshot,timeout_ns);

        if(backend==SubmissionQueryResult::Complete)
        {
            MutexLock lock(&state_lock);

            SubmissionRing *ring=FindRing(token.queue_instance);

            if(ring!=nullptr)
            {
                for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
                {
                    if(ring->records[i].token.submit_serial==token.submit_serial)
                    {
                        ring->records[i].state=SubmissionRecordState::Complete;
                        return SubmissionQueryResult::Complete;
                    }
                }
            }
        }

        return backend;
    }

    return SubmissionQueryResult::Pending;
}

SubmissionQueryResult SubmissionTracker::WaitSlot(const uint64_t ring_id,const uint32_t slot,
                                                 const uint64_t timeout_ns) const
{
    GpuSubmissionToken newest;

    {
        MutexLock lock(&state_lock);

        if(closed)
            return SubmissionQueryResult::Error;

        const SubmissionRing *ring=FindRing(ring_id);

        if(ring==nullptr)
            return SubmissionQueryResult::Invalid;

        if(slot>=ring->fence_count)
            return SubmissionQueryResult::Invalid;

        // 该槽位最近的记录：无记录 = 槽位上没有在飞提交（等价于既有的「未提交即视为完成」）。
        for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
        {
            const SubmissionRecord &rec=ring->records[i];

            if(rec.token.fence_index!=slot)
                continue;

            if(rec.state==SubmissionRecordState::Abandoned)
                continue;

            if(rec.state==SubmissionRecordState::Reserved)
                return SubmissionQueryResult::Error;

            newest=rec.token;
            break;
        }
    }

    if(not newest.IsValid())
        return SubmissionQueryResult::Complete;

    return WaitToken(newest,timeout_ns);
}

Fence * SubmissionTracker::GetRingFence(const uint64_t ring_id,const uint32_t slot) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr || ring->fences==nullptr || slot>=ring->fence_count)
        return nullptr;

    return ring->fences[slot];
}

uint64_t SubmissionTracker::GetSubmitCount(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr?ring->submit_count:0;
}

uint32_t SubmissionTracker::GetFenceCount(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr?ring->fence_count:0;
}

uint32_t SubmissionTracker::GetCurrentFenceIndex(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr?ring->current_fence:0;
}

uint32_t SubmissionTracker::GetLastSubmittedFenceIndex(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr?ring->last_submitted_fence:0;
}

bool SubmissionTracker::IsFrozen(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr && ring->frozen;
}

bool SubmissionTracker::IsRingDeviceLost(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr && ring->device_lost;
}

void SubmissionTracker::MarkDeviceLost(const uint64_t ring_id)
{
    MutexLock lock(&state_lock);

    SubmissionRing *ring=FindRing(ring_id);

    if(ring!=nullptr)
        ring->device_lost=true;
}

void SubmissionTracker::MarkAllDeviceLost()
{
    MutexLock lock(&state_lock);

    for(int i=0;i<rings.GetCount();++i)
        rings[i]->device_lost=true;
}

Mutex * SubmissionTracker::GetQueueSyncMutex(const VkQueue queue)
{
    if(queue==(VkQueue)0)
        return nullptr;

    MutexLock lock(&state_lock);

    QueueDomain *domain=FindDomain(queue);

    if(domain==nullptr)
    {
        domain=new QueueDomain();
        domain->queue=queue;
        domains.Add(domain);
    }

    return &domain->mutex;
}

uint32_t SubmissionTracker::GetDomainCount() const
{
    MutexLock lock(&state_lock);

    return (uint32_t)domains.GetCount();
}

void SubmissionTracker::BeginShutdown()
{
    MutexLock lock(&state_lock);

    closed=true;
}

uint32_t SubmissionTracker::GetRecordCount() const
{
    MutexLock lock(&state_lock);

    uint32_t count=0;

    for(int i=0;i<rings.GetCount();++i)
    {
        const SubmissionRing *ring=rings[i];

        if(ring->records.GetCount()>ring->head)
            count+=(uint32_t)(ring->records.GetCount()-ring->head);
    }

    return count;
}

uint32_t SubmissionTracker::GetOutstandingLeaseCountLocked() const
{
    uint32_t count=0;

    for(int i=0;i<rings.GetCount();++i)
    {
        const SubmissionRing *ring=rings[i];

        for(int j=ring->head;j<ring->records.GetCount();++j)
            count+=ring->records[j].lease_count;
    }

    return count;
}

uint32_t SubmissionTracker::GetOutstandingLeaseCount() const
{
    MutexLock lock(&state_lock);

    return GetOutstandingLeaseCountLocked();
}

}//namespace hgl::graph
