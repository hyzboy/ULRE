#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VKFrameSubmission.h>
#include<hgl/sync/Atomic.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/* ── R3-D：进程级事务审计计数（见头文件说明）────────────────────────────── */
static hgl::atom<uint64_t> g_tx_owner_seq{0u};
static hgl::atom<int64_t>  g_tx_refs{0};
static hgl::atom<int64_t>  g_tx_discards{0};
static hgl::atom<int64_t>  g_tx_live{0};

void TxAuditAddRefs(int64_t delta)    { g_tx_refs.fetch_add(delta); }
void TxAuditAddDiscards(int64_t delta){ g_tx_discards.fetch_add(delta); }
void TxAuditAddLive(int64_t delta)    { g_tx_live.fetch_add(delta); }
int64_t TxAuditRefs()                 { return g_tx_refs.load(); }
int64_t TxAuditDiscards()             { return g_tx_discards.load(); }
int64_t TxAuditLive()                 { return g_tx_live.load(); }

uint64_t TxAuditNextOwnerId()
{
    return g_tx_owner_seq.fetch_add(1u)+1u;   // 从 1 起号，0 表示「无」
}

namespace{

bool SameIdentity(const ResourceIdentity &a,const ResourceIdentity &b)
{
    return SameResourceIdentity(a,b);
}

bool SameCommandOwner(const CommandOwner &a,const CommandOwner &b)
{
    return a.id==b.id && a.generation==b.generation;
}

bool SameSubmitIdentity(const GpuSubmissionToken &tk,uint64_t queue_instance,uint64_t submit_serial)
{
    return tk.queue_instance==queue_instance && tk.submit_serial==submit_serial;
}

bool SameSubmitIdentity(const GpuSubmissionToken &a,const GpuSubmissionToken &b)
{
    return SameSubmitIdentity(a,b.queue_instance,b.submit_serial);
}

/**
 * 诊断标量：只取身份低位字（kind|slot|generation），供日志/拒绝归因阅读。
 * 域在高位字里，**不参与折叠** —— 本函数产出的是给人看的数，不是身份，
 * 任何比较都必须用 `SameResourceIdentity` 走完整 128 位。
 */
uint64_t LeaseIdentity(const FrameSubmission::ResourceRef &ref)
{
    return ref.key.LowWord();
}

bool Exclusive(ResourceUsage usage)
{
    return usage!=ResourceUsage::Read;
}

}//(anon)

FrameSubmission::FrameSubmission()
{
    pending_reservation.Clear();
}

FrameSubmission::~FrameSubmission()
{
    Close();
}

/* ── 生命周期 ───────────────────────────────────────────────────────────── */

bool FrameSubmission::Open(uint64_t in_frame_serial,uint64_t in_world_id,uint32_t max_resources,const char *in_label)
{
    if(in_label==nullptr) in_label="frame";

    hgl::MutexLock lock(&state_lock);

    if(state!=FrameSubmissionState::Invalid && state!=FrameSubmissionState::Retired &&
       state!=FrameSubmissionState::DiscardConfirmed)
    {
        MLogErrorF(Vulkan,"[FrameSubmission] 未结束的事务不能重新 Open:state={} frame={}",
                  FrameSubmissionStateName(state),(unsigned long long)frame_serial);
        return false;
    }

    if(max_resources>kFrameSubmissionMaxRefs)
        return false;

    // 槽位代际跨事务保留在独立的 slot_epochs 中；refs 按本次实际使用槽按需增长。
    refs.Clear();
    bound_holders.Clear();

    max_refs    = max_resources;   ///< 0 = 默认可扩展；>0 = 显式硬预算
    frame_serial= in_frame_serial;
    world_id    = in_world_id;
    label       = in_label;

    state             = FrameSubmissionState::Open;
    frozen            = false;
    discard_requested = false;
    has_recorded_owner= false;
    has_build_owner   = false;
    recorded_owner    = CommandOwner{};
    build_owner       = CommandOwner{};

    pending_reservation.Clear();
    reservation_epoch=0u;
    reserved_refs   =0u;

    for(uint32_t i=0;i<kFrameSubmissionMaxConsumers;++i) consumer_queue[i]=0u;
    consumer_count=0u;

    stat_acquired=stat_rejected=stat_released=stat_retired=stat_unproven=stat_reuse_max=0u;
    stat_prepared=stat_bound=stat_blocked=stat_merges=0u;

    last_diag = FrameDiag{};
    return true;
}

void FrameSubmission::MarkRecording()
{
    hgl::MutexLock lock(&state_lock);

    if(frozen) return;
    if(state==FrameSubmissionState::Open) state=FrameSubmissionState::Recording;
    else if(state==FrameSubmissionState::Recorded)
    {
        // 尚未预留提交时，另一个命令单元可以加入同一帧事务共同录制
        // （一次提交共享证据）。已预留/已提交后不得重开。
        if(!pending_reservation.IsValid())
            state=FrameSubmissionState::Recording;
    }
}

FrameDiag FrameSubmission::MarkRecorded(const CommandOwner &owner)
{
    hgl::MutexLock lock(&state_lock);

    if(frozen) return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);

    if(state==FrameSubmissionState::Recorded)
    {
        // 一个帧事务可被多个命令单元共同录制（一次提交共享证据）。
        // 首个录制者仍是唯一授权依据，后来者幂等成功，不改写所有权。
        return RejectLocked(FrameSubmitStatus::Already,"already-recorded",recorded_owner.id);
    }

    if(state!=FrameSubmissionState::Open && state!=FrameSubmissionState::Recording)
        return RejectLocked(FrameSubmitStatus::Rejected,"state-not-recordable",0u);

    // 共享事务允许后来者加入共同录制：`MarkRecording` 会把 Recorded 重开成 Recording，
    // 于是后来者的 EndRecording 会再次走到这里。状态照常收口，但**授权依据必须锁在
    // 首个录制者身上** —— 否则「谁最后收口谁就能 reset/discard 整笔事务」，后来者
    // 可以处置不属于自己的引用（R3-E 验收：非首录制者无 reset/discard 授权）。
    if(has_recorded_owner)
    {
        state = FrameSubmissionState::Recorded;
        return RejectLocked(FrameSubmitStatus::Already,"already-recorded",recorded_owner.id);
    }

    recorded_owner     = owner;
    has_recorded_owner = true;
    if(!has_build_owner)
    {
        build_owner     = owner;
        has_build_owner = true;
    }
    state = FrameSubmissionState::Recorded;
    return FrameDiag{};
}

void FrameSubmission::Close()
{
    FrameSubmissionReport report;
    bool warn = false;

    {
        hgl::MutexLock lock(&state_lock);

        if(state==FrameSubmissionState::Invalid) return;

        BuildReportLocked(report);
        warn = !report.Clean();

        if(report.refs_active>0u && state!=FrameSubmissionState::Quarantined &&
           state!=FrameSubmissionState::DiscardPending)
        {
            // 不隐式释放：仍有 GPU 引用时关闭只暴露事实，退休判定由调用方负责。
            state=FrameSubmissionState::Quarantined;
            frozen=true;
        }
        pending_reservation.Clear();
        reserved_refs=0u;
    }

    if(warn) MLogWarningF(Vulkan,"[FrameSubmission] 关闭时仍未收敛:{}",report.ToString().c_str());
}

/* ── 资源引用租约 ───────────────────────────────────────────────────────── */

FrameDiag FrameSubmission::AcquireResource(const ResourceIdentity &key,const CommandOwner &acquirer,
                                           ResourceUsage usage,ResourceLease &out_lease)
{
    out_lease.Clear();

    hgl::MutexLock lock(&state_lock);

    // 身份准入：结构无效（无域 / kind 未定义 / 代际 0）一律拒绝，且在任何状态改动之前。
    // 未登记资源因此不会被记成「某个真实资源」，也不会静默占用引用槽。
    const ResourceIdentityStatus id_status = ValidateResourceIdentity(key);
    if(id_status!=ResourceIdentityStatus::Ok)
    {
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord());
    }

    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",key.LowWord());

    if(state!=FrameSubmissionState::Open && state!=FrameSubmissionState::Recording)
        return RejectLocked(FrameSubmitStatus::Rejected,"state-not-acquirable",key.LowWord());

    const int idx = FindSlotLocked(key);
    if(idx>=0)
    {
        ResourceRef &ref=refs.GetData()[idx];

        if(ref.closing)
        {
            ++stat_rejected;
            return RejectLocked(FrameSubmitStatus::Rejected,"generation-closing",LeaseIdentity(ref));
        }
        if(Exclusive(usage) || Exclusive(ref.usage))
        {
            // 先取得者计入依赖，后取得者拒绝：不存在静默共享或隐式替换。
            ++stat_rejected;
            return RejectLocked(FrameSubmitStatus::Rejected,
                               Exclusive(ref.usage)?"exclusive-usage-held":"exclusive-usage-requested",
                               LeaseIdentity(ref));
        }

        ++ref.reuse_count;
        if(ref.reuse_count>stat_reuse_max) stat_reuse_max=ref.reuse_count;
        if(ref.untagged_holders==0u)
            ref.untagged_holders=1u;   // 旧入口直接共享：归属按未标记持有者计，阻止后续唯一升级

        // 同一资源键只有一份引用：重复取得返回同一租约（Already），不额外增加引用数。
        out_lease.slot = uint32_t(idx)+1u;
        out_lease.epoch= ref.epoch;

        FrameDiag reuse;
        reuse.status =FrameSubmitStatus::Already;
        reuse.reason ="read-reused";
        reuse.identity=LeaseIdentity(ref);
        last_diag=reuse;
        return reuse;
    }

    int free_idx = FindFreeSlotLocked();

    if(free_idx<0)
    {
        if(refs.GetCount()>=static_cast<int>(kFrameSubmissionMaxRefs) ||
           (max_refs>0u && refs.GetCount()>=static_cast<int>(max_refs)))
        {
            // 显式预算或可寻址上限耗尽：硬阻塞，调用方因此不会走到 vkQueueSubmit*。
            ++stat_rejected;
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"ref-capacity-exhausted",key.LowWord());
        }

        try
        {
            free_idx=refs.GetCount();
            while(slot_epochs.GetCount()<=free_idx)
                slot_epochs.Add(0u);
            refs.Add(ResourceRef{});
        }
        catch(...)
        {
            ++stat_rejected;
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"ref-allocation-failed",key.LowWord());
        }
    }

    ResourceRef &ref = refs.GetData()[free_idx];
    const uint32_t next_epoch = slot_epochs[free_idx]+1u;   // 槽位复用保号 + 代际递增，防 ABA
    slot_epochs[free_idx] = (next_epoch==0u)?1u:next_epoch;
    ref = ResourceRef{};
    ref.key      = key;
    ref.acquirer = acquirer;
    ref.usage    = usage;
    ref.epoch    = slot_epochs[free_idx];
    ref.active   = true;
    ref.untagged_holders = 1u;

    if(!has_build_owner)
    {
        build_owner     = acquirer;
        has_build_owner = true;
    }

    // 取得引用即视为已开始触碰资源：Open 自动进入 Recording。
    if(state==FrameSubmissionState::Open) state=FrameSubmissionState::Recording;

    ++stat_acquired;
    out_lease.slot = uint32_t(free_idx)+1u;
    out_lease.epoch= ref.epoch;
    return FrameDiag{};
}

FrameDiag FrameSubmission::ReleaseResource(const ResourceLease &lease)
{
    hgl::MutexLock lock(&state_lock);

    ResourceRef *data=refs.GetData();
    const int    idx = int(lease.slot)-1;
    if(idx<0 || idx>=refs.GetCount()) return RejectLocked(FrameSubmitStatus::Invalid,"bad-lease",0u);

    ResourceRef &ref=data[idx];
    if(!ref.active || ref.epoch!=lease.epoch) return RejectLocked(FrameSubmitStatus::Invalid,"stale-lease",lease.epoch);

    if(ref.bound_count>0u || ref.dep_count>0u)
    {
        // 已交给 GPU 的引用只能由完成证明收敛，不能靠 CPU 侧「取消」蒸发。
        return RejectLocked(FrameSubmitStatus::Rejected,"gpu-reference-held",LeaseIdentity(ref));
    }

    if(ref.discard_pending || ref.discarded)
    {
        // 丢弃协议期间引用归命令所有者/丢弃确认负责释放，CPU 侧不得先行蒸发。
        return RejectLocked(FrameSubmitStatus::Rejected,"discard-pending",LeaseIdentity(ref));
    }

    if(CountBoundHoldersLocked(ref,idx)>0u)
        return RejectLocked(FrameSubmitStatus::Rejected,"shared-holders-held",LeaseIdentity(ref));

    ReleaseSlotLocked(ref);
    ++stat_released;
    return FrameDiag{};
}

int FrameSubmission::FindBoundHolderLocked(const ResourceRef &ref,int slot_idx,uint64_t token) const
{
    const int n=bound_holders.GetCount();
    for(int i=0;i<n;++i)
    {
        const BoundHolder &h=bound_holders[i];
        if(h.token==token && h.epoch==ref.epoch && SameIdentity(h.key,ref.key) && slot_idx>=0)
            return i;
    }
    return -1;
}

uint32_t FrameSubmission::CountBoundHoldersLocked(const ResourceRef &ref,int) const
{
    uint32_t count=0u;
    const int n=bound_holders.GetCount();
    for(int i=0;i<n;++i)
    {
        const BoundHolder &h=bound_holders[i];
        if(h.epoch==ref.epoch && SameIdentity(h.key,ref.key))
            ++count;
    }
    return count;
}

int FrameSubmission::IndexOfKeyLocked(const ResourceIdentity &key) const
{
    for(int i=0;i<bound_holders.GetCount();++i)
        if(SameIdentity(bound_holders[i].key,key))
            return i;
    return -1;
}

FrameDiag FrameSubmission::AcquireHeldResource(const ResourceIdentity &key,const CommandOwner &acquirer,
                                               uint64_t holder_token,ResourceUsage usage,
                                               ResourceLease &out_lease)
{
    out_lease.Clear();
    if(holder_token==0u)
        return RejectLocked(FrameSubmitStatus::Invalid,"holder-token-invalid",key.LowWord());

    const uint8_t usage_bit=uint8_t(1u<<uint32_t(usage));
    if(usage!=ResourceUsage::Read && usage!=ResourceUsage::Write)
        return RejectLocked(FrameSubmitStatus::Invalid,"exclusive-usage-unsupported",key.LowWord());

    hgl::MutexLock lock(&state_lock);

    const ResourceIdentityStatus id_status=ValidateResourceIdentity(key);
    if(id_status!=ResourceIdentityStatus::Ok)
    {
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord());
    }
    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",key.LowWord());
    if(state!=FrameSubmissionState::Open && state!=FrameSubmissionState::Recording)
        return RejectLocked(FrameSubmitStatus::Rejected,"state-not-acquirable",key.LowWord());
    if(discard_requested)
        return RejectLocked(FrameSubmitStatus::Rejected,"discard-pending",key.LowWord());

    const int idx=FindSlotLocked(key);
    if(idx>=0)
    {
        ResourceRef &ref=refs.GetData()[idx];
        if(ref.closing)
        {
            ++stat_rejected;
            return RejectLocked(FrameSubmitStatus::Rejected,"generation-closing",LeaseIdentity(ref));
        }

        const int holder_idx=FindBoundHolderLocked(ref,idx,holder_token);
        if(holder_idx>=0)
        {
            BoundHolder &holder=bound_holders[holder_idx];
            if((holder.usage_mask & usage_bit)!=0u)
            {
                ++ref.reuse_count;
                out_lease.slot=uint32_t(idx)+1u;
                out_lease.epoch=ref.epoch;
                return FrameDiag{FrameSubmitStatus::Already,"hold-reused",LeaseIdentity(ref)};
            }

            // 只有唯一且可证明的本持有者可把 Read 原位升级为 Write。
            if(usage!=ResourceUsage::Write || ref.usage!=ResourceUsage::Read
               || holder.usage_mask!=uint8_t(1u<<uint32_t(ResourceUsage::Read))
               || ref.untagged_holders!=0u
               || CountBoundHoldersLocked(ref,idx)!=1u)
            {
                ++stat_rejected;
                return RejectLocked(FrameSubmitStatus::Rejected,"exclusive-holder-upgrade-refused",LeaseIdentity(ref));
            }

            holder.usage_mask=uint8_t(holder.usage_mask|usage_bit);
            ref.usage=ResourceUsage::Write;
            ++ref.reuse_count;
            out_lease.slot=uint32_t(idx)+1u;
            out_lease.epoch=ref.epoch;
            return FrameDiag{FrameSubmitStatus::Already,"hold-upgraded",LeaseIdentity(ref)};
        }

        if(usage!=ResourceUsage::Read || ref.usage!=ResourceUsage::Read)
        {
            ++stat_rejected;
            return RejectLocked(FrameSubmitStatus::Rejected,
                                ref.usage!=ResourceUsage::Read?"exclusive-usage-held":"exclusive-usage-requested",
                                LeaseIdentity(ref));
        }

        BoundHolder joined;
        joined.key=ref.key;
        joined.epoch=ref.epoch;
        joined.token=holder_token;
        joined.usage_mask=usage_bit;
        try
        {
            if(bound_holders.Add(joined)<0)
            {
                ++stat_blocked;
                return RejectLocked(FrameSubmitStatus::Blocked,"holder-allocation-failed",LeaseIdentity(ref));
            }
        }
        catch(...)
        {
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"holder-allocation-failed",LeaseIdentity(ref));
        }

        ++ref.reuse_count;
        if(ref.reuse_count>stat_reuse_max) stat_reuse_max=ref.reuse_count;
        out_lease.slot=uint32_t(idx)+1u;
        out_lease.epoch=ref.epoch;
        return FrameDiag{FrameSubmitStatus::Already,"read-reused",LeaseIdentity(ref)};
    }

    int free_idx=FindFreeSlotLocked();
    if(free_idx<0)
    {
        if(refs.GetCount()>=static_cast<int>(kFrameSubmissionMaxRefs) ||
           (max_refs>0u && refs.GetCount()>=static_cast<int>(max_refs)))
        {
            ++stat_rejected;
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"ref-capacity-exhausted",key.LowWord());
        }

        try
        {
            free_idx=refs.GetCount();
            while(slot_epochs.GetCount()<=free_idx)
                slot_epochs.Add(0u);
            refs.Add(ResourceRef{});
        }
        catch(...)
        {
            ++stat_rejected;
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"ref-allocation-failed",key.LowWord());
        }
    }

    BoundHolder holder;
    holder.key=key;
    holder.token=holder_token;
    holder.usage_mask=usage_bit;

    ResourceRef &ref=refs.GetData()[free_idx];
    const uint32_t saved_epoch=slot_epochs[free_idx];
    const uint32_t next_epoch=saved_epoch+1u;
    slot_epochs[free_idx]=(next_epoch==0u)?1u:next_epoch;
    ref=ResourceRef{};
    ref.key=key;
    ref.acquirer=acquirer;
    ref.usage=usage;
    ref.epoch=slot_epochs[free_idx];
    ref.active=true;
    holder.epoch=ref.epoch;
    try
    {
        if(bound_holders.Add(holder)<0)
        {
            ref=ResourceRef{};
            ref.epoch=saved_epoch;
            slot_epochs[free_idx]=saved_epoch;
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"holder-allocation-failed",key.LowWord());
        }
    }
    catch(...)
    {
        ref=ResourceRef{};
        ref.epoch=saved_epoch;
        slot_epochs[free_idx]=saved_epoch;
        ++stat_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"holder-allocation-failed",key.LowWord());
    }

    if(!has_build_owner)
    {
        build_owner=acquirer;
        has_build_owner=true;
    }
    if(state==FrameSubmissionState::Open) state=FrameSubmissionState::Recording;

    ++stat_acquired;
    out_lease.slot=uint32_t(free_idx)+1u;
    out_lease.epoch=ref.epoch;
    return FrameDiag{};
}

FrameDiag FrameSubmission::ReleaseHeldResource(const ResourceLease &lease,uint64_t holder_token)
{
    hgl::MutexLock lock(&state_lock);
    const int idx=int(lease.slot)-1;
    if(idx<0 || idx>=refs.GetCount())
        return RejectLocked(FrameSubmitStatus::Invalid,"bad-lease",0u);

    ResourceRef &ref=refs.GetData()[idx];
    if(!ref.active || ref.epoch!=lease.epoch)
        return RejectLocked(FrameSubmitStatus::Invalid,"stale-lease",lease.epoch);

    if(ref.bound_count>0u || ref.dep_count>0u)
        return RejectLocked(FrameSubmitStatus::Rejected,"gpu-reference-held",LeaseIdentity(ref));
    if(ref.discard_pending || ref.discarded)
        return RejectLocked(FrameSubmitStatus::Rejected,"discard-pending",LeaseIdentity(ref));

    const int holder_idx=FindBoundHolderLocked(ref,idx,holder_token);
    if(holder_idx<0)
        return RejectLocked(FrameSubmitStatus::Invalid,"holder-not-found",LeaseIdentity(ref));

    bound_holders.Delete(holder_idx,1);
    if(CountBoundHoldersLocked(ref,idx)==0u && ref.untagged_holders==0u)
    {
        ReleaseSlotLocked(ref);
        ++stat_released;
    }
    return FrameDiag{};
}

FrameDiag FrameSubmission::RestoreHeldRead(const ResourceLease &lease,uint64_t holder_token)
{
    hgl::MutexLock lock(&state_lock);
    const int idx=int(lease.slot)-1;
    if(idx<0 || idx>=refs.GetCount())
        return RejectLocked(FrameSubmitStatus::Invalid,"bad-lease",0u);

    ResourceRef &ref=refs.GetData()[idx];
    if(!ref.active || ref.epoch!=lease.epoch)
        return RejectLocked(FrameSubmitStatus::Invalid,"stale-lease",lease.epoch);

    const int holder_idx=FindBoundHolderLocked(ref,idx,holder_token);
    if(holder_idx<0)
        return RejectLocked(FrameSubmitStatus::Invalid,"holder-not-found",LeaseIdentity(ref));

    const uint8_t read_bit=uint8_t(1u<<uint32_t(ResourceUsage::Read));
    const uint8_t write_bit=uint8_t(1u<<uint32_t(ResourceUsage::Write));
    BoundHolder &holder=bound_holders[holder_idx];
    if((holder.usage_mask&write_bit)==0u || (holder.usage_mask&read_bit)==0u || ref.usage!=ResourceUsage::Write)
        return RejectLocked(FrameSubmitStatus::Rejected,"upgrade-restore-invalid",LeaseIdentity(ref));

    holder.usage_mask=uint8_t(holder.usage_mask&~write_bit);
    ref.usage=ResourceUsage::Read;
    return FrameDiag{};
}

FrameDiag FrameSubmission::BeginRetire(const ResourceIdentity &key)
{
    hgl::MutexLock lock(&state_lock);

    const ResourceIdentityStatus id_status = ValidateResourceIdentity(key);
    if(id_status!=ResourceIdentityStatus::Ok)
        return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord());

    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",key.LowWord());

    if(state==FrameSubmissionState::DiscardPending || state==FrameSubmissionState::DiscardConfirmed)
        return RejectLocked(FrameSubmitStatus::Rejected,"discarding",key.LowWord());

    const int idx=FindSlotLocked(key);
    if(idx<0) return RejectLocked(FrameSubmitStatus::Invalid,"no-active-ref",key.LowWord());

    ResourceRef &ref=refs.GetData()[idx];
    if(ref.closing)
    {
        FrameDiag diag;
        diag.status=FrameSubmitStatus::Already;
        diag.reason="already-closing";
        diag.identity=LeaseIdentity(ref);
        last_diag=diag;
        return diag;
    }

    ref.closing=true;
    return FrameDiag{};
}

RetireGateResult FrameSubmission::QueryRetireGate(const ResourceLease &lease) const
{
    RetireGateResult gate;

    hgl::MutexLock lock(&state_lock);

    const ResourceRef *data=refs.GetData();
    const int    idx = int(lease.slot)-1;
    if(idx<0 || idx>=refs.GetCount())
    {
        gate.status=RetireGateStatus::Invalid;
        gate.reason="bad-lease";
        return gate;
    }

    const ResourceRef &ref=data[idx];
    if(!ref.active)
    {
        gate.status=RetireGateStatus::Invalid;
        gate.reason="stale-lease";
        return gate;
    }

    gate.bound_count=ref.bound_count;

    uint32_t live=0u;
    uint64_t first=0u;
    for(uint32_t d=0u;d<ref.dep_count;++d)
    {
        if(ref.deps[d].live==0u) continue;
        ++live;
        if(first==0u) first=ref.deps[d].token.submit_serial;
    }
    gate.pending_deps=live;
    gate.first_pending_serial=first;

    if(ref.unproven || frozen)
    {
        gate.status=RetireGateStatus::Quarantined;
        gate.reason=ref.unproven?"dependency-unproven":"transaction-frozen";
        return gate;
    }
    if(!ref.closing)
    {
        gate.status=RetireGateStatus::NotClosing;
        gate.reason="not-closing";
        return gate;
    }
    if(ref.bound_count==0u)
    {
        // 录制过却没有任何已证明的提交 ⇒ 无法证明 GPU 不再触碰，禁止复用。
        gate.status=RetireGateStatus::BlockedByUnprovenSubmit;
        gate.reason="unproven-submit";
        return gate;
    }
    if(live>0u)
    {
        gate.status=RetireGateStatus::BlockedByPendingCompletion;
        gate.reason="completion-pending";
        return gate;
    }

    gate.status=RetireGateStatus::Ready;
    gate.reason="ready";
    return gate;
}

FrameDiag FrameSubmission::ConfirmPayloadReleased(const ResourceIdentity &key)
{
    hgl::MutexLock lock(&state_lock);

    const ResourceIdentityStatus id_status = ValidateResourceIdentity(key);
    if(id_status!=ResourceIdentityStatus::Ok)
        return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord());

    if(frozen) return RejectLocked(FrameSubmitStatus::Rejected,"frozen",key.LowWord());

    const int idx=FindSlotLocked(key);
    if(idx<0) return RejectLocked(FrameSubmitStatus::Invalid,"no-active-ref",key.LowWord());

    ResourceRef &ref=refs.GetData()[idx];
    if(!ref.closing) return RejectLocked(FrameSubmitStatus::Rejected,"not-closing",LeaseIdentity(ref));

    uint32_t live=0u;
    for(uint32_t d=0u;d<ref.dep_count;++d) if(ref.deps[d].live!=0u) ++live;

    if(ref.unproven)  return RejectLocked(FrameSubmitStatus::Rejected,"dependency-unproven",LeaseIdentity(ref));
    if(ref.bound_count==0u) return RejectLocked(FrameSubmitStatus::Blocked,"unproven-submit",LeaseIdentity(ref));
    if(live>0u)       return RejectLocked(FrameSubmitStatus::Blocked,"completion-pending",LeaseIdentity(ref));

    ref.payload_released=true;
    ReleaseSlotLocked(ref);
    ++stat_retired;

    if(ActiveRefCountLocked()==0u && state==FrameSubmissionState::Submitted)
        state=FrameSubmissionState::Retired;

    return FrameDiag{};
}

/* ── 提交边界 ───────────────────────────────────────────────────────────── */

FrameDiag FrameSubmission::PrepareSubmit(SubmitReservation &out_reservation)
{
    out_reservation.Clear();

    hgl::MutexLock lock(&state_lock);

    if(frozen) return RejectLocked(FrameSubmitStatus::Rejected,"frozen",0u);
    if(pending_reservation.IsValid())
        return RejectLocked(FrameSubmitStatus::Rejected,"reservation-outstanding",0u);
    if(state!=FrameSubmissionState::Recorded && state!=FrameSubmissionState::Submitted)
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recorded",0u);

    const uint32_t active=ActiveRefCountLocked();
    if(active==0u) return RejectLocked(FrameSubmitStatus::Rejected,"no-active-refs",0u);

    ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        ResourceRef &ref=data[i];
        if(!ref.active) continue;

        if(ref.dep_count>=kFrameSubmissionMaxDeps)
        {
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"dependency-capacity-exhausted",LeaseIdentity(ref));
        }
        if(ref.consumer_count>=kFrameSubmissionMaxConsumers)
        {
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"consumer-capacity-exhausted",LeaseIdentity(ref));
        }
    }

    ++reservation_epoch;
    if(reservation_epoch==0u) reservation_epoch=1u;

    out_reservation.index    = 1u;
    out_reservation.epoch    = reservation_epoch;
    out_reservation.ref_count= active;
    pending_reservation      = out_reservation;
    reserved_refs            = active;

    ++stat_prepared;
    state=FrameSubmissionState::SubmitPrepared;
    return FrameDiag{};
}

void FrameSubmission::CommitSubmitted(const SubmitReservation &reservation,const GpuSubmissionToken &token)
{
    hgl::MutexLock lock(&state_lock);

    if(!pending_reservation.IsValid() || reservation_epoch!=reservation.epoch || !reservation.IsValid())
    {
        // 契约违例：既不能假装提交成功，也不能当作未提交 ⇒ 冻结并暴露证据缺口。
        MLogErrorF(Vulkan,"[FrameSubmission] 预留凭据无效或已过期,事务冻结:res={}/{} cur={} frame={}",
                  reservation.index,reservation.epoch,reservation_epoch,(unsigned long long)frame_serial);
        FreezeLocked("stale-reservation");
        return;
    }
    if(!token.IsValid())
    {
        MLogErrorF(Vulkan,"[FrameSubmission] 提交了无效 token,事务冻结:frame={}",
                  (unsigned long long)frame_serial);
        pending_reservation.Clear();
        reserved_refs=0u;
        FreezeLocked("invalid-token");
        return;
    }
    if(state!=FrameSubmissionState::SubmitPrepared)
    {
        MLogErrorF(Vulkan,"[FrameSubmission] 状态非 SubmitPrepared 却绑定 token,事务冻结:state={}",
                  FrameSubmissionStateName(state));
        pending_reservation.Clear();
        reserved_refs=0u;
        FreezeLocked("state-mismatch");
        return;
    }

    pending_reservation.Clear();
    reserved_refs=0u;

    ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        ResourceRef &ref=data[i];
        if(!ref.active) continue;

        if(ref.dep_count>=kFrameSubmissionMaxDeps)
        {
            // PrepareSubmit 已保证容量；走到这里说明中间状态被破坏。
            MLogErrorF(Vulkan,"[FrameSubmission] 提交时依赖容量溢出,事务冻结:slot={} frame={}",
                      i,(unsigned long long)frame_serial);
            FreezeLocked("commit-capacity-overflow");
            return;
        }

        DependencyBinding &b=ref.deps[ref.dep_count++];
        b.token=token;
        b.live =1u;
        ++ref.bound_count;

        bool seen=false;
        for(uint32_t c=0u;c<ref.consumer_count;++c)
        {
            if(ref.consumers[c]==token.queue_instance){ seen=true; break; }
        }
        if(!seen && ref.consumer_count<kFrameSubmissionMaxConsumers)
            ref.consumers[ref.consumer_count++]=token.queue_instance;

        if(ref.usage==ResourceUsage::Present && consumer_count<kFrameSubmissionMaxConsumers)
        {
            bool dup=false;
            for(uint32_t c=0u;c<consumer_count;++c)
            {
                if(consumer_queue[c]==token.queue_instance){ dup=true; break; }
            }
            if(!dup) consumer_queue[consumer_count++]=token.queue_instance;
        }
    }

    ++stat_bound;
    // Submitted 是既成事实：present 失败、RT 替换、resize 都不能把它改回未提交。
    state=FrameSubmissionState::Submitted;
}

FrameDiag FrameSubmission::CancelReservation(const SubmitReservation &reservation,const char *reason)
{
    if(reason==nullptr) reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    if(!reservation.IsValid()) return RejectLocked(FrameSubmitStatus::Invalid,"no-reservation",0u);
    if(!pending_reservation.IsValid() || pending_reservation.epoch!=reservation.epoch)
        return RejectLocked(FrameSubmitStatus::Invalid,"stale-reservation",reservation.epoch);
    if(state!=FrameSubmissionState::SubmitPrepared)
        return RejectLocked(FrameSubmitStatus::Rejected,"state-not-prepared",0u);

    pending_reservation.Clear();
    reserved_refs=0u;
    state=FrameSubmissionState::Recorded;

    FrameDiag diag;
    diag.status=FrameSubmitStatus::Ok;
    diag.reason=reason;
    last_diag=diag;
    return diag;
}

FrameDiag FrameSubmission::AddConsumer(uint64_t queue_instance)
{
    hgl::MutexLock lock(&state_lock);

    if(frozen) return RejectLocked(FrameSubmitStatus::Rejected,"frozen",queue_instance);
    if(queue_instance==0u) return RejectLocked(FrameSubmitStatus::Invalid,"zero-queue",0u);

    for(uint32_t c=0u;c<consumer_count;++c)
    {
        if(consumer_queue[c]==queue_instance)
        {
            FrameDiag diag;
            diag.status=FrameSubmitStatus::Already;
            diag.reason="consumer-already-recorded";
            diag.identity=queue_instance;
            last_diag=diag;
            return diag;
        }
    }
    if(consumer_count>=kFrameSubmissionMaxConsumers)
        return RejectLocked(FrameSubmitStatus::Blocked,"consumer-capacity-exhausted",queue_instance);

    consumer_queue[consumer_count++]=queue_instance;
    return FrameDiag{};
}

FrameDiag FrameSubmission::ProveCoverage(const ResourceLease &lease,
                                         uint64_t earlier_queue,uint64_t earlier_serial,
                                         uint64_t later_queue,uint64_t later_serial)
{
    hgl::MutexLock lock(&state_lock);

    ResourceRef *data=refs.GetData();
    const int    idx = int(lease.slot)-1;
    if(idx<0 || idx>=refs.GetCount()) return RejectLocked(FrameSubmitStatus::Invalid,"bad-lease",0u);

    ResourceRef &ref=data[idx];
    if(!ref.active || ref.epoch!=lease.epoch) return RejectLocked(FrameSubmitStatus::Invalid,"stale-lease",lease.epoch);

    int earlier=-1,later=-1;
    for(uint32_t d=0u;d<ref.dep_count;++d)
    {
        if(SameSubmitIdentity(ref.deps[d].token,earlier_queue,earlier_serial)) earlier=int(d);
        if(SameSubmitIdentity(ref.deps[d].token,later_queue,later_serial))     later  =int(d);
    }
    if(earlier<0) return RejectLocked(FrameSubmitStatus::Invalid,"earlier-dependency-missing",earlier_serial);
    if(later <0) return RejectLocked(FrameSubmitStatus::Invalid,"later-dependency-missing",later_serial);
    if(earlier==later) return RejectLocked(FrameSubmitStatus::Rejected,"same-submission",later_serial);
    if(ref.deps[earlier].live==0u)
    {
        FrameDiag diag;
        diag.status=FrameSubmitStatus::Already;
        diag.reason="already-merged";
        diag.identity=earlier_serial;
        last_diag=diag;
        return diag;
    }

    // 只有调用方明确证明依赖覆盖时才合并；不存在基于「最近提交」的自动合并。
    ref.deps[earlier].live=0u;
    ++ref.merged_count;
    ++stat_merges;
    return FrameDiag{};
}

/* ── 完成证明（三阶段）────────────────────────────────────────────────── */

int FrameSubmission::CollectDependencies(hgl::ValueArray<DependencySnapshot> &out) const
{
    out.Clear();

    hgl::MutexLock lock(&state_lock);

    const ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        const ResourceRef &ref=data[i];
        if(!ref.active) continue;

        for(uint32_t d=0u;d<ref.dep_count;++d)
        {
            const DependencyBinding &b=ref.deps[d];
            if(b.live==0u) continue;

            bool seen=false;
            const int cnt=out.GetCount();
            const DependencySnapshot *items=out.GetData();
            for(int k=0;k<cnt;++k)
            {
                if(SameSubmitIdentity(items[k].token,b.token.queue_instance,b.token.submit_serial))
                { seen=true; break; }
            }
            if(seen) continue;

            DependencySnapshot snap;
            snap.queue_instance=b.token.queue_instance;
            snap.token        = b.token;
            out.Add(snap);
        }
    }
    return out.GetCount();
}

FrameDiag FrameSubmission::ReportCompletion(uint64_t queue_instance,uint64_t submit_serial,
                                            DependencyCompletion result)
{
    hgl::MutexLock lock(&state_lock);

    if(result==DependencyCompletion::Pending)
    {
        // 未证明：引用保持不变，退休门继续阻塞。
        FrameDiag diag;
        diag.status=FrameSubmitStatus::Ok;
        diag.reason="completion-pending";
        diag.identity=submit_serial;
        last_diag=diag;
        return diag;
    }

    if(frozen && result!=DependencyCompletion::DeviceLost)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",submit_serial);

    uint32_t touched=0u;
    ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        ResourceRef &ref=data[i];
        if(!ref.active) continue;

        for(uint32_t d=0u;d<ref.dep_count;++d)
        {
            DependencyBinding &b=ref.deps[d];
            if(b.live==0u) continue;
            if(!SameSubmitIdentity(b.token,queue_instance,submit_serial)) continue;

            ++touched;
            switch(result)
            {
                case DependencyCompletion::Complete:
                    b.live=0u;
                    break;

                case DependencyCompletion::Invalid:
                    // 身份不匹配：不能当作完成，永久标记不可证明（保守）。
                    if(!ref.unproven){ ref.unproven=true; ++stat_unproven; }
                    break;

                case DependencyCompletion::DeviceLost:
                    if(!ref.unproven){ ref.unproven=true; ++stat_unproven; }
                    break;

                default:
                    break;
            }
        }
    }

    if(touched==0u)
    {
        // 本事务不认识该提交：可能是用「最近提交」冒名顶替（§4.5 明确禁止）。
        return RejectLocked(FrameSubmitStatus::Invalid,"unknown-submission",submit_serial);
    }

    if(result==DependencyCompletion::DeviceLost)
    {
        FreezeLocked("device-lost");
        FrameDiag diag;
        diag.status=FrameSubmitStatus::DeviceLost;
        diag.reason="device-lost";
        diag.identity=submit_serial;
        last_diag=diag;
        return diag;
    }

    if(result==DependencyCompletion::Invalid && state==FrameSubmissionState::Submitted)
    {
        // 证据本身不可判定 ⇒ 立刻隔离（可报告、可走终态协议），但不冻结：
        // 冻结只保留给设备终态与契约违例，否则丢弃协议与关闭汇总都会失去依据。
        state=FrameSubmissionState::Quarantined;
    }

    FrameDiag diag;
    diag.status=FrameSubmitStatus::Ok;
    diag.reason=(result==DependencyCompletion::Complete)?"completion-proven":"dependency-unproven";
    diag.identity=submit_serial;
    last_diag=diag;
    return diag;
}

/* ── 丢弃与终态 ─────────────────────────────────────────────────────────── */

FrameDiag FrameSubmission::RequestDiscard(const char *reason)
{
    if(reason==nullptr) reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    if(state==FrameSubmissionState::DiscardPending)
    {
        FrameDiag diag;
        diag.status=FrameSubmitStatus::Already;
        diag.reason="discard-already-requested";
        last_diag=diag;
        return diag;
    }
    if(state==FrameSubmissionState::DiscardConfirmed)
    {
        FrameDiag diag;
        diag.status=FrameSubmitStatus::Already;
        diag.reason="already-discarded";
        last_diag=diag;
        return diag;
    }
    if(frozen) return RejectLocked(FrameSubmitStatus::Rejected,"frozen",0u);

    ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        if(data[i].active && data[i].bound_count>0u)
        {
            // 已提交绝不能 Cancel：只能等完成证明或走终态协议。
            return RejectLocked(FrameSubmitStatus::Rejected,"submitted-cannot-cancel",LeaseIdentity(data[i]));
        }
    }

    discard_requested=true;
    state=FrameSubmissionState::DiscardPending;
    for(int i=0;i<refs.GetCount();++i)
    {
        if(data[i].active) data[i].discard_pending=true;
    }

    FrameDiag diag;
    diag.status=FrameSubmitStatus::Ok;
    diag.reason=reason;
    last_diag=diag;
    return diag;
}

FrameDiag FrameSubmission::ConfirmDiscard(const CommandOwner &owner,const char *reason)
{
    if(reason==nullptr) reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    if(state!=FrameSubmissionState::DiscardPending)
        return RejectLocked(FrameSubmitStatus::Rejected,"not-discard-pending",owner.id);

    if(!has_recorded_owner && !has_build_owner)
        return RejectLocked(FrameSubmitStatus::Invalid,"no-command-owner",owner.id);

    const CommandOwner &auth = has_recorded_owner?recorded_owner:build_owner;
    if(!SameCommandOwner(owner,auth))
    {
        // 只有命令缓冲的所有者能确认丢弃；调度器标 Aborted 不等于命令已丢弃。
        return RejectLocked(FrameSubmitStatus::Rejected,"not-command-owner",owner.id);
    }

    ResourceRef *data=refs.GetData();
    uint32_t released=0u;
    for(int i=0;i<refs.GetCount();++i)
    {
        ResourceRef &ref=data[i];
        if(!ref.active) continue;
        if(ref.bound_count>0u)
        {
            return RejectLocked(FrameSubmitStatus::Rejected,"submitted-cannot-cancel",LeaseIdentity(ref));
        }
        ref.discarded=true;
        ref.discard_pending=false;
        ReleaseSlotLocked(ref);
        ++released;
    }

    stat_released += released;
    discard_requested=false;
    state=FrameSubmissionState::DiscardConfirmed;
    reserved_refs=0u;
    pending_reservation.Clear();

    FrameDiag diag;
    diag.status=FrameSubmitStatus::Ok;
    diag.reason=reason;
    diag.identity=released;
    last_diag=diag;
    return diag;
}

void FrameSubmission::MarkSubmitUnknown(const char *reason)
{
    hgl::MutexLock lock(&state_lock);
    FreezeLocked(reason?reason:"submit-unknown");
}

void FrameSubmission::MarkDeviceLost(const char *reason)
{
    hgl::MutexLock lock(&state_lock);
    FreezeLocked(reason?reason:"device-lost");
}

/* ── 查询与审计 ─────────────────────────────────────────────────────────── */

FrameSubmissionState FrameSubmission::GetState() const
{
    hgl::MutexLock lock(&state_lock);
    return state;
}

bool FrameSubmission::IsFrozen() const
{
    hgl::MutexLock lock(&state_lock);
    return frozen;
}

bool FrameSubmission::IsSubmitted() const
{
    hgl::MutexLock lock(&state_lock);
    return state==FrameSubmissionState::Submitted || state==FrameSubmissionState::Retired;
}

uint64_t FrameSubmission::GetFrameSerial() const
{
    hgl::MutexLock lock(&state_lock);
    return frame_serial;
}

uint64_t FrameSubmission::GetWorldId() const
{
    hgl::MutexLock lock(&state_lock);
    return world_id;
}

const char * FrameSubmission::GetLabel() const
{
    hgl::MutexLock lock(&state_lock);
    return label;
}

uint32_t FrameSubmission::GetActiveRefCount() const
{
    hgl::MutexLock lock(&state_lock);
    return ActiveRefCountLocked();
}

uint32_t FrameSubmission::GetLiveDependencyCount() const
{
    hgl::MutexLock lock(&state_lock);
    uint32_t live=0u;
    const ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        if(!data[i].active) continue;
        for(uint32_t d=0u;d<data[i].dep_count;++d) if(data[i].deps[d].live!=0u) ++live;
    }
    return live;
}

uint32_t FrameSubmission::GetPendingDiscardCount() const
{
    hgl::MutexLock lock(&state_lock);
    return discard_requested?1u:0u;
}

uint32_t FrameSubmission::GetUnprovenRefCount() const
{
    hgl::MutexLock lock(&state_lock);
    return stat_unproven;
}

uint32_t FrameSubmission::GetConsumerCount() const
{
    hgl::MutexLock lock(&state_lock);
    return consumer_count;
}

FrameDiag FrameSubmission::GetLastDiag() const
{
    hgl::MutexLock lock(&state_lock);
    return last_diag;
}

bool FrameSubmission::HasBoundSubmission(const ResourceLease &lease) const
{
    hgl::MutexLock lock(&state_lock);

    const ResourceRef *data=refs.GetData();
    const int idx=int(lease.slot)-1;
    if(idx<0 || idx>=refs.GetCount()) return false;
    return data[idx].active && data[idx].epoch==lease.epoch && data[idx].bound_count>0u;
}

bool FrameSubmission::QueryReferenceUsage(const ResourceIdentity &key,ResourceUsage &out_usage) const
{
    out_usage = ResourceUsage::Read;

    hgl::MutexLock lock(&state_lock);

    const int idx=FindSlotLocked(key);
    if(idx<0)
        return false;

    out_usage = refs.GetData()[idx].usage;
    return true;
}

const FrameSubmission::ResourceRef * FrameSubmission::PeekSlot(int index) const
{
    hgl::MutexLock lock(&state_lock);
    if(index<0 || index>=refs.GetCount()) return nullptr;
    return &refs.GetData()[index];
}

uint32_t FrameSubmission::GetSlotCount() const
{
    hgl::MutexLock lock(&state_lock);
    return static_cast<uint32_t>(refs.GetCount());
}

void FrameSubmission::GetReport(FrameSubmissionReport &out) const
{
    hgl::MutexLock lock(&state_lock);
    BuildReportLocked(out);
}

void FrameSubmission::AppendReportLine(AnsiString &out) const
{
    FrameSubmissionReport report;
    GetReport(report);
    out = out + report.ToString();
}

AnsiString FrameSubmissionReport::ToString() const
{
    AnsiString s("[FrameSubmission] frame=");
    s = s + AnsiString::numberOf(frame_serial);
    s = s + " world=";
    s = s + AnsiString::numberOf(world_id);
    s = s + AnsiString(" label=") + AnsiString(label);
    s = s + AnsiString(" state=") + AnsiString(FrameSubmissionStateName(state));
    s = s + " refs=";
    s = s + AnsiString::numberOf(refs_active);
    s = s + " deps=";
    s = s + AnsiString::numberOf(deps_live);
    s = s + " unproven=";
    s = s + AnsiString::numberOf(refs_unproven);
    s = s + " discards=";
    s = s + AnsiString::numberOf(pending_discards);
    s = s + " submits=";
    s = s + AnsiString::numberOf(submits_bound);
    s = s + "/";
    s = s + AnsiString::numberOf(submits_prepared);
    s = s + " blocked=";
    s = s + AnsiString::numberOf(submit_blocked);
    s = s + " retired=";
    s = s + AnsiString::numberOf(refs_retired);
    s = s + " consumers=";
    s = s + AnsiString::numberOf(consumers);
    return s;
}

/* ── 内部（调用方必须已持锁）─────────────────────────────────────────── */

int FrameSubmission::FindSlotLocked(const ResourceIdentity &key) const
{
    const ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        if(data[i].active && SameIdentity(data[i].key,key)) return i;
    }
    return -1;
}

int FrameSubmission::FindFreeSlotLocked() const
{
    const ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        if(!data[i].active) return i;
    }
    return -1;
}

void FrameSubmission::ReleaseSlotLocked(ResourceRef &ref)
{
    const ResourceIdentity old_key=ref.key;
    const uint32_t old_epoch=ref.epoch;
    if(old_epoch!=0u)
    {
        for(int i=bound_holders.GetCount()-1;i>=0;--i)
        {
            const BoundHolder &h=bound_holders[i];
            if(h.epoch==old_epoch && SameIdentity(h.key,old_key))
                bound_holders.Delete(i,1);
        }
    }
    const uint32_t next_epoch=ref.epoch+1u;
    ref=ResourceRef{};
    ref.epoch=(next_epoch==0u)?1u:next_epoch;
}

FrameDiag FrameSubmission::RejectLocked(FrameSubmitStatus status,const char *reason,uint64_t identity)
{
    FrameDiag diag;
    diag.status  = status;
    diag.reason  = reason;
    diag.identity= identity;
    last_diag    = diag;
    return diag;
}

uint32_t FrameSubmission::ActiveRefCountLocked() const
{
    uint32_t n=0u;
    const ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i) if(data[i].active) ++n;
    return n;
}

void FrameSubmission::FreezeLocked(const char *reason)
{
    frozen=true;
    state =FrameSubmissionState::Quarantined;
    pending_reservation.Clear();
    reserved_refs=0u;

    ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        if(data[i].active && !data[i].unproven)
        {
            data[i].unproven=true;
            ++stat_unproven;
        }
    }
    RejectLocked(FrameSubmitStatus::Unknown,reason,0u);
}

void FrameSubmission::BuildReportLocked(FrameSubmissionReport &out) const
{
    out = FrameSubmissionReport{};
    out.frame_serial=frame_serial;
    out.world_id    =world_id;
    out.label       =label;
    out.state       =state;

    out.refs_acquired    =stat_acquired;
    out.refs_rejected    =stat_rejected;
    out.refs_released    =stat_released;
    out.refs_retired     =stat_retired;
    out.refs_unproven    =stat_unproven;
    out.reuse_max        =stat_reuse_max;
    out.submits_prepared =stat_prepared;
    out.submits_bound    =stat_bound;
    out.submit_blocked   =stat_blocked;
    out.coverage_merges  =stat_merges;
    out.pending_discards = discard_requested?1u:0u;
    out.consumers        = consumer_count;
    out.refs_active      = ActiveRefCountLocked();

    uint32_t live=0u;
    const ResourceRef *data=refs.GetData();
    for(int i=0;i<refs.GetCount();++i)
    {
        if(!data[i].active) continue;
        for(uint32_t d=0u;d<data[i].dep_count;++d) if(data[i].deps[d].live!=0u) ++live;
    }
    out.deps_live=live;
}

};//namespace hgl::render::vulkan
