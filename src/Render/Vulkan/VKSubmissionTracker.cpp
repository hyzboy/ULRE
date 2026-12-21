#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKSubmissionFaults.h>
#include<hgl/render/vulkan/VKFence.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/* ============================================================================
 * SubmissionRing / QueueDomain —— 定义在实现文件内，头文件只前向声明。
 * ==========================================================================*/

struct SubmissionRing
{
    uint64_t    ring_id             = 0;    ///< 提交环进程唯一身份（Queue::instance_id）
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

    /**
     * 保护 fence 对象的**变更与观察**（Reset / queue_submitted / GetStatus / Wait）。
     *
     * 锁顺序约定（与头文件一致，禁止违反）：本锁与 `SubmissionTracker::state_lock`、
     * 队列域锁一律**不嵌套**——先放一把再取另一把。域锁 → 状态锁是唯一允许的嵌套。
     */
    mutable Mutex fence_lock;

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
    ,untracked_queue_ops(0)
    ,wrap_reported(false)
{
    // R3-E：故障注入开关的唯一生产入口（默认全关；env 缺失时不动掩码）。
    SubmissionFaults::InitFromEnvironment();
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
        LogWarningF("tracker 销毁时仍有 {} 个未释放证据租约（租约生命周期必须短于 tracker）",leaks);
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
        LogErrorF("RegisterRing 参数非法：ring_id={} vk_queue={} fence_count={}",
                 (unsigned long long)ring_id,(unsigned long long)(size_t)vk_queue,fence_count);
        return false;
    }

    if(fences!=nullptr)
    {
        for(uint32_t f=0;f<fence_count;++f)
        {
            if(fences[f]==nullptr)
            {
                LogWarningF("提交环 {} 的 fence 槽位 {} 为空，该槽位的完成只能由外部探针判定",
                           (unsigned long long)ring_id,f);
            }
        }
    }

    MutexLock lock(&state_lock);

    if(closed)
        return false;

    if(FindRing(ring_id)!=nullptr)
    {
        LogErrorF("提交环 {} 重复注册", (unsigned long long)ring_id);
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

uint32_t SubmissionTracker::GetRegisteredRingCount() const
{
    MutexLock lock(&state_lock);

    uint32_t count=0;

    for(int i=0;i<rings.GetCount();++i)
    {
        if(rings[i]->wrapper_registered)
            ++count;
    }

    return count;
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
        LogErrorF("提交环 {} 存在未绑定的预留（serial={}），拒绝新提交",
                 (unsigned long long)ring_id,(unsigned long long)ring->reserved_serial);
        return false;
    }

    // R3-E 注入点①：预留失败（记录分配失败 / 环满）。位于健康环判定之后、
    // 任何记录构造之前 ⇒ 不推进序号、不占 fence 槽、不产生 token，输出保持归零。
    // 默认 mask=0 时这里只有一次 relaxed 原子读。
    if(SubmissionFaults::Consume(kSubmissionFaultReserveOOM))
    {
        ++rejected_reservations;
        LogErrorF("提交环 {} 预留被注入拒绝（injected-reserve-oom）",(unsigned long long)ring_id);
        return false;
    }

    if(SubmissionFaults::Consume(kSubmissionFaultRingFull))
    {
        ++rejected_reservations;
        LogWarningF("提交环 {} 预留被注入拒绝（injected-ring-full）",(unsigned long long)ring_id);
        return false;
    }

    // 序号逼近回绕：环冻结并永久拒绝提交（fail-closed）。
    if(ring->submit_count>=serial_freeze_limit)
    {
        ring->frozen=true;

        if(not wrap_reported)
        {
            wrap_reported=true;
            LogErrorF("submit_serial 逼近回绕，提交环 {} 已冻结", (unsigned long long)ring_id);
        }

        ++rejected_reservations;
        return false;
    }

    if(not RecycleRingHead(*ring))
    {
        ++rejected_reservations;
        LogWarningF("提交环 {} 记录已满且队首仍被持有，拒绝提交（fail-closed）",(unsigned long long)ring_id);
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
        LogErrorF("CommitSubmission 预留不匹配：ring={} serial={} slot={}",
                 (unsigned long long)ring_id,(unsigned long long)serial,slot);
        return false;
    }

    const int index=ring->records.GetCount()-1;

    if(index<0)
    {
        LogErrorF("CommitSubmission 找不到预留记录：ring={}",(unsigned long long)ring_id);
        ring->reserved_serial=0;
        return false;
    }

    SubmissionRecord &record=ring->records[index];

    if(record.state!=SubmissionRecordState::Reserved || record.token.submit_serial!=serial)
    {
        LogErrorF("CommitSubmission 记录状态异常：ring={} serial={} state={}",
                 (unsigned long long)ring_id,(unsigned long long)serial,(int)record.state);
        ring->reserved_serial=0;
        return false;
    }

    record.state=SubmissionRecordState::Submitted;
    record.token.submitted=1u;

    // 设备级提交纪元：任何成功提交都会让此前的静默证明失效。递增必须在
    // 记录转 Submitted 之后、释放 lock 之前，保证静默线程读到的纪元
    // 要么覆盖这次提交（更晚），要么这次提交发生在静默之后（证明作废）。
    if(submit_epoch_counter!=nullptr)
        submit_epoch_counter->fetch_add(1u);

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

        if(index>=0 && ring->records[index].token.submit_serial==serial &&
           ring->records[index].state==SubmissionRecordState::Reserved)
            ring->records[index].state=SubmissionRecordState::Abandoned;

        ring->reserved_serial=0;
        return;
    }

    // 回退扫描：只处置仍为 Reserved 且槽位一致的同序号记录。
    // 把在飞（Submitted）记录改判为 Abandoned 会让 CanClose 误判放行、
    // fence 可能在 pending 时被销毁；身份对不上时一律不改判（fail-closed）。
    for(int i=ring->records.GetCount()-1;i>=ring->head;--i)
    {
        SubmissionRecord &record=ring->records[i];

        if(record.token.submit_serial!=serial)
            continue;

        if(record.state==SubmissionRecordState::Reserved && record.token.fence_index==slot)
            record.state=SubmissionRecordState::Abandoned;

        return;
    }
}

bool SubmissionTracker::AcquireEvidence(const GpuSubmissionToken &token,SubmissionEvidence *out)
{
    if(out!=nullptr)
        out->Release();

    if(out==nullptr || not token.IsValid())
        return false;

    MutexLock lock(&state_lock);

    // closed 由 TryBeginShutdown/BeginShutdown 在锁内写入，只能在锁内读：
    // 与 QueryToken / CanClose 同一范式（锁外预判会与关闭竞态到已销毁的互斥量）。
    if(closed)
        return false;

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

bool SubmissionTracker::ValidateTokenStructure(const GpuSubmissionToken &token) const
{
    MutexLock lock(&state_lock);

    // 与 QueryToken 的前缀逐字一致：任何一项不成立都意味着这个 token
    // 不可能是本设备本环真实发出过的凭据（伪造/跨代/跨环/槽位错配）。
    if(closed)
        return false;

    if(not token.IsValid() || token.device_generation!=device_generation)
        return false;

    const SubmissionRing *ring=FindRing(token.queue_instance);

    if(ring==nullptr)
        return false;

    if(ring->fence_count==0u)
        return false;

    if(token.fence_index>=ring->fence_count || token.submit_serial>ring->submit_count)
        return false;

    return ((token.submit_serial-1u)%ring->fence_count)==token.fence_index;
}

SubmissionQueryResult SubmissionTracker::QueryToken(const GpuSubmissionToken &token) const
{
    SubmissionRecord snapshot;
    SubmissionQueryResult verdict;
    bool probe_needed=false;
    Fence * slot_fence=nullptr;
    SubmissionRing * fence_ring=nullptr;

    {
        MutexLock lock(&state_lock);

        if(closed)
            return SubmissionQueryResult::Error;

        if(not token.IsValid() || token.device_generation!=device_generation)
            return SubmissionQueryResult::Invalid;

        SubmissionRing *ring=FindRing(token.queue_instance);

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
        {
            slot_fence=ring->fences[token.fence_index];
            fence_ring=ring;   // 环对象存活到 tracker 销毁，可安全持有以取 fence_lock
        }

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
        // 默认后端：直接查该槽位 fence。状态读取与提交侧的 Reset 互斥（环 fence_lock），
        // 因此不会观察到「半复位」的 fence；此处永不等待，锁不与 GPU 等待共存。
        SubmissionQueryResult local_backend;

        {
            MutexLock fence_guard(&fence_ring->fence_lock);

            const VkResult status=slot_fence->GetStatus();

            if(status==VK_SUCCESS)
                local_backend=SubmissionQueryResult::Complete;
            else if(status==VK_NOT_READY)
                local_backend=SubmissionQueryResult::Pending;
            else if(status==VK_ERROR_DEVICE_LOST)
                local_backend=SubmissionQueryResult::DeviceLost;
            else
            {
                MLogErrorF(Vulkan,"提交环 {} 槽位 {} 的 fence 状态查询失败 res={}",
                         (unsigned long long)token.queue_instance,(unsigned)token.fence_index,
                         static_cast<int>(status));
                local_backend=SubmissionQueryResult::Error;
            }
        }

        backend=local_backend;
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
    SubmissionRing * fence_ring=nullptr;

    {
        MutexLock lock(&state_lock);

        local_probe=probe;

        SubmissionRing *ring=FindRing(token.queue_instance);

        if(ring==nullptr)
            return SubmissionQueryResult::Invalid;

        if(token.fence_index>=ring->fence_count)
            return SubmissionQueryResult::Invalid;

        if(ring->fences!=nullptr)
        {
            slot_fence=ring->fences[token.fence_index];
            fence_ring=ring;
        }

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

        VkResult status;

        // 等待与提交侧 Reset 互斥（环 fence_lock）：不会等待一个正被复用的 fence。
        // 本等待只依赖 GPU 完成已入队工作，不依赖任何被这把锁挡住的 CPU 线程，
        // 因此不构成循环等待。锁内不做任何其它加锁调用。
        {
            MutexLock fence_guard(&fence_ring->fence_lock);
            status=slot_fence->Wait(timeout_ns);
        }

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
            MLogErrorF(Vulkan,"提交环 {} 槽位 {} 的 fence 等待失败 res={}",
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

VkResult SubmissionTracker::WaitFenceSlot(const uint64_t ring_id,const uint32_t slot,const uint64_t timeout_ns) const
{
    SubmissionRing *ring=nullptr;
    Fence         * fence=nullptr;

    {
        MutexLock lock(&state_lock);

        if(closed)
            return VK_ERROR_INITIALIZATION_FAILED;

        ring=FindRing(ring_id);

        if(ring==nullptr || ring->fences==nullptr || slot>=ring->fence_count)
            return VK_ERROR_INITIALIZATION_FAILED;

        fence=ring->fences[slot];

        if(fence==nullptr)
            return VK_ERROR_INITIALIZATION_FAILED;
    }

    // 与 RecycleFenceSlot 互斥：等待期间该槽位不会被复位（等待只依赖已入队的 GPU 工作）。
    MutexLock fence_guard(&ring->fence_lock);

    return fence->Wait(timeout_ns);
}

Fence * SubmissionTracker::GetRingFence(const uint64_t ring_id,const uint32_t slot) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr || ring->fences==nullptr || slot>=ring->fence_count)
        return nullptr;

    return ring->fences[slot];
}

void SubmissionTracker::MarkFenceSubmitted(const uint64_t ring_id,const uint32_t slot)
{
    SubmissionRing *ring=nullptr;
    Fence         * fence=nullptr;

    {
        MutexLock lock(&state_lock);

        ring=FindRing(ring_id);

        if(ring==nullptr || ring->fences==nullptr || slot>=ring->fence_count)
            return;

        fence=ring->fences[slot];

        if(fence==nullptr)
            return;
    }

    // 提交成功后调用（即使 tracker 正在关闭，该事实也已发生，必须记录）。
    MutexLock fence_guard(&ring->fence_lock);

    fence->queue_submitted=true;
}

VkResult SubmissionTracker::RecycleFenceSlot(const uint64_t ring_id,const uint32_t slot,
                                            const uint64_t timeout_ns)
{
    SubmissionRing *ring=nullptr;
    Fence         * fence=nullptr;

    {
        MutexLock lock(&state_lock);

        if(closed)
        {
            MLogErrorF(Vulkan,"RecycleFenceSlot: tracker 已关闭 ring={} slot={}",(unsigned long long)ring_id,(unsigned)slot);
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        ring=FindRing(ring_id);

        if(ring==nullptr || ring->fences==nullptr || slot>=ring->fence_count)
            return VK_ERROR_INITIALIZATION_FAILED;

        fence=ring->fences[slot];

        if(fence==nullptr)
            return VK_ERROR_INITIALIZATION_FAILED;
    }

    // 环对象存活到 tracker 销毁 ⇒ 此处持有的 ring / fence 在放掉状态锁后依然有效。
    VkResult result=VK_SUCCESS;

    {
        MutexLock fence_guard(&ring->fence_lock);

        // 与 Queue::Submit 的既有语义一致：只有「已提交且可能仍在飞」的 fence 才等。
        if(fence->queue_submitted)
        {
            VkResult status=fence->GetStatus();

            if(status==VK_NOT_READY)
            {
                MLogWarningF(Vulkan,"[FENCE] ring slot reuse wait ring={} slot={} fence={:p} queue={:p} timeout_ns={}",
                            (unsigned long long)ring_id,(unsigned)slot,(void*)(VkFence)*fence,
                            (void*)ring->vk_queue,(unsigned long long)timeout_ns);
                status=fence->Wait(timeout_ns);
            }

            if(status!=VK_SUCCESS)
            {
                result=status;
            }
            else
            {
                result=fence->Reset();

                if(result==VK_SUCCESS)
                    fence->queue_submitted=false;
            }
        }
        else
        {
            // 未提交过（或已复位）：仍需保证 fence 处于未信号状态，避免下一次误判。
            result=fence->Reset();

            if(result==VK_SUCCESS)
                fence->queue_submitted=false;
        }
    }

    if(result==VK_ERROR_DEVICE_LOST)
    {
        // 设备丢失是不可逆事实，先放掉 fence_lock 再固化到环（两把锁一律不嵌套）。
        MutexLock lock(&state_lock);

        if(FindRing(ring_id)==ring)
            ring->device_lost=true;
    }

    return result;
}

uint64_t SubmissionTracker::GetSubmitCount(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    const SubmissionRing *ring=FindRing(ring_id);

    return ring!=nullptr?ring->submit_count:0;
}

uint64_t SubmissionTracker::GetProvenCompletedSerial(const uint64_t ring_id) const
{
    MutexLock lock(&state_lock);

    // BeginShutdown() 允许无证明地终态化，关闭后不再声称任何完成事实。
    // 环缺失 / 设备丢失同样返回 0：设备丢失的记录永不可能取得证明，
    // 回收由关闭仲裁（UINT64_MAX 口径）统一处理，不在此处放行。
    if(closed)
        return 0;

    const SubmissionRing *ring=FindRing(ring_id);

    if(ring==nullptr || ring->device_lost)
        return 0;

    uint64_t watermark  =0;
    bool     all_proven=true;

    // 记录按 serial 递增追加、仅队首在证明后移除，故 FIFO 连续前缀即水位线边界。
    for(int i=ring->head;i<ring->records.GetCount();++i)
    {
        const SubmissionRecord &record=ring->records[i];

        // 放弃的记录从未到达 GPU，不阻塞水位线；但其 serial 会被后续提交复用
        // （submit_count 只在 CommitSubmission 推进），故不得作为水位线取值。
        if(record.state==SubmissionRecordState::Abandoned)
            continue;

        if(!IsProvableCompleteLocked(*ring,record))
        {
            all_proven=false;
            break;
        }

        if(record.token.submit_serial>watermark)
            watermark=record.token.submit_serial;
    }

    // 环内已无未证明记录 ⇒ 已被回收的队首记录同样有证明，水位线可推进到提交总数。
    if(all_proven && ring->submit_count>watermark)
        watermark=ring->submit_count;

    return watermark;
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

void SubmissionTracker::NotifyUntrackedQueueOp(const VkQueue queue)
{
    if(queue==(VkQueue)0)
        return;

    MutexLock lock(&state_lock);

    ++untracked_queue_ops;
}

uint64_t SubmissionTracker::GetUntrackedQueueOpCount() const
{
    MutexLock lock(&state_lock);

    return untracked_queue_ops;
}

void SubmissionTracker::BeginShutdown()
{
    MutexLock lock(&state_lock);

    closed=true;
}

void SubmissionTracker::SampleShutdownBlockageLocked(ShutdownBlockage &out) const
{
    out=ShutdownBlockage();

    for(int i=0;i<rings.GetCount();++i)
    {
        const SubmissionRing *ring=rings[i];
        bool ring_blocks=false;                             // 本环是否贡献了任一条阻塞证据

        for(int j=ring->head;j<ring->records.GetCount();++j)
        {
            const SubmissionRecord &record=ring->records[j];

            // 租约释放是纯 CPU 操作，任何情况下都必须先做完，故不按 device_lost 豁免。
            if(record.lease_count!=0u)
            {
                out.outstanding_leases+=record.lease_count;
                ring_blocks=true;
            }

            if(record.state==SubmissionRecordState::Reserved)
            {
                ++out.unresolved_reserved;
                ring_blocks=true;
                continue;
            }

            if(record.state!=SubmissionRecordState::Submitted)
                continue;                                   // Complete / Abandoned：仅待回收

            if(IsProvableCompleteLocked(*ring,record))
                continue;                                   // 环复用已证明完成，无需探针

            if(ring->device_lost)
                ++out.device_lost_records;                  // 永不可能取得证明 → 终态出口处理
            else
            {
                ++out.unproven_submitted;
                ring_blocks=true;
            }
        }

        if(ring_blocks)
        {
            ++out.blocking_rings;

            if(out.first_blocking_ring_id==0ull)
            {
                out.first_blocking_ring_id=ring->ring_id;
                out.first_blocking_queue=(uint64_t)(size_t)ring->vk_queue;
            }
        }
    }
}

uint32_t SubmissionTracker::ResolveSubmittedRecords()
{
    // 先在状态锁内取快照：探针与 fence 观察一律在锁外进行（与 QueryToken 同一约定）。
    ValueArray<GpuSubmissionToken> pending;

    {
        MutexLock lock(&state_lock);

        if(closed)
            return 0u;

        for(int i=0;i<rings.GetCount();++i)
        {
            const SubmissionRing *ring=rings[i];

            for(int j=ring->head;j<ring->records.GetCount();++j)
            {
                const SubmissionRecord &record=ring->records[j];

                if(record.state!=SubmissionRecordState::Submitted)
                    continue;                               // 终态/预留不属本函数处置

                if(IsProvableCompleteLocked(*ring,record))
                    continue;                               // 环复用已证明，无需观察

                pending.Add(record.token);
            }
        }
    }

    uint32_t resolved=0u;

    // QueryToken 承担全部判定与写回（探针优先，否则查槽位 fence；DeviceLost 整环标记）。
    for(int k=0;k<pending.GetCount();++k)
    {
        if(QueryToken(pending[k])==SubmissionQueryResult::Complete)
            ++resolved;
    }

    return resolved;
}

bool SubmissionTracker::CanClose(ShutdownBlockage *out_blockage) const
{
    MutexLock lock(&state_lock);

    if(closed)
    {
        if(out_blockage)
            *out_blockage=ShutdownBlockage();

        return true;
    }

    ShutdownBlockage blockage;

    SampleShutdownBlockageLocked(blockage);

    if(out_blockage)
        *out_blockage=blockage;

    return !blockage.BlocksClose();
}

bool SubmissionTracker::TryBeginShutdown(ShutdownBlockage *out_blockage)
{
    MutexLock lock(&state_lock);

    if(closed)
    {
        if(out_blockage)
            *out_blockage=ShutdownBlockage();

        return true;                                        // 幂等：已处于终态
    }

    ShutdownBlockage blockage;

    SampleShutdownBlockageLocked(blockage);

    const bool ok=!blockage.BlocksClose();

    if(ok)
        closed=true;

    if(out_blockage)
        *out_blockage=blockage;

    return ok;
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

SubmissionTracker::RecordAudit SubmissionTracker::AuditRecords() const
{
    MutexLock lock(&state_lock);

    RecordAudit audit;

    for(int i=0;i<rings.GetCount();++i)
    {
        const SubmissionRing *ring=rings[i];

        for(int j=ring->head;j<ring->records.GetCount();++j)
        {
            const SubmissionRecord &record=ring->records[j];

            ++audit.total;
            audit.leases+=record.lease_count;

            switch(record.state)
            {
                case SubmissionRecordState::Complete:   ++audit.complete;   break;
                case SubmissionRecordState::Abandoned:  ++audit.abandoned;  break;
                case SubmissionRecordState::Reserved:   ++audit.reserved;   break;
                case SubmissionRecordState::Submitted:
                    if(IsProvableCompleteLocked(*ring,record))
                        ++audit.provable;
                    else
                        ++audit.unproven;
                    break;
            }
        }
    }

    audit.unaccounted=audit.reserved+audit.unproven;

    return audit;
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

}//namespace hgl::render::vulkan
