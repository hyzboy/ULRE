#include<hgl/log/LogModules.h>
#include<hgl/vk/VKMultiFrameRenderTarget.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/Queue.h>
#include<hgl/vk/VkContractAliases.h>
#include<hgl/type/String.h>

namespace hgl::vk{

MultiFrameRenderTarget::MultiFrameRenderTarget(Device *dev,const VkExtent2D &ext,const uint32_t frames)
    : IRenderTarget(dev,ext)
    , slot_count(frames)
{
}

MultiFrameRenderTarget::~MultiFrameRenderTarget()
{
    // 派生类析构负责先排空/收敛；若仍有未收敛事务，TxDestroy 会按契约隔离并报告审计。
    TxDestroy();
}

CommandOwner MultiFrameRenderTarget::TxOwner()
{
    if(tx_owner_id==0u)
        tx_owner_id = TxAuditNextOwnerId();

    CommandOwner owner;
    owner.id         = tx_owner_id;
    owner.generation = tx_owner_gen;
    return owner;
}

bool MultiFrameRenderTarget::TxEnsure()
{
    if(txs && tx_slot_cap==slot_count)
        return true;

    TxDestroy();

    if(slot_count==0u)
        return false;

    txs = new FrameSubmission[slot_count];
    tx_slot_cap = slot_count;
    TxAuditAddLive(static_cast<int64_t>(slot_count));

    if(tx_owner_id==0u)
        tx_owner_id = TxAuditNextOwnerId();

    // 重建数组即换代：上一代 CommandOwner 不再能确认丢弃（防 ABA）
    ++tx_owner_gen;
    return true;
}

bool MultiFrameRenderTarget::TxRetireActiveRefs(FrameSubmission &tx,const char *why)
{
    for(int i=0;i<static_cast<int>(kFrameSubmissionMaxRefs);++i)
    {
        const FrameSubmission::ResourceRef *ref = tx.PeekSlot(i);
        if(!ref || !ref->active)
            continue;

        const ResourceIdentity key = ref->key;

        const FrameDiag bd = tx.BeginRetire(key);
        if(!bd.Ok())
        {
            MLogError(Vulkan, "[%s] TxRetireActiveRefs BeginRetire 失败 domain=%llu kind=%u idx=%u gen=%u "
                     "status=%s reason=%s (%s)",
                     GetTxLogTag(),
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),key.Generation(),
                     FrameSubmitStatusName(bd.status),bd.reason,why);
            return false;
        }

        ResourceLease lease;
        lease.slot  = static_cast<uint32_t>(i)+1u;
        lease.epoch = ref->epoch;

        const RetireGateResult gate = tx.QueryRetireGate(lease);
        if(!gate.IsReady())
        {
            MLogError(Vulkan, "[%s] TxRetireActiveRefs 退休门未就绪 domain=%llu kind=%u idx=%u gen=%u "
                     "gate=%s reason=%s pending_deps=%u bound=%u first_serial=%llu (%s)",
                     GetTxLogTag(),
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),key.Generation(),
                     RetireGateStatusName(gate.status),gate.reason,gate.pending_deps,gate.bound_count,
                     (unsigned long long)gate.first_pending_serial,why);
            return false;
        }

        const FrameDiag cd = tx.ConfirmPayloadReleased(key);
        if(!cd.Ok())
        {
            MLogError(Vulkan, "[%s] TxRetireActiveRefs ConfirmPayloadReleased 失败 domain=%llu kind=%u idx=%u gen=%u "
                     "status=%s reason=%s (%s)",
                     GetTxLogTag(),
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),key.Generation(),
                     FrameSubmitStatusName(cd.status),cd.reason,why);
            return false;
        }

        TxAuditAddRefs(-1);
    }

    return tx.GetActiveRefCount()==0u;
}

bool MultiFrameRenderTarget::TxProveSubmitted(const uint32_t slot,const char *why)
{
    if(!txs || slot>=tx_slot_cap)
        return false;

    FrameSubmission &tx = txs[slot];
    const Queue *queue = GetFrameQueue(slot);
    const uint64_t qid = queue ? queue->GetInstanceId() : 0u;

    if(qid==0u)
    {
        MLogError(Vulkan, "[%s] 槽缺少队列,无法证明完成 slot=%u (%s)",GetTxLogTag(),slot,why);
        return false;
    }

    hgl::ValueArray<DependencySnapshot> deps;
    const int dep_count = tx.CollectDependencies(deps);

    for(int i=0;i<dep_count;++i)
    {
        if(deps[i].queue_instance!=qid)
        {
            MLogError(Vulkan, "[%s] 存在外来队列依赖 slot=%u dep_queue=%llu 本槽队列=%llu serial=%llu ⇒ 无法证明 (%s)",
                     GetTxLogTag(),slot,
                     (unsigned long long)deps[i].queue_instance,(unsigned long long)qid,
                     (unsigned long long)deps[i].token.submit_serial,why);
            return false;
        }

        const FrameDiag rd = tx.ReportCompletion(qid,deps[i].token.submit_serial,
                                                 DependencyCompletion::Complete);
        if(!rd.Ok())
        {
            MLogError(Vulkan, "[%s] ReportCompletion 被拒 slot=%u serial=%llu status=%s reason=%s",
                     GetTxLogTag(),slot,(unsigned long long)deps[i].token.submit_serial,
                     FrameSubmitStatusName(rd.status),rd.reason);
            return false;
        }
    }

    return TxRetireActiveRefs(tx,why);
}

bool MultiFrameRenderTarget::TxConvergeForReuse(const uint32_t slot)
{
    if(!txs || slot>=tx_slot_cap)
        return false;

    FrameSubmission &tx = txs[slot];
    const FrameSubmissionState st = tx.GetState();

    if(st==FrameSubmissionState::Invalid)
        return true;

    if(st==FrameSubmissionState::Retired || st==FrameSubmissionState::DiscardConfirmed)
        return true;

    if(tx.IsFrozen())
    {
        AnsiString line;
        tx.AppendReportLine(line);
        MLogError(Vulkan, "[%s] BeginRender 事务冻结⇒硬阻塞该槽 slot=%u state=%s reason=%s | %s",
                 GetTxLogTag(),slot,FrameSubmissionStateName(st),tx.GetLastDiag().reason,line.c_str());
        return false;
    }

    if(st==FrameSubmissionState::Quarantined)
    {
        AnsiString line;
        tx.AppendReportLine(line);
        MLogError(Vulkan, "[%s] BeginRender 事务已隔离⇒硬阻塞该槽 slot=%u | %s",
                 GetTxLogTag(),slot,line.c_str());
        return false;
    }

    if(st==FrameSubmissionState::Submitted)
    {
        if(!TxProveSubmitted(slot,"slot-reuse"))
        {
            AnsiString line;
            tx.AppendReportLine(line);
            MLogError(Vulkan, "[%s] BeginRender 引用未能退休⇒硬阻塞该槽 slot=%u | %s",
                     GetTxLogTag(),slot,line.c_str());
            return false;
        }

        const Queue *queue = GetFrameQueue(slot);
        const uint64_t qid = queue ? queue->GetInstanceId() : 0u;

        hgl::ValueArray<DependencySnapshot> deps;
        tx.CollectDependencies(deps);

        if(!TxConvergeUseSetForReuse(slot,qid,deps,"slot-reuse"))
            return false;

        return true;
    }

    // Open / Recording / Recorded / SubmitPrepared / DiscardPending：命令确定未提交
    // ⇒ 走丢弃协议。确认延到 vkBeginCommandBuffer 成功之后。
    if(st==FrameSubmissionState::DiscardPending)
        return true;

    const FrameDiag dd = tx.RequestDiscard("slot-reuse-unsubmitted");
    if(!dd.Ok())
    {
        MLogError(Vulkan, "[%s] BeginRender RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                 GetTxLogTag(),slot,FrameSubmissionStateName(st),
                 FrameSubmitStatusName(dd.status),dd.reason);
        return false;
    }

    if(dd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(1);
    return true;
}

void MultiFrameRenderTarget::TxOpenFrame(const uint32_t slot,const char *label,
                                         const ResourceIdentity *keys,
                                         const ResourceUsage *usages,
                                         const uint32_t count)
{
    if(!txs || slot>=tx_slot_cap)
        return;

    FrameSubmission &tx = txs[slot];
    const CommandOwner owner = TxOwner();

    ++tx_frame_serial;
    tx_frame_refs = 0u;

    if(!tx.Open(tx_frame_serial,0u,kFrameSubmissionDefaultMaxRefs,label))
    {
        MLogError(Vulkan, "[%s] TxOpen 失败 slot=%u state=%s frame=%llu",
                 GetTxLogTag(),slot,FrameSubmissionStateName(tx.GetState()),
                 (unsigned long long)tx_frame_serial);
        return;
    }

    tx.MarkRecording();

    uint32_t expect = 0u;
    uint32_t acquired = 0u;

    for(uint32_t i=0;i<count;++i)
    {
        if(!IsUsableResourceIdentity(keys[i]))
            continue;

        ++expect;

        ResourceLease lease;
        const FrameDiag ad = tx.AcquireResource(keys[i],owner,usages[i],lease);
        if(ad.Ok())
        {
            ++acquired;
            if(ad.status==FrameSubmitStatus::Ok)
                TxAuditAddRefs(1);
        }
        else
        {
            MLogWarning(Vulkan, "[%s] TxOpen 附件引用被拒 slot=%u index=%u status=%s reason=%s",
                       GetTxLogTag(),slot,i,FrameSubmitStatusName(ad.status),ad.reason);
        }
    }

    tx_frame_refs = expect;

    if(acquired==0u && expect>0u)
    {
        MLogError(Vulkan, "[%s] TxOpen 附件引用全部未取得 slot=%u expect=%u frame=%llu ⇒ 本帧将被阻塞",
                 GetTxLogTag(),slot,expect,(unsigned long long)tx_frame_serial);
    }
}

void MultiFrameRenderTarget::TxConfirmPendingDiscard(const uint32_t slot)
{
    if(!txs || slot>=tx_slot_cap)
        return;

    FrameSubmission &tx = txs[slot];
    if(tx.GetState()!=FrameSubmissionState::DiscardPending)
        return;

    const FrameDiag cd = tx.ConfirmDiscard(TxOwner(),"cmdbuf-reset");
    if(!cd.Ok())
    {
        MLogError(Vulkan, "[%s] TxConfirmPendingDiscard 失败 slot=%u status=%s reason=%s",
                 GetTxLogTag(),slot,FrameSubmitStatusName(cd.status),cd.reason);
        return;
    }

    if(cd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(-1);
    if(cd.identity>0u)
        TxAuditAddRefs(-static_cast<int64_t>(cd.identity));
}

void MultiFrameRenderTarget::TxMarkEnd(const uint32_t slot,const bool ended,const char *why)
{
    if(!txs || slot>=tx_slot_cap)
        return;

    FrameSubmission &tx = txs[slot];

    if(ended)
    {
        const FrameDiag md = tx.MarkRecorded(TxOwner());
        if(!md.Ok())
        {
            MLogError(Vulkan, "[%s] TxMarkEnd MarkRecorded 失败 slot=%u state=%s status=%s reason=%s",
                     GetTxLogTag(),slot,FrameSubmissionStateName(tx.GetState()),
                     FrameSubmitStatusName(md.status),md.reason);
        }
        return;
    }

    const FrameDiag dd = tx.RequestDiscard(why?why:"end-failed");
    if(dd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(1);
    else if(dd.status!=FrameSubmitStatus::Already)
    {
        MLogError(Vulkan, "[%s] TxMarkEnd RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                 GetTxLogTag(),slot,FrameSubmissionStateName(tx.GetState()),
                 FrameSubmitStatusName(dd.status),dd.reason);
    }
}

void MultiFrameRenderTarget::TxRetireSubmittedSlots(const char *why)
{
    if(!txs)
        return;

    for(uint32_t slot=0;slot<tx_slot_cap;++slot)
    {
        if(txs[slot].GetState()!=FrameSubmissionState::Submitted)
            continue;

        if(!TxProveSubmitted(slot,why))
        {
            AnsiString line;
            txs[slot].AppendReportLine(line);
            MLogWarning(Vulkan, "[%s] 排空后仍未退休 slot=%u（下次复用该槽时重试）| %s",
                       GetTxLogTag(),slot,line.c_str());
        }
    }
}

void MultiFrameRenderTarget::TxRetireAll(const char *proof)
{
    if(!txs)
        return;

    const char *why = proof ? proof : "device-idle";

    for(uint32_t slot=0;slot<tx_slot_cap;++slot)
    {
        FrameSubmission &tx = txs[slot];
        const FrameSubmissionState st = tx.GetState();

        if(st==FrameSubmissionState::Invalid || st==FrameSubmissionState::Retired ||
           st==FrameSubmissionState::DiscardConfirmed)
            continue;

        if(tx.IsFrozen() || st==FrameSubmissionState::Quarantined)
        {
            AnsiString line;
            tx.AppendReportLine(line);
            MLogError(Vulkan, "[%s] 事务无法收敛（冻结/隔离）slot=%u state=%s | %s",
                     GetTxLogTag(),slot,FrameSubmissionStateName(st),line.c_str());
            continue;
        }

        if(st==FrameSubmissionState::Submitted)
        {
            const Queue *queue = GetFrameQueue(slot);
            const uint64_t qid = queue ? queue->GetInstanceId() : 0u;
            bool proven = true;

            hgl::ValueArray<DependencySnapshot> deps;
            const int dep_count = tx.CollectDependencies(deps);

            for(int i=0;proven && i<dep_count;++i)
            {
                if(deps[i].queue_instance!=qid)
                {
                    MLogError(Vulkan, "[%s] 存在外来队列依赖 slot=%u dep_queue=%llu (%s)",
                             GetTxLogTag(),slot,
                             (unsigned long long)deps[i].queue_instance,why);
                    proven = false;
                    break;
                }

                proven = tx.ReportCompletion(qid,deps[i].token.submit_serial,
                                             DependencyCompletion::Complete).Ok();
            }

            if(proven)
                proven = TxConvergeUseSetForRetireAll(slot,qid,deps,why);

            if(proven)
                proven = TxRetireActiveRefs(tx,why);

            if(!proven)
            {
                AnsiString line;
                tx.AppendReportLine(line);
                MLogError(Vulkan, "[%s] 事务引用未退休 slot=%u | %s",
                         GetTxLogTag(),slot,line.c_str());
            }
            continue;
        }

        const FrameDiag dd = tx.RequestDiscard("rt-retire-unsubmitted");
        if(!dd.Ok())
        {
            MLogError(Vulkan, "[%s] RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                     GetTxLogTag(),slot,FrameSubmissionStateName(tx.GetState()),
                     FrameSubmitStatusName(dd.status),dd.reason);
            continue;
        }

        const FrameDiag cd = tx.ConfirmDiscard(TxOwner(),"rt-retire");
        if(!cd.Ok())
        {
            MLogError(Vulkan, "[%s] ConfirmDiscard 失败 slot=%u status=%s reason=%s",
                     GetTxLogTag(),slot,FrameSubmitStatusName(cd.status),cd.reason);
            continue;
        }

        if(cd.status==FrameSubmitStatus::Ok)
            TxAuditAddDiscards(-1);
        if(cd.identity>0u)
            TxAuditAddRefs(-static_cast<int64_t>(cd.identity));
    }
}

void MultiFrameRenderTarget::TxDestroy()
{
    if(!txs)
        return;

    int64_t residual = 0;

    for(uint32_t slot=0;slot<tx_slot_cap;++slot)
    {
        FrameSubmission &tx = txs[slot];

        residual += static_cast<int64_t>(tx.GetActiveRefCount());

        if(tx.GetState()==FrameSubmissionState::DiscardPending)
            TxAuditAddDiscards(-1);

        tx.Close();
    }

    if(residual>0)
        TxAuditAddRefs(-residual);

    delete[] txs;
    txs = nullptr;
    TxAuditAddLive(-static_cast<int64_t>(tx_slot_cap));
    tx_slot_cap = 0;
}

}//namespace hgl::vk
