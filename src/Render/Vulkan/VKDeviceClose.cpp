#include<hgl/render/vulkan/VKDeviceClose.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

const char * DeviceCloseStatusName(DeviceCloseStatus status)
{
    switch(status)
    {
    case DeviceCloseStatus::Closed:               return "Closed";
    case DeviceCloseStatus::GatePrepared:         return "GatePrepared";
    case DeviceCloseStatus::ResourcesRetired:      return "ResourcesRetired";
    case DeviceCloseStatus::RetirementSealed:     return "RetirementSealed";
    case DeviceCloseStatus::Blocked:              return "Blocked";
    case DeviceCloseStatus::DeviceLostFinalized:  return "DeviceLostFinalized";
    case DeviceCloseStatus::DeviceLostLeaked:     return "DeviceLostLeaked";
    case DeviceCloseStatus::Error:                break;
    }
    return "Error";
}

const char * DeviceCloseStageName(DeviceCloseStage stage)
{
    switch(stage)
    {
    case DeviceCloseStage::None:              return "None";
    case DeviceCloseStage::StopAdmissions:    return "StopAdmissions";
    case DeviceCloseStage::StopProducers:     return "StopProducers";
    case DeviceCloseStage::ResolveRecorded:   return "ResolveRecorded";
    case DeviceCloseStage::DrainSubmitted:    return "DrainSubmitted";
    case DeviceCloseStage::Quiesce:           return "Quiesce";
    case DeviceCloseStage::RetireResources:   return "RetireResources";
    case DeviceCloseStage::CloseDomains:      return "CloseDomains";
    case DeviceCloseStage::SealUseIndex:      return "SealUseIndex";
    case DeviceCloseStage::DrainUseIndex:     return "DrainUseIndex";
    case DeviceCloseStage::DestroyDependents: return "DestroyDependents";
    case DeviceCloseStage::DestroyDevice:     return "DestroyDevice";
    }
    return "Unknown";
}

const DeviceClosePolicy & DeviceClosePolicy::Default()
{
    static const DeviceClosePolicy kDefault;
    return kDefault;
}

AnsiString DeviceCloseReport::ToString() const
{
    // 单行、键值对形式：台架、probe 日志与 audit_sync_trace 都能按同一口径对齐。
    // 拼接一律走 operator+（成员版对 const T* 是精确匹配），避免与
    // operator+=(StringView) 的自由函数重载产生歧义。
    AnsiString s = "status=";
    s = s + DeviceCloseStatusName(status);
    s = s + " stage=";
    s = s + DeviceCloseStageName(stage);
    s = s + " identity=";
    s = s + AnsiString::numberOf(device_identity);
    s = s + " lost=";
    s = s + (device_lost ? "1" : "0");
    s = s + " attempts=";
    s = s + AnsiString::numberOf(attempts);
    s = s + " rings=";
    s = s + AnsiString::numberOf(rings_left);
    s = s + " domains=";
    s = s + AnsiString::numberOf(domains_left);
    s = s + " records=";
    s = s + AnsiString::numberOf(records_left);
    s = s + " leases=";
    s = s + AnsiString::numberOf(leases_left);
    s = s + " untracked=";
    s = s + AnsiString::numberOf(untracked_ops);
    s = s + " rt_refs=";          // R3-C：事务侧残余（关闭判据：0）
    s = s + AnsiString::numberOf(resource_refs);
    s = s + " rt_discards=";
    s = s + AnsiString::numberOf(resource_discards);
    s = s + " rt_live=";
    s = s + AnsiString::numberOf(resource_live_tx);
    s = s + " blockage=";
    s = s + AnsiString::numberOf(blockage.unproven_submitted);
    s = s + "/";
    s = s + AnsiString::numberOf(blockage.unresolved_reserved);
    s = s + "/";
    s = s + AnsiString::numberOf(blockage.outstanding_leases);
    s = s + "/";
    s = s + AnsiString::numberOf(blockage.device_lost_records);
    // R3-E：借用/录制/依赖租约/在途释放任务；rh9-dispatch-lifecycle 在**末尾**追加
    // 已录制未提交段。前四段位置保持不变，历史日志样本与既有子串断言无需改写。
    s = s + " res_blockage=";
    s = s + AnsiString::numberOf(resource_blockage.borrow_slots);
    s = s + "/";
    s = s + AnsiString::numberOf(resource_blockage.recording_units);
    s = s + "/";
    s = s + AnsiString::numberOf(resource_blockage.dependency_leases);
    s = s + "/";
    s = s + AnsiString::numberOf(resource_blockage.pending_release_tasks);
    s = s + "/";
    s = s + AnsiString::numberOf(resource_blockage.recorded_units);
    // R1-c：外部消费者份额单独一段（追加在末尾，保持前五段位置不变）。
    s = s + "/";
    s = s + AnsiString::numberOf(resource_blockage.external_holders);
    s = s + " res_domains=";
    s = s + AnsiString::numberOf(resource_blockage.domains_alive);
    s = s + "/";
    s = s + AnsiString::numberOf(resource_blockage.domains_closing);
    s = s + " use_index=";
    s = s + AnsiString::numberOf(use_index_leases);
    s = s + "/";
    s = s + AnsiString::numberOf(use_index_in_flight);
    s = s + " vk=";
    s = s + AnsiString::numberOf(static_cast<int>(vk_result));
    // 第三轮：跨重试的阶段事实。Blocked 不等于零副作用，必须一眼可见。
    s = s + " retired=";
    s = s + (resources_retired ? "1" : "0");
    s = s + " domains_closed=";
    s = s + (domains_closed ? "1" : "0");
    s = s + " dep_destroyed=";
    s = s + (dependents_destroyed ? "1" : "0");

    if(!reason.IsEmpty())
        s = s + " reason=" + reason;

    return s;
}

namespace
{

    /// 阶段实现未填原因时补一个，保证 Blocked/Error 永远可追溯（§4.6）。
    void EnsureReason(DeviceCloseReport &io,const char *stage_name)
    {
        if(io.reason.IsEmpty())
            io.reason = AnsiString("stage ") + AnsiString(stage_name) +
                        AnsiString(" reported failure without a reason");
    }

    void SleepBounded(const DeviceClosePolicy &policy)
    {
        if(policy.retry_sleep_us==0ull)
            return;

        // SleepSecond 以秒为单位：微秒预算换算成小数秒。
        SleepSecond(static_cast<PreciseTime>(policy.retry_sleep_us)/static_cast<PreciseTime>(1000000ull));
    }

    /// 设备丢失终态出口：跳过 GPU 静默，但**不**跳过 CPU 侧索引访问者排空。
    DeviceCloseStatus FinalizeDeviceLost(IDeviceCloseHooks &hooks,const DeviceClosePolicy &policy,
                                        DeviceCloseReport &report)
    {
        report.device_lost = true;
        const bool use_index_drain_already_failed =
            report.stage == DeviceCloseStage::DrainUseIndex;

        // A lost GPU removes completion-proof requirements, not CPU submitters.
        // Close admission and drain the whole submit transaction before touching
        // either the use index or any contributor dependency.
        report.stage = DeviceCloseStage::StopAdmissions;
        if(!hooks.StopAdmissions(report))
        {
            EnsureReason(report,DeviceCloseStageName(report.stage));
            report.status = DeviceCloseStatus::Blocked;
            return report.status;
        }

        report.stage = DeviceCloseStage::DrainSubmitted;
        if(!hooks.DrainSubmitAdmissions(policy,report))
        {
            EnsureReason(report,DeviceCloseStageName(report.stage));
            report.status = DeviceCloseStatus::Blocked;
            report.reason = AnsiString("device lost: CPU submitters not drained; context retained: ") +
                            report.reason;
            MLogWarningF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
            return report.status;
        }

        // 丢失只免除「等待 GPU 完成证明」，不免除「等待 CPU 线程退出索引」。
        // 仍有 acquire 窗口/访问租约时，销毁依赖或属性会让它们踩到悬垂对象。
        if(!use_index_drain_already_failed)
        {
            report.stage = DeviceCloseStage::DrainUseIndex;

            if(!hooks.DrainUseIndex(policy,report))
            {
                EnsureReason(report,DeviceCloseStageName(report.stage));
                report.status = DeviceCloseStatus::Blocked;
                report.reason = AnsiString("device lost: CPU use-index users not drained; context retained: ") +
                                report.reason;
                MLogWarningF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
                return report.status;
            }
        }
        else
        {
            // 本次调用已经在 DrainUseIndex 失败；终态出口不得把同一失败当成可拆除。
            EnsureReason(report,DeviceCloseStageName(report.stage));
            report.status = DeviceCloseStatus::Blocked;
            report.reason = AnsiString("device lost: CPU use-index users not drained; context retained: ") +
                            report.reason;
            MLogWarningF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
            return report.status;
        }

        // The lost-device path still retires CPU-owned resource trees. Their
        // managed-access leases remain available until SealUseIndex below; only
        // destruction of their modules is deferred until after that seal.
        if(!report.resources_retired)
        {
            report.stage = DeviceCloseStage::RetireResources;
            if(!hooks.RetireResources(report))
            {
                EnsureReason(report,DeviceCloseStageName(report.stage));
                report.status = DeviceCloseStatus::DeviceLostLeaked;
                MLogErrorF(Vulkan,"[CLOSE] device-lost: resource retirement incomplete; context retained ({})",
                          report.reason.c_str());
                return report.status;
            }
            report.resources_retired = true;
            report.domains_closed = true;
        }

        if(!report.use_index_retirement_closed)
        {
            report.stage = DeviceCloseStage::SealUseIndex;
            if(!hooks.SealUseIndex(policy,report))
            {
                EnsureReason(report,DeviceCloseStageName(report.stage));
                report.status = DeviceCloseStatus::Blocked;
                report.reason = AnsiString("device lost: retirement access not drained; context retained: ") +
                                report.reason;
                MLogWarningF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
                return report.status;
            }
            report.use_index_retirement_closed = true;
        }

        report.stage = DeviceCloseStage::DestroyDependents;
        if(!report.dependents_destroyed)
        {
            if(hooks.DestroyDependents(report))
            {
                report.dependents_destroyed = true;
            }
            else
            {
                // 依赖树没拆完 ⇒ 绝不能再拆设备（部分拆除会留下悬垂依赖），
                // 也不能报终态成功：整组上下文保留，明确标注为泄漏。
                EnsureReason(report,DeviceCloseStageName(report.stage));
                report.status = DeviceCloseStatus::DeviceLostLeaked;
                MLogErrorF(Vulkan,"[CLOSE] device-lost: DestroyDependents incomplete; context retained ({})",
                          report.reason.c_str());
                return report.status;
            }
        }

        report.stage = DeviceCloseStage::DestroyDevice;
        if(!hooks.DestroyDeviceOnLost(report))
        {
            MLogErrorF(Vulkan,"[CLOSE] device-lost finalize failed: {}",report.reason.c_str());
            report.status = DeviceCloseStatus::Error;
            return report.status;
        }

        report.status = DeviceCloseStatus::DeviceLostFinalized;
        if(report.reason.IsEmpty())
            report.reason = "device lost; finalized without quiesce";

        MLogWarningF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
        return report.status;
    }

    /// 阶段失败后的统一裁决：先判设备丢失终态，再区分 Blocked / Error。
    DeviceCloseStatus FailStage(IDeviceCloseHooks &hooks,const DeviceClosePolicy &policy,
                                DeviceCloseReport &report,bool blocked_allowed)
    {
        if(policy.finalize_on_device_lost && !policy.prepare_gate_only && hooks.IsDeviceLost())
            return FinalizeDeviceLost(hooks,policy,report);

        if(hooks.IsDeviceLost())
        {
            // 宿主明确拒绝「丢失即终态拆除」：此时只能上报，绝不进入静默点，
            // 也绝不销毁任何东西（理由必须无条件写明，否则审计看不出为何没走终态出口）。
            report.device_lost = true;

            const AnsiString prior = report.reason;
            report.reason = "device lost but finalize_on_device_lost=false";
            if(!prior.IsEmpty())
                report.reason = report.reason + ": " + prior;

            report.status = DeviceCloseStatus::Error;
            return report.status;
        }

        report.status = blocked_allowed ? DeviceCloseStatus::Blocked : DeviceCloseStatus::Error;
        return report.status;
    }

}//namespace

DeviceRetireVerdict EvaluateDeviceRetire(const ShutdownBlockage &blockage,bool has_device,
                                        bool tracker_present,bool device_lost,bool quiesce_proven)
{
    DeviceRetireVerdict verdict;
    verdict.blockage = blockage;

    if(!has_device)
    {
        verdict.can_retire = true;
        verdict.vacuous    = true;
        verdict.status     = DeviceCloseStatus::Closed;
        verdict.reason     = "no device: nothing to retire";
        return verdict;
    }

    if(!tracker_present)
    {
        verdict.can_retire = true;
        verdict.vacuous    = true;
        verdict.status     = DeviceCloseStatus::Closed;
        verdict.reason     = "no submission tracker: no in-flight evidence to wait for";
        return verdict;
    }

    if(device_lost)
    {
        // 丢失设备上销毁 GPU 依赖对象已无意义：整棵树保活，由宿主上报后处置。
        verdict.can_retire  = false;
        verdict.device_lost = true;
        verdict.status      = DeviceCloseStatus::DeviceLostFinalized;
        verdict.reason      = AnsiString("device lost: retire skipped, tree retained (lost_records=") +
                              AnsiString::numberOf(blockage.device_lost_records) +
                              AnsiString(")");
        return verdict;
    }

    if(quiesce_proven)
    {
        verdict.can_retire = true;
        verdict.status     = DeviceCloseStatus::Closed;
        verdict.reason     = "device quiesced: single wait point already passed";
        return verdict;
    }

    if(!blockage.BlocksClose())
    {
        verdict.can_retire = true;
        verdict.status     = DeviceCloseStatus::Closed;
        return verdict;
    }

    verdict.can_retire = false;
    verdict.status     = DeviceCloseStatus::Blocked;
    verdict.reason     = AnsiString("unproven=") + AnsiString::numberOf(blockage.unproven_submitted) +
                         AnsiString(" reserved=") + AnsiString::numberOf(blockage.unresolved_reserved) +
                         AnsiString(" leases=") + AnsiString::numberOf(blockage.outstanding_leases);
    return verdict;
}

DomainCloseVerdict EvaluateDomainClose(const ResourceCloseBlockage &blockage,bool quiesce_proven,bool device_lost)
{
    DomainCloseVerdict verdict;
    verdict.blockage = blockage;

    if(device_lost)
    {
        // 与 EvaluateDeviceRetire 同口径：丢失设备上再关域没有意义，整棵树保活上报。
        verdict.device_lost = true;
        verdict.status      = DeviceCloseStatus::DeviceLostFinalized;
        verdict.reason      = "device lost: domain close skipped, tree retained";
        return verdict;
    }

    if(!quiesce_proven)
    {
        // 清域必须晚于回收：否则会把仍可能在飞的使用从域里抹掉。
        verdict.status = DeviceCloseStatus::Blocked;
        verdict.reason = "domain close requires the single quiesce point to be passed";
        return verdict;
    }

    if(blockage.BlocksClose())
    {
        verdict.status = DeviceCloseStatus::Blocked;
        verdict.reason = AnsiString("domain close blocked: borrow=") +
                         AnsiString::numberOf(blockage.borrow_slots) +
                         AnsiString(" recording=") +
                         AnsiString::numberOf(blockage.recording_units) +
                         AnsiString(" recorded=") +
                         AnsiString::numberOf(blockage.recorded_units) +
                         AnsiString(" dep_leases=") +
                         AnsiString::numberOf(blockage.dependency_leases) +
                         AnsiString(" release_tasks=") +
                         AnsiString::numberOf(blockage.pending_release_tasks) +
                         AnsiString(" external_holders=") +
                         AnsiString::numberOf(blockage.external_holders);
        return verdict;
    }

    verdict.can_close = true;
    verdict.status    = DeviceCloseStatus::Closed;
    return verdict;
}

RingTeardownVerdict EvaluateRingTeardown(uint32_t registered_rings,uint32_t total_rings)
{
    RingTeardownVerdict verdict;

    verdict.registered = registered_rings>total_rings ? total_rings : registered_rings;
    verdict.kept_alive = total_rings-verdict.registered;
    verdict.wrapper_leak = verdict.registered!=0u;

    return verdict;
}

DeviceCloseStatus RunDeviceCloseStateMachine(IDeviceCloseHooks &hooks,const DeviceClosePolicy &policy,DeviceCloseReport &report)
{
    report.status = DeviceCloseStatus::Error;
    report.stage  = DeviceCloseStage::None;
    report.reason.Clear();
    report.blockage = ShutdownBlockage();
    report.resource_blockage = ResourceCloseBlockage();
    report.use_index_leases = 0u;
    report.use_index_in_flight = 0u;
    report.use_index_gate_drained = false;
    report.quiesce_proven = false;

    /* ── 预检门：只做 CPU 访问排空 ─────────────────────────────────────── */
    // 宿主必须在退休资源、清域、拆依赖之前调用它。这里刻意**不**跑静默、
    // 不跑提交排空、不跑资源占用闸：那些闸门的证据（借用/录制）有一部分正是
    // 由后续退休释放的，放进预检会形成「等退休 → 退休等闸门」的循环。
    // 预检只回答一件事：还有没有 CPU 访问者停留在用途索引里。
    if(policy.prepare_gate_only)
    {
        report.stage = DeviceCloseStage::DrainUseIndex;

        if(!hooks.DrainUseIndex(policy,report))
        {
            EnsureReason(report,DeviceCloseStageName(report.stage));
            return FailStage(hooks,policy,report,true);
        }

        report.use_index_gate_drained = true;
        report.status = DeviceCloseStatus::GatePrepared;
        if(report.reason.IsEmpty())
            report.reason = "gate prepared: use-index drained; device not quiesced, nothing retired or destroyed";
        return report.status;
    }

    /* ── StopAdmissions ─────────────────────────────────────────────── */
    report.stage = DeviceCloseStage::StopAdmissions;
    if(!hooks.StopAdmissions(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,false);
    }

    /* ── StopProducers ──────────────────────────────────────────────── */
    report.stage = DeviceCloseStage::StopProducers;
    if(!hooks.StopProducers(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,false);
    }

    /* ── ResolveRecorded ────────────────────────────────────────────── */
    report.stage = DeviceCloseStage::ResolveRecorded;
    if(!hooks.ResolveRecorded(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,false);
    }

    /* ── DrainSubmitted（有限重试；失败=Blocked，不得销毁任何东西）────── */
    report.stage = DeviceCloseStage::DrainSubmitted;
    bool drained = false;
    const uint32_t attempts = (policy.drain_attempts!=0u)?policy.drain_attempts:1u;

    for(uint32_t a=0u; a<attempts; ++a)
    {
        report.attempts = a+1u;
        hooks.SampleResidual(report);

        if(policy.finalize_on_device_lost && !policy.prepare_gate_only && hooks.IsDeviceLost())
            return FinalizeDeviceLost(hooks,policy,report);

        if(hooks.DrainSubmitted(policy,report))
        {
            drained = true;
            break;
        }

        if(a+1u<attempts)
            SleepBounded(policy);
    }

    hooks.SampleResidual(report);

    if(!drained)
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,true);
    }

    // 闸门：证据不可判定 ⇒ 推迟关闭。此后任何 vkDestroy 都被禁止（§3.3-3）。
    // 资源侧只计**外部持有者**占用（借用/录制/已录制未提交/依赖租约）。在途释放任务要靠完成证明
    // 收敛，而完成证明要靠本协议推进，在此阻塞就是真正的租约循环；它由贡献者在
    // RetireResources 里驱动到终态，清域阶段再校验（见 ResourceCloseBlockage）。
    const bool tracker_blocks  = report.blockage.BlocksClose();
    const bool resource_blocks = report.resource_blockage.BlocksBeforeQuiesce();

    if(tracker_blocks || resource_blocks)
    {
        if(policy.finalize_on_device_lost && !policy.prepare_gate_only && hooks.IsDeviceLost())
            return FinalizeDeviceLost(hooks,policy,report);

        report.status = DeviceCloseStatus::Blocked;
        if(report.reason.IsEmpty())
        {
            if(tracker_blocks)
            {
                report.reason = AnsiString("close blocked by tracker evidence: unproven=") +
                                AnsiString::numberOf(report.blockage.unproven_submitted) +
                                AnsiString(" reserved=") +
                                AnsiString::numberOf(report.blockage.unresolved_reserved) +
                                AnsiString(" leases=") +
                                AnsiString::numberOf(report.blockage.outstanding_leases);
            }

            if(resource_blocks)
            {
                const AnsiString occ = AnsiString("borrow=") +
                                       AnsiString::numberOf(report.resource_blockage.borrow_slots) +
                                       AnsiString(" recording=") +
                                       AnsiString::numberOf(report.resource_blockage.recording_units) +
                                       AnsiString(" recorded=") +
                                       AnsiString::numberOf(report.resource_blockage.recorded_units) +
                                       AnsiString(" dep_leases=") +
                                       AnsiString::numberOf(report.resource_blockage.dependency_leases) +
                                       AnsiString(" external_holders=") +
                                       AnsiString::numberOf(report.resource_blockage.external_holders);

                if(report.reason.IsEmpty())
                    report.reason = AnsiString("close blocked by resource occupancy: ") + occ;
                else
                    report.reason = report.reason + "; resource occupancy: " + occ;
            }
        }
        MLogInfoF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
        return report.status;
    }

    /* ── Quiesce（唯一设备级静默点，进入即不可中断）───────────────────── */
    // 预检门**不能**代替静默：`use_index_gate_drained` 只说明 CPU 访问者已
    // 排空，与 GPU 完成证明是两件事。预检完成时只跳过索引排空这一步。
    const bool gate_done = hooks.GateAlreadyDrained();

    if(hooks.IsDeviceLost())
    {
        // 已丢失就不进静默点：`vkDeviceWaitIdle` 在丢失设备上的返回时机不是规范保证。
        if(policy.finalize_on_device_lost && !policy.prepare_gate_only)
            return FinalizeDeviceLost(hooks,policy,report);

        report.device_lost = true;
        report.reason = "device lost before quiesce; finalize_on_device_lost=false refuses the terminal exit";
        report.status = DeviceCloseStatus::Error;
        MLogErrorF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
        return report.status;
    }

    report.stage = DeviceCloseStage::Quiesce;
    if(!hooks.Quiesce(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,false);
    }

    report.quiesce_proven = true;

    if(gate_done)
    {
        // 同一设备上预检门已经排空过 CPU 访问者：不重复排空，但静默仍必须
        // 真实发生（上面刚做）。报告如实保留两道事实互相独立。
        report.use_index_gate_drained = true;
    }
    else
    {
        /* ── DrainUseIndex（唯一可重试的 post-quiesce 阻塞点）───────────── */
        // 必须在 RetireResources / CloseDomains **之前**：这两阶段会退休资源、
        // 摘除贡献者，而仍在索引里的 CPU 访问者可能依赖它们。放在前面，失败时
        // 一个资源都没退休、一个域都没清。
        report.stage = DeviceCloseStage::DrainUseIndex;
        if(!hooks.DrainUseIndex(policy,report))
        {
            EnsureReason(report,DeviceCloseStageName(report.stage));
            return FailStage(hooks,policy,report,true);
        }

        report.use_index_gate_drained = true;
    }

    /* ── RetireResources ────────────────────────────────────────────── */
    report.stage = DeviceCloseStage::RetireResources;

    // 静默证明必须覆盖到退休开始：期间若仍有新提交，旧证明已失效，
    // 不能用一个「曾经空闲过」的事实去销毁 GPU 依赖对象。
    if(!hooks.QuiesceStillProven())
    {
        report.quiesce_proven = false;
        report.reason = "quiesce proof invalidated by a submission after the wait point";

        if(policy.finalize_on_device_lost && hooks.IsDeviceLost())
            return FinalizeDeviceLost(hooks,policy,report);

        report.status = DeviceCloseStatus::Blocked;
        MLogWarningF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
        return report.status;
    }

    if(!hooks.RetireResources(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        // 已过静默点：无法再退回 Blocked，只能作为 Error 上报（依赖树由宿主保留）。
        return FailStage(hooks,policy,report,false);
    }
    report.resources_retired = true;

    /* ── CloseDomains（清域：资源句柄域走准入关闭，不是违约兜底）──────── */
    report.stage = DeviceCloseStage::CloseDomains;
    if(!hooks.CloseDomains(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        // 已过静默点：无法再退回 Blocked，只能作为 Error 上报（域由宿主保留）。
        return FailStage(hooks,policy,report,false);
    }
    report.domains_closed = true;

    /* ── SealUseIndex（退休期结束：管理侧证据访问也关闭并排空）──────────── */
    // 必须在 DestroyDependents/DestroyDevice 之前：此后任何管理访问都可能
    // 触碰即将销毁的依赖树。失败=尚未销毁任何东西，可重试。
    report.stage = DeviceCloseStage::SealUseIndex;
    if(!hooks.SealUseIndex(policy,report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,true);
    }
    report.use_index_retirement_closed = true;

    /* ── DestroyDependents ──────────────────────────────────────────── */
    report.stage = DeviceCloseStage::DestroyDependents;
    if(!hooks.DestroyDependents(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,false);
    }
    report.dependents_destroyed = true;

    /* ── DestroyDevice ──────────────────────────────────────────────── */
    report.stage = DeviceCloseStage::DestroyDevice;
    if(!hooks.DestroyDevice(report))
    {
        EnsureReason(report,DeviceCloseStageName(report.stage));
        return FailStage(hooks,policy,report,false);
    }

    report.status = DeviceCloseStatus::Closed;
    if(report.reason.IsEmpty())
        report.reason = "closed";

    MLogInfoF(Vulkan,"[CLOSE] {}",report.ToString().c_str());
    return report.status;
}

}//namespace hgl::render::vulkan
