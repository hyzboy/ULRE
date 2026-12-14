#include<hgl/vk/VKRenderTargetSwapchain.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKSemaphore.h>
#include<hgl/vk/VKQueue.h>
#include<hgl/vk/VKSwapchain.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/vk/VKSubmissionFaults.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/vk/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/vk/VKSyncTrace.h>
#include<hgl/vk/DebugCaptureQueue.h>
#include<hgl/vk/DebugSnapshotGPU.h>
#endif
#include<hgl/debug/DebugChannel.h>
#include<hgl/Macro.h>
#include<hgl/log/Log.h>
#include<hgl/vk/VkContractAliases.h>

namespace hgl::vk{

SwapchainRenderTarget::SwapchainRenderTarget(
    VulkanDevice* dev,
    Swapchain* sc,
    SwapchainFrameSync* slots,
    uint32_t slot_cnt)
    : IRenderTarget(dev, sc->extent)
    , swapchain(sc)
    , sync_slots(slots)
    , slot_count(slot_cnt)
    , current_slot(0)
    , acquired_image(0)
{
#if ULRE_ENABLE_DEBUG_BRIDGE
    if(ULRE_DEBUG_ON(DebugBridge) && swapchain && swapchain->image_count>0 && swapchain->sc_image)
    {
        Texture2D *color=swapchain->sc_image[0].color;
        Texture2D *depth=swapchain->sc_image[0].depth;
        debug_capture_target=DebugCaptureQueue::RegisterTarget(
            color && (color->GetUsage()&VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
            depth && (depth->GetUsage()&VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
    }
#endif
    present_info.waitSemaphoreCount = 0;
    present_info.pWaitSemaphores    = nullptr;
    present_info.swapchainCount     = 1;
    present_info.pResults           = nullptr;
    present_info.pSwapchains        = &(swapchain->swap_chain);

    // Zero-initialise per-image ownership table
    images_in_flight = new DeviceQueue*[swapchain->image_count]();

    // 主帧车道（A1）**不在此创建**：构造期 `ecs_context` 还没绑定 GPU 设备
    //（`ECSContext::Initialize(device, target)` 的入参就是本 RT ⇒ 本 RT 必须先存在）
    // ⇒ 这里 `GetDevice()` 必为 null，建了也是恒 null 且静默失效。
    // 改为首次真正需要时经 `EnsureMainLane()` 延迟创建（见下方定义）。
}

/// 主帧车道（A1）**延迟创建**：构造期设备未绑定（见构造里的说明）——首次真正
/// 需要时（主帧提交 signal / 离屏 prepass 询问 GetMainLane）才建。
/// 车道是**单调递增值**：等"最新值"即可覆盖所有更早的在途主帧（同队列提交序 ⇒
/// 值 N 完成蕴含 N-1… 已完成）⇒ 单个 timeline 车道足以保护跨帧共享的阴影纹理。
Semaphore *SwapchainRenderTarget::EnsureMainLane()
{
    if (main_lane)
        return main_lane;

    VulkanDevice *device = GetDevice();
    if (!device)
        return nullptr;             // 设备仍未就绪：按"无车道"降级（不刷屏、不报错）

    main_lane = device->CreateTimelineSemaphore("Swapchain:MainLane");

    if (!main_lane)
    {
        LogError("SwapchainRenderTarget: 主帧车道（timeline 信号量）创建失败");
        return nullptr;
    }

    GLogInfo("[SwapchainRenderTarget] 主帧车道（A1 timeline 信号量）就位（延迟创建）");
    return main_lane;
}

/* ── R3-D：交换链帧提交事务 ───────────────────────────────────────────────
 * 与离屏 `RenderTargetData`（R3-C）同一套契约、同构的实现模式、**同一套审计计数**
 *（`TxAudit*`）。为什么要同构而不是各写一套：交换链与离屏共用同一个关闭报告口径
 *（`rt_refs/rt_discards/rt_live`），两条路径若各自记账，「离屏归零」就会掩盖
 * 「交换链仍有未退休引用」。
 *
 * 交换链这一侧比离屏多出来的东西只有三件：
 *  1. 键取自**本次 acquire 到的 image**（`acquired_image`），不是槽号 —— `current_slot`
 *     与 image 索引独立推进（Vulkan 允许乱序返回），同一张 image 可能被不同槽先后使用；
 *  2. color 的用途是 `ResourceUsage::Present`（命令以 PRESENT_SRC 收尾、随后
 *     `vkQueuePresentKHR` 消费），depth 是 `Write`；两者都独占 ⇒ 上一帧没被证明完成
 *     就拿不到租约，这正是 §4.4/A7 要拦住的情形；
 *  3. present 的成败、`OUT_OF_DATE`/`SUBOPTIMAL`、槽位前进，**一律不改写事务状态**
 *     （A3：已提交是既成事实）。
 */

// 交换链附件与离屏附件共用同一身份规则：MakeAttachmentResourceIdentity（VKRenderTarget.h）。
// rh6-shadow 之前这里另有一份同规则的私有副本，两份实现随时可能漂移。

uint64_t SwapchainRenderTarget::PeekMainLaneSignalValue()
{
    return main_lane ? main_lane->PeekNextValue() : 0u;
}

void SwapchainRenderTarget::CommitMainLaneSignalValue(const uint64_t value)
{
    if(main_lane)
        main_lane->CommitSignalValue(value);
    main_lane_value = value;
}

CommandOwner SwapchainRenderTarget::TxOwner()
{
    if(tx_owner_id==0u)
        tx_owner_id = TxAuditNextOwnerId();   // 从 1 起号，0 表示「无」

    CommandOwner owner;
    owner.id         = tx_owner_id;
    owner.generation = tx_owner_gen;
    return owner;
}

bool SwapchainRenderTarget::TxEnsure()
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
        tx_owner_id = TxAuditNextOwnerId();

    // 重建数组即换代：上一代的 CommandOwner 不再能确认丢弃（防 ABA）
    ++tx_owner_gen;
    return(true);
}

bool SwapchainRenderTarget::TxRetireActiveRefs(FrameSubmission &tx,const char *why)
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
            LogError("[WSI] TxRetireActiveRefs BeginRetire 失败 domain=%llu kind=%u idx=%u gen=%u "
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
            LogError("[WSI] TxRetireActiveRefs 退休门未就绪 domain=%llu kind=%u idx=%u gen=%u "
                     "gate=%s reason=%s pending_deps=%u bound=%u first_serial=%llu (%s)",
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),key.Generation(),
                     RetireGateStatusName(gate.status),gate.reason,gate.pending_deps,gate.bound_count,
                     (unsigned long long)gate.first_pending_serial,why);
            return(false);
        }

        const FrameDiag cd = tx.ConfirmPayloadReleased(key);
        if(!cd.Ok())
        {
            LogError("[WSI] TxRetireActiveRefs ConfirmPayloadReleased 失败 domain=%llu kind=%u idx=%u "
                     "status=%s reason=%s (%s)",
                     (unsigned long long)key.HighWord(),(unsigned)key.Kind(),(unsigned)key.Index(),FrameSubmitStatusName(cd.status),cd.reason,why);
            return(false);
        }

        TxAuditAddRefs(-1);
    }

    return(tx.GetActiveRefCount()==0u);
}

bool SwapchainRenderTarget::TxProveSubmitted(uint32_t slot,const char *why)
{
    if(!txs||slot>=tx_slot_cap)
        return(false);

    FrameSubmission &tx = txs[slot];

    /* 完成证明：调用方刚等过 `sync_slots[slot].queue` 的 last-submit fence。
     * 每个交换链槽绑定**自己的**队列（SwapchainModule 按槽建队列），该队列的提交序号
     * 单调递增且串行执行 ⇒ 比最近一次更早的依赖同样已完成（离屏 R3-C 同一论证）。
     * 跨队列依赖在这里判不出来（我们没有等那条队列）⇒ 交由调用方硬阻塞。 */
    const DeviceQueue *queue = sync_slots[slot].queue;
    const uint64_t      qid  = queue ? queue->GetInstanceId() : 0u;

    if(qid==0u)
    {
        LogError("[WSI] 槽缺少队列,无法证明完成 slot=%u (%s)",slot,why);
        return(false);
    }

    hgl::ValueArray<DependencySnapshot> deps;
    const int dep_count = tx.CollectDependencies(deps);

    for(int i=0;i<dep_count;i++)
    {
        if(deps[i].queue_instance!=qid)
        {
            LogError("[WSI] 存在外来队列依赖 slot=%u dep_queue=%llu 本槽队列=%llu serial=%llu ⇒ 无法证明 (%s)",
                     slot,(unsigned long long)deps[i].queue_instance,(unsigned long long)qid,
                     (unsigned long long)deps[i].token.submit_serial,why);
            return(false);
        }

        const FrameDiag rd = tx.ReportCompletion(qid,deps[i].token.submit_serial,
                                                 DependencyCompletion::Complete);
        if(!rd.Ok())
        {
            LogError("[WSI] ReportCompletion 被拒 slot=%u serial=%llu status=%s reason=%s",
                     slot,(unsigned long long)deps[i].token.submit_serial,
                     FrameSubmitStatusName(rd.status),rd.reason);
            return(false);
        }
    }

    return TxRetireActiveRefs(tx,why);
}

bool SwapchainRenderTarget::TxConvergeUseSet(RenderCmdBuffer *cmd,const char *why)
{
    if(!cmd)
        return(true);

    const FrameDiag diag=cmd->PollUseCompletions();
    if(!diag.Ok())
    {
        LogError("[WSI] command uses not converged cmd=%p reason=%s (%s)",
                 (void*)(VkCommandBuffer)*cmd,diag.reason,why);
        return(false);
    }

    return(true);
}

bool SwapchainRenderTarget::TxConvergeForReuse(uint32_t slot)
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
        // 否则会在 GPU 仍可能触碰的 image 上重录（恢复路径 = 重建交换链）。
        AnsiString line;
        tx.AppendReportLine(line);
        LogError("[WSI] BeginRender 事务冻结⇒硬阻塞该槽 slot=%u state=%s reason=%s | %s",
                 slot,FrameSubmissionStateName(st),tx.GetLastDiag().reason,line.c_str());
        return(false);
    }

    if(st==FrameSubmissionState::Quarantined)
    {
        AnsiString line;
        tx.AppendReportLine(line);
        LogError("[WSI] BeginRender 事务已隔离⇒硬阻塞该槽 slot=%u | %s",slot,line.c_str());
        return(false);
    }

    if(st==FrameSubmissionState::Submitted)
    {
        // NextFrame() 第 1 步刚等过本槽队列的 fence（跨槽持有者在其第 3 步等过）⇒ 证明成立
        if(!TxProveSubmitted(slot,"slot-reuse"))
        {
            AnsiString line;
            tx.AppendReportLine(line);
            LogError("[WSI] BeginRender 引用未能退休⇒硬阻塞该槽 slot=%u | %s",slot,line.c_str());
            return(false);
        }

        return(true);
    }

    // Open / Recording / Recorded / SubmitPrepared / DiscardPending：命令确定未提交
    // ⇒ 走丢弃协议（§4.6）。确认延到「本槽 vkBeginCommandBuffer 成功」之后。
    if(st==FrameSubmissionState::DiscardPending)
        return(true);            // 已请求，等重置证据

    const FrameDiag dd = tx.RequestDiscard("slot-reuse-unsubmitted");
    if(!dd.Ok())
    {
        LogError("[WSI] BeginRender RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                 slot,FrameSubmissionStateName(st),FrameSubmitStatusName(dd.status),dd.reason);
        return(false);
    }

    if(dd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(1);              // Already（已在排队）不重复计数
    return(true);
}

void SwapchainRenderTarget::TxConfirmPendingDiscard(uint32_t slot)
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
        LogError("[WSI] TxConfirmPendingDiscard 失败 slot=%u status=%s reason=%s",
                 slot,FrameSubmitStatusName(cd.status),cd.reason);
        return;
    }

    if(cd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(-1);
    if(cd.identity>0u)
        TxAuditAddRefs(-(int64_t)cd.identity);   // diag.identity = 本次释放的引用数
}

void SwapchainRenderTarget::TxOpen(uint32_t slot)
{
    if(!txs||slot>=tx_slot_cap||!swapchain||!swapchain->sc_image||
       acquired_image>=swapchain->image_count)
        return;

    FrameSubmission &tx      = txs[slot];
    const CommandOwner owner = TxOwner();
    const SwapchainImage &img= swapchain->sc_image[acquired_image];

    ++tx_frame_serial;

    // world_id 暂用 0：交换链与 world 的归属在 R3-E 的故障注入/审计里再补，
    // 事务本身不依赖它做任何判定（与离屏 R3-C 同一处理）。
    tx_frame_refs = 0u;
    if(!tx.Open(tx_frame_serial,0u,kFrameSubmissionDefaultMaxRefs,"swapchain-rt"))
    {
        LogError("[WSI] TxOpen 失败 slot=%u state=%s frame=%llu",
                 slot,FrameSubmissionStateName(tx.GetState()),(unsigned long long)tx_frame_serial);
        return;
    }

    tx.MarkRecording();

    /* color=Present、depth=Write：两者都是独占用途。
     * 「本帧本应持有几个附件」必须先记下来：Submit 只能对**本来就没有附件**的空事务
     * 放行（无预留提交）。若附件存在却引用未取得，active==0 只是失败的结果，
     * 绝不能被当成空帧放过 ⇒ 必须硬阻塞。 */
    const uint32_t expect = (img.color?1u:0u) + (img.depth?1u:0u);
    uint32_t       acquired = 0u;

    tx_frame_refs = expect;

    if(img.color)
    {
        ResourceLease lease;
        const FrameDiag ad = tx.AcquireResource(MakeAttachmentResourceIdentity(img.color),owner,
                                                ResourceUsage::Present,lease);
        if(ad.Ok())
        {
            ++acquired;
            if(ad.status==FrameSubmitStatus::Ok)
                TxAuditAddRefs(1);          // Already（同键复用）不新增引用
        }
        else
        {
            LogWarning("[WSI] TxOpen 颜色附件引用被拒 slot=%u image=%u tex=%llu status=%s reason=%s",
                       slot,acquired_image,(unsigned long long)img.color->GetUniqueID(),
                       FrameSubmitStatusName(ad.status),ad.reason);
        }
    }

    if(img.depth)
    {
        ResourceLease lease;
        const FrameDiag ad = tx.AcquireResource(MakeAttachmentResourceIdentity(img.depth),owner,
                                                ResourceUsage::Write,lease);
        if(ad.Ok())
        {
            ++acquired;
            if(ad.status==FrameSubmitStatus::Ok)
                TxAuditAddRefs(1);
        }
        else
        {
            LogWarning("[WSI] TxOpen 深度附件引用被拒 slot=%u image=%u tex=%llu status=%s reason=%s",
                       slot,acquired_image,(unsigned long long)img.depth->GetUniqueID(),
                       FrameSubmitStatusName(ad.status),ad.reason);
        }
    }

    if(acquired==0u && expect>0u)
    {
        // 有附件却一个引用都没拿到 ⇒ 后面的 PrepareSubmit 必然被拒（no-active-refs），
        // 这里先给出可读原因，真正的硬阻塞发生在 Submit。
        LogError("[WSI] TxOpen 附件引用全部未取得 slot=%u expect=%u image=%u frame=%llu ⇒ 本帧将被阻塞",
                 slot,expect,acquired_image,(unsigned long long)tx_frame_serial);
    }
}

int SwapchainRenderTarget::MergeAdvisoryLeases(Texture2D *const *textures,int count)
{
    tx_merged_leases = 0u;
    tx_refused_leases= 0u;

    if(!textures||count<=0||!txs||current_slot>=tx_slot_cap)
        return 0;

    FrameSubmission &tx = txs[current_slot];

    // 只在「事务还接受新引用」的状态下合并；已 Recorded/Submitted 的帧不再改动画像，
    // 未 Open 的帧（空槽）没有可归属的帧序号 ⇒ 静默跳过，不算异常。
    const FrameSubmissionState st = tx.GetState();
    if(st!=FrameSubmissionState::Open && st!=FrameSubmissionState::Recording)
        return 0;

    /* 本帧交换链自身的 color/depth 已由 TxOpen 以 Present/Write **独占**取得，而
     * `Exclusive(usage)==(usage!=Read)` ⇒ 对它们再请求 Read 必然被判
     * `exclusive-usage-held`。`SetupScheduledTarget` 的 bind_color/bind_depth 又必定
     * 把这两个纹理登记为本帧 use，于是 `refused` 恒定大于 0，日志退化成每 pass 每帧一条。
     * 这两笔权威引用本来就在本事务里（强度高于 Read），跳过不损失覆盖，只让 refused
     * 重新只反映真正的异常。 */
    const SwapchainImage *self = nullptr;
    if(swapchain && swapchain->sc_image && acquired_image < swapchain->image_count)
        self = &swapchain->sc_image[acquired_image];

    const CommandOwner owner = TxOwner();
    int merged = 0;
    int refused = 0;
    int refused_capacity = 0;   // Blocked：容量/状态所致（异常）；Rejected：先取者独占（正常）

    for(int i=0;i<count;++i)
    {
        Texture2D *t = textures[i];
        if(!t)
            continue;

        if(self && (t==self->color || t==self->depth))
            continue;

        ResourceLease lease;
        const FrameDiag d = tx.AcquireResource(MakeAttachmentResourceIdentity(t),owner,
                                              ResourceUsage::Read,lease);
        if(!d.Ok())
        {
            ++refused;
            if(d.status==FrameSubmitStatus::Blocked)
                ++refused_capacity;
            continue;
        }

        if(d.status==FrameSubmitStatus::Ok)
            TxAuditAddRefs(1);   // 新引用才进审计（Already 是同键复用）

        ++merged;
    }

    tx_merged_leases  = (uint32_t)merged;
    tx_refused_leases = (uint32_t)refused;

    if(refused>0)
    {
        // 建议性：只汇总一条，绝不逐条刷屏，也绝不阻塞出帧。
        // 正常帧在这里应当保持沉默（交换链自身附件已在上面排除）⇒ 剩下两类都是异常：
        // Rejected=本事务之外的持有者/状态冲突；Blocked=容量或状态上限（须与 R3-E 的注入用例一起看）。
        LogInfo("[WSI] 建议性租约并入 slot=%u merged=%d refused=%d"
                "（独占冲突=%d 容量/状态受限=%d；权威保护在各自离屏 RT 事务，见 §4.6）",
                current_slot,merged,refused,refused-refused_capacity,refused_capacity);
    }

    return merged;
}

// 留给交换链自己（附件引用 + Present 引用 + 少量余量）的引用槽。buffer 覆盖是「多多益善」
// 的记账，绝不能把主车道挤到 PrepareSubmit 耗尽 —— 那才是 owner 决策②里唯一该硬阻塞的事。
static const uint32_t kAdvisoryBufferRefHeadroom = 12u;

int SwapchainRenderTarget::MergeAdvisoryBufferLeases(const SwapchainAdvisoryBufferLease *leases,
                                                     int count)
{
    tx_merged_buffers = 0u;
    tx_refused_buffers= 0u;

    if(!leases||count<=0||!txs||current_slot>=tx_slot_cap)
        return 0;

    FrameSubmission &tx = txs[current_slot];

    // 状态门槛与纹理版一致：只有还接受新引用的帧才并账，已 Recorded/Submitted 不再改画像。
    const FrameSubmissionState st = tx.GetState();
    if(st!=FrameSubmissionState::Open && st!=FrameSubmissionState::Recording)
        return 0;

    const CommandOwner owner = TxOwner();
    int merged = 0;
    int refused = 0;
    int refused_capacity = 0;

    for(int i=0;i<count;++i)
    {
        const ResourceIdentity key = leases[i].key;

        // 身份必须结构有效（域非零、kind 已定义、代际非零）。不满足就是上游算错了，
        // 宁可不记，也不能让另一类资源冒充这条 buffer 引用。
        if(!IsUsableResourceIdentity(key))
            continue;

        // 同一帧内本函数会被多次调用（每个调度 pass 之后一次），而声明表是整帧累积的 ⇒
        // 已用 Write 落账的 buffer 会在后续调用里被重复请求，必然判 exclusive-usage-requested。
        // 已独占持有 = 已覆盖（本次请求强度不高于它），跳过不丢覆盖、也不刷日志；
        // Read 已持有则照常走 AcquireResource 拿 `Already`（仍计入「已覆盖」）。
        ResourceUsage held_usage;
        if(tx.QueryReferenceUsage(key,held_usage) && held_usage!=ResourceUsage::Read)
            continue;

        if(tx.GetActiveRefCount()+1u+kAdvisoryBufferRefHeadroom>kFrameSubmissionMaxRefs)
        {
            ++refused;
            ++refused_capacity;
            continue;
        }

        ResourceLease lease;
        const FrameDiag d = tx.AcquireResource(key,owner,leases[i].usage,lease);
        if(!d.Ok())
        {
            ++refused;
            if(d.status==FrameSubmitStatus::Blocked)
                ++refused_capacity;
            continue;
        }

        if(d.status==FrameSubmitStatus::Ok)
            TxAuditAddRefs(1);   // 新引用才进审计（Already 是同键复用）

        ++merged;
    }

    tx_merged_buffers  = (uint32_t)merged;
    tx_refused_buffers = (uint32_t)refused;

    if(refused>0)
    {
        // 同纹理版：一条汇总，不逐条刷屏，不影响出帧。正常帧（独占键已在上面跳过）应当沉默。
        LogInfo("[WSI] buffer 覆盖并入 slot=%u merged=%d refused=%d"
                "（独占冲突=%d 容量/预留受限=%d；身份取自 SyncResourceRegistry，见 §4.6）",
                current_slot,merged,refused,refused-refused_capacity,refused_capacity);
    }

    return merged;
}

void SwapchainRenderTarget::TxMarkEnd(bool ended,const char *why)
{
    if(!txs||current_slot>=tx_slot_cap)
        return;

    FrameSubmission &tx = txs[current_slot];

    if(ended)
    {
        const FrameDiag md = tx.MarkRecorded(TxOwner());
        if(!md.Ok())
        {
            LogError("[WSI] TxMarkEnd MarkRecorded 失败 slot=%u state=%s status=%s reason=%s",
                     current_slot,FrameSubmissionStateName(tx.GetState()),
                     FrameSubmitStatusName(md.status),md.reason);
        }
        return;
    }

    // vkEndCommandBuffer 失败：命令缓冲状态不可信，也不能当作「已录制」。请求丢弃，
    // 确认延到下一次 vkBeginCommandBuffer 成功（或析构）。
    const FrameDiag dd = tx.RequestDiscard(why?why:"end-failed");
    if(dd.status==FrameSubmitStatus::Ok)
        TxAuditAddDiscards(1);
    else if(dd.status!=FrameSubmitStatus::Already)
    {
        LogError("[WSI] TxMarkEnd RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                 current_slot,FrameSubmissionStateName(tx.GetState()),
                 FrameSubmitStatusName(dd.status),dd.reason);
    }
}

void SwapchainRenderTarget::TxRetireSubmittedSlots(const char *why)
{
    if(!txs)
        return;

    for(uint32_t slot=0;slot<tx_slot_cap;slot++)
    {
        if(txs[slot].GetState()!=FrameSubmissionState::Submitted)
            continue;

        if(!TxProveSubmitted(slot,why))
        {
            AnsiString line;
            txs[slot].AppendReportLine(line);
            LogWarning("[WSI] 排空后仍未退休 slot=%u（下次复用该槽时重试）| %s",slot,line.c_str());
        }
    }
}

void SwapchainRenderTarget::TxYieldImageHolders()
{
    if(!txs||!swapchain||!swapchain->sc_image||acquired_image>=swapchain->image_count)
        return;

    const SwapchainImage &img = swapchain->sc_image[acquired_image];
    const ResourceIdentity color_key = MakeAttachmentResourceIdentity(img.color);
    const ResourceIdentity depth_key = MakeAttachmentResourceIdentity(img.depth);

    if(!IsUsableResourceIdentity(color_key) && !IsUsableResourceIdentity(depth_key))
        return;

    /* 独占租约的持有者可能不是本槽：image 索引与我们的槽号各自推进，上一帧可能把这张
     * image 记在别的槽的事务里。不先收敛它，本帧 TxOpen 必然被 `exclusive-usage-held`
     * 拒绝 ⇒ 每帧硬阻塞（只在对齐的 FIFO 链上看不出来）。
     * 依据仍然成立：NextFrame 第 3 步已经等过该 image 上一个持有者队列的 fence。 */
    for(uint32_t slot=0;slot<tx_slot_cap;slot++)
    {
        if(slot==current_slot)
            continue;                        // 本槽由 TxConvergeForReuse 处理

        FrameSubmission &tx = txs[slot];
        if(tx.GetState()!=FrameSubmissionState::Submitted)
            continue;

        bool holds = false;
        for(int i=0;i<(int)kFrameSubmissionMaxRefs;i++)
        {
            const FrameSubmission::ResourceRef *ref = tx.PeekSlot(i);
            if(!ref||!ref->active)
                continue;

            if((IsUsableResourceIdentity(color_key)&&SameResourceIdentity(ref->key,color_key))||
               (IsUsableResourceIdentity(depth_key)&&SameResourceIdentity(ref->key,depth_key)))
            {
                holds = true;
                break;
            }
        }

        if(!holds)
            continue;

        if(!TxProveSubmitted(slot,"image-reacquire"))
            LogWarning("[WSI] 该 image 的原持有槽未能退休 slot=%u 本槽=%u ⇒ 本帧将被独占阻塞",
                       slot,current_slot);
    }
}

void SwapchainRenderTarget::TxRetireAll(const char *proof)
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
            LogError("[WSI] 析构 事务无法收敛（冻结/隔离）slot=%u state=%s | %s",
                     slot,FrameSubmissionStateName(st),line.c_str());
            continue;
        }

        if(st==FrameSubmissionState::Submitted)
        {
            // 设备已静默 ⇒ 各队列的提交都已完成；但外来依赖的 serial 归属仍按同一
            // 队列口径写，证明不了就保留事实（不凭空销账）。
            const DeviceQueue *queue = sync_slots[slot].queue;
            const uint64_t      qid  = queue ? queue->GetInstanceId() : 0u;
            bool                proven = true;

            hgl::ValueArray<DependencySnapshot> deps;
            const int dep_count = tx.CollectDependencies(deps);

            for(int i=0;proven && i<dep_count;i++)
            {
                if(deps[i].queue_instance!=qid)
                {
                    LogError("[WSI] 析构 存在外来队列依赖 slot=%u dep_queue=%llu (%s)",
                             slot,(unsigned long long)deps[i].queue_instance,why);
                    proven = false;
                    break;
                }

                proven = tx.ReportCompletion(qid,deps[i].token.submit_serial,
                                             DependencyCompletion::Complete).Ok();
            }

            if(proven)
                proven = TxRetireActiveRefs(tx,why);

            if(!proven)
            {
                AnsiString line;
                tx.AppendReportLine(line);
                LogError("[WSI] 析构 引用未退休 slot=%u | %s",slot,line.c_str());
            }
            continue;
        }

        // 未提交：设备已静默 ⇒ 命令缓冲不可能再被提交；随交换链销毁即「命令已丢弃」的证据
        const FrameDiag dd = tx.RequestDiscard("rt-destroy-unsubmitted");
        if(!dd.Ok())
        {
            LogError("[WSI] 析构 RequestDiscard 失败 slot=%u state=%s status=%s reason=%s",
                     slot,FrameSubmissionStateName(tx.GetState()),
                     FrameSubmitStatusName(dd.status),dd.reason);
            continue;
        }

        const FrameDiag cd = tx.ConfirmDiscard(TxOwner(),"rt-destroy");
        if(!cd.Ok())
        {
            LogError("[WSI] 析构 ConfirmDiscard 失败 slot=%u status=%s reason=%s",
                     slot,FrameSubmitStatusName(cd.status),cd.reason);
            continue;
        }

        if(cd.status==FrameSubmitStatus::Ok)
            TxAuditAddDiscards(-1);
        if(cd.identity>0u)
            TxAuditAddRefs(-(int64_t)cd.identity);
    }
}

bool SwapchainRenderTarget::ConvergeCommandUsesForClose(const char *why)
{
    if(why==nullptr)
        why="rt-close-converge";

    /* 1) 事务侧：与析构路径同一套证据与丢弃协议（设备已静默 ⇒ 已提交槽可判定完成）。
     *    这一步只退休事务引用，**不**收回命令单元的用途槽。 */
    if(txs)
        TxRetireAll(why);

    if(!swapchain||!swapchain->sc_image||swapchain->image_count==0u)
        return(true);

    /* 2) 命令单元侧：先证明在飞提交，再由所有者收回用途槽。
     *
     *    只做证明是不够的：可重提交集合即使全部提交已证明完成，用途仍由所有者
     *    持有（`accepting_submits`），退休侧照旧判 `Pending`。这正是裸驱动关闭被
     *    误报成「缓冲没收敛」的全部原因——真正缺的是这一步 `ConfirmReset`。 */
    bool ok=true;

    for(uint32_t image=0u;image<swapchain->image_count;++image)
    {
        RenderCmdBuffer *cmd=swapchain->sc_image[image].cmd_buf;

        if(!cmd)
            continue;

        if(!TxConvergeUseSet(cmd,why))
        {
            ok=false;
            continue;
        }

        ResourceUseSet &us=cmd->GetUseSet();

        if(us.GetState()==ResourceUseSetState::DiscardPending)
        {
            const FrameDiag cd=cmd->ConfirmUseDiscard(why);
            if(!cd.Ok()&&cd.status!=FrameSubmitStatus::Already)
            {
                LogError("[WSI] 关闭收敛：丢弃确认被拒 image=%u status=%s reason=%s (%s)",
                         image,FrameSubmitStatusName(cd.status),cd.reason,why);
                ok=false;
            }
            continue;
        }

        if(us.GetState()==ResourceUseSetState::Invalid)
            continue;

        const FrameDiag rd=cmd->ConfirmUseReset(why);
        if(!rd.Ok()&&rd.status!=FrameSubmitStatus::Already)
        {
            LogError("[WSI] 关闭收敛：用途收回被拒 image=%u state=%s status=%s reason=%s (%s)",
                     image,ResourceUseSetStateName(us.GetState()),
                     FrameSubmitStatusName(rd.status),rd.reason,why);
            ok=false;
        }
    }

    return(ok);
}

void SwapchainRenderTarget::TxDestroy(){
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
        // 未收敛就销毁：引用计数必须扣平，否则审计数永远挂着不属于任何事务的份额。
        // 事实本身已经由上面 Close() 的警告暴露。
        TxAuditAddRefs(-residual);
    }

    delete[] txs;
    txs = nullptr;
    TxAuditAddLive(-(int64_t)tx_slot_cap);
    tx_slot_cap = 0;
}

SwapchainRenderTarget::~SwapchainRenderTarget()
{
    /* R3-D：换链/关停前先收敛本 RT 的帧事务（§4.4/§4.6，A7）。
     * 顺序要求：先让设备静默 —— 走 `RunRawQueueOp`，这次「未经 tracker 的等待」会作为
     * untracked op 出现在关闭报告里（可审计，不是隐藏）—— 已提交槽的依赖才**可判定完成**；
     * 未提交槽的命令缓冲随交换链一起销毁 ⇒ 丢弃可确认。两条路径都收敛后引用计数才能归零，
     * 否则审计会永远挂着不属于任何事务的份额。必须在队列/swapchain 销毁之前做。 */
    if(txs)
    {
        VulkanDevice *device = GetDevice();
        if(device)
        {
            SubmissionTracker *tracker = device->GetSubmissionTracker();
            const VkResult idle = RunRawQueueOp(tracker,device->GetGraphicsQueue(),
                                                [device](){ return device->WaitIdleResult(); });
            if(idle!=VK_SUCCESS)
                LogError("[WSI] 析构 WaitIdle 未成功 result=%d，交换链事务无法全部收敛",(int)idle);
        }
        else
            LogError("[WSI] 析构时无设备，交换链事务只能隔离销毁");

        TxRetireAll("rt-destroy");
    }
    // 必须在 queue wrapper 注销凭据环之前查询全部 image 命令。
    if(swapchain && swapchain->sc_image)
        for(uint32_t image=0u;image<swapchain->image_count;++image)
            TxConvergeUseSet(swapchain->sc_image[image].cmd_buf,"rt-destroy");
    TxDestroy();

#if ULRE_ENABLE_DEBUG_BRIDGE
    if(debug_capture_target)
        DebugCaptureQueue::UnregisterTarget(debug_capture_target);
#endif
    SAFE_CLEAR(main_lane);

    delete[] images_in_flight;
    images_in_flight = nullptr;

    if (sync_slots)
    {
        for (uint32_t i = 0; i < slot_count; i++)
        {
            SAFE_CLEAR(sync_slots[i].image_available);
            SAFE_CLEAR(sync_slots[i].render_finished);
#if ULRE_ENABLE_PROFILING
            if(GpuQueryProfiler *gp=GpuQueryProfiler::GetActive())
                gp->ForgetSubmitQueue(sync_slots[i].queue);
#endif
            SAFE_CLEAR(sync_slots[i].queue);
        }
        delete[] sync_slots;
        sync_slots = nullptr;
    }

    SAFE_CLEAR(swapchain);
}

bool SwapchainRenderTarget::NextFrame()
{
    if(fatal_sync_error)
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"submission_failed");
#endif
        if(frame_submission_failed)
            frame_submission_failed(this,debug_capture_frame);
        return false;
    }

    if(acquire_wait_pending)
    {
        acquire_window_open=false;
        resize_required=true;
        LogError("[WSI] NextFrame rejected unconsumed acquire slot=%u image=%u; recreate required",
                 current_slot,acquired_image);
        return false;
    }

    if(!swapchain||!sync_slots||slot_count==0||current_slot>=slot_count)
    {
        LogError("[WSI] NextFrame rejected invalid state swapchain=%p slots=%p slot_count=%u current_slot=%u",
                 (void*)swapchain,(void*)sync_slots,slot_count,current_slot);
        return false;
    }

    SwapchainFrameSync& slot = sync_slots[current_slot];
    if(!slot.queue||!slot.image_available||!slot.render_finished)
    {
        LogError("[WSI] NextFrame missing sync object slot=%u queue=%p image_available=%p render_finished=%p",
                 current_slot,(void*)slot.queue,(void*)slot.image_available,
                 (void*)slot.render_finished);
        return false;
    }

    // 1. Wait this slot's fence so its image_available semaphore is free to reuse
    if(!slot.queue->WaitLastSubmitFence())
    {
        if(slot.queue->IsDeviceLost())
            fatal_sync_error=true;
        LogError("[WSI] Not acquiring: frame-slot fence wait failed slot=%u queue=%p image_available=%p",
                 current_slot,(void*)slot.queue,(void*)*slot.image_available);
        return false;
    }

    // 2. Acquire next swapchain image, signalling this slot's image_available semaphore
    VkResult result = vkAcquireNextImageKHR(
        GetVkDevice(),
        swapchain->swap_chain,
        UINT64_MAX,
        *(slot.image_available),
        VK_NULL_HANDLE,
        &acquired_image);

#if ULRE_ENABLE_DEBUG_BRIDGE
    SyncTrace::OnBoundary(
        SyncBoundaryKind::Acquire,
        result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR);
#endif

    if (result == VK_ERROR_OUT_OF_DATE_KHR)
    {
        resize_required = true;
        acquire_window_open = false;
        LogWarning("[WSI] vkAcquireNextImageKHR OUT_OF_DATE slot=%u semaphore=%p swapchain=%p",
                   current_slot,(void*)*slot.image_available,(void*)swapchain->swap_chain);
        return false;
    }
    if (result == VK_SUBOPTIMAL_KHR)
        resize_required = true;

    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
    {
        if(result==VK_ERROR_DEVICE_LOST)
            fatal_sync_error=true;
        acquire_window_open = false;
        LogError("[WSI] vkAcquireNextImageKHR failed result=%d slot=%u semaphore=%p swapchain=%p",
                 (int)result,current_slot,(void*)*slot.image_available,
                 (void*)swapchain->swap_chain);
        return false;
    }
    acquire_wait_pending=true;
    if(acquired_image>=swapchain->image_count)
    {
        fatal_sync_error=true;
        acquire_window_open=false;
        LogError("[WSI] vkAcquireNextImageKHR returned invalid image index=%u image_count=%u slot=%u",
                 acquired_image,swapchain->image_count,current_slot);
        return false;
    }

    // 3. If this swapchain image is still in-flight from a different slot, wait that slot too
    DeviceQueue* prev_owner = images_in_flight[acquired_image];
    if (prev_owner && prev_owner != slot.queue)
    {
        if(!prev_owner->WaitLastSubmitFence())
        {
            LogWarning("[WSI] Image owner fence timed out after acquire slot=%u image=%u owner_queue=%p; waiting queue idle",
                       current_slot,acquired_image,(void*)prev_owner);
            if(!prev_owner->WaitQueue())
            {
                fatal_sync_error=true;
                LogError("[WSI] Cannot safely reuse acquired image slot=%u image=%u owner_queue=%p",
                         current_slot,acquired_image,(void*)prev_owner);
                return false;
            }
        }
    }

    // 4. Claim this image for the current slot
    images_in_flight[acquired_image] = slot.queue;

    // 5. 颜色读回窗口开启：本帧这张 image 已是「已 acquire、未 present」
    //    （Submit 收尾时关闭；见 SwapchainRenderTarget::SetInFrameReadbackHook）
    acquire_window_open = true;
#if ULRE_ENABLE_DEBUG_BRIDGE
    if(debug_capture_target)
        DebugCaptureQueue::BeginFrame(debug_capture_target,++debug_capture_frame);
#endif

    return true;
}

void SwapchainRenderTarget::RecordCaptureCamera(const graph::CameraInfo *camera)
{
#if ULRE_ENABLE_DEBUG_BRIDGE
    if(debug_capture_target && acquire_window_open)
        DebugCaptureQueue::RecordCamera(debug_capture_target,camera);
#endif
}

bool SwapchainRenderTarget::Submit(const SemaphoreSubmit *extra_waits,const uint32_t extra_wait_count)
{
    // R3：队列提交结果与 present / 重建分离记账。入口先清 token 并置 NotSubmitted；
    // 走到 vkQueueSubmit 后按真实结果改写。bool 返回值语义不变（综合结果）。
    BeginQueueSubmit();

    /* R3-D：本帧的结构化证据与 present 结果都写在这里，供 SwapchainSubmitSystem /
     * SyncTrace / 回读路径直接读取，不再由 `FromLegacy` 事后拼装（那是"猜测"而非证据）。
     * 队列在入口处就解析：三个「确定未提交」的早退出口也要给出可归因的 identity。 */
    DeviceQueue *const q = (sync_slots && current_slot<slot_count) ? sync_slots[current_slot].queue : nullptr;
    const uint64_t     qid = q ? q->GetInstanceId() : 0u;

    last_submit_result = SubmitResult::NotSubmitted(qid,"not-attempted");
    last_present_ok    = false;

    // 统一的「确定未提交」收尾：记账清零 + 审计槽失败 + 帧失败回调
    auto fail_not_submitted = [&](const char *why)
    {
        ClearQueueSubmission(SyncSubmitStatus::NotSubmitted);
        last_submit_result = SubmitResult::NotSubmitted(qid,why);
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"submission_failed");
#endif
        if(frame_submission_failed)
            frame_submission_failed(this,debug_capture_frame);
    };

    if(fatal_sync_error)
    {
        last_submit_result = SubmitResult::NotSubmitted(qid,"wsi-fatal-sync-error");
        return false;
    }

    if(!acquire_window_open||!swapchain||!sync_slots||current_slot>=slot_count
       ||acquired_image>=swapchain->image_count)
    {
        LogError("[WSI] Submit rejected without a valid acquired image slot=%u image=%u slot_count=%u image_count=%u acquired=%d",
                 current_slot,acquired_image,slot_count,swapchain?swapchain->image_count:0,
                 acquire_window_open?1:0);
        fail_not_submitted("wsi-invalid-acquired-image");
        return false;
    }
    if(extra_wait_count>0&&!extra_waits)
    {
        LogError("[WSI] Submit rejected null extra-wait list count=%u slot=%u image=%u",
                 extra_wait_count,current_slot,acquired_image);
        fail_not_submitted("wsi-null-extra-waits");
        return false;
    }

    SwapchainFrameSync& slot  = sync_slots[current_slot];
    SwapchainImage*     image = swapchain->sc_image + acquired_image;

    // Keep device-close submit admission across the entire outer FrameSubmission
    // transaction (PrepareSubmit -> queue->SubmitDetailed -> Commit/Cancel/MarkUnknown).
    const VulkanDevAttr *dev_attr = slot.queue ? slot.queue->GetDevAttr() : nullptr;
    if(dev_attr && !dev_attr->BeginSubmitAdmission())
    {
        fail_not_submitted("device-admissions-closed");
        acquire_window_open = false;
        return false;
    }

    struct OuterSubmitAdmissionGuard
    {
        const VulkanDevAttr *attr = nullptr;

        ~OuterSubmitAdmissionGuard()
        {
            if(attr)
                attr->EndSubmitAdmission();
        }
    } outer_admission_guard{dev_attr};

    // 等待列表：本槽 image_available（COLOR_ATTACHMENT_OUTPUT）+ 上传车道（latest signal）
    // + 调用方额外等待（A1：本帧各离屏 RT 的车道值）
    constexpr uint32_t MAX_WAITS = 16;
    SemaphoreSubmit waits[MAX_WAITS];
    uint32_t wait_count = 0;

    waits[wait_count++] = SemaphoreSubmit::WaitImage(slot.image_available);

    if (upload_lane_provider)
    {
        const UploadLaneSignal lane = upload_lane_provider->GetUploadLaneSignal();

        // 上传车道 timeline：**单个等待项覆盖全部在飞 DMA 拷贝**
        //（旧逐任务二进制 sem 收集：溢出丢弃 = 裸用未同步纹理；且提交后未消费即被
        //  任务析构删除 = VUID-vkDestroySemaphore-semaphore-05149）
        if (lane.IsValid() && wait_count < MAX_WAITS)
            waits[wait_count++] = SemaphoreSubmit::Wait(lane.semaphore, lane.value);
    }

    for (uint32_t i = 0; i < extra_wait_count && wait_count < MAX_WAITS; i++)
        if (extra_waits[i].semaphore)
            waits[wait_count++] = extra_waits[i];

    /* ── R3-D：先预留，再提交（owner 决策 2：容量/预留耗尽 ⇒ 硬阻塞）────────────
     * `PrepareSubmit` 被拒时**绝不**调用 vkQueueSubmit*：宁可丢一帧，也不放一条
     * 引用尚未退休的提交出去（那正是 §4.4/A7 要拦住的「上一帧还在写这张 image」）。
     * 唯一放行的空事务 = 本来就没有附件（`tx_frame_refs==0`）：那种帧没有任何可追踪
     * 资源，退休门不存在提前复用的风险（与离屏 R3-C 同一口径）。
     *
     * 硬阻塞时同时置 `resize_required`：拒绝 present 会让这张 image 永不归还交换链，
     * 后续 acquire 会饿死整条 WSI 链 ⇒ 重建交换链是自愈路径。这是本步骤**有意新增**的
     * 行为（原先只 return false），理由记录在 handoff 的 R3-D 步骤记录里。 */
    FrameSubmission *tx = (txs && current_slot<tx_slot_cap) ? &txs[current_slot] : nullptr;
    SubmitReservation reservation;
    bool              reserved = false;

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
            reservation.Clear();
            LogVerbose("[WSI] Submit 无附件引用,不预留照常提交 slot=%u reason=%s",
                       current_slot,pd.reason);
        }
        else
        {
            AnsiString line;
            tx->AppendReportLine(line);
            LogError("[WSI] Submit 事务预留被拒⇒硬阻塞不提交 slot=%u image=%u state=%s "
                     "status=%s reason=%s active=%u | %s",
                     current_slot,acquired_image,FrameSubmissionStateName(tx->GetState()),
                     FrameSubmitStatusName(pd.status),pd.reason,tx->GetActiveRefCount(),line.c_str());
            fail_not_submitted(pd.reason);
            acquire_window_open = false;
            resize_required     = true;
            return false;
        }
    }

    SemaphoreSubmit extra_signal = SemaphoreSubmit::Signal(slot.render_finished);
    SemaphoreSubmit signals[2];
    uint32_t signal_count = 0;

    signals[signal_count++] = extra_signal;

    // 主帧车道（A1）：signal 一个递增值，供下一次离屏 prepass await
    // R3-D：只**预览**信号值 —— 硬阻塞或未提交时绝不消耗，否则会留下永不 signal 的
    // 值，下一次 prepass await 它即挂死（见 VKRenderTargetData.h 的同名注释）。
    Semaphore *const main_lane_item = EnsureMainLane();
    uint64_t         main_signal_value = 0u;

    if(main_lane_item)
    {
        main_signal_value = PeekMainLaneSignalValue();
        signals[signal_count++] = SemaphoreSubmit::Signal(main_lane_item,main_signal_value);
    }

    // Submit: wait image_available + upload lane + 调用方额外等待（本帧各离屏 RT 车道）；signal render_finished + 主帧车道
    if(!slot.queue||!slot.image_available||!slot.render_finished||!image||!image->cmd_buf)
    {
        // 前置条件缺失：没有任何 vkQueueSubmit* 被调用 ⇒ 确定性「未提交」，预留可取消。
        // 仍置 fatal_sync_error（与既有行为一致）：这是 RT/交换链生命周期被破坏，不重试。
        if(tx && reserved)
            tx->CancelReservation(reservation,"wsi-missing-sync-objects");

        ClearQueueSubmission(SyncSubmitStatus::NotSubmitted);
        last_submit_result = SubmitResult::NotSubmitted(qid,"wsi-missing-sync-objects");
        fatal_sync_error    = true;
        acquire_window_open = false;

        LogError("[WSI] Submit 同步对象缺失⇒硬阻塞 slot=%u image=%u queue=%p image_avail=%p render_fin=%p cmd=%p",
                 current_slot,acquired_image,(void*)slot.queue,(void*)(VkSemaphore)slot.image_available,
                 (void*)(VkSemaphore)slot.render_finished,
                 image?(void*)*image->cmd_buf:nullptr);
#if ULRE_ENABLE_DEBUG_BRIDGE
        DebugSnapshotGPU::OnSubmit(image?image->cmd_buf:nullptr,slot.queue,false);
        if(debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"submission_failed");
#endif
        if(frame_submission_failed)
            frame_submission_failed(this,debug_capture_frame);
        return false;
    }

    /* 走 SubmitDetailed 取真实分类结果（Submitted / 确定未提交 / 可能已发出），
     * bool 出口无法区分这三者，而事务的处置完全不同（取消预留 vs 冻结）。 */
    const SubmitResult res = slot.queue->SubmitDetailed(image->cmd_buf,waits,wait_count,
                                                        signals,signal_count);
    last_submit_result = res;

    if(!res.IsSubmitted())
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        // 提交失败 ⇒ 快照成员显式失败并立即释放 staging（命令未被本调用确认执行）。
        DebugSnapshotGPU::OnSubmit(image->cmd_buf,slot.queue,false);
#endif

        if(res.IsDeterministicNotSubmitted())
        {
            /* 确定性证据：驱动调用没有发生（如 fence 槽回收失败）⇒ 取消预留、事务留在
             * Recorded 等丢弃/重试，本帧可以安全重来 ⇒ **不**置 fatal_sync_error。
             * 这是相对旧行为（一律 fatal）的有意改变：旧代码把可重试的未提交当成设备级
             * 故障，会白白毁掉整条链。image 仍归本帧持有者，故关闭 acquire 窗口并请求重建。 */
            if(tx && reserved)
                tx->CancelReservation(reservation,res.reason);

            ClearQueueSubmission(SyncSubmitStatus::NotSubmitted);
            acquire_window_open = false;
            resize_required     = true;

            LogError("[WSI] Submit 确定未提交⇒本帧作废 slot=%u image=%u reason=%s",
                     current_slot,acquired_image,res.reason);
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(debug_capture_target)
                DebugCaptureQueue::FailQueued(debug_capture_target,"submission_failed");
#endif
            if(frame_submission_failed)
                frame_submission_failed(this,debug_capture_frame);
            return false;
        }

        // Failed / Unknown：无法证明驱动未执行 ⇒ 冻结事务（绝不当作未提交，A6/A7）。
        if(tx)
        {
            tx->MarkSubmitUnknown(res.reason);
            if(reserved)
                reservation.Clear();
        }

        ClearQueueSubmission(res.status);
        fatal_sync_error    = true;
        acquire_window_open = false;

        LogError("SwapchainRenderTarget: queue submit failed (slot=%u image=%u status=%s reason=%s)",
                 current_slot,acquired_image,SubmitStatusName(res.status),res.reason);
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"submission_failed");
#endif
        if(frame_submission_failed)
            frame_submission_failed(this,debug_capture_frame);
        return false;
    }

    // 成功提交已包含 image_available 的等待；下次 slot fence 完成后才可再次 signal。
    acquire_wait_pending=false;
    const GpuSubmissionToken &submission_token = res.token;

    // 提交成功 ⇒ 车道值此刻才真正生效（timeline 信号已随本次提交发出）
    if(main_lane_item && main_signal_value)
        CommitMainLaneSignalValue(main_signal_value);

    // 队列提交成功是**独立事实**：此后无论 present 成败、交换链是否重建，
    // GPU 都已接收本帧命令（trace / 历史提交 / R2 状态发布以此为事实来源）。
    PublishQueueSubmission(submission_token);

    // R3-D：事务侧记录同一事实 —— 用**本次调用**返回的 token（禁双采样，§4.2）。
    // 此后 present 失败 / OUT_OF_DATE / resize / 槽位前进都不能把状态退回「未提交」。
    // 注意 `reserved`：真空帧（无附件）没有预留，也就无需绑定；它的退休由
    // `WaitFence/复用收敛` 照常处理（active 引用为 0，退休门天然就绪）。
    if(tx && reserved)
    {
        tx->CommitSubmitted(reservation,submission_token);

        // R4-pre-c：主车道的消费事实也要落在账本上。Present 用量的引用已在
        // `CommitSubmitted` 里带出 tx 级 consumers，但**真空帧**（无 Present 引用）与
        // 只用 Write 用量的帧仍然显示 0；显式登记一次，让「本帧被哪个队列提交并消费」
        // 可断言。Already 属正常（`FrameDiag::Ok()` 已含），故只在异常时出声。
        const FrameDiag cd = tx->AddConsumer(submission_token.queue_instance);
        if(!cd.Ok())
        {
            LogWarning("[WSI] 消费者登记未生效 slot=%u status=%s reason=%s"
                       "（仅记账，不回退提交事实）",
                       current_slot,FrameSubmitStatusName(cd.status),cd.reason?cd.reason:"");
        }
    }

    // P2：绑定真实提交凭据（submit_serial + fence_index 的权威载体）；完成证明前绝不释放 staging。
#if ULRE_ENABLE_DEBUG_BRIDGE
    DebugSnapshotGPU::OnSubmit(image->cmd_buf,slot.queue,true,&submission_token);
#endif

#if ULRE_ENABLE_PROFILING
    // GPU 查询：本帧已提交 = 帧边界。交回本次提交的凭据（禁止用 GetLastSubmittedFenceIndex
    // 事后组装）；内部随即做一次非阻塞回收，早完成的帧更早进历史。
    if(GpuQueryProfiler *gp=GpuQueryProfiler::GetActive())
    {
        gp->SetSubmitQueue(slot.queue);
        gp->FrameSubmitted(slot.queue,submission_token);
    }
#endif

#if ULRE_ENABLE_DEBUG_BRIDGE
    if(debug_capture_target)
        DebugCaptureQueue::Process(this,debug_capture_target,debug_capture_frame);
#endif
    if(frame_submitted)
        frame_submitted(this,debug_capture_frame);

    // ── 帧内回读窗口：本帧已提交、尚未 present ───────────────────────────────
    // 此刻交换链 image 仍是「已 acquire、未 present」，是唯一能对它做布局转换/拷贝的时点。
    // 钩子内（如 ReadbackColorTarget）会排空图形队列，故拷贝拿到的是本帧已完成的画面；
    // 随后 present 照常在 render_finished 上等待，与本窗口无冲突。
    if (in_frame_readback_hook)
    {
        auto hook = std::move(in_frame_readback_hook);
        in_frame_readback_hook = nullptr;      // 一次性：执行后即清除

        hook();
    }

    // Present: wait render_finished
    VkSemaphore rs = *(slot.render_finished);
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores    = &rs;
    present_info.pImageIndices      = &acquired_image;

    VkResult result = slot.queue->Present(&present_info);

    /* R3-E 注入点③：present 失败。真实 present 调用**已经发生**（画面已上交、
     * render_finished 已被等待），这里只改写驱动返回值，用来确定性触发
     * OUT_OF_DATE 重建分支与 fatal_sync_error 分支，验证 A3：present 失败
     * 不得回滚更早已 CommitSubmitted 的事务。默认全关时只有一次 relaxed 原子读。 */
    if (SubmissionFaults::Consume(kSubmissionFaultPresentOutOfDate))
    {
        result = VK_ERROR_OUT_OF_DATE_KHR;
        LogWarning("[WSI] present result injected OUT_OF_DATE (injected-present-out-of-date)");
    }
    else if (SubmissionFaults::Consume(kSubmissionFaultPresentFail))
    {
        result = VK_ERROR_SURFACE_LOST_KHR;
        LogError("[WSI] present result injected failure (injected-present-fail)");
    }

    /* R3-D（A3）：present 的成败**不改动事务状态**。队列提交在更早处已成为既成事实，
     * present 失败（含 OUT_OF_DATE）只影响 WSI 记账与重建决策；在这里把
     * 事务退回「未提交/已丢弃」就是伪造一份与 GPU 相反的账。
     * SUBOPTIMAL 仍算 present 成功（与旧 bool 语义一致：本帧画面已上交）。 */
    last_present_ok = (result==VK_SUCCESS || result==VK_SUBOPTIMAL_KHR);

    // present 之后该 image 已归还交换链 ⇒ 本帧颜色访问窗口关闭（所有路径一致）
    acquire_window_open = false;

    // Advance slot regardless of present result
    current_slot = (current_slot + 1) % slot_count;

    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
    {
        resize_required = true;
        LogWarning("vkQueuePresentKHR: result=%d (OUT_OF_DATE or SUBOPTIMAL)", (int)result);
        return result == VK_SUBOPTIMAL_KHR;
    }
    if (result != VK_SUCCESS)
    {
        fatal_sync_error=true;
        LogError("vkQueuePresentKHR failed, result=%d", (int)result);
        return false;
    }

    return true;
}

SubmitResult SwapchainRenderTarget::SubmitDetailed(const SemaphoreSubmit *extra_waits,
                                                   const uint32_t extra_wait_count)
{
    /* R3-D：证据在 `Submit()` 内部就地生成（`last_submit_result`），这里只负责取回。
     * 不能「调 Submit 之后再拼一个结果」——那是事后组装/双采样，正是 §4.2 禁止的口径。 */
    Submit(extra_waits,extra_wait_count);
    return last_submit_result;
}

bool SwapchainRenderTarget::WaitFence()
{
    // Full drain: wait all slots (use before resize / recreation / descriptor updates)
    bool ok = true;
    for (uint32_t i = 0; i < slot_count; i++)
        if (!sync_slots[i].queue->WaitLastSubmitFence())
            ok = false;

    /* R3-D：全槽排空 ⇒ 每个「已提交」槽的完成都可以证明 ⇒ 顺手把引用退休掉
     *（换链、描述符更新、关停这些路径都靠它收敛，不必等到复用该槽时才补课）。
     * 未提交的槽**不动**：调用方可能正在录制本帧（读回/上传路径），此刻没有任何
     * 「命令已丢弃」的证据，凭空确认丢弃等于销账。 */
    if(ok)
        TxRetireSubmittedSlots("wait-fence");

    return ok;
}

bool SwapchainRenderTarget::WaitQueue()
{
    return sync_slots[current_slot].queue->WaitQueue();
}

Framebuffer* SwapchainRenderTarget::GetFramebuffer()
{
    return swapchain->sc_image[acquired_image].fbo;
}

RenderPass* SwapchainRenderTarget::GetRenderPass()
{
    return swapchain->sc_image[acquired_image].fbo->GetRenderPass();
}

uint32_t SwapchainRenderTarget::GetColorCount()
{
    return 1;   // swapchain always has exactly 1 colour attachment
}

bool SwapchainRenderTarget::hasDepth()
{
    return swapchain->depth_format != VK_FORMAT_UNDEFINED;
}

Texture2D* SwapchainRenderTarget::GetColorTexture(int index)
{
    if (index != 0) return nullptr;
    return swapchain->sc_image[acquired_image].color;
}

Texture2D* SwapchainRenderTarget::GetDepthTexture()
{
    return swapchain->sc_image[acquired_image].depth;
}

DeviceQueue* SwapchainRenderTarget::GetQueue()
{
    return sync_slots[current_slot].queue;
}

RenderCmdBuffer* SwapchainRenderTarget::GetRenderCmdBuffer()
{
    return swapchain->sc_image[acquired_image].cmd_buf;
}

RenderCmdBuffer* SwapchainRenderTarget::BeginRender()
{
    const auto fail_acquired_frame=[this](const char *reason)->RenderCmdBuffer*
    {
        acquire_window_open=false;
        if(acquire_wait_pending)
            resize_required=true;
        LogError("[WSI] acquired frame abandoned slot=%u image=%u reason=%s",
                 current_slot,acquired_image,reason);
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"recording_failed");
#endif
        if(frame_submission_failed)
            frame_submission_failed(this,debug_capture_frame);
        return nullptr;
    };

    if(fatal_sync_error||!acquire_window_open||!swapchain||!swapchain->sc_image
       ||acquired_image>=swapchain->image_count)
    {
        LogError("[WSI] BeginRender without valid acquired image slot=%u image=%u acquired=%d",
                 current_slot,acquired_image,acquire_window_open?1:0);
        return fail_acquired_frame("invalid-acquired-image");
    }

    RenderCmdBuffer* cb = swapchain->sc_image[acquired_image].cmd_buf;
    if (!cb) return fail_acquired_frame("missing-command-buffer");

    /* R3-D：先建立/收敛本槽事务，再开始录制 —— 顺序是刻意的：
     *  - TxEnsure：槽数与 slot_count 对齐（换链后 slot_count 可能变化）；
     *  - TxYieldImageHolders：这张 image 的**原持有槽**若还挂在 Submitted，必须先退休，
     *    否则独占租约拿不到（image 索引与槽号各自推进）；
     *  - TxConvergeForReuse：本槽上一帧的未提交事务在这里走丢弃协议；
     *    收敛失败即硬阻塞（返回 nullptr，绝不录一条没有归属的帧）。
     * 事务不可用（槽数为 0 等）只降级为警告：保持既有行为，不让审计机制阻断渲染。 */
    if(!TxEnsure())
    {
        // 事务不可用只降级为警告：本帧不纳入事务审计，但渲染照常（保持既有行为）
        LogWarning("[WSI] 帧事务不可用 slot=%u cap=%u ⇒ 本帧不纳入事务审计",current_slot,tx_slot_cap);
    }
    else
    {
        TxYieldImageHolders();

        if(!TxConvergeForReuse(current_slot))
        {
            LogError("[WSI] BeginRender 事务未收敛⇒硬阻塞 slot=%u image=%u",current_slot,acquired_image);
            return fail_acquired_frame("transaction-not-converged");
        }
    }

    if(!TxConvergeUseSet(cb,"image-reuse"))
        return fail_acquired_frame("command-uses-not-converged");

    if(!cb->Begin())
    {
        LogError("[WSI] BeginRender failed slot=%u image=%u cmd=%p",
                 current_slot,acquired_image,(void*)(VkCommandBuffer)*cb);
        return fail_acquired_frame("command-begin-failed");
    }

    // vkBeginCommandBuffer 成功 = 上一段录制内容已重置且从未提交 ⇒ 待确认的丢弃成立
    TxConfirmPendingDiscard(current_slot);
    TxOpen(current_slot);
    // Dynamic Rendering：不再 BindFramebuffer——附件由 RenderSystemCore::BeginRenderPass
    // 经 IRenderTarget::GetColorAttachment/GetDepthAttachment 提供（见 VKCommandBuffer.h）
    return cb;
}

void SwapchainRenderTarget::EndRender()
{
    RenderCmdBuffer* cb = swapchain->sc_image[acquired_image].cmd_buf;
    if (!cb)
        return;

    /* R3-D：录制结束的结果要进事务。成功 ⇒ MarkRecorded（Submit 才允许 PrepareSubmit）；
     * 失败 ⇒ 请求丢弃（命令缓冲状态不可信，绝不能当作「已录制」提交出去）。 */
    const bool ended = cb->End();
    TxMarkEnd(ended,ended ? nullptr : "end-failed");
}

}//namespace hgl::vk
