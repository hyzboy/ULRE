#include<hgl/vk/VKRenderTargetData.h>
#include<hgl/vk/VKRenderTarget.h>     // MakeAttachmentResourceIdentity：事务与用途共用的附件身份
#include<hgl/vk/Device.h>
#include<hgl/vk/VKSemaphore.h>
#include<hgl/vk/VKFramebuffer.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/Queue.h>
#include<hgl/vk/CommandBuffer.h>
#include<hgl/vk/VKSubmissionTracker.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/vk/DebugSnapshotGPU.h>
#endif
#include<hgl/log/Log.h>
#include<hgl/vk/VkContractAliases.h>

namespace hgl::vk{

/* ── R3-C/R3-D：帧提交事务的进程级审计计数 ─────────────────────────────────
 *
 * 契约 §4.4 的「关闭时 resource_refs==0」门需要一个在关停时刻可读的数，而
 * DeviceCloseReport 是设备级汇总，拿不到存活的 RenderTargetData（见 R0 交接
 * R3-C 侦察结论）。因此维护原子计数：取得租约 +1，退休/丢弃确认时按实际释放数
 * -N，事务销毁时把残余一并扣掉并记入日志。正常关停路径（先 TxRetireAll 再
 * TxDestroy）应收敛到 0；不为 0 即说明仍有 GPU 资源被未证明的提交持有，属审计
 * 红线，由关闭报告暴露。
 *
 * R3-D：计数与取号搬到 VKFrameSubmission.cpp，离屏与交换链走同一口径，
 * 否则「离屏归零」会掩盖交换链侧未收敛的事务。以下三个静态接口保留为
 * 关闭报告的旧入口（VKDevice.cpp 调用点不变）。
 */
int64_t RenderTargetData::GetAuditResourceRefs()     { return TxAuditRefs(); }
int64_t RenderTargetData::GetAuditPendingDiscards()  { return TxAuditDiscards(); }
int64_t RenderTargetData::GetAuditLiveTransactions() { return TxAuditLive(); }

// 附件身份规则已上移到 VKRenderTarget.h 的 MakeAttachmentResourceIdentity：
// 事务引用与命令单元用途集合必须用同一套附件键（rh6-shadow）。

bool RenderTargetData::Submit(const SemaphoreSubmit *extra_waits,const uint32_t extra_wait_count,
                              GpuSubmissionToken *out_token)
{
    // R3-C：bool 语义 = 「已提交」。区分「确定未提交 / 可能已发出」的调用方改用 SubmitDetailed。
    return SubmitDetailed(extra_waits,extra_wait_count,out_token).IsSubmitted();
}

SubmitResult RenderTargetData::SubmitDetailed(const SemaphoreSubmit *extra_waits,
                                              const uint32_t extra_wait_count,
                                              GpuSubmissionToken *out_token)
{
    Queue *    queue   = GetQueue();
    RenderCmdBuffer *cmd_buf = GetCmdBuffer();

    const uint64_t qid = queue ? queue->GetInstanceId() : 0u;

    if(!queue||!cmd_buf)
        return(SubmitResult::NotSubmitted(qid,"missing-queue-or-cmdbuf"));

    // Keep device-close submit admission across the entire outer FrameSubmission
    // transaction (PrepareSubmit -> queue->SubmitDetailed -> Commit/Cancel/MarkUnknown).
    const DeviceAttribute *dev_attr = device ? device->GetDevAttr() : queue->GetDevAttr();
    if(dev_attr && !dev_attr->BeginSubmitAdmission())
        return(SubmitResult::NotSubmitted(qid,"device-admissions-closed"));

    struct OuterSubmitAdmissionGuard
    {
        const DeviceAttribute *attr = nullptr;

        ~OuterSubmitAdmissionGuard()
        {
            if(attr)
                attr->EndSubmitAdmission();
        }
    } outer_admission_guard{dev_attr};

    // 等待列表：调用方给的额外等待（主导入方向：主帧车道、上传完成等）
    constexpr uint32_t MAX_WAITS = 16;
    SemaphoreSubmit waits[MAX_WAITS];
    uint32_t wait_count = 0;

    for(uint32_t i=0;i<extra_wait_count && wait_count<MAX_WAITS;i++)
        if(extra_waits[i].semaphore)
            waits[wait_count++] = extra_waits[i];

    // 信号：本 RT 的车道（timeline）——主帧提交会 await 本帧提交过的值（A1）。
    // timeline 允许「只 signal 无人等」，不存在二进制那种重复 signal 的非法状态。
    // R3-D：只**预览**信号值（硬阻塞/未提交时绝不消耗），成功后才 CommitLaneSignalValue。
    const uint64_t signal_value = PeekLaneSignalValue();
    SemaphoreSubmit signal_item = SemaphoreSubmit::Signal(lane, signal_value);

    // ── R3-C：先预留，再提交（契约 §4.6）────────────────────────────────
    // 预留被拒 ⇒ 直接返回，**不触碰** vkQueueSubmit*（A1 硬阻塞，不放行）。
    FrameSubmission *tx = (txs && slot_index<tx_slot_cap) ? &txs[slot_index] : nullptr;
    SubmitReservation  reservation;
    bool               reserved = false;

    if(tx)
    {
        const FrameDiag pd = tx->PrepareSubmit(reservation);
        if(pd.Ok())
        {
            reserved = true;
        }
        else if(pd.status==FrameSubmitStatus::Rejected && tx->GetActiveRefCount()==0u &&
                tx_frame_refs==0u)
        {
            // 无附件的离屏目标（既无颜色也无深度）：本帧没有任何可追踪的 GPU 资源，
            // 事务是空壳，退休门不存在「提前复用」的风险。照常提交，但
            // 不预留、不绑定 token（提交事实仍由 queue/tracker 记账）。
            // 注意 tx_frame_refs：有附件却引用全失败的帧不走这条出口，按下方硬阻塞处理。
            LogVerbose("[RenderTargetData] SubmitDetailed no attachment refs,submit without reservation slot=%u",
                       slot_index);
            reservation.Clear();
        }
        else
        {
            AnsiString line;
            tx->AppendReportLine(line);
            LogError("[RenderTargetData] SubmitDetailed 事务预留被拒⇒硬阻塞 slot=%u state=%s "
                     "status=%s reason=%s | %s",
                     slot_index,FrameSubmissionStateName(tx->GetState()),
                     FrameSubmitStatusName(pd.status),pd.reason,line.c_str());
            return(SubmitResult::NotSubmitted(qid,pd.reason));
        }
    }

    const SubmitResult res = queue->SubmitDetailed(cmd_buf,waits,wait_count,
                                                  lane ? &signal_item : nullptr,
                                                  lane ? 1u : 0u);

    if(submit_handoff_barrier_for_testing_)
        submit_handoff_barrier_for_testing_(submit_handoff_barrier_user_);

    if(res.IsSubmitted())
    {
        // R3-D：提交成功 ⇒ 车道值此刻才真正生效（timeline 信号已随本次提交发出）
        CommitLaneSignalValue(signal_value);

        if(out_token)
            *out_token = res.token;
    }

    if(tx)
    {
        if(res.IsSubmitted())
        {
            if(reserved)
            {
                // 既成事实：token 必须来自本次调用（禁双采样，§4.2）。此后 present/
                // 替换/resize 一律不可回退为「未提交」。
                tx->CommitSubmitted(reservation,res.token);

                // R4-pre-c：事务级消费者由提交点显式登记。`CommitSubmitted` 只为
                // `Present` 用量的引用累加 tx 级 consumers，而离屏 RT 是 Write/Read
                // ⇒ 活账本上长期 consumers=0，看不出「这一帧被哪个队列消费过」。
                // 这里补的是**已发生的事实**，不是新的同步决策：`FrameDiag::Ok()` 已把
                // 重复登记（Already）当成正常，只有冻结/容量耗尽才出声，且都不改写提交事实。
                const FrameDiag cd = tx->AddConsumer(res.token.queue_instance);
                if(!cd.Ok())
                {
                    LogWarning("[RenderTargetData] 消费者登记未生效 status=%s reason=%s"
                               "（仅记账，不回退提交事实）",
                               FrameSubmitStatusName(cd.status),cd.reason?cd.reason:"");
                }
            }
        }
        else if(res.IsDeterministicNotSubmitted())
        {
            // 确定性证据：驱动调用没发生 ⇒ 可以取消预留，事务留在 Recorded 等丢弃/重试。
            if(reserved)
                tx->CancelReservation(reservation,res.reason);
        }
        else
        {
            // Failed / Unknown：无法证明驱动未执行 ⇒ 冻结，绝不当作未提交（A6/A7）。
            // 设备丢失分支（MarkDeviceLost）在 R3-D/E 与关闭仲裁一起接。
            tx->MarkSubmitUnknown(res.reason);
            if(reserved)
                reservation.Clear();
        }
    }

    // P3：离屏/CSM 级联的真实独立提交——把本命令缓冲上录制的快照成员绑定到真实
    // 提交凭据（失败则成员显式失败）。无快照成员时零开销。
#if ULRE_ENABLE_DEBUG_BRIDGE
    const bool       ok = res.IsSubmitted();
    GpuSubmissionToken token = res.token;   // 未提交时为全零（无效凭据），OnSubmit 据此显式失败
    DebugSnapshotGPU::OnSubmit(cmd_buf, queue, ok, &token);
#endif

    return res;
}

/* ── R3-C：事务推进 ────────────────────────────────────────────────────── */

bool RenderTargetData::TxEnsure()
{
    if(txs && tx_slot_cap==slot_count)
        return(true);

    TxDestroy();

    if(slot_count==0)
        return(false);

    txs = new FrameSubmission[slot_count];
    tx_slot_cap = slot_count;
    TxAuditAddLive((int64_t)slot_count);

    if(tx_owner_id==0u)
        tx_owner_id = TxAuditNextOwnerId();   // 从 1 起号，0 表示「无」

    // 重建数组即换代：上一代的 CommandOwner 不再能确认丢弃（防 ABA）
    ++tx_owner_gen;
    return(true);
}

bool RenderTargetData::TxRetireActiveRefs(FrameSubmission &tx,const char *why)
{
    for(int i=0;i<(int)kFrameSubmissionMaxRefs;i++)
    {
        const FrameSubmission::ResourceRef *ref = tx.PeekSlot(i);
        if(!ref||!ref->active)
            continue;

        const ResourceIdentity key = ref->key;

        const FrameDiag bd = tx.BeginRetire(key);
        if(!bd.Ok())
        {
            LogError("[RenderTargetData] TxRetireActiveRefs BeginRetire 失败 domain=%llu kind=%u idx=%u gen=%u "
                     "status=%s reason=%s (%s)",
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),key.Generation(),
                     FrameSubmitStatusName(bd.status),bd.reason,why);
            return(false);
        }

        ResourceLease lease;
        lease.slot  = (uint32_t)i+1u;
        lease.epoch = ref->epoch;

        const RetireGateResult gate = tx.QueryRetireGate(lease);
        if(!gate.IsReady())
        {
            LogError("[RenderTargetData] TxRetireActiveRefs 退休门未就绪 domain=%llu kind=%u idx=%u gen=%u "
                     "gate=%s reason=%s pending_deps=%u bound=%u first_serial=%llu (%s)",
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),key.Generation(),
                     RetireGateStatusName(gate.status),gate.reason,gate.pending_deps,gate.bound_count,
                     (unsigned long long)gate.first_pending_serial,why);
            return(false);
        }

        const FrameDiag cd = tx.ConfirmPayloadReleased(key);
        if(!cd.Ok())
        {
            LogError("[RenderTargetData] TxRetireActiveRefs ConfirmPayloadReleased 失败 domain=%llu kind=%u idx=%u "
                     "status=%s reason=%s (%s)",
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),FrameSubmitStatusName(cd.status),cd.reason,why);
            return(false);
        }

        TxAuditAddRefs(-1);
    }

    return(tx.GetActiveRefCount()==0u);
}

bool RenderTargetData::TxConvergeUseSet(uint32_t slot,uint64_t qid,
                                       const hgl::ValueArray<DependencySnapshot> &deps,
                                       const char *why)
{
    RenderCmdBuffer *cmd = (cmd_bufs && slot<slot_count) ? cmd_bufs[slot] : nullptr;
    if(!cmd)
        return(true);               // 没有命令单元就没有用途集合，无需收敛

    ResourceUseSet &us = cmd->GetUseSet();

    ResourceUseSetReport rep;
    us.GetReport(rep);

    // 没有在飞提交 ⇒ 无需回报。三种情形都落在这里：从未接入用途的路径（零行为变化）、
    // 提交已被证明完成、以及所有者已确认 reset/丢弃导致提交历史被清空。最后一种若仍按
    // 事务凭据硬回报，会得到 unknown-submission 并把 BeginRender 永久挡死 —— 那不是
    // fail-closed，是误锁。真正的 fail-closed 由下面的「回报被拒」与「仍有在飞」承担。
    if(rep.submits_live==0u)
        return(true);

    if(qid==0u)
    {
        LogError("[RenderTargetData] 用途收敛缺少队列身份 slot=%u (%s)",slot,why);
        return(false);
    }

    const int dep_count = deps.GetCount();
    for(int i=0;i<dep_count;i++)
    {
        const FrameDiag rd = us.ReportCompletion(qid,deps[i].token.submit_serial,
                                                 DependencyCompletion::Complete);
        if(!rd.Ok())
        {
            LogError("[RenderTargetData] 用途完成回报被拒 slot=%u serial=%llu status=%s reason=%s (%s)",
                     slot,(unsigned long long)deps[i].token.submit_serial,
                     FrameSubmitStatusName(rd.status),rd.reason,why);
            return(false);
        }
    }

    // 事务已证明完成，用途集合却还挂着未证明的提交 ⇒ 两套账不一致，不能当作收敛。
    us.GetReport(rep);
    if(rep.submits_live>0u)
    {
        LogError("[RenderTargetData] 用途仍有未证明提交 slot=%u live=%u deps=%d (%s)",
                 slot,rep.submits_live,dep_count,why);
        return(false);
    }

    return(true);
}

bool RenderTargetData::TxConvergeForReuse(uint32_t slot)
{
    if(!txs||slot>=tx_slot_cap)
        return(false);

    FrameSubmission &tx = txs[slot];
    const FrameSubmissionState st = tx.GetState();

    if(st==FrameSubmissionState::Invalid)
        return(true);            // 该槽尚未使用过（首帧）

    if(st==FrameSubmissionState::Retired||st==FrameSubmissionState::DiscardConfirmed)
        return(true);            // 已收敛，可直接重开

    if(tx.IsFrozen())
    {
        // 冻结只能来自 Unknown/DeviceLost/未收敛关闭：引用永不退休 ⇒ 本槽必须硬阻塞，
        // 否则会在 GPU 仍可能触碰的附件上重录。恢复路径 = 重建 RT（Clear+recreate）；
        // 设备丢失场景由 R3-D/E 的关闭仲裁处理。
        AnsiString line;
        tx.AppendReportLine(line);
        LogError("[RenderTargetData] BeginRender 事务冻结⇒硬阻塞该槽 slot=%u state=%s reason=%s | %s",
                 slot,FrameSubmissionStateName(st),tx.GetLastDiag().reason,line.c_str());
        return(false);
    }

    if(st==FrameSubmissionState::Quarantined)
    {
        AnsiString line;
        tx.AppendReportLine(line);
        LogError("[RenderTargetData] BeginRender 事务已隔离⇒硬阻塞该槽 slot=%u | %s",slot,line.c_str());
        return(false);
    }

    if(st==FrameSubmissionState::Submitted)
    {
        // 完成证明：本槽的 queue 只有一个 fence 槽位，BeginRender 之前刚等过它自己的
        // fence（WaitLastSubmitFence ⇒ 经 SubmissionTracker 的 fence 等待，非裸等待）。
        // 该 fence 对应本槽**最近**一次提交，而同一 queue 上的提交序号单调递增、
        // 且串行执行 ⇒ 更早的依赖同样已完成。（跨队列消费者属于 R3-D。）
        const Queue *queue = queues ? queues[slot] : nullptr;
        const uint64_t      qid  = queue ? queue->GetInstanceId() : 0u;

        if(qid==0u)
        {
            LogError("[RenderTargetData] BeginRender 槽缺少队列,无法证明完成 slot=%u",slot);
            return(false);
        }

        hgl::ValueArray<DependencySnapshot> deps;
        const int dep_count = tx.CollectDependencies(deps);

        for(int i=0;i<dep_count;i++)
        {
            if(deps[i].queue_instance!=qid)
            {
                LogError("[RenderTargetData] BeginRender 存在外来队列依赖 slot=%u dep_queue=%llu "
                         "本槽队列=%llu serial=%u ⇒ 本批无法证明,硬阻塞",
                         slot,(unsigned long long)deps[i].queue_instance,(unsigned long long)qid,
                         (uint32_t)deps[i].token.submit_serial);
                return(false);
            }

            const FrameDiag rd = tx.ReportCompletion(qid,deps[i].token.submit_serial,
                                                     DependencyCompletion::Complete);
            if(!rd.Ok())
            {
                LogError("[RenderTargetData] BeginRender ReportCompletion 被拒 slot=%u serial=%llu "
                         "status=%s reason=%s",
                         slot,(unsigned long long)deps[i].token.submit_serial,
                         FrameSubmitStatusName(rd.status),rd.reason);
                return(false);
            }
        }

        if(!TxConvergeUseSet(slot,qid,deps,"slot-reuse"))
            return(false);

        if(!TxRetireActiveRefs(tx,"slot-reuse"))
        {
            AnsiString line;
            tx.AppendReportLine(line);
            LogError("[RenderTargetData] BeginRender 引用未能退休⇒硬阻塞该槽 slot=%u | %s",slot,line.c_str());
            return(false);
        }

        return(true);
    }

    // Open / Recording / Recorded / SubmitPrepared / DiscardPending：命令确定未提交
    // ⇒ 走丢弃协议（§4.6）。确认延到「本槽 vkBeginCommandBuffer 成功」之后：重置命令
    // 缓冲就是「命令已丢弃」的证据，之前确认等于凭空销账。
    if(st==FrameSubmissionState::DiscardPending)
        return(true);            // 已请求，等重置证据

    const FrameDiag dd = tx.RequestDiscard("slot-reuse-unsubmitted");
    if(!dd.Ok())
    {
        LogError("[RenderTargetData] BeginRender RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                 slot,FrameSubmissionStateName(st),FrameSubmitStatusName(dd.status),dd.reason);
        return(false);
    }

    if(dd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(1);              // Already（已在排队）不重复计数
    return(true);
}

void RenderTargetData::TxConfirmPendingDiscard(uint32_t slot)
{
    if(!txs||slot>=tx_slot_cap)
        return;

    FrameSubmission &tx = txs[slot];
    if(tx.GetState()!=FrameSubmissionState::DiscardPending)
        return;

    // 依据：vkBeginCommandBuffer 成功 ⇒ 该命令缓冲此前的录制内容已被重置且从未提交
    //（RenderCmdBuffer::Begin 只在 vkBeginCommandBuffer 成功时置 cmd_begin）。
    const FrameDiag cd = tx.ConfirmDiscard(TxOwner(),"cmdbuf-reset");
    if(!cd.Ok())
    {
        LogError("[RenderTargetData] TxConfirmPendingDiscard 失败 slot=%u status=%s reason=%s",
                 slot,FrameSubmitStatusName(cd.status),cd.reason);
        return;
    }

    if(cd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(-1);              // 只有本次真正完成确认才计数
    if(cd.identity>0u)
        TxAuditAddRefs(-(int64_t)cd.identity);   // diag.identity = 本次释放的引用数
}

void RenderTargetData::TxOpen(uint32_t slot)
{
    if(!txs||slot>=tx_slot_cap)
        return;

    FrameSubmission &tx  = txs[slot];
    const CommandOwner   owner = TxOwner();

    ++tx_frame_serial;

    // world_id 暂用 0：离屏目标与 world 的归属关系在 R3-D 由 WorldRenderRunner 传入。
    tx_frame_refs = 0u;
    if(!tx.Open(tx_frame_serial,0u,kFrameSubmissionDefaultMaxRefs,"offscreen-rt"))
    {
        LogError("[RenderTargetData] TxOpen 失败 slot=%u state=%s frame=%llu",
                 slot,FrameSubmissionStateName(tx.GetState()),(unsigned long long)tx_frame_serial);
        return;
    }

    tx.MarkRecording();

    // 每个附件登记一次 Write 租约（Write/Snapshot/Present 互斥，同键第二次 Write 会被拒）。
    // PerFrame 附件模式下只登记本提交槽实际使用的那一组附件。
    Texture2D *current_depth = GetDepthTexture();
    const uint32_t expect = color_count + (current_depth?1u:0u);
    uint32_t       acquired = 0u;

    // 「本帧本应持有几个附件」必须被记住：SubmitDetailed 只能对**本来就没有附件**的
    // 空事务放行（无预留提交）。若附件存在却引用未取得，事务里 active==0 只是失败的
    // 结果，绝不能被当成空帧放过 ⇒ 必须硬阻塞。
    tx_frame_refs = expect;

    if(color_textures)
    {
        for(uint32_t i=0;i<color_count;i++)
        {
            Texture2D *color_texture = GetColorTextureAt(GetAttachmentFrameIndex(),i);
            if(!color_texture)
                continue;

            ResourceLease lease;
            const FrameDiag ad = tx.AcquireResource(MakeAttachmentResourceIdentity(color_texture),owner,
                                                    ResourceUsage::Write,lease);
            if(ad.Ok())
            {
                ++acquired;
                if(ad.status==FrameSubmitStatus::Ok)
                    TxAuditAddRefs(1);      // Already（同键复用）不新增引用
            }
            else
            {
                LogWarning("[RenderTargetData] TxOpen 颜色附件引用被拒 slot=%u index=%u tex=%llu "
                           "status=%s reason=%s",
                           slot,i,(unsigned long long)color_texture->GetUniqueID(),
                           FrameSubmitStatusName(ad.status),ad.reason);
            }
        }
    }

    if(current_depth)
    {
        ResourceLease lease;
        const FrameDiag ad = tx.AcquireResource(MakeAttachmentResourceIdentity(current_depth),owner,
                                                ResourceUsage::Write,lease);
        if(ad.Ok())
        {
            ++acquired;
            if(ad.status==FrameSubmitStatus::Ok)
                TxAuditAddRefs(1);          // Already（同键复用）不新增引用
        }
        else
        {
            LogWarning("[RenderTargetData] TxOpen 深度附件引用被拒 slot=%u tex=%llu status=%s reason=%s",
                       slot,(unsigned long long)current_depth->GetUniqueID(),
                       FrameSubmitStatusName(ad.status),ad.reason);
        }
    }

    if(acquired==0u && expect>0u)
    {
        // 有附件却一个引用都没拿到 ⇒ 后面的 PrepareSubmit 必然被拒（no-active-refs），
        // 这里先给出可读原因，真正的硬阻塞发生在 SubmitDetailed。
        LogError("[RenderTargetData] TxOpen 附件引用全部未取得 slot=%u expect=%u frame=%llu ⇒ 本帧将被阻塞",
                 slot,expect,(unsigned long long)tx_frame_serial);
    }
}

void RenderTargetData::TxMarkEnd(bool ended,const char *why)
{
    if(!txs||slot_index>=tx_slot_cap)
        return;

    FrameSubmission &tx = txs[slot_index];

    if(ended)
    {
        const FrameDiag md = tx.MarkRecorded(TxOwner());
        if(!md.Ok())
        {
            LogError("[RenderTargetData] TxMarkEnd MarkRecorded 失败 slot=%u state=%s status=%s reason=%s",
                     slot_index,FrameSubmissionStateName(tx.GetState()),
                     FrameSubmitStatusName(md.status),md.reason);
        }
        return;
    }

    // vkEndCommandBuffer 失败：命令缓冲状态不可信，也不能当作「已录制」。请求丢弃，
    // 确认延到下一次 vkBeginCommandBuffer 成功（或 Clear）。
    const FrameDiag dd = tx.RequestDiscard(why?why:"end-failed");
    if(dd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(1);
    else if(dd.status!=FrameSubmitStatus::Already)
    {
        LogError("[RenderTargetData] TxMarkEnd RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                 slot_index,FrameSubmissionStateName(tx.GetState()),
                 FrameSubmitStatusName(dd.status),dd.reason);
    }
}

void RenderTargetData::TxRetireAll(const char *proof)
{
    if(!txs)
        return;

    const char *why = proof ? proof : "device-idle";

    for(uint32_t slot=0;slot<tx_slot_cap;slot++)
    {
        FrameSubmission &tx = txs[slot];
        const FrameSubmissionState st = tx.GetState();

        if(st==FrameSubmissionState::Invalid||st==FrameSubmissionState::Retired||
           st==FrameSubmissionState::DiscardConfirmed)
            continue;

        if(tx.IsFrozen()||st==FrameSubmissionState::Quarantined)
        {
            AnsiString line;
            tx.AppendReportLine(line);
            LogError("[RenderTargetData] Clear 事务无法收敛（冻结/隔离）slot=%u state=%s | %s",
                     slot,FrameSubmissionStateName(st),line.c_str());
            continue;
        }

        if(st==FrameSubmissionState::Submitted)
        {
            const Queue *queue = queues ? queues[slot] : nullptr;
            const uint64_t      qid  = queue ? queue->GetInstanceId() : 0u;
            bool                proven = true;

            hgl::ValueArray<DependencySnapshot> deps;
            const int dep_count = tx.CollectDependencies(deps);

            for(int i=0;proven && i<dep_count;i++)
            {
                if(deps[i].queue_instance!=qid)
                {
                    LogError("[RenderTargetData] Clear 存在外来队列依赖 slot=%u dep_queue=%llu (%s)",
                             slot,(unsigned long long)deps[i].queue_instance,why);
                    proven = false;
                    break;
                }

                proven = tx.ReportCompletion(qid,deps[i].token.submit_serial,
                                             DependencyCompletion::Complete).Ok();
            }

            if(proven)
                proven = TxConvergeUseSet(slot,qid,deps,why);

            if(proven)
                proven = TxRetireActiveRefs(tx,why);

            if(proven)
            {
                // 关闭路径：设备已静默且完成已证明 ⇒ 所有者此刻确认重置，用途归零。
                // 拒绝不阻断销毁（结构即将消失），但必须如实报出来，不静默销账。
                RenderCmdBuffer *cmd = cmd_bufs ? cmd_bufs[slot] : nullptr;
                if(cmd)
                {
                    const FrameDiag rd = cmd->ConfirmUseReset("rt-clear");
                    if(!rd.Ok())
                        LogWarning("[RenderTargetData] Clear 用途重置被拒 slot=%u status=%s reason=%s (%s)",
                                   slot,FrameSubmitStatusName(rd.status),rd.reason,why);
                }
            }

            if(!proven)
            {
                AnsiString line;
                tx.AppendReportLine(line);
                LogError("[RenderTargetData] Clear 引用未退休 slot=%u | %s",slot,line.c_str());
            }
            continue;
        }

        // 未提交：设备已静默 ⇒ 命令缓冲不可能再被提交；销毁它即「命令已丢弃」的证据
        const FrameDiag dd = tx.RequestDiscard("rt-clear-unsubmitted");
        if(!dd.Ok())
        {
            LogError("[RenderTargetData] Clear RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                     slot,FrameSubmissionStateName(tx.GetState()),
                     FrameSubmitStatusName(dd.status),dd.reason);
            continue;
        }

        const FrameDiag cd = tx.ConfirmDiscard(TxOwner(),"rt-clear");
        if(!cd.Ok())
        {
            LogError("[RenderTargetData] Clear ConfirmDiscard 失败 slot=%u status=%s reason=%s",
                     slot,FrameSubmitStatusName(cd.status),cd.reason);
            continue;
        }

        if(cd.status==FrameSubmitStatus::Ok)
            TxAuditAddDiscards(-1);
        if(cd.identity>0u)
            TxAuditAddRefs(-(int64_t)cd.identity);
    }
}

CommandOwner RenderTargetData::TxOwner()
{
    if(tx_owner_id==0u)
        tx_owner_id = TxAuditNextOwnerId();   // 从 1 起号，0 表示「无」

    CommandOwner owner;
    owner.id        = tx_owner_id;
    owner.generation= tx_owner_gen;
    return owner;
}

void RenderTargetData::TxDestroy()
{
    if(!txs)
        return;

    int64_t residual = 0;

    for(uint32_t slot=0;slot<tx_slot_cap;slot++)
    {
        FrameSubmission &tx = txs[slot];

        residual += (int64_t)tx.GetActiveRefCount();

        if(tx.GetState()==FrameSubmissionState::DiscardPending)
            TxAuditAddDiscards(-1);

        tx.Close();   // 仍有活跃引用时按契约隔离 + 警告（不隐式释放）
    }

    if(residual>0)
    {
        // 未收敛就销毁：引用计数必须扣平，否则审计数会永远挂着不属于任何事务的份额。
        // 事实本身已经由上面 Close() 的警告暴露。
        TxAuditAddRefs(-residual);
    }

    delete[] txs;
    txs = nullptr;
    TxAuditAddLive(-(int64_t)tx_slot_cap);
    tx_slot_cap = 0;
}


RenderCmdBuffer *RenderTargetData::BeginRender()
{
    if(!cmd_bufs||!queues||slot_count==0)
        return(nullptr);

    // 轮到下一个槽：复用前先等该槽自己的 fence。等待失败时不推进游标，
    // 避免下一帧跳过这个仍在使用的槽。
    const uint32_t next_slot_index=(slot_index+1)%slot_count;
    Queue *queue=queues[next_slot_index];
    if(!queue)
    {
        LogError("[RenderTargetData] BeginRender missing queue for slot=%u",next_slot_index);
        return nullptr;
    }
    if(!queue->WaitLastSubmitFence())
    {
        LogError("[RenderTargetData] BeginRender fence wait failed slot=%u queue=%p",
                 next_slot_index,(void*)queue);
        return nullptr;
    }

    // ── R3-C：复用该槽之前先收敛上一帧事务（契约 §4.6）──────────────────
    // 完成证明来自本槽自己的 fence：WaitLastSubmitFence 经 SubmissionTracker 的
    // fence 等待（非裸等待），wait_all=true ⇒ 同队列上更早的提交序号也已完成。
    // 收敛不了（冻结/隔离/外来队列依赖/引用无法退休）⇒ 硬阻塞本槽，不重录。
    if(!TxEnsure())
    {
        LogError("[RenderTargetData] BeginRender 事务数组分配失败 slot_count=%u",slot_count);
        return nullptr;
    }

    if(!TxConvergeForReuse(next_slot_index))
        return(nullptr);

    const uint32_t previous_slot_index=slot_index;
    slot_index=next_slot_index;

    RenderCmdBuffer *cmd_buf = GetCmdBuffer();
    if(!cmd_buf)
    {
        slot_index=previous_slot_index;
        return(nullptr);
    }

    if(!cmd_buf->Begin())
    {
        LogError("[RenderTargetData] BeginRender command buffer begin failed slot=%u cmd=%p",
                 slot_index,(void*)(VkCommandBuffer)*cmd_buf);
        slot_index=previous_slot_index;
        return nullptr;
    }

    // Begin 成功 = 命令缓冲已被重置 = 上一帧「已录制但未提交」的命令确定被丢弃 ⇒
    // 此刻才允许确认丢弃（提前确认等于凭空销账）。
    TxConfirmPendingDiscard(slot_index);

    // 为新帧打开事务并登记附件引用（Write 租约）。
    TxOpen(slot_index);    // Submit 后 GetRenderCompleteSemaphore() 仍对应本次提交使用的槽。
    // Dynamic Rendering：不再 BindFramebuffer——附件由渲染循环经 IRenderTarget 附件接口提供
    return cmd_buf;
}

bool RenderTargetData::EndRender()
{
    RenderCmdBuffer *cmd_buf = GetCmdBuffer();
    if(!cmd_buf)
        return false;

    // Ensure our tracked layout matches the render pass finalLayout (SRO).
    // This covers both cases: whether or not any draw happened, the render pass
    // transitions attachments to finalLayout. We avoid inserting extra barriers here.
    const uint32_t attachment_frame = GetAttachmentFrameIndex();

    if (color_count > 0 && color_textures)
    {
        for (uint32_t i = 0; i < color_count; ++i)
        {
            Texture2D *tex = GetColorTextureAt(attachment_frame,i);
            if (!tex) continue;

            TextureData *td = tex->GetData();
            if (td)
                td->image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
    }

    // 深度同理：EndRenderingPresent 已把深度转到 SHADER_READ_ONLY_OPTIMAL
    //（与采样侧 descriptor 的 imageLayout 一致）。
    // depth-only 目标（shadow map）没有颜色附件，这一步是它唯一需要同步的布局标记。
    if (Texture2D *depth_texture = GetDepthTextureAt(attachment_frame))
    {
        TextureData *td = depth_texture->GetData();
        if (td)
            td->image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    const bool ended = cmd_buf->End();

    // 成功 ⇒ 事务进入 Recorded（提交预留的前置条件）；失败 ⇒ 请求丢弃，
    // 确认延到下一次 vkBeginCommandBuffer 成功或 Clear()。
    TxMarkEnd(ended,ended?nullptr:"end-failed");

    return ended;
}

void RenderTargetData::Clear()
{
    LogDebug("[RenderTargetData] Clear");

    if(fbos)
    {
        for(uint32_t i=0;i<attachment_frame_count;++i)
            SAFE_CLEAR(fbos[i]);
        delete[] fbos;
        fbos = nullptr;
    }
    attachment_frame_count = 1;
    per_frame_attachments = false;

    // 销毁同步对象前必须让**设备静默**。lane 不只被本 RT 的提交 signal，还被
    // **主帧提交 await**（Context.cpp 的 AddFrameLaneWait(rt->GetLane(),...)），
    // 那个队列不属于本结构 ⇒ 只等自己的 queue fence 不够（实测：世界存活时
    // DisableMainLightShadow ⇒ 级联 RT 析构即报
    // "vkDestroySemaphore(): ... in use by VkQueue"（VUID-vkDestroySemaphore-semaphore-05149）；
    // cmd_buf 在途释放、Queue 的 fence 在途销毁同类）。
    // RT 销毁是低频路径（Enable/Disable、Resize、关停）⇒ 全局静默的代价可接受。
    // 注：创建失败路径也会调 Clear()（此时 device 可能为空/未提交）⇒ 必须守卫。
    //
    // R3-C：这次静默同时承担**事务的完成证明**（§4.4/§4.6）：
    //  - 已提交的槽：设备静默 ⇒ 依赖可判定完成 ⇒ 引用得以退休；
    //  - 未提交的槽：不可能再被提交，命令缓冲在紧随其后的循环中销毁 ⇒ 丢弃可确认。
    // 走 RunRawQueueOp 是为了让这次「未经 tracker 的队列级等待」出现在关闭报告的
    // untracked_ops 里（可审计），而不是隐藏在裸调用中。归因到图形队列只是记账口径：
    // vkDeviceWaitIdle 静默的是整个设备。
    if(device)
    {
        SubmissionTracker *tracker = device->GetSubmissionTracker();
        const VkResult idle = RunRawQueueOp(tracker,device->GetGraphicsQueue(),
                                            [this](){ return device->WaitIdleResult(); });
        if(idle!=VK_SUCCESS)
            LogError("[RenderTargetData] Clear WaitIdle 未成功 result=%d,事务无法全部收敛",(int)idle);

        TxRetireAll("device-idle");
    }

    // queue（含其 fence 数组）与 cmd_buf 由 CreateOffscreenRT 创建、本结构独占，
    // 仅在 OffscreenRenderTarget 析构走到这里时销毁。此前只置空不销毁，
    // 导致 fence 泄漏至 vkDestroyDevice（VUID-vkDestroyDevice-device-05137）。
    // 注意：必须在置空前销毁，且本结构无其它持有者（SwapchainRenderTarget
    // 使用自有 sync_slots，不经此处）。R3-C：命令缓冲在这里销毁，正是上一步
    // TxRetireAll 里「未提交事务已丢弃」的证据落地点。
    if(cmd_bufs)
    {
        for(uint32_t i=0;i<slot_count;i++)
            SAFE_CLEAR(cmd_bufs[i]);

        delete[] cmd_bufs;
        cmd_bufs = nullptr;
    }

    if(queues)
    {
        for(uint32_t i=0;i<slot_count;i++)
            SAFE_CLEAR(queues[i]);

        delete[] queues;
        queues = nullptr;
    }

    // 车道（timeline 信号量）由本结构独占，随 RT 销毁
    SAFE_CLEAR(lane);
    lane_value = 0;

    // R3-C：同步对象与命令缓冲都已销毁 ⇒ 事务可以终止了。仍未退休的引用由
    // Close() 隔离并写进行级报告（不静默释放），审计数在这里扣平。
    TxDestroy();

    slot_count = 0;
    slot_index = 0;

    // Textures are managed by TextureManager, so just clear the pointers
    // Do NOT delete the textures themselves to avoid double deletion
    if(color_textures)
    {
        delete[] color_textures;
        color_textures = nullptr;
    }
    if(depth_textures)
    {
        delete[] depth_textures;
        depth_textures = nullptr;
    }
    color_count = 0;
}

}//namespace hgl::vk
