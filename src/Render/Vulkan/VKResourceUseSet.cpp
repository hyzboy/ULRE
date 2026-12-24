#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/DeferredRetirementQueue.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/ResourceVersionAuthority.h>
#include<hgl/sync/Atomic.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#if HGL_OS == HGL_OS_Windows
#include <windows.h>
#else
#include <stdlib.h>
#endif

namespace hgl::vulkan{

namespace{

bool ReadUseTraceEnv()
{
    const char *const env_name="ULRE_USE_TRACE";
#if HGL_OS == HGL_OS_Windows
    char buf[16];
    return ::GetEnvironmentVariableA(env_name,buf,sizeof(buf))>0 && buf[0]!='\0' && buf[0]!='0';
#else
    const char *v=::getenv(env_name);
    return v && v[0]!='\0' && v[0]!='0';
#endif
}

bool SameKey(const ResourceIdentity &a,const ResourceIdentity &b)
{
    return SameResourceIdentity(a,b);
}

bool SameOwner(const CommandOwner &a,const CommandOwner &b)
{
    return a.id==b.id && a.generation==b.generation;
}

template<typename T>
void ReserveGeometric(hgl::ValueArray<T> &array,int required)
{
    if(required<=array.GetAllocCount())
        return;

    int capacity=array.GetAllocCount();
    if(capacity<1)
        capacity=1;

    const int max_capacity=int(kResourceUseSetMaxAddressableUses);
    while(capacity<required)
        capacity=capacity>max_capacity/2?required:capacity*2;

    array.Reserve(capacity);
}

bool Exclusive(const ResourceUsage usage)
{
    return usage!=ResourceUsage::Read;
}

uint8_t AccessBit(const ResourceUsage usage)
{
    return uint8_t(1u<<uint32_t(usage));
}

bool ReadWriteUsage(const ResourceUsage usage)
{
    return usage==ResourceUsage::Read || usage==ResourceUsage::Write;
}

ResourceUsage StrongerUsage(const ResourceUsage a,const ResourceUsage b)
{
    if(a==ResourceUsage::Write || b==ResourceUsage::Write)
        return ResourceUsage::Write;
    return a;
}

bool ContainsKey(const ResourceIdentity *list,uint32_t count,const ResourceIdentity &key)
{
    for(uint32_t i=0u;i<count;++i)
        if(SameKey(list[i],key))
            return true;
    return false;
}

void PushKeyUnique(hgl::ValueArray<ResourceIdentity> &list,const ResourceIdentity &key)
{
    if(ContainsKey(list.GetData(),uint32_t(list.GetCount()),key))
        return;
    list.Add(key);
}

uint64_t LeaseIdentity(uint32_t slot,uint32_t epoch)
{
    return (uint64_t(slot)<<32) | uint64_t(epoch);
}

}//namespace

/* ── rh9-dispatch-lifecycle：进程级派发窗普查 ───────────────────────────────
 *
 * 关闭报告 res_blockage 的第二段与第五段（recording_units / recorded_units）读的就是
 * 这两个数。之所以放在本文件而不是各上下文的 static：契约 §4.4 的静默点前门是
 * **设备级**的，而命令单元（ResourceUseSet）的持有者分布在多个上下文与命令缓冲，
 * 分成多套计数就会出现「一个上下文归零、另一个没算」的假绿。
 *
 * 计数由 ResourceUseSet 自身在状态迁移处按「翻转位」增减：幂等分支（Already）与
 * 未真正迁移的拒绝路径一律不计数。本设施不创建任何 Vulkan 对象，可纯 CPU 单测。
 */
static hgl::atom<int64_t> g_use_set_recording{0};
static hgl::atom<int64_t> g_use_set_recorded{0};
static hgl::atom<uint64_t> g_use_set_holder_token{1};

void    UseSetAuditAddRecording(int64_t delta){ g_use_set_recording.fetch_add(delta); }
void    UseSetAuditAddRecorded(int64_t delta) { g_use_set_recorded.fetch_add(delta); }
int64_t UseSetAuditRecording()                { return g_use_set_recording.load(); }
int64_t UseSetAuditRecorded()                 { return g_use_set_recorded.load(); }

/* ── 汇总行 ─────────────────────────────────────────────────────────────── */

AnsiString ResourceUseSetReport::ToString() const
{
    AnsiString s("[ResourceUseSet] label=");
    s = s + AnsiString(label);
    s = s + AnsiString(" owner=") + AnsiString::numberOf(owner_id);
    s = s + AnsiString(" state=") + AnsiString(ResourceUseSetStateName(state));
    s = s + " resubmit=";
    s = s + AnsiString(resubmittable?"1":"0");
    s = s + " uses=";
    s = s + AnsiString::numberOf(uses_active);
    s = s + " deps=";
    s = s + AnsiString::numberOf(deps_recorded);
    s = s + " closure=";
    s = s + AnsiString::numberOf(closure_max);
    s = s + " unproven=";
    s = s + AnsiString::numberOf(uses_unproven);
    s = s + " blocked=";
    s = s + AnsiString::numberOf(uses_blocked);
    s = s + " submits=";
    s = s + AnsiString::numberOf(submits_bound);
    s = s + " live=";
    s = s + AnsiString::numberOf(submits_live);
    s = s + " secondary=";
    s = s + AnsiString::numberOf(secondary_links);
    s = s + "/";
    s = s + AnsiString::numberOf(secondary_execs);
    return s;
}

/* ── 构造/析构 ─────────────────────────────────────────────────────────── */

ResourceUseSet::ResourceUseSet()
{
    holder_token=g_use_set_holder_token.fetch_add(1);
    if(holder_token==0u) holder_token=g_use_set_holder_token.fetch_add(1);
    for(uint32_t i=0u;i<kMaxSettledQueues;++i)
        queue_watermarks[i]=QueueSettledWatermark{};
}

ResourceUseSet::~ResourceUseSet()
{
    ResourceUseIndex *detach_index = nullptr;

    {
        hgl::MutexLock lock(&state_lock);

        if(state!=ResourceUseSetState::Invalid
           && state!=ResourceUseSetState::DiscardConfirmed
           && state!=ResourceUseSetState::Reset
           && state!=ResourceUseSetState::Retired)
        {
            ResourceUseSetReport rep;
            BuildReportLocked(rep);
            if(!rep.Clean())
                LogWarningF("销毁时仍未收敛:{}",rep.ToString().c_str());
        }

        DropDispatchCensusLocked();
        ResetUseStorageLocked();

        detach_index = use_index;
        use_index    = nullptr;
    }

    // 索引项不得指向已析构的集合。这里必须在**不持集合锁**时等待在飞查询：
    // 查询要取集合锁才能结束，持锁等待会互等。
    if(detach_index)
        detach_index->DetachSetAndWait(this);
}

/* ── 派发窗普查（调用方已持锁）─────────────────────────────────────────── */

void ResourceUseSet::SyncDispatchCensusLocked()
{
    const uint8_t now=uint8_t((state==ResourceUseSetState::Recording?1u:0u)
                             |(state==ResourceUseSetState::Recorded ?2u:0u));
    if(now==census_flags)
        return;

    if((now&1u)!=(census_flags&1u))
        UseSetAuditAddRecording((now&1u)!=0u?1:-1);
    if((now&2u)!=(census_flags&2u))
        UseSetAuditAddRecorded((now&2u)!=0u?1:-1);

    census_flags=now;
}

void ResourceUseSet::DropDispatchCensusLocked()
{
    if((census_flags&1u)!=0u)
        UseSetAuditAddRecording(-1);
    if((census_flags&2u)!=0u)
        UseSetAuditAddRecorded(-1);
    census_flags=0u;
}

/* ── 内部查找（调用方已持锁）───────────────────────────────────────────── */

int ResourceUseSet::FindUseLocked(const ResourceIdentity &key) const
{
    const uint32_t *slot=key_index.GetValuePointerByKey(key);
    if(!slot || *slot>=uint32_t(uses.GetCount()))
        return -1;
    const Use &u=uses[int(*slot)];
    return u.active && SameKey(u.key,key) ? int(*slot) : -1;
}

uint32_t ResourceUseSet::EffectiveHardBudgetLocked() const
{
    return hard_budget!=0u?hard_budget:kResourceUseSetMaxAddressableUses;
}

bool ResourceUseSet::AllocateUseSlotLocked(uint32_t &out_slot)
{
    out_slot=kResourceUseSetInvalidSlot;

    while(free_head!=kResourceUseSetInvalidSlot)
    {
        const uint32_t slot=free_head;
        if(slot>=uint32_t(uses.GetCount()))
        {
            free_head=kResourceUseSetInvalidSlot;
            break;
        }
        Use &free_use=uses[int(slot)];
        free_head=free_use.free_next;
        free_use.free_next=kResourceUseSetInvalidSlot;
        if(slot_epoch[int(slot)]==0xffffffffu)
            continue;   // 槽代际耗尽：永久退役，不回绕

        out_slot=slot;
        return true;
    }

    if(uint32_t(uses.GetCount())>=kResourceUseSetMaxAddressableUses
       || uint32_t(slot_epoch.GetCount())!=uint32_t(uses.GetCount()))
        return false;

    const int slot=uses.GetCount();
    uses.Resize(slot+1);
    slot_epoch.Resize(slot+1);
    slot_epoch[slot]=0u;
    out_slot=uint32_t(slot);
    return true;
}

int ResourceUseSet::FindGroupHoldLocked(uint32_t slot,uint32_t epoch) const
{
    for(int i=0;i<group_holds.GetCount();++i)
        if(group_holds[i].slot==slot && group_holds[i].epoch==epoch)
            return i;
    return -1;
}

void ResourceUseSet::RemoveGroupHoldLocked(uint32_t slot,uint32_t epoch)
{
    const int index=FindGroupHoldLocked(slot,epoch);
    if(index<0)
        return;

    const GroupHold hold=group_holds[index];
    if(hold.member_count>0u
       && hold.member_offset+hold.member_count<=uint32_t(group_member_keys.GetCount()))
    {
        group_member_keys.Delete(int(hold.member_offset),int(hold.member_count));
        for(int i=0;i<group_holds.GetCount();++i)
        {
            if(i==index || group_holds[i].member_count==0u)
                continue;
            if(group_holds[i].member_offset>hold.member_offset)
                group_holds[i].member_offset-=hold.member_count;
        }
    }

    group_holds.Delete(index,1);
}

bool ResourceUseSet::GroupProtectsMemberLocked(const ResourceIdentity &key,uint32_t exclude_slot) const
{
    for(int i=0;i<group_holds.GetCount();++i)
    {
        const GroupHold &hold=group_holds[i];
        if(hold.slot==kResourceUseSetInvalidSlot || hold.slot==exclude_slot || hold.member_count==0u)
            continue;
        if(hold.slot>=uint32_t(uses.GetCount()))
            continue;

        const Use &group=uses[int(hold.slot)];
        if(!group.active || group.epoch!=hold.epoch)
            continue;
        if(hold.member_offset+hold.member_count>uint32_t(group_member_keys.GetCount()))
            continue;
        if(ContainsKey(group_member_keys.GetData()+hold.member_offset,hold.member_count,key))
            return true;
    }
    return false;
}

void ResourceUseSet::DeactivateUseLocked(uint32_t slot)
{
    if(slot>=uint32_t(uses.GetCount()) || !uses[int(slot)].active)
        return;

    Use &u=uses[int(slot)];
    RemoveGroupHoldLocked(slot,u.epoch);
    key_index.DeleteByKey(u.key);

    const uint32_t pos=u.active_pos;
    if(pos<uint32_t(active_slots.GetCount()))
    {
        active_slots.DeleteSwap(int(pos));
        if(pos<uint32_t(active_slots.GetCount()))
            uses[int(active_slots[int(pos)])].active_pos=pos;
    }

    detail::GetVersionSealRegistry().RemoveActiveUse(u.key);
    u.active=false;
    u.tx_lease.Clear();
    u.free_next=free_head;
    free_head=slot;
}

void ResourceUseSet::ResetUseStorageLocked()
{
    scratch_journal.Clear();
    const int count=uses.GetCount();
    for(int i=0;i<count;++i)
        if(uses[i].active)
            detail::GetVersionSealRegistry().RemoveActiveUse(uses[i].key);
    active_slots.Clear();
    key_index.Clear();
    group_holds.Clear();
    group_member_keys.Clear();
    free_head=kResourceUseSetInvalidSlot;
    for(int i=count-1;i>=0;--i)
    {
        uses[i]=Use{};
        uses[i].free_next=free_head;
        free_head=uint32_t(i);
    }
}

ResourceUseSet::UseReserveResult ResourceUseSet::ReserveOperationLocked(
    uint32_t new_count,uint32_t modified_bound,bool may_update_closure,UseUndoJournal &journal)
{
    journal.Clear();

    const uint32_t active_count=ActiveUseCountLocked();
    const uint32_t slot_count=uint32_t(uses.GetCount());
    if(new_count>kResourceUseSetMaxAddressableUses-active_count)
        return UseReserveResult::Capacity;
    if(active_count+new_count>EffectiveHardBudgetLocked())
        return UseReserveResult::Capacity;

    const uint32_t active_after=active_count+new_count;
    uint32_t reusable_slots=0u;
    uint32_t free_slot=free_head;
    uint32_t scanned_slots=0u;
    while(free_slot!=kResourceUseSetInvalidSlot
          && reusable_slots<new_count
          && scanned_slots<slot_count)
    {
        if(free_slot>=slot_count)
            break;

        const Use &free_use=uses[int(free_slot)];
        const uint32_t next_free=free_use.free_next;
        if(slot_epoch[int(free_slot)]!=0xffffffffu)
            ++reusable_slots;
        free_slot=next_free;
        ++scanned_slots;
    }

    const uint32_t new_slots=new_count-reusable_slots;
    if(new_slots>kResourceUseSetMaxAddressableUses-slot_count)
        return UseReserveResult::Capacity;
    const uint32_t slot_bound=slot_count+new_slots;

    try
    {
        if(fail_array_reserve_for_testing)
            throw 0;

        ReserveGeometric(uses,int(slot_bound));
        ReserveGeometric(slot_epoch,int(slot_bound));
        ReserveGeometric(active_slots,int(active_after));
        ReserveGeometric(closure_marks,int(slot_bound));
        ReserveGeometric(closure_queue,int(active_after));
        ReserveGeometric(closure_affected,int(active_after));
        ReserveGeometric(journal.modified,int(modified_bound));
        ReserveGeometric(journal.added,int(new_count));
        if(may_update_closure)
        {
            ReserveGeometric(journal.closure,int(active_after));
            ReserveGeometric(journal.roots,int(active_after));
        }

        if(fail_map_reserve_for_testing)
            throw 0;

        key_index.Reserve(size_t(key_index.GetCount())+size_t(new_count));

        if(closure_marks.GetCount()<int(slot_bound))
            closure_marks.Resize(int(slot_bound));
    }
    catch(...)
    {
        return UseReserveResult::AllocationFailed;
    }

    journal.acquired_before=stat_acquired;
    journal.deps_before=stat_deps;
    journal.closure_max_before=stat_closure_max;
    return UseReserveResult::Ok;
}

void ResourceUseSet::RecordModificationLocked(UseUndoJournal &journal,uint32_t slot)
{
    // 本次事务新增的槽由 added 撤销项整体移除，不得再保存快照供回滚恢复。
    for(int i=0;i<journal.added.GetCount();++i)
        if(journal.added[i].slot==slot)
            return;
    for(int i=0;i<journal.modified.GetCount();++i)
        if(journal.modified[i].slot==slot)
            return;
    journal.modified.Add(UseModificationUndo{slot,uses[int(slot)]});
}

void ResourceUseSet::RecordAdditionLocked(UseUndoJournal &journal,uint32_t slot,const ResourceIdentity &key)
{
    journal.added.Add(UseAdditionUndo{slot,key});
}

void ResourceUseSet::RollbackJournalLocked(UseUndoJournal &journal,bool drop_index)
{
    if(drop_index && use_index)
    {
        for(int i=0;i<journal.added.GetCount();++i)
            use_index->Unregister(this,journal.added[i].key);
    }

    for(int i=journal.added.GetCount()-1;i>=0;--i)
    {
        const uint32_t slot=journal.added[i].slot;
        if(slot<uint32_t(uses.GetCount()) && uses[int(slot)].active)
            DeactivateUseLocked(slot);
    }

    for(int i=journal.modified.GetCount()-1;i>=0;--i)
    {
        const uint32_t slot=journal.modified[i].slot;
        if(slot<uint32_t(uses.GetCount()))
            uses[int(slot)]=journal.modified[i].before;
    }

    for(int i=journal.closure.GetCount()-1;i>=0;--i)
    {
        const uint32_t slot=journal.closure[i].slot;
        if(slot<uint32_t(uses.GetCount()) && uses[int(slot)].active)
            uses[int(slot)].closure_count=journal.closure[i].before;
    }

    stat_acquired=journal.acquired_before;
    stat_deps=journal.deps_before;
    stat_closure_max=journal.closure_max_before;
    journal.Clear();
}

uint32_t ResourceUseSet::NextClosureToken()
{
    if(closure_token>=0xfffffffdu)
    {
        for(int i=0;i<closure_marks.GetCount();++i)
            closure_marks[i]=0u;
        closure_token=0u;
    }
    return ++closure_token;
}

void ResourceUseSet::UpdateClosuresLocked(UseUndoJournal &journal)
{
    if(journal.roots.IsEmpty())
        return;

    const int slot_count=uses.GetCount();
    if(closure_marks.GetCount()<slot_count)
        closure_marks.Resize(slot_count);

    const uint32_t affected_token=NextClosureToken();
    closure_affected.Clear();
    for(int i=0;i<journal.roots.GetCount();++i)
    {
        const uint32_t root=journal.roots[i];
        if(root>=uint32_t(slot_count) || !uses[int(root)].active)
            continue;
        if(closure_marks[int(root)]==affected_token)
            continue;
        closure_marks[int(root)]=affected_token;
        closure_affected.Add(root);
    }

    // 新增/扩充出边只会改变这些节点及其反向可达祖先的闭包规模。
    const int active_count=active_slots.GetCount();
    for(int ai=0;ai<closure_affected.GetCount();++ai)
    {
        const ResourceIdentity node_key=uses[int(closure_affected[ai])].key;
        for(int j=0;j<active_count;++j)
        {
            const uint32_t slot=active_slots[j];
            if(closure_marks[int(slot)]==affected_token)
                continue;
            const Use &candidate=uses[int(slot)];
            bool depends=false;
            for(uint32_t k=0u;k<candidate.dep_count;++k)
            {
                if(SameKey(candidate.deps[k],node_key))
                {
                    depends=true;
                    break;
                }
            }
            if(depends)
            {
                closure_marks[int(slot)]=affected_token;
                closure_affected.Add(slot);
            }
        }
    }

    for(int ai=0;ai<closure_affected.GetCount();++ai)
    {
        const uint32_t start=closure_affected[ai];
        const uint32_t seen_token=NextClosureToken();
        closure_queue.Clear();
        closure_marks[int(start)]=seen_token;
        closure_queue.Add(start);
        uint32_t count=0u;
        for(int qhead=0;qhead<closure_queue.GetCount();++qhead)
        {
            const uint32_t slot=closure_queue[qhead];
            ++count;
            const Use &u=uses[int(slot)];
            for(uint32_t k=0u;k<u.dep_count;++k)
            {
                const int dep=FindUseLocked(u.deps[k]);
                if(dep<0 || closure_marks[dep]==seen_token)
                    continue;
                closure_marks[dep]=seen_token;
                closure_queue.Add(uint32_t(dep));
            }
        }
        journal.closure.Add(UseClosureUndo{start,uses[int(start)].closure_count});
        uses[int(start)].closure_count=count;
        if(count>stat_closure_max)
            stat_closure_max=count;
    }
}

UseSetIndexSyncResult ResourceUseSet::SyncIndexForClosureLocked(uint32_t main_slot,bool rollback_on_failure)
{
    if(!use_index)
        return UseSetIndexSyncResult::Ok;
    if(main_slot>=uint32_t(uses.GetCount()) || !uses[int(main_slot)].active)
        return UseSetIndexSyncResult::Ok;

    const uint32_t seen_token=NextClosureToken();
    closure_queue.Clear();
    closure_marks[int(main_slot)]=seen_token;
    closure_queue.Add(main_slot);

    bool any_closed=false;
    bool any_failed=false;
    for(int qhead=0;qhead<closure_queue.GetCount();++qhead)
    {
        const uint32_t slot=closure_queue[qhead];
        const Use &u=uses[int(slot)];
        bool closed=false;
        ++stat_index_calls;
        const bool registered=u.authorized_version
            ? use_index->RegisterAuthorizedVersion(this,u.key,u.epoch,&closed,!rollback_on_failure)
            : use_index->RegisterAdmitted(this,u.key,u.epoch,&closed,!rollback_on_failure);
        if(!registered)
            ++stat_index_failed;
        if(closed)
            any_closed=true;
        if(!registered)
            any_failed=true;

        for(uint32_t k=0u;k<u.dep_count;++k)
        {
            const int dep=FindUseLocked(u.deps[k]);
            if(dep<0 || closure_marks[dep]==seen_token)
                continue;
            closure_marks[dep]=seen_token;
            closure_queue.Add(uint32_t(dep));
        }
    }

    if(any_closed)
        return UseSetIndexSyncResult::IdentityClosed;
    if(any_failed)
        return UseSetIndexSyncResult::RegistrationFailed;
    return UseSetIndexSyncResult::Ok;
}

int ResourceUseSet::FindSubmitLocked(uint64_t queue_instance,uint64_t submit_serial) const
{
    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
    {
        const SubmitRecord &s=submits[i];
        if(s.token.submitted==0u)
            continue;
        // 身份按 (queue_instance,submit_serial) 精确匹配：绝不跨队列比较 serial。
        if(s.token.queue_instance==queue_instance && s.token.submit_serial==submit_serial)
            return int(i);
    }
    return -1;
}

void ResourceUseSet::RecordSettledLocked(const GpuSubmissionToken &token)
{
    if(token.submitted==0u)
        return;

    // 环形覆盖：容量只与并发提交上限成比例，绝不随运行时长增长。
    SettledReceipt &slot=settled_receipts[settled_head%kResourceUseSetSettledReceipts];
    slot.token=token;
    slot.owner_generation=owner.generation;
    slot.valid=true;
    ++settled_head;

    int target_idx=-1;
    for(uint32_t i=0u;i<kMaxSettledQueues;++i)
    {
        if(queue_watermarks[i].valid && queue_watermarks[i].queue_instance==token.queue_instance)
        {
            target_idx=int(i);
            break;
        }
    }
    if(target_idx<0)
    {
        for(uint32_t i=0u;i<kMaxSettledQueues;++i)
        {
            if(!queue_watermarks[i].valid)
            {
                target_idx=int(i);
                break;
            }
        }
    }
    if(target_idx>=0)
    {
        auto &w=queue_watermarks[target_idx];
        if(!w.valid)
        {
            w.queue_instance=token.queue_instance;
            w.min_serial=token.submit_serial;
            w.max_serial=token.submit_serial;
            w.valid=true;
        }
        else
        {
            if(token.submit_serial<w.min_serial)
                w.min_serial=token.submit_serial;
            if(token.submit_serial>w.max_serial)
                w.max_serial=token.submit_serial;
        }
    }
}

bool ResourceUseSet::FindSettledLocked(uint64_t queue_instance,uint64_t submit_serial) const
{
    for(uint32_t i=0u;i<kResourceUseSetSettledReceipts;++i)
    {
        const SettledReceipt &r=settled_receipts[i];
        if(!r.valid || r.token.submitted==0u)
            continue;
        if(r.token.queue_instance==queue_instance && r.token.submit_serial==submit_serial)
            return true;
    }

    // 环溢出时：走有界历史已结算水位安全保活契约，避免盲目 LRU 覆盖导致合法迟到回报被拒
    if(settled_head>kResourceUseSetSettledReceipts)
    {
        for(uint32_t i=0u;i<kMaxSettledQueues;++i)
        {
            const auto &w=queue_watermarks[i];
            if(w.valid && w.queue_instance==queue_instance)
            {
                if(submit_serial>=w.min_serial && submit_serial<=w.max_serial)
                    return true;
            }
        }
    }

    return false;
}

int ResourceUseSet::FindFreeSubmitLocked() const
{    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
    {
        if(submits[i].token.submitted!=0u)
            continue;
        if(pending_reservation.IsValid() && pending_reservation.index==i+1u)
            continue;   // 已预留未落地
        return int(i);
    }
    return -1;
}

int ResourceUseSet::FindSecondaryLocked(uint64_t owner_id) const
{
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
        if(secondary[i].active && secondary[i].owner.id==owner_id)
            return int(i);
    return -1;
}

int ResourceUseSet::FindFreeSecondaryLocked() const
{
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
        if(!secondary[i].active)
            return int(i);
    return -1;
}

uint32_t ResourceUseSet::ActiveUseCountLocked() const
{
    return uint32_t(active_slots.GetCount());
}

uint32_t ResourceUseSet::LiveSubmitCountLocked() const
{
    uint32_t n=0u;
    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
        if(submits[i].live)
            ++n;
    return n;
}

bool ResourceUseSet::IsActiveKeyLocked(const ResourceIdentity &key) const
{
    return FindUseLocked(key)>=0;
}

bool ResourceUseSet::HasAnySubmitRecordLocked() const
{
    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
        if(submits[i].token.submitted!=0u)
            return true;
    return false;
}

FrameDiag ResourceUseSet::RejectLocked(FrameSubmitStatus status,const char *reason,uint64_t identity)
{
    FrameDiag diag;
    diag.status  =status;
    diag.reason  =reason;
    diag.identity=identity;
    last_diag=diag;
    return diag;
}

void ResourceUseSet::UpdatePeakActiveLocked()
{
    const uint32_t active=ActiveUseCountLocked();
    if(active>stat_peak_active)
        stat_peak_active=active;
}

void ResourceUseSet::TraceLocked(const char *site,const ResourceIdentity &key,ResourceUsage usage,
                                 FrameSubmitStatus status,const char *reason,uint8_t flags,
                                 uint32_t lease_slot,uint32_t lease_epoch,uint64_t handle_bits)
{
    if(!trace_enabled)
        return;

    ++trace_pending_events;

    const uint32_t idx=(trace_head+trace_count)&(kResourceUseSetTraceCapacity-1u);
    if(trace_count>=kResourceUseSetTraceCapacity)
    {
        // 有界环形覆盖最旧记录；溢出只影响诊断事件，不改变任何准入/状态判定。
        ++trace_dropped;
        trace_head=(trace_head+1u)&(kResourceUseSetTraceCapacity-1u);
    }
    else
    {
        ++trace_count;
    }

    UseSetTraceEvent &e=trace_events[idx];
    e=UseSetTraceEvent{};
    e.label           =label?label:"";
    e.owner_id        =owner.id;
    e.owner_generation=owner.generation;
    e.site            =site?site:"";
    e.identity        =key;
    e.handle_bits     =handle_bits;
    e.lease_slot      =lease_slot;
    e.lease_epoch     =lease_epoch;
    e.usage           =usage;
    e.status          =status;
    e.reason          =reason?reason:"";
    e.flags           =flags;
}

void ResourceUseSet::PoisonUse(const char *site,const char *reason)
{
    hgl::MutexLock lock(&state_lock);
    if(use_poisoned)
        return;
    use_poisoned=true;
    poison_site=site?site:"";
    poison_reason=reason?reason:"required-use-failed";
}

bool ResourceUseSet::IsUsePoisoned() const
{
    hgl::MutexLock lock(&state_lock);
    return use_poisoned || registration_refused;
}

const char * ResourceUseSet::GetUsePoisonSite() const
{
    hgl::MutexLock lock(&state_lock);
    return poison_site?poison_site:"";
}

const char * ResourceUseSet::GetUsePoisonReason() const
{
    hgl::MutexLock lock(&state_lock);
    if(use_poisoned)
        return poison_reason?poison_reason:"";
    return registration_refused?"use-registration-refused":"";
}

void ResourceUseSet::NoteExternalUseFailure(const char *site,const char *reason,bool required,
                                            const ResourceIdentity &key,bool identity_resolved,
                                            uint64_t handle_bits,ResourceUsage usage,FrameSubmitStatus status)
{
    hgl::MutexLock lock(&state_lock);
    ++stat_external_failures;
    if(required)
    {
        ++stat_external_required;
        if(!use_poisoned)
        {
            use_poisoned=true;
            poison_site=site?site:"";
            poison_reason=reason?reason:"required-use-failed";
        }
    }
    uint8_t flags=kUseTraceExternal|kUseTraceRejected;
    if(identity_resolved)
        flags|=kUseTraceResolved;
    TraceLocked(site?site:"external",key,usage,status,reason?reason:"external-use-failure",flags,0u,0u,handle_bits);
}

void ResourceUseSet::NoteExternalUseDisabled(const char *site,const char *reason,
                                             const ResourceIdentity &key,bool identity_resolved,
                                             uint64_t handle_bits,ResourceUsage usage)
{
    hgl::MutexLock lock(&state_lock);
    ++stat_external_disabled;
    uint8_t flags=kUseTraceDisabled;
    if(identity_resolved)
        flags|=kUseTraceResolved;
    TraceLocked(site?site:"external",key,usage,FrameSubmitStatus::Ok,reason?reason:"use-disabled",flags,0u,0u,handle_bits);
}

bool ResourceUseSet::IsUseTraceEnabled() const
{
    hgl::MutexLock lock(&state_lock);
    return trace_enabled;
}

uint32_t ResourceUseSet::GetUseTraceCount() const
{
    hgl::MutexLock lock(&state_lock);
    return trace_count;
}

uint32_t ResourceUseSet::GetUseTraceDropped() const
{
    hgl::MutexLock lock(&state_lock);
    return trace_dropped;
}

bool ResourceUseSet::GetUseTraceEvent(uint32_t index,UseSetTraceEvent &out) const
{
    hgl::MutexLock lock(&state_lock);
    if(index>=trace_count)
        return false;
    out=trace_events[(trace_head+index)&(kResourceUseSetTraceCapacity-1u)];
    return true;
}

void ResourceUseSet::LogUseTraceSummary(const char *site,bool dump_events) const
{
    ResourceUseSetReport rep;
    GetReport(rep);
    if(!trace_enabled && rep.external_failures==0u && rep.external_disabled==0u)
        return;

    MLogInfoF(Vulkan,"[USE_TRACE] site={} label={} owner={} gen={} req={} add={} reuse={} rej[cycle={},closed={},state={},invalid={},conflict={}] blk[cap={},alloc={}] idx[calls={},fail={}] rollback={} ext[fail={},required={},disabled={}] active={} peak={} trace[{} dropped={}] | {}",
             site?site:"",label?label:"",static_cast<unsigned long long>(owner.id),owner.generation,
             rep.requests,rep.uses_added,rep.hold_reused,
             rep.rejected_cycle,rep.rejected_closed,rep.rejected_state,
             rep.rejected_invalid,rep.rejected_conflict,
             rep.blocked_capacity,rep.blocked_alloc,
             rep.index_register_calls,rep.index_register_failed,rep.rollbacks,
             rep.external_failures,rep.external_required,rep.external_disabled,
             rep.uses_active,rep.peak_active,trace_count,trace_dropped,rep.ToString().c_str());

    if(!dump_events)
        return;

    UseSetTraceEvent ev;
    for(uint32_t i=0u;i<trace_count;++i)
    {
        if(!GetUseTraceEvent(i,ev))
            continue;
        const char *tag=(ev.flags&kUseTraceRollback)?"ROLLBACK":
                        (ev.flags&kUseTraceDisabled)?"DISABLED":
                        (ev.flags&kUseTraceExternal)?"EXTERNAL":
                        (ev.flags&kUseTraceAdded)?"ADD":
                        (ev.flags&kUseTraceReused)?"REUSE":
                        (ev.flags&kUseTraceBlocked)?"BLOCK":
                        (ev.flags&kUseTraceRejected)?"REJECT":"EVENT";
        MLogInfoF(Vulkan,"[USE_TRACE_EVT] seq={} label={} owner={} gen={} site={} tag={} handle={:#x} resolved={} domain={:#x} low={:#x} slot={} epoch={} access={} result={} reason={}",
                 i,ev.label,static_cast<unsigned long long>(ev.owner_id),ev.owner_generation,
                 ev.site,tag,static_cast<unsigned long long>(ev.handle_bits),
                 (ev.flags&kUseTraceResolved)?1:0,
                 static_cast<unsigned long long>(ev.identity.HighWord()),
                 static_cast<unsigned long long>(ev.identity.LowWord()),
                 ev.lease_slot,ev.lease_epoch,ResourceUsageName(ev.usage),
                 FrameSubmitStatusName(ev.status),ev.reason);
    }
}

void ResourceUseSet::FreezeLocked(const char *reason)
{
    frozen=true;
    state=ResourceUseSetState::Quarantined;
    SyncDispatchCensusLocked();
    pending_reservation.Clear();
    tx_reservation.Clear();
    last_diag=FrameDiag{FrameSubmitStatus::Unknown,reason,owner.id};
    LogErrorF("使用集合冻结（{}）:{}",reason,label);
}

void ResourceUseSet::ReleaseAllUsesLocked()
{
    const int active_count=active_slots.GetCount();
    for(int i=0;i<active_count;++i)
    {
        const uint32_t slot=active_slots[i];
        const int i_slot=int(slot);
        if(!uses[i_slot].active)
            continue;
        detail::GetVersionSealRegistry().RemoveActiveUse(uses[i_slot].key);
        uses[i_slot].active=false;
        uses[i_slot].tx_lease.Clear();
        ++stat_released;
    }
    ResetUseStorageLocked();
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
        secondary[i].active=false;

    // 用途已全部释放 ⇒ 索引里不得再留下「本集合仍在使用」的项。
    if(use_index)
        use_index->UnregisterSet(this);
}

UseSetIndexSyncResult ResourceUseSet::SyncIndexLocked(const bool rollback_on_failure)
{
    if(!use_index)
        return UseSetIndexSyncResult::Ok;

    bool any_closed=false;
    bool any_failed=false;

    const int active_count=active_slots.GetCount();
    for(int j=0;j<active_count;++j)
    {
        const Use &u=uses[int(active_slots[j])];
        // 闭入与登记失败是不同原因，但都意味着这条命令**不能发出**：
        //  · 身份已闭入 ⇒ 发出就是 use-after-free；
        //  · 登记失败   ⇒ 这次用途无法被退休侧看见，只能放弃命令。
        bool closed=false;
        ++stat_index_calls;
        const bool registered=u.authorized_version
            ? use_index->RegisterAuthorizedVersion(this,u.key,u.epoch,&closed,!rollback_on_failure)
            : use_index->RegisterAdmitted(this,u.key,u.epoch,&closed,!rollback_on_failure);
        if(!registered)
            ++stat_index_failed;
        if(closed)
            any_closed=true;
        if(!registered)
            any_failed=true;
    }

    if(any_closed)
        return UseSetIndexSyncResult::IdentityClosed;
    if(any_failed)
        return UseSetIndexSyncResult::RegistrationFailed;
    return UseSetIndexSyncResult::Ok;
}

void ResourceUseSet::SettleCompletionLocked()
{
    if(state!=ResourceUseSetState::Submitted && state!=ResourceUseSetState::Closing)
        return;
    if(resubmittable)
        return;             // 可重提交命令单元：完成后仍保活，直到所有者确认 reset/discard
    if(stat_bound==0u)
        return;
    if(LiveSubmitCountLocked()!=0u)
        return;

    ReleaseAllUsesLocked();
    state=ResourceUseSetState::Retired;
    SyncDispatchCensusLocked();
}

/* ── 用途预检：容量/环/独占冲突全部在改动任何状态之前判定 ─────────────── */

FrameSubmitStatus ResourceUseSet::PrecheckUseLocked(const ResourceIdentity &key,ResourceUsage usage,
                                                    const ResourceIdentity *deps,uint32_t dep_count,
                                                    uint32_t &out_new_count,const char *&out_reason) const
{
    out_new_count=0u;
    out_reason="precheck-failed";

    if(dep_count>kResourceUseSetMaxDeps)
    {
        out_reason="use-capacity-exhausted";
        return FrameSubmitStatus::Blocked;
    }
    if(dep_count>0u && deps==nullptr)
    {
        out_reason="use-capacity-exhausted";
        return FrameSubmitStatus::Blocked;
    }

    const int existing=FindUseLocked(key);
    if(existing>=0)
    {
        const Use &u=uses[existing];
        const bool exclusive_conflict=!ReadWriteUsage(usage) || !ReadWriteUsage(u.usage);
        if(exclusive_conflict)
        {
            out_reason="exclusive-usage-conflict";
            return FrameSubmitStatus::Rejected;
        }

        uint32_t extra=0u;
        for(uint32_t i=0u;i<dep_count;++i)
        {
            if(SameKey(deps[i],key))
            {
                out_reason="dependency-cycle";
                return FrameSubmitStatus::Rejected;      // 自依赖即环
            }
            if(!ContainsKey(u.deps,u.dep_count,deps[i]))
                ++extra;
        }
        if(u.dep_count+extra>kResourceUseSetMaxDeps)
        {
            out_reason="use-capacity-exhausted";
            return FrameSubmitStatus::Blocked;
        }
    }

    // 从直接依赖出发传递展开闭包；回到 key 自身即成环。临时集合按实际闭包增长。
    hgl::ValueArray<ResourceIdentity> seen;
    hgl::ValueArray<ResourceIdentity> queue;
    for(uint32_t i=0u;i<dep_count;++i)
        PushKeyUnique(queue,deps[i]);

    for(int qhead=0;qhead<queue.GetCount();++qhead)
    {
        const ResourceIdentity cur=queue[qhead];
        if(ContainsKey(seen.GetData(),uint32_t(seen.GetCount()),cur))
            continue;
        seen.Add(cur);

        if(SameKey(cur,key))
        {
            out_reason="dependency-cycle";
            return FrameSubmitStatus::Rejected;          // 依赖闭包回到自身 ⇒ 环
        }

        const int idx=FindUseLocked(cur);
        if(idx<0)
            continue;
        const Use &u=uses[idx];
        for(uint32_t k=0u;k<u.dep_count;++k)
            PushKeyUnique(queue,u.deps[k]);
    }

    uint32_t new_count=IsActiveKeyLocked(key)?0u:1u;
    const int seen_count=seen.GetCount();
    for(int i=0;i<seen_count;++i)
        if(!IsActiveKeyLocked(seen[i]))
            ++new_count;

    out_new_count=new_count;
    if(ActiveUseCountLocked()+new_count>EffectiveHardBudgetLocked())
    {
        out_reason="use-capacity-exhausted";
        return FrameSubmitStatus::Blocked;
    }

    return FrameSubmitStatus::Ok;
}

FrameDiag ResourceUseSet::MergeUseLocked(const ResourceIdentity &key,ResourceUsage usage,
                                         bool from_dep,bool from_sec,
                                         const ResourceIdentity *deps,uint32_t dep_count,int &out_index,
                                         UseUndoJournal *journal)
{
    out_index=-1;

    const int idx=FindUseLocked(key);
    if(idx>=0)
    {
        Use &u=uses[idx];
        const bool exclusive_conflict=!ReadWriteUsage(usage) || !ReadWriteUsage(u.usage);
        if(exclusive_conflict)
            return RejectLocked(FrameSubmitStatus::Rejected,
                                Exclusive(u.usage)?"exclusive-usage-held":"exclusive-usage-requested",
                                LeaseIdentity(uint32_t(idx)+1u,u.epoch));

        if(journal)
            RecordModificationLocked(*journal,uint32_t(idx));

        const bool read_only_repeat=(usage==ResourceUsage::Read && u.usage==ResourceUsage::Read);
        u.access_mask=uint8_t(u.access_mask|AccessBit(usage));
        u.usage=StrongerUsage(u.usage,usage);
        ++u.reuse_count;
        for(uint32_t i=0u;i<dep_count;++i)
        {
            if(u.dep_count>=kResourceUseSetMaxDeps)
                break;
            if(!ContainsKey(u.deps,u.dep_count,deps[i]))
                u.deps[u.dep_count++]=deps[i];
        }
        if(from_sec)
            u.from_secondary=true;

        out_index=idx;
        FrameDiag diag;
        diag.status  =FrameSubmitStatus::Already;
        diag.reason  =read_only_repeat?"read-reused":"hold-reused";
        diag.identity=LeaseIdentity(uint32_t(idx)+1u,u.epoch);
        last_diag=diag;
        return diag;
    }

    if(ActiveUseCountLocked()>=EffectiveHardBudgetLocked())
    {
        ++stat_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"use-capacity-exhausted",key.LowWord());
    }

    uint32_t free_idx=kResourceUseSetInvalidSlot;
    if(!AllocateUseSlotLocked(free_idx))
    {
        ++stat_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"use-capacity-exhausted",key.LowWord());
    }

    if(!detail::GetVersionSealRegistry().TryAddActiveUse(key))
    {
        uses[int(free_idx)].free_next=free_head;
        free_head=free_idx;
        ++stat_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",key.LowWord());
    }

    if(!key_index.Add(key,free_idx))
    {
        detail::GetVersionSealRegistry().RemoveActiveUse(key);
        uses[int(free_idx)].free_next=free_head;
        free_head=free_idx;
        ++stat_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"use-capacity-exhausted",key.LowWord());
    }

    const uint32_t next_epoch=slot_epoch[int(free_idx)]+1u;
    slot_epoch[int(free_idx)]=next_epoch;

    Use fresh;
    fresh.key           =key;
    fresh.usage         =usage;
    fresh.access_mask   =AccessBit(usage);
    fresh.epoch         =next_epoch;
    fresh.active        =true;
    fresh.from_dependency=from_dep;
    fresh.from_secondary =from_sec;
    fresh.closure_count =1u;
    for(uint32_t i=0u;i<dep_count && i<kResourceUseSetMaxDeps;++i)
        fresh.deps[fresh.dep_count++]=deps[i];

    fresh.active_pos=uint32_t(active_slots.GetCount());
    uses[int(free_idx)]=fresh;
    active_slots.Add(free_idx);

    if(journal)
        RecordAdditionLocked(*journal,free_idx,key);

    out_index=int(free_idx);
    ++stat_acquired;
    if(from_dep)
        ++stat_deps;

    Use &u=uses[int(free_idx)];
    FrameDiag diag;
    diag.status  =FrameSubmitStatus::Ok;
    diag.reason  ="ok";
    diag.identity=LeaseIdentity(free_idx+1u,u.epoch);
    last_diag=diag;
    return diag;
}

/* ── 生命周期 ─────────────────────────────────────────────────────────── */

bool ResourceUseSet::Open(const CommandOwner &command_owner,uint32_t max_resources,
                          bool resubmit,const char *use_label)
{
    ResourceUseSetOptions options;
    if(max_resources==0u)
        options.hard_budget=kResourceUseSetDefaultUses;
    else
        options.hard_budget=max_resources;

    options.initial_reserve=options.hard_budget;
    if(options.initial_reserve>kResourceUseSetDefaultUses)
        options.initial_reserve=kResourceUseSetDefaultUses;

    return Open(command_owner,options,resubmit,use_label);
}

bool ResourceUseSet::Open(const CommandOwner &command_owner,const ResourceUseSetOptions &options,
                          bool resubmit,const char *use_label)
{
    hgl::MutexLock lock(&state_lock);

    if(frozen)
    {
        LogErrorF("冻结的使用集合不得重开:{}",label);
        return false;
    }
    if(state!=ResourceUseSetState::Invalid
       && state!=ResourceUseSetState::Reset
       && state!=ResourceUseSetState::DiscardConfirmed
       && state!=ResourceUseSetState::Retired)
    {
        LogErrorF("使用集合状态不允许重开:{} state={}",label,ResourceUseSetStateName(state));
        return false;
    }
    if(command_owner.id==0u)
    {
        LogErrorF("使用集合缺少命令所有者身份:{}",use_label?use_label:"");
        return false;
    }
    if(options.initial_reserve>kResourceUseSetMaxAddressableUses
       || (options.hard_budget!=0u && options.hard_budget>kResourceUseSetMaxAddressableUses))
    {
        LogErrorF("使用集合容量配置超出可表示范围:initial={} budget={} max={}",
                  options.initial_reserve,options.hard_budget,kResourceUseSetMaxAddressableUses);
        return false;
    }

    uint32_t effective_initial=options.initial_reserve;
    if(options.hard_budget!=0u && effective_initial>options.hard_budget)
        effective_initial=options.hard_budget;

    // 先完成全部可能失败的存储预留；失败时保持原集合状态不变。
    try
    {
        const int current_count=uses.GetCount();
        if(uint32_t(current_count)<effective_initial)
        {
            uses.Reserve(int(effective_initial));
            slot_epoch.Reserve(int(effective_initial));
            active_slots.Reserve(int(effective_initial));
            key_index.Reserve(size_t(effective_initial));
            uses.Resize(int(effective_initial));
            slot_epoch.Resize(int(effective_initial));
            for(uint32_t i=uint32_t(current_count);i<effective_initial;++i)
                slot_epoch[int(i)]=0u;
        }
        else if(slot_epoch.GetCount()!=uses.GetCount())
        {
            LogErrorF("使用集合槽代际表与用途槽不一致:uses={} epochs={}",
                      uses.GetCount(),slot_epoch.GetCount());
            return false;
        }
    }
    catch(...)
    {
        LogErrorF("使用集合初始预留分配失败:reserve={} label={}",
                  effective_initial,use_label?use_label:"");
        return false;
    }

    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
        submits[i]=SubmitRecord{};
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
        secondary[i]=SecondaryLink{};

    if(!has_owner || command_owner.id!=owner.id)
    {
        settled_head=0u;
        for(uint32_t i=0u;i<kResourceUseSetSettledReceipts;++i)
            settled_receipts[i]=SettledReceipt{};
        for(uint32_t i=0u;i<kMaxSettledQueues;++i)
            queue_watermarks[i]=QueueSettledWatermark{};
    }

    // 上一轮用途即使没有走 ReleaseAllUses 也必须从索引摘除，否则新身份会
    // 看到已不存在的旧用途（或旧项泄漏到索引里）。
    if(use_index)
        use_index->UnregisterSet(this);

    // 槽位代际跨 Open 保留：上一轮的旧租约永远判 stale。
    owner          =command_owner;
    has_owner      =true;
    resubmittable  =resubmit;
    label          =use_label?use_label:"";
    initial_reserve=effective_initial;
    hard_budget    =options.hard_budget;
    ResetUseStorageLocked();

    state              =ResourceUseSetState::Open;
    closing            =false;
    discard_requested  =false;
    registration_refused       =false;
    registration_refusal_logged=false;
    use_poisoned=false;
    poison_site="";
    poison_reason="";
    pending_reservation.Clear();
    tx_reservation.Clear();

    stat_acquired=stat_rejected=stat_blocked=stat_released=0u;
    stat_unproven=stat_deps=stat_closure_max=0u;
    stat_bound=stat_submit_blocked=stat_secondary_uses=0u;
    stat_requests=stat_added=stat_hold_reused=0u;
    stat_rejected_cycle=stat_rejected_closed=stat_rejected_state=0u;
    stat_rejected_invalid=stat_rejected_conflict=0u;
    stat_blocked_capacity=stat_blocked_alloc=0u;
    stat_index_calls=stat_index_failed=0u;
    stat_rollbacks=stat_peak_active=0u;
    stat_external_failures=stat_external_required=stat_external_disabled=0u;
    trace_enabled=ReadUseTraceEnv();
    trace_head=trace_count=trace_dropped=trace_pending_events=0u;
    last_diag=FrameDiag{};
    SyncDispatchCensusLocked();
    return true;
}

void ResourceUseSet::BindTransaction(FrameSubmission *transaction)
{
    hgl::MutexLock lock(&state_lock);
    tx=transaction;
}

FrameSubmission * ResourceUseSet::GetTransaction() const
{
    hgl::MutexLock lock(&state_lock);
    return tx;
}

void ResourceUseSet::SetAllocationFailureForTesting(bool array_reserve,bool map_reserve)
{
    hgl::MutexLock lock(&state_lock);
    fail_array_reserve_for_testing=array_reserve;
    fail_map_reserve_for_testing=map_reserve;
}

bool ResourceUseSet::SetUseSlotEpochForTesting(uint32_t zero_based_slot,uint32_t epoch)
{
    hgl::MutexLock lock(&state_lock);
    if(zero_based_slot>=uint32_t(uses.GetCount()) || zero_based_slot>=uint32_t(slot_epoch.GetCount()))
        return false;
    if(slot_epoch[int(zero_based_slot)]==0xffffffffu)
        return false;
    slot_epoch[int(zero_based_slot)]=epoch;
    return true;
}

void ResourceUseSet::SetPreRegisterBarrierForTesting(void (*fn)(void *),void *user)
{
    hgl::MutexLock lock(&state_lock);
    pre_register_barrier      = fn;
    pre_register_barrier_user = user;
}

void ResourceUseSet::SetPreDetachBarrierForTesting(void (*fn)(void *),void *user)
{
    hgl::MutexLock lock(&state_lock);
    pre_detach_barrier      = fn;
    pre_detach_barrier_user = user;
}

void ResourceUseSet::BindUseIndex(ResourceUseIndex *index)
{
    // 整个重绑定（切换 → 登记 → 旧索引摘除排空）必须串行：否则 A→B 的排空
    // 与 B→A 的登记交错时，前者会把后者刚写入的条目删掉，留下「已切换但无登记」
    // 的静默漏账。查询不取此锁，因此不影响并发查询。
    hgl::MutexLock rebind_guard(&rebind_lock);

    ResourceUseIndex *previous = nullptr;
    void (*detach_barrier)(void *) = nullptr;
    void *detach_barrier_user      = nullptr;

    {
        // linearization 仅覆盖切换与索引登记，不能覆盖随后的 DetachSetAndWait：
        // 在飞查询可能阻塞在集合锁/其他门控上，持全局门等待会造成全局阻塞或死锁。
        hgl::MutexLock version_gate(&detail::GetVersionSealRegistry().linearization);
        hgl::MutexLock lock(&state_lock);

        if(use_index==index)
            return;

        // 认证版本用途绑定到签发域索引；存在此类用途时禁止重绑定/解绑，避免证据漏账。
        const int active_count=active_slots.GetCount();
        for(int i=0;i<active_count;++i)
        {
            const uint32_t slot=active_slots[i];
            if(uses[int(slot)].active && uses[int(slot)].authorized_version)
            {
                last_diag=FrameDiag{FrameSubmitStatus::Rejected,"version-index-rebind-forbidden",owner.id};
                return;
            }
        }

        // 旧索引里的登记项指向本对象。只改指针会让它永久保留这个裸指针：
        // 本对象析构时只会向**当前**索引 Detach，旧索引随后就是悬垂引用。
        // 这里先记下旧索引，等释放集合锁之后再排空它。
        previous=use_index;
        use_index=index;

        // 屏障指针与其它测试同步点一样在 `state_lock` 内读取：锁外读会与
        // `SetPreDetachBarrierForTesting` 的写入构成数据竞争。
        detach_barrier      = pre_detach_barrier;
        detach_barrier_user = pre_detach_barrier_user;

        const UseSetIndexSyncResult index_sync=SyncIndexLocked(false);

        if(index_sync!=UseSetIndexSyncResult::Ok)
        {
            // 重绑定没有回滚点：这批用途无法被如实登记。退休侧会把「查不到」
            // 当成「没有用途」，因此把用途标成不可证明 ⇒ 永久 Unknown；同时
            // 本命令单元的证据已不完整，后续 dispatch/draw 必须放弃发出。
            registration_refused = true;

            const int active_count=active_slots.GetCount();
            for(int j=0;j<active_count;++j)
            {
                Use &u=uses[int(active_slots[j])];
                if(!u.active)
                    continue;

                u.unproven=true;
                ++stat_unproven;
            }

            MLogErrorF(Vulkan,"[ResourceUseSet] 重绑定索引未能登记全部用途({})，用途标为不可证明: label={}",
                      UseSetIndexSyncResultName(index_sync),label?label:"");
        }
    }

    // 必须在**不持集合锁**时排空旧索引：在飞查询要取集合锁才能结束，持锁等待会
    // 互等（这正是 §12.5 记录的窗口）。排空之后「重绑定返回 ⇒ 旧索引不再引用
    // 本对象」，调用方才能安全析构旧索引。
    if(detach_barrier)
        detach_barrier(detach_barrier_user);

    if(previous)
        previous->DetachSetAndWait(this);
}

ResourceUseIndex * ResourceUseSet::GetUseIndex() const
{
    hgl::MutexLock lock(&state_lock);
    return use_index;
}

bool ResourceUseSet::HasRegistrationRefusal() const
{
    hgl::MutexLock lock(&state_lock);
    return registration_refused;
}

bool ResourceUseSet::ShouldLogRegistrationRefusal()
{
    hgl::MutexLock lock(&state_lock);

    if(!registration_refused || registration_refusal_logged)
        return false;

    registration_refusal_logged=true;
    return true;
}

bool ResourceUseSet::QueryUseEvidence(const ResourceIdentity &key, UseSetUseEvidence &out) const
{
    out=UseSetUseEvidence{};

    hgl::MutexLock lock(&state_lock);

    out.frozen       =frozen;
    out.live_submits =LiveSubmitCountLocked();

    const int idx=FindUseLocked(key);
    if(idx<0)
        return true;    // 本集合不持有该身份：没有任何证据可加

    out.present  =true;
    out.usage    =uses[idx].usage;
    out.unproven =uses[idx].unproven;
    out.recording=(state==ResourceUseSetState::Recording
                   ||state==ResourceUseSetState::Recorded);

    // 可重提交集合即使当前提交全部完成，也仍可能再次提交 ⇒ 不得据此宣告
    // 「该本体已无后续使用」。用途本身由所有者持有：关闭提交入口
    // （BeginClosing）只是拒绝新提交，不释放用途；只有所有者确认
    // reset/discard 才真正没收这次使用。
    out.resubmittable     =resubmittable;

    // 只要有提交预留，就说明下一次提交已经占位；它和「可提交」同属
    // 「仍可能产生新提交」，不得因为存在预留反而报告为不可提交。
    out.accepting_submits =resubmittable && !frozen
                           && (state==ResourceUseSetState::Recorded
                               ||state==ResourceUseSetState::Submitted);
    return true;
}

FrameDiag ResourceUseSet::BeginRecording()
{
    hgl::MutexLock lock(&state_lock);

    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
    if(state==ResourceUseSetState::Recording)
        return RejectLocked(FrameSubmitStatus::Already,"already-recording",owner.id);
    if(state!=ResourceUseSetState::Open)
        return RejectLocked(FrameSubmitStatus::Rejected,"not-open",owner.id);

    if(tx)
        tx->MarkRecording();

    state=ResourceUseSetState::Recording;
    SyncDispatchCensusLocked();
    return FrameDiag{};
}

FrameDiag ResourceUseSet::EndRecording()
{
    hgl::MutexLock lock(&state_lock);

    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
    if(state==ResourceUseSetState::Recorded)
        return RejectLocked(FrameSubmitStatus::Already,"already-recorded",owner.id);
    if(state!=ResourceUseSetState::Recording)
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recording",owner.id);
    if(use_poisoned || registration_refused)
        return RejectLocked(FrameSubmitStatus::Rejected,"recording-poisoned",owner.id);

    if(tx)
    {
        const FrameDiag d=tx->MarkRecorded(owner);
        if(!d.Ok())
            return RejectLocked(d.status,d.reason,owner.id);
    }

    state=ResourceUseSetState::Recorded;
    SyncDispatchCensusLocked();
    return FrameDiag{};
}

/* ── 用途记录 ─────────────────────────────────────────────────────────── */

FrameDiag ResourceUseSet::AddUse(const ResourceIdentity &key,ResourceUsage usage,ResourceLease &out_lease)
{
    return AddUseWithDeps(key,usage,nullptr,0u,out_lease);
}

FrameDiag ResourceUseSet::AddGroupUse(const ResourceIdentity &group_key,ResourceUsage usage,
                                      const ResourceIdentity *members,uint32_t member_count,
                                      ResourceLease &out_lease)
{
    out_lease.Clear();

    // R6-F1：无管理器认证的合组入口一律拒绝。仅 Seal 成功、同一集合、
    // 无索引或未登记成员都不能替代「独占·不可覆写·发布后代际唯一」证明；
    // 在申请槽位/事务/索引前失败，调用方据此阻断对应录制。
    hgl::MutexLock lock(&state_lock);
    ++stat_rejected;
    ++stat_rejected_state;
    TraceLocked("AddGroupUse",group_key,usage,FrameSubmitStatus::Rejected,
                "version-group-unauthenticated",kUseTraceRejected);
    return RejectLocked(FrameSubmitStatus::Rejected,"version-group-unauthenticated",group_key.LowWord());
}

FrameDiag ResourceUseSet::AddUseWithDeps(const ResourceIdentity &key,ResourceUsage usage,
                                         const ResourceIdentity *deps,uint32_t dep_count,
                                         ResourceLease &out_lease)
{
    return AddUseInternal(key,usage,deps,dep_count,nullptr,0u,out_lease);
}

FrameDiag ResourceUseSet::AddAuthorizedVersionUse(const ResourceIdentity &version_key,ResourceUsage usage,
                                                  ResourceLease &out_lease)
{
    return AddUseInternal(version_key,usage,nullptr,0u,nullptr,0u,out_lease,true);
}

FrameDiag ResourceUseSet::AddUseInternal(const ResourceIdentity &key,ResourceUsage usage,
                                         const ResourceIdentity *deps,uint32_t dep_count,
                                         const ResourceIdentity *group_members,uint32_t group_member_count,
                                         ResourceLease &out_lease,const bool authorized_version)
{
    if(authorized_version)
        return AddUseInternalImpl(key,usage,deps,dep_count,group_members,group_member_count,out_lease,true);

    hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
    return AddUseInternalImpl(key,usage,deps,dep_count,group_members,group_member_count,out_lease,false);
}

FrameDiag ResourceUseSet::AddUseInternalImpl(const ResourceIdentity &key,ResourceUsage usage,
                                             const ResourceIdentity *deps,uint32_t dep_count,
                                             const ResourceIdentity *group_members,uint32_t group_member_count,
                                             ResourceLease &out_lease,const bool authorized_version)
{
    out_lease.Clear();
    hgl::MutexLock lock(&state_lock);
    ++stat_requests;

    if(frozen)
    {
        ++stat_rejected_state;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"frozen",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",key.LowWord());
    }
    if(closing)
    {
        ++stat_rejected;
        ++stat_rejected_state;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"closing-no-new-use",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"closing-no-new-use",key.LowWord());
    }
    if(state!=ResourceUseSetState::Recording)
    {
        ++stat_rejected;
        ++stat_rejected_state;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"not-recording",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recording",key.LowWord());
    }

    // 身份准入：主身份与全部依赖项都必须在任何状态改动之前通过结构校验
    // （无域 / kind 未定义 / 代际 0 一律拒绝）。未登记资源因此无法占用用途槽。
    {
        const ResourceIdentityStatus id_status = ValidateResourceIdentity(key);
        if(id_status!=ResourceIdentityStatus::Ok)
        {
            ++stat_rejected;
            ++stat_rejected_invalid;
            TraceLocked("AddUse",key,usage,FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord());
        }

        // R6-F3：已由管理侧认证的复合版本成员/版本键只能经权威入口使用。
        // 成员身份禁止任何独立登记；版本键禁止裸 AddUse 冒充授权。
        const uint32_t seal_kind=detail::GetVersionSealRegistry().KindOf(key);
        if(seal_kind==1u)
        {
            ++stat_rejected;
            ++stat_rejected_conflict;
            TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"version-member-owned",kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Rejected,"version-member-owned",key.LowWord());
        }
        if(seal_kind==2u && !authorized_version)
        {
            ++stat_rejected;
            ++stat_rejected_conflict;
            TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"version-key-requires-authority",kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Rejected,"version-key-requires-authority",key.LowWord());
        }
        if(authorized_version && seal_kind!=2u)
        {
            ++stat_rejected;
            ++stat_rejected_invalid;
            TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"version-key-not-sealed",kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Rejected,"version-key-not-sealed",key.LowWord());
        }

        if(authorized_version && dep_count>0u)
        {
            ++stat_rejected;
            ++stat_rejected_conflict;
            TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"version-dependencies-forbidden",kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Rejected,"version-dependencies-forbidden",key.LowWord());
        }
        for(uint32_t i=0u;i<dep_count;++i)
        {
            const ResourceIdentityStatus dep_status = ValidateResourceIdentity(deps[i]);
            if(dep_status!=ResourceIdentityStatus::Ok)
            {
                ++stat_rejected;
                ++stat_rejected_invalid;
                TraceLocked("AddUse",deps[i],usage,FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(dep_status),kUseTraceRejected);
                return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(dep_status),deps[i].LowWord());
            }
            const uint32_t dep_seal_kind=detail::GetVersionSealRegistry().KindOf(deps[i]);
            if(dep_seal_kind==1u)
            {
                ++stat_rejected;
                ++stat_rejected_conflict;
                TraceLocked("AddUse",deps[i],usage,FrameSubmitStatus::Rejected,"version-member-owned",kUseTraceRejected);
                return RejectLocked(FrameSubmitStatus::Rejected,"version-member-owned",deps[i].LowWord());
            }
            if(dep_seal_kind!=0u)
            {
                ++stat_rejected;
                ++stat_rejected_conflict;
                TraceLocked("AddUse",deps[i],usage,FrameSubmitStatus::Rejected,"version-key-requires-authority",kUseTraceRejected);
                return RejectLocked(FrameSubmitStatus::Rejected,"version-key-requires-authority",deps[i].LowWord());
            }
        }

        if(group_member_count>0u)
        {
            if(!group_members)
            {
                ++stat_rejected;
                ++stat_rejected_invalid;
                TraceLocked("AddGroupUse",key,usage,FrameSubmitStatus::Invalid,"group-members-missing",kUseTraceRejected);
                return RejectLocked(FrameSubmitStatus::Invalid,"group-members-missing",key.LowWord());
            }

            for(uint32_t i=0u;i<group_member_count;++i)
            {
                const ResourceIdentityStatus member_status = ValidateResourceIdentity(group_members[i]);
                if(member_status!=ResourceIdentityStatus::Ok)
                {
                    ++stat_rejected;
                    ++stat_rejected_invalid;
                    TraceLocked("AddGroupUse",group_members[i],usage,FrameSubmitStatus::Invalid,
                                GetResourceIdentityStatusName(member_status),kUseTraceRejected);
                    return RejectLocked(FrameSubmitStatus::Invalid,
                                        GetResourceIdentityStatusName(member_status),
                                        group_members[i].LowWord());
                }
                if(SameKey(group_members[i],key))
                {
                    ++stat_rejected;
                    ++stat_rejected_conflict;
                    TraceLocked("AddGroupUse",group_members[i],usage,FrameSubmitStatus::Rejected,
                                "group-member-self",kUseTraceRejected);
                    return RejectLocked(FrameSubmitStatus::Rejected,"group-member-self",group_members[i].LowWord());
                }
                for(uint32_t j=0u;j<i;++j)
                {
                    if(SameKey(group_members[j],group_members[i]))
                    {
                        ++stat_rejected;
                        ++stat_rejected_conflict;
                        TraceLocked("AddGroupUse",group_members[i],usage,FrameSubmitStatus::Rejected,
                                    "group-member-duplicate",kUseTraceRejected);
                        return RejectLocked(FrameSubmitStatus::Rejected,
                                            "group-member-duplicate",
                                            group_members[i].LowWord());
                    }
                }
            }
        }
    }

    uint32_t new_count=0u;
    const char *pre_reason="precheck-failed";
    FrameSubmitStatus pre=FrameSubmitStatus::Invalid;
    try
    {
        pre=PrecheckUseLocked(key,usage,deps,dep_count,new_count,pre_reason);
    }
    catch(...)
    {
        ++stat_blocked;
        ++stat_blocked_alloc;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Blocked,"use-alloc-failed",kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",key.LowWord());
    }
    if(pre==FrameSubmitStatus::Blocked)
    {
        ++stat_blocked;
        ++stat_blocked_capacity;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Blocked,pre_reason,kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,pre_reason,key.LowWord());
    }
    if(pre!=FrameSubmitStatus::Ok)
    {
        ++stat_rejected;
        if(strcmp(pre_reason,"dependency-cycle")==0)
            ++stat_rejected_cycle;
        else
            ++stat_rejected_conflict;
        TraceLocked("AddUse",key,usage,pre,pre_reason,kUseTraceRejected);
        return RejectLocked(pre,pre_reason,key.LowWord());
    }

    // 闭入后的新用途必须在**登记之前**就被拒绝：此时还没有产生任何命令，放弃不
    // 需要回滚已发出的 GPU 工作。
    if(use_index && use_index->IsIdentityClosed(key))
    {
        registration_refused = true;
        ++stat_rejected;
        ++stat_rejected_closed;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Rejected,"identity-closing-no-new-use",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"identity-closing-no-new-use",key.LowWord());
    }

    const int existing_idx=FindUseLocked(key);
    if(group_member_count>0u && existing_idx>=0)
    {
        const Use &existing=uses[existing_idx];
        const int hold_idx=FindGroupHoldLocked(uint32_t(existing_idx),existing.epoch);
        if(hold_idx<0)
        {
            ++stat_rejected;
            ++stat_rejected_conflict;
            TraceLocked("AddGroupUse",key,usage,FrameSubmitStatus::Rejected,"group-key-conflict",kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Rejected,"group-key-conflict",key.LowWord());
        }

        const GroupHold &hold=group_holds[hold_idx];
        bool same_members=(hold.member_count==group_member_count
                           && hold.member_offset+hold.member_count<=uint32_t(group_member_keys.GetCount()));
        if(same_members)
        {
            for(uint32_t i=0u;i<group_member_count;++i)
                if(!SameKey(group_member_keys[int(hold.member_offset+i)],group_members[i]))
                {
                    same_members=false;
                    break;
                }
        }
        if(!same_members)
        {
            ++stat_rejected;
            ++stat_rejected_conflict;
            TraceLocked("AddGroupUse",key,usage,FrameSubmitStatus::Rejected,"group-members-mismatch",kUseTraceRejected);
            return RejectLocked(FrameSubmitStatus::Rejected,"group-members-mismatch",key.LowWord());
        }
    }

    if(group_member_count>0u && existing_idx<0)
    {
        try
        {
            group_holds.Reserve(group_holds.GetCount()+1);
            group_member_keys.Reserve(group_member_keys.GetCount()+int(group_member_count));
        }
        catch(...)
        {
            ++stat_blocked;
            ++stat_blocked_alloc;
            TraceLocked("AddGroupUse",key,usage,FrameSubmitStatus::Blocked,"use-alloc-failed",kUseTraceBlocked);
            return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",key.LowWord());
        }
    }

    bool adds_dependency_edges=false;
    if(dep_count>0u)
    {
        if(existing_idx<0)
            adds_dependency_edges=true;
        else
        {
            const Use &existing_use=uses[existing_idx];
            for(uint32_t i=0u;i<dep_count;++i)
            {
                if(!ContainsKey(existing_use.deps,existing_use.dep_count,deps[i]))
                {
                    adds_dependency_edges=true;
                    break;
                }
            }
        }
    }

    UseUndoJournal &journal=scratch_journal;
    const UseReserveResult reserve=ReserveOperationLocked(new_count,(existing_idx>=0)?1u:0u,
                                                          adds_dependency_edges,journal);
    if(reserve==UseReserveResult::Capacity)
    {
        ++stat_blocked;
        ++stat_blocked_capacity;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Blocked,"use-capacity-exhausted",kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-capacity-exhausted",key.LowWord());
    }
    if(reserve==UseReserveResult::AllocationFailed)
    {
        ++stat_blocked;
        ++stat_blocked_alloc;
        TraceLocked("AddUse",key,usage,FrameSubmitStatus::Blocked,"use-alloc-failed",kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",key.LowWord());
    }

    // 先取得/升级帧事务持有：只有真正新增持有或同一 holder 的唯一 Read→Write
    // 升级才触达事务；合法重复访问不重复申请，更不释放既有租约。
    ResourceLease tx_lease;
    bool tx_primary_new=false;
    bool tx_primary_upgraded=false;
    if(tx)
    {
        bool need_tx=false;
        if(existing_idx<0)
            need_tx=true;
        else if(usage==ResourceUsage::Write
                && (uses[existing_idx].access_mask & AccessBit(ResourceUsage::Write))==0u)
            need_tx=true;

        if(need_tx)
        {
            const FrameDiag td=tx->AcquireHeldResource(key,owner,holder_token,usage,tx_lease);
            if(!td.Ok())
            {
                if(td.status==FrameSubmitStatus::Blocked)
                {
                    ++stat_blocked;
                    ++stat_blocked_capacity;
                }
                else
                {
                    ++stat_rejected;
                    ++stat_rejected_conflict;
                }
                TraceLocked("AddUse",key,usage,td.status,td.reason,
                            td.status==FrameSubmitStatus::Blocked?kUseTraceBlocked:kUseTraceRejected);
                return RejectLocked(td.status,td.reason,key.LowWord());
            }
            tx_primary_new=(existing_idx<0);
            tx_primary_upgraded=(existing_idx>=0 && usage==ResourceUsage::Write);
        }
    }

    ResourceLease dep_tx_leases[kResourceUseSetMaxDeps];
    uint32_t dep_tx_count=0u;

    auto rollback_all=[&](const bool drop_index)
    {
        if(tx)
        {
            if(tx_primary_new && tx_lease.IsValid())
                tx->ReleaseHeldResource(tx_lease,holder_token);
            else if(tx_primary_upgraded && tx_lease.IsValid())
                tx->RestoreHeldRead(tx_lease,holder_token);
            for(uint32_t k=0u;k<dep_tx_count;++k)
                if(dep_tx_leases[k].IsValid())
                    tx->ReleaseHeldResource(dep_tx_leases[k],holder_token);
        }
        RollbackJournalLocked(journal,drop_index);
        ++stat_rollbacks;
    };

    int idx=-1;
    FrameDiag d;
    bool added_here=false;
    try
    {
        d=MergeUseLocked(key,usage,false,false,deps,dep_count,idx,&journal);
        if(idx>=0)
            uses[idx].authorized_version=authorized_version;
        if(!d.Ok())
        {
            if(d.status==FrameSubmitStatus::Blocked)
            {
                ++stat_blocked;
                ++stat_blocked_capacity;
            }
            else
            {
                ++stat_rejected;
                ++stat_rejected_conflict;
            }
            rollback_all(false);
            TraceLocked("AddUse:rollback",key,usage,d.status,d.reason,
                        kUseTraceRollback,0u,0u,0u);
            return d;
        }
        added_here=(d.status==FrameSubmitStatus::Ok);
        if(tx && tx_lease.IsValid())
            uses[idx].tx_lease=tx_lease;

        if(group_member_count>0u && added_here)
        {
            GroupHold hold;
            hold.slot          =uint32_t(idx);
            hold.epoch         =uses[idx].epoch;
            hold.member_offset =uint32_t(group_member_keys.GetCount());
            hold.member_count  =group_member_count;
            group_holds.Add(hold);
            for(uint32_t i=0u;i<group_member_count;++i)
                group_member_keys.Add(group_members[i]);
        }

        // 依赖闭包内尚未记录的键以 Read 用途引入（保活传递依赖）；事务申请失败
        // 不得静默跳过，必须连同主键一起整体回滚。
        for(uint32_t i=0u;i<dep_count;++i)
        {
            if(IsActiveKeyLocked(deps[i]))
                continue;

            ResourceLease dep_tx_lease;
            if(tx)
            {
                const FrameDiag dd=tx->AcquireHeldResource(deps[i],owner,holder_token,ResourceUsage::Read,dep_tx_lease);
                if(!dd.Ok())
                {
                    if(dd.status==FrameSubmitStatus::Blocked)
                    {
                        ++stat_blocked;
                        ++stat_blocked_capacity;
                    }
                    else
                    {
                        ++stat_rejected;
                        ++stat_rejected_conflict;
                    }
                    rollback_all(false);
                    TraceLocked("AddUse:rollback",deps[i],ResourceUsage::Read,dd.status,dd.reason,
                                kUseTraceRollback);
                    return RejectLocked(dd.status,dd.reason,deps[i].LowWord());
                }
                dep_tx_leases[dep_tx_count++]=dep_tx_lease;
            }

            int dep_idx=-1;
            FrameDiag dep_diag=MergeUseLocked(deps[i],ResourceUsage::Read,true,false,nullptr,0u,dep_idx,&journal);
            if(!dep_diag.Ok())
            {
                rollback_all(false);
                ++stat_rejected;
                ++stat_rejected_conflict;
                TraceLocked("AddUse:rollback",deps[i],ResourceUsage::Read,dep_diag.status,dep_diag.reason,
                            kUseTraceRollback);
                return dep_diag;
            }
            if(dep_idx>=0 && dep_tx_lease.IsValid())
                uses[dep_idx].tx_lease=dep_tx_lease;
        }

        if(adds_dependency_edges)
            journal.roots.Add(uint32_t(idx));
        UpdateClosuresLocked(journal);
    }
    catch(...)
    {
        rollback_all(false);
        ++stat_blocked;
        ++stat_blocked_alloc;
        TraceLocked("AddUse:rollback",key,usage,FrameSubmitStatus::Blocked,"use-alloc-failed",
                    kUseTraceRollback,0u,0u,0u);
        out_lease.Clear();
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",key.LowWord());
    }

    // 索引登记是闭入的线性化点：新增键逐项登记；本次请求闭包内的复用键仍经
    // 索引锁检查闭入（Register 去重不改条目），失败整体回滚。
    if(void (*const barrier)(void *)=pre_register_barrier)
        barrier(pre_register_barrier_user);

    const UseSetIndexSyncResult index_sync=SyncIndexForClosureLocked(uint32_t(idx),true);

    if(index_sync!=UseSetIndexSyncResult::Ok)
    {
        registration_refused = true;
        rollback_all(true);

        ++stat_rejected;
        if(index_sync==UseSetIndexSyncResult::IdentityClosed)
            ++stat_rejected_closed;
        else
            ++stat_rejected_conflict;
        TraceLocked("AddUse:rollback",key,usage,FrameSubmitStatus::Rejected,
                    index_sync==UseSetIndexSyncResult::IdentityClosed
                        ? "identity-closing-no-new-use": "index-registration-failed",
                    kUseTraceRollback);
        out_lease.Clear();
        return RejectLocked(FrameSubmitStatus::Rejected,
                            index_sync==UseSetIndexSyncResult::IdentityClosed
                                ? "identity-closing-no-new-use"
                                : "index-registration-failed",
                            key.LowWord());
    }

    out_lease.slot =uint32_t(idx)+1u;
    out_lease.epoch=uses[idx].epoch;
    if(added_here)
        ++stat_added;
    else
        ++stat_hold_reused;
    UpdatePeakActiveLocked();
    TraceLocked("AddUse",key,usage,d.status,d.reason,
                added_here?kUseTraceAdded:kUseTraceReused,
                out_lease.slot,out_lease.epoch,0u);
    return d;
}

FrameDiag ResourceUseSet::AddConsumerReadUse(const ResourceIdentity &key,ResourceLease &out_lease)
{
    out_lease.Clear();
    hgl::MutexLock lock(&state_lock);
    ++stat_requests;

    if(frozen)
    {
        ++stat_rejected_state;
        TraceLocked("ConsumerRead",key,ResourceUsage::Read,FrameSubmitStatus::Rejected,"frozen",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",key.LowWord());
    }
    if(closing)
    {
        ++stat_rejected;
        ++stat_rejected_state;
        TraceLocked("ConsumerRead",key,ResourceUsage::Read,FrameSubmitStatus::Rejected,"closing-no-new-use",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"closing-no-new-use",key.LowWord());
    }
    if(state!=ResourceUseSetState::Recording)
    {
        ++stat_rejected;
        ++stat_rejected_state;
        TraceLocked("ConsumerRead",key,ResourceUsage::Read,FrameSubmitStatus::Rejected,"not-recording",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recording",key.LowWord());
    }
    const ResourceIdentityStatus id_status = ValidateResourceIdentity(key);
    if(id_status!=ResourceIdentityStatus::Ok)
    {
        ++stat_rejected;
        ++stat_rejected_invalid;
        TraceLocked("ConsumerRead",key,ResourceUsage::Read,FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord());
    }
    const int idx=FindUseLocked(key);
    if(idx<0 || !uses[idx].active || uses[idx].usage!=ResourceUsage::Write)
    {
        ++stat_rejected;
        ++stat_rejected_conflict;
        TraceLocked("ConsumerRead",key,ResourceUsage::Read,FrameSubmitStatus::Rejected,"consumer-read-requires-write",kUseTraceRejected);
        return RejectLocked(FrameSubmitStatus::Rejected,"consumer-read-requires-write",key.LowWord());
    }
    Use &u=uses[idx];
    ++u.reuse_count;
    ++u.consumer_reads;
    ++stat_hold_reused;
    FrameDiag diag;
    diag.status  =FrameSubmitStatus::Already;
    diag.reason  ="write-consumer-read";
    diag.identity=LeaseIdentity(uint32_t(idx)+1u,u.epoch);
    last_diag=diag;
    TraceLocked("ConsumerRead",key,ResourceUsage::Read,diag.status,diag.reason,kUseTraceReused,
                uint32_t(idx)+1u,u.epoch,0u);
    return diag;
}

bool ResourceUseSet::HasSecondaryMergeCycleLocked(const hgl::ValueArray<SecondaryUseSnapshot> &snapshot) const
{
    const int active_count=active_slots.GetCount();
    const int snap_count=snapshot.GetCount();

    hgl::UnorderedMap<ResourceIdentity,uint32_t,ResourceUseSetIdentityHash> snap_lookup;
    snap_lookup.Reserve(size_t(snap_count));
    for(int i=0;i<snap_count;++i)
        snap_lookup.Add(snapshot[i].key,uint32_t(i));

    hgl::ValueArray<uint32_t> slot_to_node;
    slot_to_node.Resize(uses.GetCount());
    for(int i=0;i<uses.GetCount();++i)
        slot_to_node[i]=kResourceUseSetInvalidSlot;

    hgl::ValueArray<ResourceIdentity> node_key;
    node_key.Reserve(active_count + snap_count*(int(kResourceUseSetMaxDeps)+1));
    for(int i=0;i<active_count;++i)
    {
        const uint32_t slot=active_slots[i];
        slot_to_node[int(slot)]=uint32_t(i);
        node_key.Add(uses[int(slot)].key);
    }

    hgl::UnorderedMap<ResourceIdentity,uint32_t,ResourceUseSetIdentityHash> new_lookup;
    new_lookup.Reserve(size_t(snap_count*(int(kResourceUseSetMaxDeps)+1)));
    auto add_new=[&](const ResourceIdentity &key)
    {
        if(FindUseLocked(key)>=0 || new_lookup.ContainsKey(key))
            return;
        const uint32_t id=uint32_t(node_key.GetCount());
        node_key.Add(key);
        new_lookup.Add(key,id);
    };
    for(int i=0;i<snap_count;++i)
    {
        add_new(snapshot[i].key);
        for(uint32_t k=0u;k<snapshot[i].dep_count;++k)
            add_new(snapshot[i].deps[k]);
    }

    const int node_count=node_key.GetCount();
    hgl::ValueArray<uint8_t> color;
    color.Resize(node_count);
    for(int i=0;i<node_count;++i)
        color[i]=0u;
    hgl::ValueArray<uint32_t> stack;
    hgl::ValueArray<uint32_t> edge;
    stack.Reserve(node_count);
    edge.Reserve(node_count);

    for(int start=0;start<node_count;++start)
    {
        if(color[start]!=0u)
            continue;
        stack.Clear();
        edge.Clear();
        stack.Add(uint32_t(start));
        edge.Add(0u);
        color[start]=1u;

        while(!stack.IsEmpty())
        {
            const uint32_t top=stack[stack.GetCount()-1];
            const ResourceIdentity &key=node_key[int(top)];
            const int prim_slot=FindUseLocked(key);
            const uint32_t prim_deps=prim_slot>=0?uses[prim_slot].dep_count:0u;
            const uint32_t *snap_idx=snap_lookup.GetValuePointerByKey(key);
            const uint32_t snap_deps=snap_idx?snapshot[int(*snap_idx)].dep_count:0u;
            const uint32_t total=prim_deps+snap_deps;

            if(edge[edge.GetCount()-1]>=total)
            {
                color[int(top)]=2u;
                stack.DeleteSwap(stack.GetCount()-1);
                edge.DeleteSwap(edge.GetCount()-1);
                continue;
            }

            const uint32_t e=edge[edge.GetCount()-1]++;
            const ResourceIdentity dep=(e<prim_deps)
                ? uses[prim_slot].deps[e]
                : snapshot[int(*snap_idx)].deps[e-prim_deps];

            const int dep_slot=FindUseLocked(dep);
            int target=-1;
            if(dep_slot>=0)
                target=int(slot_to_node[dep_slot]);
            else
            {
                const uint32_t *ni=new_lookup.GetValuePointerByKey(dep);
                if(ni)
                    target=int(*ni);
            }
            if(target<0)
                continue;
            if(color[target]==1u)
                return true;
            if(color[target]==2u)
                continue;
            color[target]=1u;
            stack.Add(uint32_t(target));
            edge.Add(0u);
        }
    }
    return false;
}

FrameDiag ResourceUseSet::ExecuteSecondary(const ResourceUseSet &secondary_set)
{
    hgl::MutexLock version_gate(&detail::GetVersionSealRegistry().linearization);
    // 两个使用集合按对象地址定序加锁：A 链 B 与 B 链 A 并发时不会互锁。
    hgl::Mutex *lock_first  = (reinterpret_cast<uintptr_t>(&secondary_set.state_lock)
                               < reinterpret_cast<uintptr_t>(&state_lock))
                              ? &secondary_set.state_lock : &state_lock;
    hgl::Mutex *lock_second = (lock_first==&state_lock) ? &secondary_set.state_lock : &state_lock;
    hgl::MutexLock guard_first(lock_first);
    hgl::MutexLock guard_second(lock_second);

    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
    if(closing)
    {
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Rejected,"closing-no-new-use",owner.id);
    }
    if(state!=ResourceUseSetState::Recording)
    {
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recording",owner.id);
    }
    if(use_poisoned || registration_refused)
    {
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Rejected,"recording-poisoned",owner.id);
    }

    // 只读快照 secondary 的身份与用途（不持有对方指针 ⇒ 无寿命耦合）。
    const CommandOwner sec_owner=secondary_set.owner;
    if(sec_owner.id==0u)
        return RejectLocked(FrameSubmitStatus::Invalid,"secondary-no-owner",0u);
    if(secondary_set.frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"secondary-frozen",sec_owner.id);
    if(secondary_set.use_poisoned || secondary_set.registration_refused)
        return RejectLocked(FrameSubmitStatus::Rejected,"secondary-recording-poisoned",sec_owner.id);
    if(secondary_set.state!=ResourceUseSetState::Recorded
       && secondary_set.state!=ResourceUseSetState::Submitted)
    {
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Rejected,"secondary-not-recorded",sec_owner.id);
    }
    if(SameOwner(sec_owner,owner))
        return RejectLocked(FrameSubmitStatus::Rejected,"secondary-is-self",sec_owner.id);
    if(secondary_set.group_holds.GetCount()>0)
    {
        // 版本组成员保护尚未支持跨集合转移；fail-closed 防止成员在合并后失去 group-held 保护。
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Rejected,"secondary-group-held-unsupported",sec_owner.id);
    }

    const int link_idx=FindSecondaryLocked(sec_owner.id);
    if(link_idx>=0)
    {
        if(secondary[link_idx].owner.generation!=sec_owner.generation)
            return RejectLocked(FrameSubmitStatus::Invalid,"secondary-stale-generation",sec_owner.id);
        return RejectLocked(FrameSubmitStatus::Already,"secondary-already-linked",sec_owner.id);
    }

    const int free_link=FindFreeSecondaryLocked();
    if(free_link<0)
    {
        ++stat_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"secondary-capacity-exhausted",sec_owner.id);
    }

    hgl::ValueArray<SecondaryUseSnapshot> snapshot;
    hgl::ValueArray<ResourceIdentity> incoming;
    hgl::ValueArray<ResourceIdentity> tx_keys;
    hgl::ValueArray<ResourceUsage> tx_usage;
    hgl::ValueArray<uint8_t> tx_mode;          // 1=新增，2=原位升级
    hgl::ValueArray<ResourceLease> tx_leases;
    uint32_t tx_count=0u;
    uint32_t new_count=0u;
    int snap_count=0;

    auto find_tx_index=[&](const ResourceIdentity &key)->int
    {
        for(int i=0;i<tx_keys.GetCount();++i)
            if(SameKey(tx_keys[i],key))
                return i;
        return -1;
    };

    auto add_tx_key=[&](const ResourceIdentity &key,const ResourceUsage usage)->bool
    {
        const int found=find_tx_index(key);
        if(found>=0)
        {
            if(usage==ResourceUsage::Write)
                tx_usage[found]=ResourceUsage::Write;
            return true;
        }
        if(uint32_t(tx_count)>=kResourceUseSetMaxAddressableUses)
            return false;
        tx_keys.Add(key);
        tx_usage.Add(usage);
        tx_mode.Add(IsActiveKeyLocked(key)?uint8_t(2u):uint8_t(1u));
        tx_leases.Add(ResourceLease{});
        ++tx_count;
        return true;
    };

    try
    {
        {
            const int sec_active=secondary_set.active_slots.GetCount();
            snapshot.Resize(sec_active);
            for(int i=0;i<sec_active;++i)
            {
                const Use &u=secondary_set.uses[int(secondary_set.active_slots[i])];
                SecondaryUseSnapshot &s=snapshot[i];
                s=SecondaryUseSnapshot{};
                s.key        =u.key;
                s.usage      =u.usage;
                s.access_mask=u.access_mask?u.access_mask:AccessBit(u.usage);
                s.authorized_version=u.authorized_version;
                s.dep_count  =u.dep_count;
                for(uint32_t k=0u;k<u.dep_count;++k)
                    s.deps[k]=u.deps[k];
            }
        }
        snap_count=snapshot.GetCount();

        // 整体预检：用途键与依赖键并成去重集合后一次核算容量，任何超限都在改动前拒绝。
        for(int i=0;i<snap_count;++i)
        {
            const SecondaryUseSnapshot &s=snapshot[i];
            const uint32_t key_kind=detail::GetVersionSealRegistry().KindOf(s.key);
            if(key_kind==1u || (s.authorized_version && key_kind!=2u))
            {
                ++stat_rejected;
                return RejectLocked(FrameSubmitStatus::Rejected,"secondary-version-member-forbidden",sec_owner.id);
            }
            if(key_kind==2u && !s.authorized_version)
            {
                ++stat_rejected;
                return RejectLocked(FrameSubmitStatus::Rejected,"secondary-version-key-requires-authority",sec_owner.id);
            }
            if(s.authorized_version && (key_kind!=2u || !use_index || use_index!=secondary_set.use_index))
            {
                ++stat_rejected;
                return RejectLocked(FrameSubmitStatus::Rejected,"secondary-version-index-mismatch",sec_owner.id);
            }
            for(uint32_t k=0u;k<s.dep_count;++k)
            {
                const uint32_t dep_kind=detail::GetVersionSealRegistry().KindOf(s.deps[k]);
                if(dep_kind!=0u)
                {
                    ++stat_rejected;
                    return RejectLocked(FrameSubmitStatus::Rejected,
                                        dep_kind==1u?"version-member-owned":"version-key-requires-authority",
                                        sec_owner.id);
                }
            }
            const int ex=FindUseLocked(s.key);
            if(ex>=0)
            {
                const Use &u=uses[ex];
                const bool exclusive_conflict=!ReadWriteUsage(s.usage) || !ReadWriteUsage(u.usage);
                if(exclusive_conflict)
                {
                    ++stat_rejected;
                    return RejectLocked(FrameSubmitStatus::Rejected,"secondary-use-conflict",sec_owner.id);
                }
                uint32_t extra=0u;
                for(uint32_t k=0u;k<s.dep_count;++k)
                    if(!ContainsKey(u.deps,u.dep_count,s.deps[k]))
                        ++extra;
                if(u.dep_count+extra>kResourceUseSetMaxDeps)
                {
                    ++stat_blocked;
                    return RejectLocked(FrameSubmitStatus::Blocked,"secondary-dep-capacity",sec_owner.id);
                }
            }
            PushKeyUnique(incoming,s.key);
            for(uint32_t k=0u;k<s.dep_count;++k)
                PushKeyUnique(incoming,s.deps[k]);
        }

        const int incoming_count=incoming.GetCount();
        for(int i=0;i<incoming_count;++i)
            if(!IsActiveKeyLocked(incoming[i]))
                ++new_count;
        if(ActiveUseCountLocked()+new_count>EffectiveHardBudgetLocked())
        {
            ++stat_blocked;
            return RejectLocked(FrameSubmitStatus::Blocked,"use-capacity-exhausted",sec_owner.id);
        }

        // 合并后的图若有环，必须在取得事务租约和改动本地状态之前拒绝。
        if(HasSecondaryMergeCycleLocked(snapshot))
        {
            ++stat_rejected;
            if(!tx)
            {
                TraceLocked("ExecuteSecondary:rollback",ResourceIdentity(),ResourceUsage::Read,
                            FrameSubmitStatus::Rejected,"secondary-dependency-cycle",kUseTraceRollback);
            }
            return RejectLocked(FrameSubmitStatus::Rejected,"secondary-dependency-cycle",sec_owner.id);
        }

        // 事务侧先汇总本次 secondary 需要新增或升级的完整键集合；这里的临时容器
        // 分配全部发生在取得租约与本地合并之前。
        if(tx)
        {
            for(int i=0;i<snap_count;++i)
            {
                const int local_idx=FindUseLocked(snapshot[i].key);
                if(local_idx<0)
                {
                    if(!add_tx_key(snapshot[i].key,snapshot[i].usage))
                    {
                        ++stat_blocked;
                        return RejectLocked(FrameSubmitStatus::Blocked,"secondary-dependency-capacity",sec_owner.id);
                    }
                }
                else if(snapshot[i].usage==ResourceUsage::Write
                        && (uses[local_idx].access_mask&AccessBit(ResourceUsage::Write))==0u)
                {
                    if(!add_tx_key(snapshot[i].key,ResourceUsage::Write))
                    {
                        ++stat_blocked;
                        return RejectLocked(FrameSubmitStatus::Blocked,"secondary-dependency-capacity",sec_owner.id);
                    }
                }

                for(uint32_t k=0u;k<snapshot[i].dep_count;++k)
                {
                    if(IsActiveKeyLocked(snapshot[i].deps[k]))
                        continue;
                    if(!add_tx_key(snapshot[i].deps[k],ResourceUsage::Read))
                    {
                        ++stat_blocked;
                        return RejectLocked(FrameSubmitStatus::Blocked,"secondary-dependency-capacity",sec_owner.id);
                    }
                }
            }
        }
    }
    catch(...)
    {
        ++stat_blocked;
        ++stat_blocked_alloc;
        TraceLocked("ExecuteSecondary",ResourceIdentity(),ResourceUsage::Read,
                    FrameSubmitStatus::Blocked,"use-alloc-failed",kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",sec_owner.id);
    }

    bool may_update_closure=false;
    for(int i=0;i<snap_count;++i)
        if(snapshot[i].dep_count>0u)
        {
            may_update_closure=true;
            break;
        }

    UseUndoJournal &journal=scratch_journal;
    const UseReserveResult reserve=ReserveOperationLocked(new_count,uint32_t(snap_count),
                                                          may_update_closure,journal);
    if(reserve==UseReserveResult::Capacity)
    {
        ++stat_blocked;
        ++stat_blocked_capacity;
        TraceLocked("ExecuteSecondary",ResourceIdentity(),ResourceUsage::Read,
                    FrameSubmitStatus::Blocked,"use-capacity-exhausted",kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-capacity-exhausted",sec_owner.id);
    }
    if(reserve==UseReserveResult::AllocationFailed)
    {
        ++stat_blocked;
        ++stat_blocked_alloc;
        TraceLocked("ExecuteSecondary",ResourceIdentity(),ResourceUsage::Read,
                    FrameSubmitStatus::Blocked,"use-alloc-failed",kUseTraceBlocked);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",sec_owner.id);
    }

    if(tx)
    {
        uint32_t acquired=0u;
        for(;acquired<tx_count;++acquired)
        {
            ResourceLease lease;
            const FrameDiag d=tx->AcquireHeldResource(tx_keys[int(acquired)],owner,holder_token,tx_usage[int(acquired)],lease);
            if(!d.Ok())
            {
                for(uint32_t k=0u;k<acquired;++k)
                {
                    if(!tx_leases[int(k)].IsValid())
                        continue;
                    if(tx_mode[int(k)]==1u)
                        tx->ReleaseHeldResource(tx_leases[int(k)],holder_token);
                    else
                        tx->RestoreHeldRead(tx_leases[int(k)],holder_token);
                }
                if(d.status==FrameSubmitStatus::Blocked)
                {
                    ++stat_blocked;
                    ++stat_blocked_capacity;
                }
                else
                {
                    ++stat_rejected;
                    ++stat_rejected_conflict;
                }
                return RejectLocked(d.status,d.reason,sec_owner.id);
            }
            tx_leases[int(acquired)]=lease;
        }
    }

    auto rollback_tx_holders=[&]()
    {
        if(!tx)
            return;
        for(uint32_t k=tx_count;k>0u;--k)
        {
            const uint32_t i=k-1u;
            if(!tx_leases[int(i)].IsValid())
                continue;
            if(tx_mode[int(i)]==1u)
                tx->ReleaseHeldResource(tx_leases[int(i)],holder_token);
            else
                tx->RestoreHeldRead(tx_leases[int(i)],holder_token);
            tx_leases[int(i)].Clear();
        }
    };

    auto rollback_local=[&](const bool drop_index)
    {
        rollback_tx_holders();
        RollbackJournalLocked(journal,drop_index);
        ++stat_rollbacks;
    };

    uint32_t merged=0u;
    try
    {
        for(int i=0;i<snap_count;++i)
        {
            const int existing_before=FindUseLocked(snapshot[i].key);
            const bool was_active=existing_before>=0;
            const uint32_t pre_dep_count=was_active?uses[existing_before].dep_count:0u;
            int idx=-1;
            FrameDiag d=MergeUseLocked(snapshot[i].key,snapshot[i].usage,false,true,
                                       snapshot[i].deps,snapshot[i].dep_count,idx,&journal);
            if(!d.Ok())
            {
                rollback_local(false);
                ++stat_rejected;
                return d;
            }
            if(idx>=0)
            {
                uses[idx].authorized_version=snapshot[i].authorized_version;
                uses[idx].access_mask=uint8_t(uses[idx].access_mask|snapshot[i].access_mask);
                if(tx)
                {
                    const int ti=find_tx_index(snapshot[i].key);
                    if(ti>=0 && tx_leases[ti].IsValid())
                        uses[idx].tx_lease=tx_leases[ti];
                }
                if(!was_active)
                {
                    ++merged;
                    if(snapshot[i].dep_count>0u)
                        journal.roots.Add(uint32_t(idx));
                }
                else if(uses[idx].dep_count!=pre_dep_count)
                    journal.roots.Add(uint32_t(idx));
            }
            for(uint32_t k=0u;k<snapshot[i].dep_count;++k)
            {
                if(IsActiveKeyLocked(snapshot[i].deps[k]))
                    continue;
                int dep_idx=-1;
                FrameDiag dd=MergeUseLocked(snapshot[i].deps[k],ResourceUsage::Read,true,true,
                                            nullptr,0u,dep_idx,&journal);
                if(!dd.Ok())
                {
                    rollback_local(false);
                    ++stat_rejected;
                    return dd;
                }
                if(dep_idx>=0)
                {
                    if(tx)
                    {
                        const int ti=find_tx_index(snapshot[i].deps[k]);
                        if(ti>=0 && tx_leases[ti].IsValid())
                            uses[dep_idx].tx_lease=tx_leases[ti];
                    }
                    ++merged;
                }
            }
        }
        UpdateClosuresLocked(journal);
    }
    catch(...)
    {
        rollback_local(false);
        ++stat_blocked;
        ++stat_blocked_alloc;
        TraceLocked("ExecuteSecondary:rollback",ResourceIdentity(),ResourceUsage::Read,
                    FrameSubmitStatus::Blocked,"use-alloc-failed",kUseTraceRollback);
        return RejectLocked(FrameSubmitStatus::Blocked,"use-alloc-failed",sec_owner.id);
    }

    // 合并后的用途同样要经索引登记：只发布新增持有；被请求闭包中的复用键
    // 仍在索引锁内检查闭入（Register 去重不改条目）。
    UseSetIndexSyncResult index_sync=UseSetIndexSyncResult::Ok;
    if(use_index)
    {
        bool any_closed=false;
        bool any_failed=false;
        const uint32_t seen_token=NextClosureToken();
        closure_queue.Clear();
        for(int i=0;i<snap_count;++i)
        {
            const int slot=FindUseLocked(snapshot[i].key);
            if(slot>=0 && closure_marks[slot]!=seen_token)
            {
                closure_marks[slot]=seen_token;
                closure_queue.Add(uint32_t(slot));
            }
        }
        for(int qhead=0;qhead<closure_queue.GetCount();++qhead)
        {
            const uint32_t slot=closure_queue[qhead];
            const Use &u=uses[int(slot)];
            bool closed=false;
            ++stat_index_calls;
            const bool registered=u.authorized_version
                ? use_index->RegisterAuthorizedVersion(this,u.key,u.epoch,&closed,false)
                : use_index->RegisterAdmitted(this,u.key,u.epoch,&closed,false);
            if(!registered)
                ++stat_index_failed;
            if(closed)
                any_closed=true;
            if(!registered)
                any_failed=true;

            for(uint32_t k=0u;k<u.dep_count;++k)
            {
                const int dep=FindUseLocked(u.deps[k]);
                if(dep<0 || closure_marks[dep]==seen_token)
                    continue;
                closure_marks[dep]=seen_token;
                closure_queue.Add(uint32_t(dep));
            }
        }
        if(any_closed)
            index_sync=UseSetIndexSyncResult::IdentityClosed;
        else if(any_failed)
            index_sync=UseSetIndexSyncResult::RegistrationFailed;
    }

    if(index_sync!=UseSetIndexSyncResult::Ok)
    {
        registration_refused = true;
        rollback_local(true);
        ++stat_rejected;
        return RejectLocked(FrameSubmitStatus::Rejected,
                            index_sync==UseSetIndexSyncResult::IdentityClosed
                                ? "secondary-identity-closing"
                                : "secondary-index-registration-failed",
                            sec_owner.id);
    }

    SecondaryLink &link=secondary[free_link];
    link.owner      =sec_owner;
    link.epoch      =sec_owner.generation;
    link.merged_uses=merged;
    link.exec_count =0u;
    link.active     =true;
    stat_secondary_uses+=merged;

    return FrameDiag{};
}
FrameDiag ResourceUseSet::ReleaseUse(const ResourceLease &lease)
{
    hgl::MutexLock lock(&state_lock);

    if(!lease.IsValid())
        return RejectLocked(FrameSubmitStatus::Invalid,"invalid-lease",0u);
    const uint32_t idx=lease.slot-1u;
    if(idx>=uint32_t(uses.GetCount()))
        return RejectLocked(FrameSubmitStatus::Invalid,"invalid-lease",lease.slot);

    const Use &u=uses[int(idx)];
    if(!u.active || u.epoch!=lease.epoch)
        return RejectLocked(FrameSubmitStatus::Invalid,"stale-lease",LeaseIdentity(lease.slot,lease.epoch));
    if(u.submit_count>0u)
        return RejectLocked(FrameSubmitStatus::Rejected,"bound-submission",LeaseIdentity(lease.slot,lease.epoch));

    // R6：活动版本组持有期间，成员资源的独立释放/换绑被阻止。
    if(GroupProtectsMemberLocked(u.key,idx))
        return RejectLocked(FrameSubmitStatus::Rejected,"group-held",u.key.LowWord());

    // 仍被其它用途依赖的键不得提前释放（闭包完整性）。
    const int active_count=active_slots.GetCount();
    for(int i=0;i<active_count;++i)
    {
        const uint32_t slot=active_slots[i];
        if(slot==idx)
            continue;
        const Use &other=uses[int(slot)];
        if(other.active && ContainsKey(other.deps,other.dep_count,u.key))
            return RejectLocked(FrameSubmitStatus::Rejected,"dependency-held",u.key.LowWord());
    }

    if(tx && u.tx_lease.IsValid())
    {
        const FrameDiag d=tx->ReleaseHeldResource(u.tx_lease,holder_token);
        if(!d.Ok())
            return RejectLocked(d.status,d.reason,u.key.LowWord());
    }

    if(use_index)
        use_index->Unregister(this,u.key);

    DeactivateUseLocked(idx);
    ++stat_released;
    return FrameDiag{};
}

/* ── 提交边界 ─────────────────────────────────────────────────────────── */

FrameDiag ResourceUseSet::PrepareSubmit(UseSetReservation &out_reservation)
{
    return PrepareSubmitShared(out_reservation,true);
}

FrameDiag ResourceUseSet::PrepareSubmitShared(UseSetReservation &out_reservation,bool mirror_tx)
{
    out_reservation.Clear();
    hgl::MutexLock lock(&state_lock);

    if(frozen)
    {
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
    }
    if(use_poisoned || registration_refused)
    {
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Rejected,"recording-poisoned",owner.id);
    }
    if(closing)
    {
        // Closing 拒绝新重提交：关闭中的命令单元不得再产生新的提交事实。
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Rejected,"closing-no-resubmit",owner.id);
    }
    if(state==ResourceUseSetState::Submitted && !resubmittable)
    {
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Rejected,"one-time-submit",owner.id);
    }
    if(state!=ResourceUseSetState::Recorded && state!=ResourceUseSetState::Submitted)
    {
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recorded",owner.id);
    }
    if(pending_reservation.IsValid())
    {
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Rejected,"reservation-pending",owner.id);
    }

    const int free_idx=FindFreeSubmitLocked();
    if(free_idx<0)
    {
        // 硬阻塞：在飞提交账已满 ⇒ 驱动调用前拒绝。
        ++stat_submit_blocked;
        return RejectLocked(FrameSubmitStatus::Blocked,"submit-capacity-exhausted",owner.id);
    }

    if(tx && mirror_tx)
    {
        const FrameDiag d=tx->PrepareSubmit(tx_reservation);
        if(!d.Ok())
        {
            ++stat_submit_blocked;
            return RejectLocked(d.status,d.reason,owner.id);
        }
    }

    ++reservation_epoch;
    pending_reservation.index    =uint32_t(free_idx)+1u;
    pending_reservation.epoch    =reservation_epoch;
    pending_reservation.use_count=ActiveUseCountLocked();
    out_reservation=pending_reservation;
    return FrameDiag{};
}

void ResourceUseSet::CommitSubmit(const UseSetReservation &reservation,const GpuSubmissionToken &token)
{
    CommitSubmitShared(reservation,token,true);
}

void ResourceUseSet::CommitSubmitShared(const UseSetReservation &reservation,const GpuSubmissionToken &token,bool mirror_tx)
{
    hgl::MutexLock lock(&state_lock);

    const bool contract_ok = !frozen
        && reservation.IsValid()
        && pending_reservation.IsValid()
        && reservation.index==pending_reservation.index
        && reservation.epoch==pending_reservation.epoch
        && reservation.epoch==reservation_epoch
        && token.IsValid()
        && (state==ResourceUseSetState::Recorded || state==ResourceUseSetState::Submitted);

    if(!contract_ok)
    {
        LogErrorF("提交契约被违反（预留过期/token 无效/状态不符）:{}",label);
        FreezeLocked("submit-contract-violation");
        if(tx)
            tx->MarkSubmitUnknown("use-set-contract-violation");
        return;
    }

    const uint32_t idx=reservation.index-1u;
    submits[idx].token  =token;
    submits[idx].live   =true;
    submits[idx].proven =false;
    submits[idx].invalid=false;

    const int active_count=active_slots.GetCount();
    for(int i=0;i<active_count;++i)
        ++uses[int(active_slots[i])].submit_count;
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
        if(secondary[i].active)
            ++secondary[i].exec_count;

    ++stat_bound;
    pending_reservation.Clear();
    state=ResourceUseSetState::Submitted;
    SyncDispatchCensusLocked();

    if(tx)
    {
        if(mirror_tx)
        {
            tx->CommitSubmitted(tx_reservation,token);
            tx_reservation.Clear();
        }
        // 共享模式下事务由组协调者绑定一次；这里只同步终态，不重复绑定。
        if(tx->IsFrozen())
            FreezeLocked("transaction-frozen");
    }
}

FrameDiag ResourceUseSet::CancelSubmit(const UseSetReservation &reservation,const char *reason)
{
    return CancelSubmitShared(reservation,reason,true);
}

FrameDiag ResourceUseSet::CancelSubmitShared(const UseSetReservation &reservation,const char *reason,bool mirror_tx)
{
    if(reason==nullptr)
        reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    if(!reservation.IsValid()
       || !pending_reservation.IsValid()
       || reservation.index!=pending_reservation.index
       || reservation.epoch!=pending_reservation.epoch)
        return RejectLocked(FrameSubmitStatus::Invalid,"stale-reservation",owner.id);

    if(tx && mirror_tx)
        tx->CancelReservation(tx_reservation,reason);

    pending_reservation.Clear();
    tx_reservation.Clear();
    return FrameDiag{};
}

/* ── 完成证明 ─────────────────────────────────────────────────────────── */

FrameDiag ResourceUseSet::PollCompletions(const SubmissionCompletionOracle &oracle)
{
    GpuSubmissionToken tokens[kResourceUseSetMaxSubmits];
    uint32_t count=0u;
    {
        hgl::MutexLock lock(&state_lock);
        if(frozen)
            return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
        for(const SubmitRecord &record:submits)
            if(record.live)
                tokens[count++]=record.token;
    }

    FrameDiag result;
    for(uint32_t i=0u;i<count;++i)
    {
        const auto completion=oracle.Query(tokens[i]);
        if(completion==SubmissionCompletion::Complete)
        {
            const FrameDiag diag=ReportCompletion(tokens[i].queue_instance,tokens[i].submit_serial,
                                                   DependencyCompletion::Complete);
            if(!diag.Ok())
                return diag;
        }
        else if(result.Ok())
            result=FrameDiag{FrameSubmitStatus::Blocked,
                            completion==SubmissionCompletion::Pending
                                ?"submission-pending":"submission-unproven",
                            tokens[i].queue_instance};
    }
    return result;
}

FrameDiag ResourceUseSet::ReportCompletion(uint64_t queue_instance,uint64_t submit_serial,
                                           DependencyCompletion result)
{
    hgl::MutexLock lock(&state_lock);

    if(queue_instance==0u)
        return RejectLocked(FrameSubmitStatus::Invalid,"zero-queue",0u);

    const int idx=FindSubmitLocked(queue_instance,submit_serial);
    if(idx<0)
    {
        // 迟到回报：该提交可能已在本集合结算过（Poll 证明后由 reset 换代清掉记账）。
        // 只有「确实结算过」才回幂等 Already；其余仍是未认识的回报，绝不释放用途。
        // 设备丢失不在此吞掉：那是设备级事实，由设备/队列的丢失路径上报。
        if(!frozen && result!=DependencyCompletion::DeviceLost
           && FindSettledLocked(queue_instance,submit_serial))
            return FrameDiag{FrameSubmitStatus::Already,"already-settled",queue_instance};

        // 本集合不认识的回报：一律拒绝，不释放任何用途（无裸水位绕过校验）。
        return RejectLocked(FrameSubmitStatus::Invalid,"unknown-submission",queue_instance);
    }

    SubmitRecord &s=submits[idx];

    if(result==DependencyCompletion::DeviceLost)
    {
        if(tx)
            tx->MarkDeviceLost("use-set-device-lost");
        frozen=true;
        state=ResourceUseSetState::Quarantined;
        SyncDispatchCensusLocked();
        pending_reservation.Clear();
        tx_reservation.Clear();
        last_diag=FrameDiag{FrameSubmitStatus::DeviceLost,"device-lost",queue_instance};
        LogErrorF("设备丢失，使用集合转终态:{}",label);
        return last_diag;
    }

    if(result==DependencyCompletion::Invalid)
    {
        s.invalid=true;
        const int active_count=active_slots.GetCount();
        for(int i=0;i<active_count;++i)
        {
            Use &u=uses[int(active_slots[i])];
            if(u.active && u.submit_count>0u && !u.unproven)
            {
                u.unproven=true;
                ++stat_unproven;
            }
        }
        if(tx)
            tx->ReportCompletion(queue_instance,submit_serial,result);
        return RejectLocked(FrameSubmitStatus::Invalid,"completion-invalid",queue_instance);
    }

    if(result==DependencyCompletion::Pending)
    {
        if(tx)
            tx->ReportCompletion(queue_instance,submit_serial,result);
        return FrameDiag{};
    }

    // Complete
    if(s.invalid)
        return RejectLocked(FrameSubmitStatus::Rejected,"unproven-submission",queue_instance);
    if(s.proven)
    {
        if(tx)
            tx->ReportCompletion(queue_instance,submit_serial,result);
        return RejectLocked(FrameSubmitStatus::Already,"already-complete",queue_instance);
    }

    s.proven=true;
    s.live  =false;

    if(tx)
        tx->ReportCompletion(queue_instance,submit_serial,result);

    SettleCompletionLocked();
    return FrameDiag{};
}

/* ── 关闭、重置与丢弃 ─────────────────────────────────────────────────── */

FrameDiag ResourceUseSet::BeginClosing()
{
    hgl::MutexLock lock(&state_lock);

    if(closing)
        return RejectLocked(FrameSubmitStatus::Already,"already-closing",owner.id);
    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
    if(state!=ResourceUseSetState::Recorded && state!=ResourceUseSetState::Submitted)
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recorded",owner.id);

    closing=true;
    state=ResourceUseSetState::Closing;
    SyncDispatchCensusLocked();
    return FrameDiag{};
}

FrameDiag ResourceUseSet::RequestDiscard(const char *reason)
{
    if(reason==nullptr)
        reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    if(state==ResourceUseSetState::DiscardPending)
        return RejectLocked(FrameSubmitStatus::Already,"discard-already-requested",owner.id);
    if(state==ResourceUseSetState::DiscardConfirmed)
        return RejectLocked(FrameSubmitStatus::Already,"already-discarded",owner.id);
    if(frozen)
        return RejectLocked(FrameSubmitStatus::Rejected,"frozen",owner.id);
    if(HasAnySubmitRecordLocked())
        return RejectLocked(FrameSubmitStatus::Rejected,"already-submitted",owner.id);
    if(state!=ResourceUseSetState::Recording
       && state!=ResourceUseSetState::Recorded
       && state!=ResourceUseSetState::Closing)
        return RejectLocked(FrameSubmitStatus::Rejected,"not-recorded",owner.id);

    if(tx)
    {
        const FrameDiag d=tx->RequestDiscard(reason);
        if(!d.Ok())
            return RejectLocked(d.status,d.reason,owner.id);
    }

    discard_requested=true;
    state=ResourceUseSetState::DiscardPending;
    SyncDispatchCensusLocked();
    return FrameDiag{};
}

FrameDiag ResourceUseSet::ConfirmDiscard(const CommandOwner &command_owner,const char *reason)
{
    if(reason==nullptr)
        reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    if(state==ResourceUseSetState::DiscardConfirmed)
        return RejectLocked(FrameSubmitStatus::Already,"already-discarded",owner.id);
    if(state!=ResourceUseSetState::DiscardPending)
        return RejectLocked(FrameSubmitStatus::Rejected,"discard-not-requested",owner.id);
    if(!has_owner || !SameOwner(command_owner,owner))
        return RejectLocked(FrameSubmitStatus::Rejected,"not-command-owner",command_owner.id);

    if(tx)
    {
        const FrameDiag d=tx->ConfirmDiscard(command_owner,reason);
        if(!d.Ok())
            return RejectLocked(d.status,d.reason,command_owner.id);
    }

    ReleaseAllUsesLocked();
    discard_requested=false;
    closing=false;
    state=ResourceUseSetState::DiscardConfirmed;
    SyncDispatchCensusLocked();
    return FrameDiag{};
}

FrameDiag ResourceUseSet::CheckResetLocked(const CommandOwner &command_owner) const
{
    if(frozen)
        return FrameDiag{FrameSubmitStatus::Rejected,"frozen",owner.id};
    if(state==ResourceUseSetState::Reset)
        return FrameDiag{FrameSubmitStatus::Already,"already-reset",owner.id};
    if(state==ResourceUseSetState::Invalid)
        return FrameDiag{FrameSubmitStatus::Rejected,"not-open",owner.id};
    if(state==ResourceUseSetState::DiscardPending)
        return FrameDiag{FrameSubmitStatus::Rejected,"discard-pending",owner.id};
    if(!has_owner || !SameOwner(command_owner,owner))
        return FrameDiag{FrameSubmitStatus::Rejected,"not-command-owner",command_owner.id};
    if(LiveSubmitCountLocked()>0u)
        return FrameDiag{FrameSubmitStatus::Rejected,"in-flight-submission",owner.id};
    return FrameDiag{};
}

FrameDiag ResourceUseSet::CheckReset(const CommandOwner &command_owner) const
{
    hgl::MutexLock lock(&state_lock);
    return CheckResetLocked(command_owner);
}

FrameDiag ResourceUseSet::ConfirmReset(const CommandOwner &command_owner,const char *reason)
{
    if(reason==nullptr)
        reason="unspecified";

    hgl::MutexLock lock(&state_lock);

    const FrameDiag check=CheckResetLocked(command_owner);
    if(check.status!=FrameSubmitStatus::Ok)
        return RejectLocked(check.status,check.reason,check.identity);

    // 未提交的事务走既有丢弃协议（与 RT 槽位复用同一口径）。
    if(tx && tx->GetState()==FrameSubmissionState::Recorded)
    {
        tx->RequestDiscard("command-reset");
        const FrameDiag d=tx->ConfirmDiscard(command_owner,reason);
        if(!d.Ok())
            return RejectLocked(d.status,d.reason,command_owner.id);
    }

    ReleaseAllUsesLocked();
    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
    {
        // 清账前把已结算凭据记入有界环。上传支路是在**下一次派发**之后才回报的，
        // 直接丢弃会让迟到回报被判成「未知提交」，任务永远无法终结。
        // CheckReset 已保证没有在飞提交，因此这里每条非 invalid 记录都已被真实
        // oracle 证明；invalid 记录不许入环（它本来就不允许放行回收）。
        if(submits[i].token.submitted!=0u && !submits[i].invalid)
            RecordSettledLocked(submits[i].token);

        submits[i]=SubmitRecord{};
    }
    pending_reservation.Clear();
    tx_reservation.Clear();
    discard_requested=false;
    closing=false;
    state=ResourceUseSetState::Reset;
    SyncDispatchCensusLocked();
    return FrameDiag{};
}

void ResourceUseSet::MarkSubmitUnknown(const char *reason)
{
    if(reason==nullptr)
        reason="unspecified";

    hgl::MutexLock lock(&state_lock);
    if(tx)
        tx->MarkSubmitUnknown(reason);
    FreezeLocked(reason);
}

void ResourceUseSet::MarkDeviceLost(const char *reason)
{
    if(reason==nullptr)
        reason="unspecified";

    hgl::MutexLock lock(&state_lock);
    if(tx)
        tx->MarkDeviceLost(reason);
    frozen=true;
    state=ResourceUseSetState::Quarantined;
    SyncDispatchCensusLocked();
    pending_reservation.Clear();
    tx_reservation.Clear();
    last_diag=FrameDiag{FrameSubmitStatus::DeviceLost,reason,owner.id};
    LogErrorF("设备丢失，使用集合转终态（{}）:{}",reason,label);
}

/* ── 查询与审计 ───────────────────────────────────────────────────────── */

bool ResourceUseSet::GetUseSnapshot(int index, Use &out) const
{
    hgl::MutexLock lock(&state_lock);
    if(index<0 || index>=uses.GetCount())
        return false;
    out=uses[index];
    return true;
}

const ResourceUseSet::SubmitRecord * ResourceUseSet::PeekSubmit(int index) const
{
    if(index<0 || uint32_t(index)>=kResourceUseSetMaxSubmits)
        return nullptr;
    return &submits[index];
}

const ResourceUseSet::SecondaryLink * ResourceUseSet::PeekSecondary(int index) const
{
    if(index<0 || uint32_t(index)>=kResourceUseSetMaxSecondary)
        return nullptr;
    return &secondary[index];
}

ResourceUseSetState ResourceUseSet::GetState() const
{
    hgl::MutexLock lock(&state_lock);
    return state;
}

bool ResourceUseSet::IsFrozen() const
{
    hgl::MutexLock lock(&state_lock);
    return frozen;
}

bool ResourceUseSet::IsResubmittable() const
{
    hgl::MutexLock lock(&state_lock);
    return resubmittable;
}

bool ResourceUseSet::IsClosing() const
{
    hgl::MutexLock lock(&state_lock);
    return closing;
}

const CommandOwner & ResourceUseSet::GetOwner() const
{
    return owner;
}

const char * ResourceUseSet::GetLabel() const
{
    return label;
}

uint32_t ResourceUseSet::GetActiveUseCount() const
{
    hgl::MutexLock lock(&state_lock);
    return ActiveUseCountLocked();
}

uint32_t ResourceUseSet::GetInitialReserve() const
{
    hgl::MutexLock lock(&state_lock);
    return initial_reserve;
}

uint32_t ResourceUseSet::GetHardBudget() const
{
    hgl::MutexLock lock(&state_lock);
    return hard_budget;
}

uint32_t ResourceUseSet::GetUseStorageCapacity() const
{
    hgl::MutexLock lock(&state_lock);
    return uint32_t(uses.GetAllocCount());
}

uint32_t ResourceUseSet::GetUseSlotCount() const
{
    hgl::MutexLock lock(&state_lock);
    return uint32_t(uses.GetCount());
}

uint32_t ResourceUseSet::GetLiveSubmitCount() const
{
    hgl::MutexLock lock(&state_lock);
    return LiveSubmitCountLocked();
}

uint32_t ResourceUseSet::GetBoundSubmitCount() const
{
    hgl::MutexLock lock(&state_lock);
    return stat_bound;
}

uint32_t ResourceUseSet::GetSecondaryCount() const
{
    hgl::MutexLock lock(&state_lock);
    uint32_t n=0u;
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
        if(secondary[i].active)
            ++n;
    return n;
}

uint32_t ResourceUseSet::GetUnprovenUseCount() const
{
    hgl::MutexLock lock(&state_lock);
    uint32_t n=0u;
    const int active_count=active_slots.GetCount();
    for(int i=0;i<active_count;++i)
        if(uses[int(active_slots[i])].unproven)
            ++n;
    return n;
}

uint32_t ResourceUseSet::GetActiveGroupHoldCount() const
{
    hgl::MutexLock lock(&state_lock);
    uint32_t n=0u;
    for(int i=0;i<group_holds.GetCount();++i)
    {
        const GroupHold &hold=group_holds[i];
        if(hold.slot==kResourceUseSetInvalidSlot || hold.slot>=uint32_t(uses.GetCount()))
            continue;
        const Use &group=uses[int(hold.slot)];
        if(group.active && group.epoch==hold.epoch)
            ++n;
    }
    return n;
}

bool ResourceUseSet::IsGroupHeldMember(const ResourceIdentity &member) const
{
    hgl::MutexLock lock(&state_lock);
    return GroupProtectsMemberLocked(member,kResourceUseSetInvalidSlot);
}

FrameDiag ResourceUseSet::GetLastDiag() const
{
    hgl::MutexLock lock(&state_lock);
    return last_diag;
}

bool ResourceUseSet::HasLiveUses() const
{
    hgl::MutexLock lock(&state_lock);

    if(frozen)
        return true;        // 不可判定：保守保活，绝不隐式释放
    if(state==ResourceUseSetState::Invalid
       || state==ResourceUseSetState::DiscardConfirmed
       || state==ResourceUseSetState::Reset
       || state==ResourceUseSetState::Retired)
        return false;

    return ActiveUseCountLocked()>0u || LiveSubmitCountLocked()>0u;
}

bool ResourceUseSet::HasBoundSubmission(const ResourceLease &lease) const
{
    hgl::MutexLock lock(&state_lock);

    if(!lease.IsValid())
        return false;
    const uint32_t idx=lease.slot-1u;
    if(idx>=uint32_t(uses.GetCount()))
        return false;
    const Use &u=uses[int(idx)];
    if(!u.active || u.epoch!=lease.epoch)
        return false;
    return u.submit_count>0u;
}

bool ResourceUseSet::QueryUse(const ResourceIdentity &key,ResourceUsage &out_usage,uint32_t &out_closure) const
{
    hgl::MutexLock lock(&state_lock);
    const int idx=FindUseLocked(key);
    if(idx<0)
        return false;
    out_usage  =uses[idx].usage;
    out_closure=uses[idx].closure_count;
    return true;
}

void ResourceUseSet::BuildReportLocked(ResourceUseSetReport &out) const
{
    out.label           =label;
    out.state           =state;
    out.owner_id        =owner.id;
    out.owner_generation=owner.generation;
    out.resubmittable   =resubmittable;

    out.uses_active     =ActiveUseCountLocked();
    out.uses_acquired   =stat_acquired;
    out.uses_rejected   =stat_rejected;
    out.uses_blocked    =stat_blocked;
    out.uses_released   =stat_released;
    out.deps_recorded   =stat_deps;
    out.closure_max     =stat_closure_max;
    out.submits_bound   =stat_bound;
    out.submits_live    =LiveSubmitCountLocked();
    out.submits_blocked =stat_submit_blocked;
    out.secondary_uses  =stat_secondary_uses;

    uint32_t proven=0u,links=0u,execs=0u,unproven=0u;
    for(uint32_t i=0u;i<kResourceUseSetMaxSubmits;++i)
        if(submits[i].proven)
            ++proven;
    for(uint32_t i=0u;i<kResourceUseSetMaxSecondary;++i)
    {
        if(!secondary[i].active)
            continue;
        ++links;
        execs+=secondary[i].exec_count;
    }
    const int active_count=active_slots.GetCount();
    for(int i=0;i<active_count;++i)
        if(uses[int(active_slots[i])].unproven)
            ++unproven;

    out.submits_proven =proven;
    out.secondary_links=links;
    out.secondary_execs=execs;
    out.uses_unproven  =unproven;

    out.requests             =stat_requests;
    out.uses_added           =stat_added;
    out.hold_reused          =stat_hold_reused;
    out.rejected_cycle       =stat_rejected_cycle;
    out.rejected_closed      =stat_rejected_closed;
    out.rejected_state       =stat_rejected_state;
    out.rejected_invalid     =stat_rejected_invalid;
    out.rejected_conflict    =stat_rejected_conflict;
    out.blocked_capacity     =stat_blocked_capacity;
    out.blocked_alloc        =stat_blocked_alloc;
    out.index_register_calls =stat_index_calls;
    out.index_register_failed=stat_index_failed;
    out.rollbacks            =stat_rollbacks;
    out.peak_active          =stat_peak_active;
    out.external_failures    =stat_external_failures;
    out.external_required    =stat_external_required;
    out.external_disabled    =stat_external_disabled;
}

void ResourceUseSet::GetReport(ResourceUseSetReport &out) const
{
    hgl::MutexLock lock(&state_lock);
    BuildReportLocked(out);
}

void ResourceUseSet::AppendReportLine(AnsiString &out) const
{
    ResourceUseSetReport rep;
    GetReport(rep);
    out=out+rep.ToString()+AnsiString("\n");
}

/* ── 共享证据组（R3 rh3-evidence-reserve）───────────────────────────────── */

UseSetSubmitGroup::UseSetSubmitGroup()
    : set_count(0u), tx_count(0u), prepared(false), settled(false)
{
    Clear();
}

void UseSetSubmitGroup::Clear()
{
    for(uint32_t i=0u;i<kResourceUseSetMaxGroup;++i)
    {
        sets[i]=nullptr;
        reservations[i].Clear();
        transactions[i]=nullptr;
        tx_reservations[i].Clear();
    }
    set_count=0u;
    tx_count=0u;
    prepared=false;
    settled=false;
}

void UseSetSubmitGroup::RollbackLocked(const char *reason)
{
    // 全有或全无：任何一步失败都必须把已经预留的集合与事务退回原状态，
    // 否则会在驱动从未被触碰的情况下留下永久悬挂的预留。
    for(uint32_t i=0u;i<set_count;++i)
        if(sets[i] && reservations[i].IsValid())
            sets[i]->CancelSubmitShared(reservations[i],reason,false);

    for(uint32_t j=0u;j<tx_count;++j)
        if(transactions[j] && tx_reservations[j].IsValid())
            transactions[j]->CancelReservation(tx_reservations[j],reason);

    Clear();
}

FrameDiag UseSetSubmitGroup::Prepare(ResourceUseSet *const *in_sets,uint32_t in_count)
{
    Clear();

    if(in_count==0u)
        return FrameDiag{};                 // 无参与方：不预留，驱动路径照常

    if(in_sets==nullptr)
        return FrameDiag{FrameSubmitStatus::Rejected,"null-use-set-array",0u};

    if(in_count>kResourceUseSetMaxGroup)
    {
        // 定长组容量不足属于硬阻塞，且必须发生在驱动调用之前。
        LogErrorF("共享证据组容量不足:count={} max={}",in_count,kResourceUseSetMaxGroup);
        return FrameDiag{FrameSubmitStatus::Blocked,"group-capacity-exhausted",0u};
    }

    for(uint32_t i=0u;i<in_count;++i)
    {
        ResourceUseSet *s=in_sets[i];
        if(s==nullptr)
        {
            RollbackLocked("null-use-set");
            return FrameDiag{FrameSubmitStatus::Rejected,"null-use-set",0u};
        }
        for(uint32_t k=0u;k<i;++k)
        {
            if(sets[k]==s)
            {
                RollbackLocked("duplicate-use-set");
                return FrameDiag{FrameSubmitStatus::Rejected,"duplicate-use-set",0u};
            }
        }

        UseSetReservation r;
        const FrameDiag d=s->PrepareSubmitShared(r,false);
        if(!d.Ok())
        {
            RollbackLocked(d.reason);
            return d;
        }
        sets[i]=s;
        reservations[i]=r;
        set_count=i+1u;

        // 事务去重：一次驱动提交对每个帧事务只预留一次。
        FrameSubmission *t=s->GetTransaction();
        if(t)
        {
            bool seen=false;
            for(uint32_t j=0u;j<tx_count;++j)
                if(transactions[j]==t){ seen=true; break; }

            if(!seen)
            {
                if(tx_count>=kResourceUseSetMaxGroup)
                {
                    RollbackLocked("group-transaction-capacity");
                    return FrameDiag{FrameSubmitStatus::Blocked,"group-transaction-capacity",0u};
                }
                SubmitReservation tr;
                const FrameDiag td=t->PrepareSubmit(tr);
                if(!td.Ok())
                {
                    RollbackLocked(td.reason);
                    return td;
                }
                transactions[tx_count]=t;
                tx_reservations[tx_count]=tr;
                ++tx_count;
            }
        }
    }

    prepared=true;
    return FrameDiag{};
}

void UseSetSubmitGroup::Commit(const GpuSubmissionToken &token)
{
    if(!prepared || settled)
        return;
    settled=true;

    if(!token.IsValid())
    {
        // 驱动已成功却拿不到有效凭据：不可判定，绝不假装未提交。
        LogErrorF("共享证据组收到无效 token:sets={}",set_count);
        for(uint32_t j=0u;j<tx_count;++j)
            if(transactions[j]) transactions[j]->MarkSubmitUnknown("group-invalid-token");
        for(uint32_t i=0u;i<set_count;++i)
            if(sets[i]) sets[i]->MarkSubmitUnknown("group-invalid-token");
        Clear();
        return;
    }

    // 零分配：事务与集合的槽位都已在驱动前预留完毕。
    for(uint32_t j=0u;j<tx_count;++j)
        if(transactions[j])
            transactions[j]->CommitSubmitted(tx_reservations[j],token);

    for(uint32_t i=0u;i<set_count;++i)
        if(sets[i])
            sets[i]->CommitSubmitShared(reservations[i],token,false);

    Clear();
}

void UseSetSubmitGroup::Cancel(const char *reason)
{
    if(!prepared || settled)
        return;
    settled=true;

    if(reason==nullptr) reason="unspecified";

    for(uint32_t i=0u;i<set_count;++i)
        if(sets[i]) sets[i]->CancelSubmitShared(reservations[i],reason,false);
    for(uint32_t j=0u;j<tx_count;++j)
        if(transactions[j]) transactions[j]->CancelReservation(tx_reservations[j],reason);

    Clear();
}

void UseSetSubmitGroup::MarkUnknown(const char *reason)
{
    if(!prepared || settled)
        return;
    settled=true;

    if(reason==nullptr) reason="unspecified";

    for(uint32_t j=0u;j<tx_count;++j)
        if(transactions[j]) transactions[j]->MarkSubmitUnknown(reason);
    for(uint32_t i=0u;i<set_count;++i)
        if(sets[i]) sets[i]->MarkSubmitUnknown(reason);

    Clear();
}

uint32_t UseSetSubmitGroup::GetCount() const { return set_count; }
uint32_t UseSetSubmitGroup::GetTransactionCount() const { return tx_count; }
bool UseSetSubmitGroup::IsPrepared() const { return prepared && !settled; }

}//namespace hgl::vulkan
