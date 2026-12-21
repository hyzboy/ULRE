/**
 * TestProductionTokenContract —— rh7-production-token-contract：生产侧
 * 「录制期声明用途 → 提交凭据绑定 → 未提交撤销 / 未知隔离」的统一契约。
 *
 * ── 为什么是源码契约 ────────────────────────────────────────────────────────
 *
 * 这条契约横跨命令缓冲、共享证据组、帧事务与各资源的退休闸门，每一环都要真实
 * VkDevice / VkQueue / Fence 才能跑起来，而 `src/ecs/tests` 下没有图形设备
 * （同 TestRetirementCredentialClock / TestSubmissionEvidenceChain 的限制）。
 * 但本节点要回答的不是「设备怎么工作」，而是「**用途是不是只能在录制期声明、
 * 凭据是不是只能由真实成功提交产生、拿不到凭据时是不是只能拒绝而不是假装成功**」。
 * 这些命题在源码层面是可判定的：任何一处被改回「提交返回后补记用途」「无凭据也
 * 受理退役」「驱动没被触碰却留下悬挂预留」，本测试立刻失败。
 *
 * ── 与 TestSubmissionEvidenceChain 的分工 ──────────────────────────────────
 *
 * 后者钉住的是 VKQueue → SubmissionTracker → RenderTargetData →
 * ClusterSelectionSlot 这条**单链**上的凭据产生与消费。本文件补的是它没有覆盖
 * 的两块：①命令缓冲 use set 侧的四态收敛与全有全无提交；②十五个
 * `rh7-*-retire` 节点各自退役入口的**凭据形状普查**。
 *
 * ── 四族凭据形状（普查按族断言，不强求统一签名）────────────────────────────
 *
 * A 族（GPU 对象环）：Retire*(handle, const GpuSubmissionToken &, reason)，
 *    无有效 token 一律 RejectedNoToken。
 * B 族（全局 SSBO 行）：以**成功提交序号**导出的 ready_epoch 为水位，
 *    未知一律 UINT64_MAX（永久 pin），绝不用帧计数。
 * C 族（引用行池）：ByEvidence 变体只认行自身的 touch serial，
 *    无记账时 fail-closed 拒绝，不得退化成「立即归还」。
 * D 族（CPU 侧 / 静默期）：geometry / target / font / sampler **刻意不带 token**
 *    （见 r4-correction §87.4 / §88.5 / §89.5），本测试断言它们没有伪造出
 *    按凭据退役的入口，并钉住关闭序列的先后。
 *
 * 本文件**不改变任何生产行为**：不新增入口、不修改签名、不接线任何调用点
 * （零调用者入口的接线归 rh7-production-retire-wiring / rh7-unpin-gate）。
 * 注意：所有源码匹配串必须是纯 ASCII —— 源文件里的中文注释与 MSVC 代码页相关，
 * 拿它当 needle 会随编码环境漂移。
 */

#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>



namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestProductionTokenContract 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        char filtered[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
        {
            int f = 0;
            for (int64 i = 0; i < got; ++i) { if (chunk[i] != '\r') filtered[f++] = chunk[i]; }
            if (f > 0) out_text.Strcat(filtered, f);
        }
        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    { return strstr(src.c_str(), needle) != nullptr; }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin) return false;
        const char *end = strstr(begin, end_needle);
        if (!end) return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    // fail-closed：段落定位失败同样判不通过，绝不把「找不到」当成「不存在」。
    bool SegmentLacks(const AnsiString &src, const char *begin_needle,
                      const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin) return false;
        const char *end = strstr(begin, end_needle);
        if (!end) return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) == nullptr;
    }

    bool OrderedAfter(const AnsiString &src, const char *anchor,
                      const char *first, const char *second)
    {
        const char *base = strstr(src.c_str(), anchor);
        if (!base) return false;
        const char *p1 = strstr(base, first);
        if (!p1) return false;
        const char *p2 = strstr(base, second);
        if (!p2) return false;
        return p1 < p2;
    }

    // ── PT-1：用途只能在录制期声明，且帧事务先于本地集合表态 ────────────────
    void TestRecordingGate(const AnsiString &use_set_src, const AnsiString &cb_hdr,
                           const AnsiString &use_set_hdr)
    {
        const char *B_ADD  = "FrameDiag ResourceUseSet::AddUseWithDeps(";
        const char *E_ADD  = "FrameDiag ResourceUseSet::ExecuteSecondary(";
        const char *B_SEC  = "FrameDiag ResourceUseSet::ExecuteSecondary(";
        const char *E_SEC  = "FrameDiag ResourceUseSet::PrepareSubmit(";
        const char *B_BEG  = "FrameDiag ResourceUseSet::BeginRecording()";
        const char *E_BEG  = "FrameDiag ResourceUseSet::EndRecording()";
        const char *B_END  = "FrameDiag ResourceUseSet::EndRecording()";
        const char *E_END  = "FrameDiag ResourceUseSet::AddUse(";
        const char *B_DISP = "FrameDiag RecordDispatchUse(const ResourceIdentity &key,ResourceUsage usage)";
        const char *E_DISP = "bool global_sets_bound=false;";

        Check(SegmentContains(use_set_src, B_BEG, E_BEG, "if(state!=ResourceUseSetState::Open)"),
              "PT-1a BeginRecording 只接受 Open");
        Check(SegmentContains(use_set_src, B_BEG, E_BEG, "\"already-recording\""),
              "PT-1b 重复 BeginRecording 判 Already");
        Check(SegmentContains(use_set_src, B_BEG, E_BEG, "tx->MarkRecording();"),
              "PT-1c BeginRecording 同步帧事务");
        Check(SegmentContains(use_set_src, B_END, E_END, "if(state!=ResourceUseSetState::Recording)"),
              "PT-1d EndRecording 只接受 Recording");
        Check(SegmentContains(use_set_src, B_END, E_END, "tx->MarkRecorded(owner)"),
              "PT-1e EndRecording 先取得事务的 Recorded 表态");
        Check(SegmentContains(use_set_src, B_END, E_END, "state=ResourceUseSetState::Recorded;")
                  && SegmentContains(use_set_src, B_END, E_END, "SyncDispatchCensusLocked();"),
              "PT-1f EndRecording 只收敛状态/派发普查（闭包已增量维护，不重算全图）");

        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "if(state!=ResourceUseSetState::Recording)"),
              "PT-1g AddUseWithDeps 只接受 Recording");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "\"not-recording\""),
              "PT-1h 非录制期声明用途判 Rejected");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "\"closing-no-new-use\""),
              "PT-1i 关闭中不得新增用途");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "GetResourceIdentityStatusName(id_status)"),
              "PT-1j 结构无效身份按具体原因判 Invalid");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "pre_reason")
                  && strstr(use_set_src.c_str(), "\"use-capacity-exhausted\"") != nullptr,
              "PT-1k 定长用途容量不足由预检给出原因并判 Blocked");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "PrecheckUseLocked(key,usage,deps,dep_count,new_count,pre_reason)"),
              "PT-1l R1 预检结果与可诊断原因在登记前产出");
        Check(strstr(use_set_src.c_str(), "\"dependency-cycle\"") != nullptr
                  && strstr(use_set_src.c_str(), "\"exclusive-usage-conflict\"") != nullptr,
              "PT-1l2 真实依赖环与独占用途冲突必须分别命名");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD, "PrecheckUseLocked(key,usage,deps,dep_count,new_count,pre_reason)"),
              "PT-1m 预检先于任何登记");
        Check(OrderedAfter(use_set_src, B_ADD,
                           "tx->AcquireHeldResource(key,owner,holder_token,usage,tx_lease)",
                           "d=MergeUseLocked(key,usage,false,false,deps,dep_count,idx,&journal);"),
              "PT-1n 帧事务先取得持有/升级租约，本地集合后以撤销日志登记");
        Check(SegmentContains(use_set_src, B_ADD, E_ADD,
                              "if(tx_primary_new && tx_lease.IsValid())")
              && SegmentContains(use_set_src, B_ADD, E_ADD,
                                 "tx->ReleaseHeldResource(tx_lease,holder_token);")
              && SegmentContains(use_set_src, B_ADD, E_ADD,
                                 "tx->RestoreHeldRead(tx_lease,holder_token);"),
              "PT-1o 本地登记失败必须按新增/升级分别归还或还原事务持有");
        Check(OrderedAfter(use_set_src, B_ADD,
                           "d=MergeUseLocked(key,usage,false,false,deps,dep_count,idx,&journal);",
                           "UpdateClosuresLocked(journal);"),
              "PT-1p 用途登记后只增量更新受影响闭包");

        Check(SegmentContains(use_set_src, B_SEC, E_SEC, "if(state!=ResourceUseSetState::Recording)"),
              "PT-1q 次级集合链入同样只接受 Recording");
        Check(SegmentContains(use_set_src, B_SEC, E_SEC, "\"secondary-not-recorded\""),
              "PT-1r 未录制的次级集合拒绝链入");
        Check(SegmentContains(use_set_src, B_SEC, E_SEC, "\"secondary-is-self\""),
              "PT-1s 自链拒绝");
        Check(SegmentContains(use_set_src, B_SEC, E_SEC, "\"secondary-stale-generation\""),
              "PT-1t 过期代次的次级集合判 Invalid");
        Check(SegmentContains(use_set_src, B_SEC, E_SEC, "hgl::MutexLock guard_first(lock_first);"),
              "PT-1u 双集合按地址定序加锁，避免互锁");

        Check(SegmentContains(cb_hdr, B_DISP, E_DISP, "GetResourceIdentityStatusName(id_status)"),
              "PT-1v RecordDispatchUse 拒绝结构无效身份");
        Check(SegmentContains(cb_hdr, B_DISP, E_DISP,
                              "if(ResourceUseSetState::Recording!=use_set.GetState())"),
              "PT-1w RecordDispatchUse 的状态门在转发之前");
        Check(SegmentContains(cb_hdr, B_DISP, E_DISP, "ResourceUseSetStateName(use_set.GetState())"),
              "PT-1x 拒绝原因取当前状态名，不伪造成功");

        Check(ContainsToken(use_set_hdr, "CommitSubmit(res,token)"),
              "PT-1y 头文件生命周期契约把凭据绑定写在驱动提交之后");
        Check(ContainsToken(use_set_hdr, "struct UseSetReservation"),
              "PT-1z 预留凭据是独立类型（先预留后绑定）");
    }

    // ── PT-2：一次驱动提交对全部参与集合全有或全无 ──────────────────────────
    void TestSubmitAllOrNothing(const AnsiString &queue_src, const AnsiString &use_set_src,
                                const AnsiString &use_set_hdr)
    {
        const char *B_WRAP = "SubmitResult Queue::SubmitDetailed(CommandBuffer *const *cmd_bufs,const uint32_t cb_count,";
        const char *E_WRAP = "bool Queue::Submit(CommandBuffer *cmd_buf,";
        const char *B_PREP = "FrameDiag ResourceUseSet::PrepareSubmitShared(";
        const char *E_PREP = "void ResourceUseSet::CommitSubmit(";
        const char *B_CMT  = "void ResourceUseSet::CommitSubmitShared(";
        const char *E_CMT  = "FrameDiag ResourceUseSet::CancelSubmit(";
        const char *B_GPRE = "FrameDiag UseSetSubmitGroup::Prepare(";
        const char *E_GPRE = "void UseSetSubmitGroup::Commit(const GpuSubmissionToken &token)";
        const char *B_GCMT = "void UseSetSubmitGroup::Commit(const GpuSubmissionToken &token)";
        const char *E_GCMT = "void UseSetSubmitGroup::Cancel(const char *reason)";
        const char *B_RBK  = "void UseSetSubmitGroup::RollbackLocked(const char *reason)";
        const char *E_RBK  = "FrameDiag UseSetSubmitGroup::Prepare(";

        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "group.Prepare(active_sets,active_count)"),
              "PT-2a wrapper 在驱动调用前预留共享证据组");
        Check(OrderedAfter(queue_src, B_WRAP,
                           "group.Prepare(active_sets,active_count)",
                           "SubmitDetailed(vk_cmds,cb_count,waits,wait_count,signals,signal_count)"),
              "PT-2b 预留严格先于 vkQueueSubmit 路径");
        Check(SegmentContains(queue_src, B_WRAP, E_WRAP,
                              "return SubmitResult::NotSubmitted(instance_id,gd.reason);"),
              "PT-2c 组预留失败在驱动前返回 NotSubmitted");
        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "\"group-capacity-exhausted\""),
              "PT-2d 参与集合超容量在驱动前硬阻塞");
        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "group.Commit(result.token)"),
              "PT-2e 只有 Submitted 才把本次 token 交给组");
        Check(OrderedAfter(queue_src, B_WRAP,
                           "SubmitDetailed(vk_cmds,cb_count,waits,wait_count,signals,signal_count)",
                           "group.Commit(result.token)"),
              "PT-2f 绑定发生在驱动返回之后，绝不预先绑定");
        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "if(result.IsSubmitted())"),
              "PT-2g 分派以 SubmitResult 四态为准，不用 bool");

        Check(SegmentContains(use_set_src, B_PREP, E_PREP, "\"closing-no-resubmit\""),
              "PT-2h 关闭中的集合拒绝再提交");
        Check(SegmentContains(use_set_src, B_PREP, E_PREP, "\"one-time-submit\""),
              "PT-2i 一次性集合不得二次提交");
        Check(SegmentContains(use_set_src, B_PREP, E_PREP, "\"reservation-pending\""),
              "PT-2j 已有悬空预留时拒绝再预留");
        Check(SegmentContains(use_set_src, B_PREP, E_PREP, "\"submit-capacity-exhausted\""),
              "PT-2k 提交槽位耗尽判 Blocked");
        Check(SegmentContains(use_set_src, B_PREP, E_PREP, "if(tx && mirror_tx)"),
              "PT-2l 事务预留只在非共享模式下由集合自己做");
        Check(SegmentContains(use_set_src, B_PREP, E_PREP, "++reservation_epoch;"),
              "PT-2m 每次预留推进 epoch，杜绝旧预留复用");

        Check(SegmentContains(use_set_src, B_CMT, E_CMT, "const bool contract_ok = !frozen"),
              "PT-2n 绑定前逐项校验契约");
        Check(SegmentContains(use_set_src, B_CMT, E_CMT, "reservation.epoch==reservation_epoch"),
              "PT-2o 预留 epoch 必须与当前一致");
        Check(SegmentContains(use_set_src, B_CMT, E_CMT, "&& token.IsValid()"),
              "PT-2p 无效 token 不得绑定");
        Check(OrderedAfter(use_set_src, B_CMT,
                           "const bool contract_ok = !frozen",
                           "submits[idx].token  =token;"),
              "PT-2q 校验先于写入凭据");
        Check(SegmentContains(use_set_src, B_CMT, E_CMT, "FreezeLocked(\"submit-contract-violation\");"),
              "PT-2r 契约被违反即冻结，不静默降级");
        Check(SegmentContains(use_set_src, B_CMT, E_CMT, "tx->MarkSubmitUnknown(\"use-set-contract-violation\");"),
              "PT-2s 契约违反同时把事务判为不可判定");
        Check(SegmentContains(use_set_src, B_CMT, E_CMT, "if(tx->IsFrozen())"),
              "PT-2t 共享模式下同步事务终态而不重复绑定");

        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "\"null-use-set-array\""),
              "PT-2u 空数组指针判 Rejected");
        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "\"null-use-set\""),
              "PT-2v 组内空集合判 Rejected");
        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "\"duplicate-use-set\""),
              "PT-2w 同一集合重复入组判 Rejected");
        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "\"group-transaction-capacity\""),
              "PT-2x 事务槽位耗尽同样硬阻塞");
        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "s->PrepareSubmitShared(r,false)"),
              "PT-2y 组内集合走共享预留（不各自绑定事务）");
        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "t->PrepareSubmit(tr)"),
              "PT-2z 每个帧事务只预留一次");
        Check(SegmentContains(use_set_src, B_GPRE, E_GPRE, "RollbackLocked(d.reason);"),
              "PT-2AA 任一参与方失败即整组回滚");
        Check(SegmentContains(use_set_src, B_RBK, E_RBK, "sets[i]->CancelSubmitShared(reservations[i],reason,false);"),
              "PT-2AB 回滚撤销已预留的集合");
        Check(SegmentContains(use_set_src, B_RBK, E_RBK, "transactions[j]->CancelReservation(tx_reservations[j],reason);"),
              "PT-2AC 回滚撤销已预留的事务");
        Check(SegmentContains(use_set_src, B_GCMT, E_GCMT, "transactions[j]->CommitSubmitted(tx_reservations[j],token);"),
              "PT-2AD 组提交把同一 token 绑给事务");
        Check(SegmentContains(use_set_src, B_GCMT, E_GCMT, "sets[i]->CommitSubmitShared(reservations[i],token,false);"),
              "PT-2AE 组提交把同一 token 绑给集合且不重复镜像事务");
        Check(OrderedAfter(use_set_src, B_GCMT,
                           "transactions[j]->CommitSubmitted(tx_reservations[j],token);",
                           "sets[i]->CommitSubmitShared(reservations[i],token,false);"),
              "PT-2AF 事务先绑定，集合随后同步终态");
        Check(ContainsToken(use_set_hdr, "kResourceUseSetMaxGroup"),
              "PT-2AG 组容量是编译期定长（提交路径零分配）");
    }

    // ── PT-3：确定性未提交必须撤销预留；未提交的录制走丢弃协议 ──────────────
    void TestUnsubmittedCancel(const AnsiString &queue_src, const AnsiString &use_set_src,
                               const AnsiString &cb_hdr)
    {
        const char *B_WRAP = "SubmitResult Queue::SubmitDetailed(CommandBuffer *const *cmd_bufs,const uint32_t cb_count,";
        const char *E_WRAP = "bool Queue::Submit(CommandBuffer *cmd_buf,";
        const char *B_CAN  = "FrameDiag ResourceUseSet::CancelSubmitShared(";
        const char *E_CAN  = "FrameDiag ResourceUseSet::ReportCompletion(";
        const char *B_REQ  = "FrameDiag ResourceUseSet::RequestDiscard(const char *reason)";
        const char *E_REQ  = "FrameDiag ResourceUseSet::ConfirmDiscard(";
        const char *B_CFM  = "FrameDiag ResourceUseSet::ConfirmDiscard(";
        const char *E_CFM  = "FrameDiag ResourceUseSet::ConfirmReset(";
        const char *B_RST  = "FrameDiag ResourceUseSet::ConfirmReset(";
        const char *E_RST  = "void ResourceUseSet::MarkSubmitUnknown(const char *reason)";
        const char *B_GCAN = "void UseSetSubmitGroup::Cancel(const char *reason)";
        const char *E_GCAN = "void UseSetSubmitGroup::MarkUnknown(const char *reason)";

        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "else if(result.IsDeterministicNotSubmitted())"),
              "PT-3a 只有确定性未提交才走取消分支");
        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "group.Cancel(result.reason);"),
              "PT-3b 确定性未提交撤销整组预留");
        Check(OrderedAfter(queue_src, B_WRAP,
                           "else if(result.IsDeterministicNotSubmitted())",
                           "group.MarkUnknown(result.reason);"),
              "PT-3c 取消分支与不可判定分支互斥且前者在前");

        Check(SegmentContains(use_set_src, B_CAN, E_CAN, "\"stale-reservation\""),
              "PT-3d 过期预留的取消判 Invalid");
        Check(SegmentContains(use_set_src, B_CAN, E_CAN, "reservation.epoch!=pending_reservation.epoch"),
              "PT-3e 取消同样校验 epoch");
        Check(SegmentContains(use_set_src, B_CAN, E_CAN, "if(tx && mirror_tx)"),
              "PT-3f 共享模式下取消不重复撤销事务");
        Check(SegmentContains(use_set_src, B_CAN, E_CAN, "pending_reservation.Clear();"),
              "PT-3g 取消后清空预留，不留悬挂");
        Check(SegmentLacks(use_set_src, B_CAN, E_CAN, "ReleaseAllUsesLocked"),
              "PT-3h 取消提交预留不等于释放用途（录制仍在）");

        Check(SegmentContains(use_set_src, B_REQ, E_REQ, "if(HasAnySubmitRecordLocked())"),
              "PT-3i 已有提交记录不得走丢弃协议");
        Check(SegmentContains(use_set_src, B_REQ, E_REQ, "\"already-submitted\""),
              "PT-3j 已提交集合的丢弃请求判 Rejected");
        Check(SegmentContains(use_set_src, B_REQ, E_REQ, "\"discard-already-requested\""),
              "PT-3k 重复丢弃请求判 Already");
        Check(SegmentContains(use_set_src, B_REQ, E_REQ, "tx->RequestDiscard(reason)"),
              "PT-3l 丢弃请求先经事务表态");
        Check(SegmentContains(use_set_src, B_CFM, E_CFM, "\"discard-not-requested\""),
              "PT-3m 未请求不得直接确认丢弃");
        Check(SegmentContains(use_set_src, B_CFM, E_CFM, "!SameOwner(command_owner,owner)"),
              "PT-3n 只有命令所有者能确认丢弃");
        Check(SegmentContains(use_set_src, B_CFM, E_CFM, "tx->ConfirmDiscard(command_owner,reason)"),
              "PT-3o 确认丢弃先经事务");
        Check(OrderedAfter(use_set_src, B_CFM,
                           "tx->ConfirmDiscard(command_owner,reason)",
                           "ReleaseAllUsesLocked();"),
              "PT-3p 事务确认后才释放本地用途");
        Check(SegmentContains(use_set_src, B_CFM, E_CFM, "state=ResourceUseSetState::DiscardConfirmed;"),
              "PT-3q 确认丢弃进入终态");

        const char *B_CHECK = "FrameDiag ResourceUseSet::CheckResetLocked(";
        Check(SegmentContains(use_set_src, B_CHECK, B_RST, "\"in-flight-submission\""),
              "PT-3r 仍有在飞提交时禁止重置");
        Check(SegmentContains(use_set_src, B_CHECK, B_RST, "if(LiveSubmitCountLocked()>0u)")
              && SegmentContains(use_set_src, B_RST, E_RST, "CheckResetLocked(command_owner)"),
              "PT-3s 重置门以在飞提交计数为准");
        Check(SegmentContains(use_set_src, B_CHECK, B_RST, "\"discard-pending\""),
              "PT-3t 丢弃待确认时禁止重置");
        Check(SegmentContains(use_set_src, B_RST, E_RST, "tx->RequestDiscard(\"command-reset\");"),
              "PT-3u 未提交事务的重置复用同一丢弃协议");
        Check(SegmentContains(use_set_src, B_RST, E_RST, "state=ResourceUseSetState::Reset;"),
              "PT-3v 重置后回到可重开状态");

        Check(SegmentContains(use_set_src, B_GCAN, E_GCAN, "sets[i]->CancelSubmitShared(reservations[i],reason,false);"),
              "PT-3w 组取消撤销全部集合预留");
        Check(SegmentContains(use_set_src, B_GCAN, E_GCAN, "transactions[j]->CancelReservation(tx_reservations[j],reason);"),
              "PT-3x 组取消撤销全部事务预留");
        Check(SegmentLacks(use_set_src, B_GCAN, E_GCAN, "MarkSubmitUnknown"),
              "PT-3y 确定性未提交不得被误判为不可判定");

        Check(ContainsToken(cb_hdr, "FrameDiag RequestUseDiscard(const char *reason){return use_set.RequestDiscard(reason);}"),
              "PT-3z 命令缓冲转发丢弃请求");
        Check(ContainsToken(cb_hdr, "FrameDiag ConfirmUseDiscard(const char *reason){return use_set.ConfirmDiscard(use_owner,reason);}"),
              "PT-3AA 确认丢弃自动带上命令所有者身份");
        Check(ContainsToken(cb_hdr, "FrameDiag ConfirmUseReset(const char *reason){return use_set.ConfirmReset(use_owner,reason);}"),
              "PT-3AB 确认重置同样带命令所有者身份");
    }

    // ── PT-4：不可判定 / 设备丢失只能隔离，不得当作未提交或已完成 ────────────
    void TestUnknownQuarantine(const AnsiString &queue_src, const AnsiString &use_set_src,
                               const AnsiString &use_set_hdr)
    {
        const char *B_WRAP = "SubmitResult Queue::SubmitDetailed(CommandBuffer *const *cmd_bufs,const uint32_t cb_count,";
        const char *E_WRAP = "bool Queue::Submit(CommandBuffer *cmd_buf,";
        const char *B_UNK  = "void ResourceUseSet::MarkSubmitUnknown(const char *reason)";
        const char *E_UNK  = "void ResourceUseSet::MarkDeviceLost(const char *reason)";
        const char *B_LOST = "void ResourceUseSet::MarkDeviceLost(const char *reason)";
        const char *E_LOST = "bool ResourceUseSet::IsFrozen() const";
        const char *B_FRZ  = "void ResourceUseSet::FreezeLocked(const char *reason)";
        const char *E_FRZ  = "void ResourceUseSet::ReleaseAllUsesLocked()";
        const char *B_RPT  = "FrameDiag ResourceUseSet::ReportCompletion(";
        const char *E_RPT  = "FrameDiag ResourceUseSet::BeginClosing()";
        const char *B_GUNK = "void UseSetSubmitGroup::MarkUnknown(const char *reason)";
        const char *E_GUNK = "uint32_t UseSetSubmitGroup::GetCount() const";
        const char *B_GCMT = "void UseSetSubmitGroup::Commit(const GpuSubmissionToken &token)";
        const char *E_GCMT = "void UseSetSubmitGroup::Cancel(const char *reason)";

        Check(SegmentContains(queue_src, B_WRAP, E_WRAP, "group.MarkUnknown(result.reason);"),
              "PT-4a 可能已发出的失败交组隔离");
        Check(OrderedAfter(queue_src, B_WRAP, "group.MarkUnknown(result.reason);", "return result;"),
              "PT-4b 三态分派完成后才返回，不存在跳过分类的提前 return");

        Check(SegmentContains(use_set_src, B_UNK, E_UNK, "tx->MarkSubmitUnknown(reason);"),
              "PT-4c 不可判定先传播给事务");
        Check(SegmentContains(use_set_src, B_UNK, E_UNK, "FreezeLocked(reason);"),
              "PT-4d 不可判定即冻结");
        Check(SegmentContains(use_set_src, B_FRZ, E_FRZ, "state=ResourceUseSetState::Quarantined;"),
              "PT-4e 冻结进入隔离终态");
        Check(SegmentContains(use_set_src, B_FRZ, E_FRZ, "pending_reservation.Clear();"),
              "PT-4f 冻结清空预留");
        Check(SegmentContains(use_set_src, B_FRZ, E_FRZ, "FrameSubmitStatus::Unknown"),
              "PT-4g 冻结诊断状态是 Unknown 而非 NotSubmitted");
        Check(SegmentLacks(use_set_src, B_FRZ, E_FRZ, "ReleaseAllUsesLocked"),
              "PT-4h 冻结不释放用途（GPU 可能仍在读）");

        Check(SegmentContains(use_set_src, B_LOST, E_LOST, "tx->MarkDeviceLost(reason);"),
              "PT-4i 设备丢失先传播给事务");
        Check(SegmentContains(use_set_src, B_LOST, E_LOST, "state=ResourceUseSetState::Quarantined;"),
              "PT-4j 设备丢失同样隔离");
        Check(SegmentContains(use_set_src, B_LOST, E_LOST, "FrameSubmitStatus::DeviceLost"),
              "PT-4k 设备丢失有独立诊断状态");

        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "\"zero-queue\""),
              "PT-4l 零队列身份的完成回报判 Invalid");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "FindSubmitLocked(queue_instance,submit_serial)"),
              "PT-4m 完成回报按 (queue,serial) 精确匹配");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "\"unknown-submission\""),
              "PT-4n 本集合不认识的回报一律拒绝，不释放用途");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "tx->MarkDeviceLost(\"use-set-device-lost\");"),
              "PT-4o 完成回报里的设备丢失转终态");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "s.invalid=true;"),
              "PT-4p Invalid 完成把该次提交标记为不可证明");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "u.unproven=true;"),
              "PT-4q Invalid 完成把用途标记为未证明");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "\"completion-invalid\""),
              "PT-4r Invalid 完成有明确拒绝原因");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "\"unproven-submission\""),
              "PT-4s 已判无效的提交不得再被认领为完成");
        Check(SegmentContains(use_set_src, B_RPT, E_RPT, "\"already-complete\""),
              "PT-4t 重复完成判 Already，不重复结算");
        Check(OrderedAfter(use_set_src, B_RPT, "s.proven=true;", "SettleCompletionLocked();"),
              "PT-4u 先置 proven 再结算，结算只能看到已证明的提交");
        Check(SegmentLacks(use_set_src, B_RPT, E_RPT, "ReleaseAllUsesLocked();"),
              "PT-4v 完成回报不直接释放用途，只经结算路径");

        Check(SegmentContains(use_set_src, B_GCMT, E_GCMT, "\"group-invalid-token\""),
              "PT-4w 驱动成功却无有效凭据时整组判不可判定");
        Check(SegmentContains(use_set_src, B_GCMT, E_GCMT, "sets[i]->MarkSubmitUnknown(\"group-invalid-token\");"),
              "PT-4x 无效凭据不得被当作未提交");
        Check(SegmentContains(use_set_src, B_GUNK, E_GUNK, "transactions[j]->MarkSubmitUnknown(reason);"),
              "PT-4y 组隔离传播给全部事务");
        Check(SegmentContains(use_set_src, B_GUNK, E_GUNK, "sets[i]->MarkSubmitUnknown(reason);"),
              "PT-4z 组隔离传播给全部集合");
        Check(ContainsToken(use_set_hdr, "Quarantined"),
              "PT-4AA 隔离是头文件公开的终态之一");
    }

    // ── PT-5：退休记录必须携带凭据，无凭据一律 fail-closed ──────────────────
    void TestRetirementCredential(const AnsiString &ring_hdr, const AnsiString &deferred_hdr)
    {
        const char *B_DET = "RetireResult RetireDetailed(const Handle handle, const GpuSubmissionToken &token,";
        const char *E_DET = "Payload *const payload = slots->PeekForDiagnostics(handle);";
        const char *B_ENQ = "bool Enqueue(void *payload, void *owner, DeferredReleaseFn release,";
        const char *E_ENQ = "int Pump(const SubmissionCompletionOracle *oracle,";

        Check(ContainsToken(ring_hdr, "RejectedNoToken"),
              "PT-5a 退休环有专门的无凭据拒绝结论");
        Check(ContainsToken(ring_hdr, "RejectedStale"),
              "PT-5b 退休环区分过期身份拒绝");
        Check(ContainsToken(ring_hdr, B_DET),
              "PT-5c RetireDetailed 以凭据为必需参数");
        Check(SegmentContains(ring_hdr, B_DET, E_DET, "if (!token.IsValid())"),
              "PT-5d 无有效凭据即拒绝");
        Check(SegmentContains(ring_hdr, B_DET, E_DET, "++stats.rejected_token;"),
              "PT-5e 无凭据拒绝可计量");
        Check(OrderedAfter(ring_hdr, B_DET,
                           "return RetireResult::RejectedNoToken;",
                           "Payload *const payload = slots->PeekForDiagnostics(handle);"),
              "PT-5f 无凭据拒绝发生在任何身份/状态改动之前");
        Check(SegmentContains(ring_hdr, B_DET, E_DET, "if (!slots->IsAlive(handle))"),
              "PT-5g 过期身份先于凭据校验被拒");
        Check(ContainsToken(ring_hdr, "result == RetireResult::RetiredPendingUses"),
              "PT-5h 仍有用途时受理但不立即回收");

        Check(SegmentContains(deferred_hdr, "struct Record", "struct Stats", "GpuSubmissionToken  token;"),
              "PT-5i 延迟退休记录本身携带凭据");
        Check(ContainsToken(deferred_hdr, "rejected_no_token"),
              "PT-5j 延迟队列统计无凭据拒绝");
        Check(SegmentContains(deferred_hdr, B_ENQ, E_ENQ, "if (!token.IsValid())"),
              "PT-5k 无凭据不得入队");
        Check(SegmentContains(deferred_hdr, B_ENQ, E_ENQ, "++stats.rejected_no_token;"),
              "PT-5l 无凭据入队被计量拒绝");
        Check(OrderedAfter(deferred_hdr, B_ENQ, "++stats.rejected_no_token;", "records.Add(record);"),
              "PT-5m 拒绝分支先于任何入队");
        Check(SegmentContains(deferred_hdr, B_ENQ, E_ENQ, "record.token   = token;"),
              "PT-5n 入队记录保存本次凭据");
        Check(SegmentContains(deferred_hdr, B_ENQ, E_ENQ, "if (!payload || !release)"),
              "PT-5o 缺释放函数同样拒绝入队");
        Check(ContainsToken(deferred_hdr, "virtual SubmissionCompletion Query(const GpuSubmissionToken &token) const = 0;"),
              "PT-5p 收割只经完成预言机按凭据判定");
        Check(ContainsToken(deferred_hdr, "unknown_kept"),
              "PT-5q 不可判定的记录保留而不是释放");
    }

    // ── PT-6 A 族：GPU 对象环入口一律要求 GpuSubmissionToken ────────────────
    void TestTokenRetireEntries(const AnsiString &buffer_hdr, const AnsiString &program_hdr,
                                const AnsiString &pass_hdr, const AnsiString &texture_hdr,
                                const AnsiString &texture_table_hdr)
    {
        Check(ContainsToken(buffer_hdr, "BufferRetireRing::RetireResult RetireIBO(BufferHandle handle,"),
              "PT-6a1 RetireIBO 入口存在");
        Check(SegmentContains(buffer_hdr, "BufferRetireRing::RetireResult RetireIBO(BufferHandle handle,",
                              "uint32 PumpIBORetirement(", "const ::hgl::render::vulkan::GpuSubmissionToken &token,"),
              "PT-6a2 RetireIBO 要求凭据");
        Check(SegmentContains(buffer_hdr, "BufferRetireRing::RetireResult RetireVertexAttribBuffer(BufferHandle handle,",
                              "BufferRetireRing::RetireResult RetireDeviceBuffer(", "const ::hgl::render::vulkan::GpuSubmissionToken &token,"),
              "PT-6a3 RetireVertexAttribBuffer 要求凭据");
        Check(SegmentContains(buffer_hdr, "BufferRetireRing::RetireResult RetireDeviceBuffer(BufferHandle handle,",
                              "BufferAddress::Resolve()", "const ::hgl::render::vulkan::GpuSubmissionToken &token,"),
              "PT-6a4 RetireDeviceBuffer 要求凭据");
        Check(ContainsToken(buffer_hdr, "uint32 PumpBufferRetirement(const ::hgl::render::vulkan::GpuSubmissionToken *token,")
                  && ContainsToken(buffer_hdr, "const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);"),
              "PT-6a5 Buffer 收割必须同时接受真实凭据与完成预言机");

        Check(SegmentContains(program_hdr, "bool RetireShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl,",
                              "int PumpShaderProgramRetirement(", "const ::hgl::render::vulkan::GpuSubmissionToken &token,"),
              "PT-6a6 RetireShaderProgram 要求凭据");
        Check(SegmentContains(program_hdr, "bool RetireComputePipeline(const ComputePipelineHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,",
                              "int PumpComputePipelineRetirement(", "const char *reason = nullptr);"),
              "PT-6a7 RetireComputePipeline 要求凭据");
        Check(ContainsToken(program_hdr, "DeferredRetirementQueue::Stats GetComputePipelineRetirementStats() const"),
              "PT-6a8 计算管线退休统计可观测（含无凭据拒绝计数）");

        Check(SegmentContains(pass_hdr, "bool RetirePipeline(const PipelineHandle handle, const GpuSubmissionToken &token,",
                              "int PumpPipelineRetirement(", "const char *reason = nullptr);"),
              "PT-6a9 pass/graphics 共用的 RetirePipeline 要求凭据");
        Check(ContainsToken(pass_hdr, "int PumpPipelineRetirement(const SubmissionCompletionOracle *oracle);"),
              "PT-6a10 管线收割只经完成预言机");

        Check(ContainsToken(texture_hdr,
                            "bool RetireTextureAsset(TextureHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token, const char *reason = nullptr);"),
              "PT-6a11 TextureManager::RetireTextureAsset 要求凭据");
        Check(ContainsToken(texture_hdr, "DeferredRetirementQueue::Stats GetTextureRetirementStats() const;"),
              "PT-6a12 纹理退休统计可观测");
        Check(SegmentContains(texture_table_hdr, "bool RetireTextureAsset(TextureHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,",
                              "int PumpTextureRetirement(", "const char *reason = nullptr);"),
              "PT-6a13 TextureAssetTable::RetireTextureAsset 要求凭据");
        Check(ContainsToken(texture_table_hdr, "texture_retire_ring_.PendingRetirementCount()"),
              "PT-6a14 纹理表在飞退休数可观测");
    }

    // ── PT-6 B 族：全局 SSBO 行以成功提交序号导出水位，未知永久 pin ──────────
    void TestEpochRetireEntries(const AnsiString &global_ssbo_hdr, const AnsiString &material_data_hdr,
                                const AnsiString &template_hdr)
    {
        const char *B_BND = "bool RetireRowRangeBounded(::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count, uint64_t ready_epoch)";
        const char *E_BND = "bool RetireRowRangeByEvidence(";
        const char *B_CUS = "bool RetireCustomDataRow(const uint32_t row, const uint64_t submit_serial)";
        const char *E_CUS = "bool IsRowLive(::hgl::scene::GlobalSSBOType type, uint32_t row) const";
        const char *B_TPL = "bool RetireModelTemplateDeferred(uint32_t template_id, uint64_t ready_epoch, const void *owner)";
        const char *E_TPL = "bool RetireRowRangeBounded(";

        Check(SegmentContains(global_ssbo_hdr, B_BND, E_BND, "ready_epoch != UINT64_MAX"),
              "PT-6b1 UINT64_MAX 不是可用水位");
        Check(SegmentContains(global_ssbo_hdr, B_BND, E_BND, ": UINT64_MAX;"),
              "PT-6b2 未知水位退化为永久 pin 而不是立即归还");
        Check(SegmentContains(global_ssbo_hdr, B_BND, E_BND, "return ReleaseRowRange(type, first, count, epoch);"),
              "PT-6b3 有界退休只经统一行区间释放");
        Check(SegmentContains(global_ssbo_hdr, B_CUS, E_CUS, "if (!IsCustomDataRowUsable(row))"),
              "PT-6b4 不可用行拒绝退休");
        Check(SegmentContains(global_ssbo_hdr, B_CUS, E_CUS, "CustomDataRowRetireEpoch(submit_serial)"),
              "PT-6b5 自定义数据行水位由成功提交序号导出");
        Check(SegmentLacks(global_ssbo_hdr, B_CUS, E_CUS, "frame_index"),
              "PT-6b6 自定义数据行退休不接受帧计数");
        Check(SegmentContains(global_ssbo_hdr, B_TPL, E_TPL, "pool->ReleaseDeferred(template_id, ready_epoch, owner)"),
              "PT-6b7 模板行走带回收域的延迟释放");
        Check(SegmentContains(global_ssbo_hdr, B_TPL, E_TPL, "InvalidateModelTemplateIdentity(template_id);"),
              "PT-6b8 模板退休成功后立即失效身份");
        Check(OrderedAfter(global_ssbo_hdr, B_TPL,
                           "pool->ReleaseDeferred(template_id, ready_epoch, owner)",
                           "InvalidateModelTemplateIdentity(template_id);"),
              "PT-6b9 先受理延迟释放，再失效身份");
        Check(ContainsToken(global_ssbo_hdr, "uint64_t MaterialDataRowRetireEpoch(const uint64_t submit_serial)"),
              "PT-6b10 材质数据行水位同样由成功提交序号导出");

        Check(ContainsToken(material_data_hdr, "bool RetireRows(uint64_t submit_serial);"),
              "PT-6b11 MaterialDataBlockAsset::RetireRows 以成功提交序号为唯一凭据");
        Check(SegmentLacks(material_data_hdr, "bool RetireRows(uint64_t submit_serial);",
                           "};//class MaterialDataBlockAsset", "GpuSubmissionToken"),
              "PT-6b12 行块资产不伪造 GPU 对象凭据入口");

        Check(ContainsToken(template_hdr, "static bool RetireModelTemplate(GlobalSSBOBufferRegistry *registry,"),
              "PT-6b13 ModelTemplateManager::RetireModelTemplate 入口存在");
        Check(SegmentContains(template_hdr, "static bool RetireModelTemplate(GlobalSSBOBufferRegistry *registry,",
                              "const void *owner);", "uint64_t ready_epoch,"),
              "PT-6b14 模板退休必须显式给出水位与回收域");
        Check(SegmentLacks(template_hdr, "static bool RetireModelTemplate(GlobalSSBOBufferRegistry *registry,",
                           "const void *owner);", "= UINT64_MAX"),
              "PT-6b15 水位无默认值，漏传必须编译失败");
    }

    // ── PT-6 C 族：ByEvidence 只认行自身的记账，无记账即拒绝 ────────────────
    void TestEvidenceRetireEntries(const AnsiString &mtrp_hdr, const AnsiString &mtrp_src,
                                   const AnsiString &ssbo_hdr, const AnsiString &row_pool_hdr,
                                   const AnsiString &row_pool_src, const AnsiString &global_ssbo_hdr)
    {
        const char *B_MTRP = "bool MaterialTextureReferencePool::RetireByEvidence(";
        const char *E_MTRP = "void MaterialTextureReferencePool::CollectRetired(";
        const char *B_ONE  = "bool ActiveRowPool::ReleaseByEvidence(const RowID id)";
        const char *E_ONE  = "bool ActiveRowPool::ReleaseRunByEvidence(const RowID first, const uint32_t count)";
        const char *B_RUN  = "bool ActiveRowPool::ReleaseRunByEvidence(const RowID first, const uint32_t count)";
        const char *E_RUN  = "bool ActiveRowPool::CommitRun(const RowID first, const uint32_t count)";
        const char *B_EVID = "bool RetireRowRangeByEvidence(::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count)";
        const char *E_EVID = "bool RetireCustomDataRow(";

        Check(ContainsToken(mtrp_hdr, "bool RetireByEvidence("),
              "PT-6c1 引用池提供按记账退休的入口");
        Check(ContainsToken(mtrp_hdr, "uint64_t GetRowTouchSerial("),
              "PT-6c2 行触摸序号可查询");
        Check(SegmentContains(mtrp_src, B_MTRP, E_MTRP, "row_pool.IsPendingRelease(allocation.row_index)"),
              "PT-6c3 已在释放中的行拒绝重复退休");
        Check(SegmentContains(mtrp_src, B_MTRP, E_MTRP, "if (touch_serial == ::hgl::render::vulkan::ActiveRowPool::UnknownTouchSerial)"),
              "PT-6c4 无记账即拒绝受理");
        Check(OrderedAfter(mtrp_src, B_MTRP,
                           "if (touch_serial == ::hgl::render::vulkan::ActiveRowPool::UnknownTouchSerial)",
                           "return row_pool.ReleaseDeferred(allocation.row_index, touch_serial);"),
              "PT-6c5 拒绝门先于任何释放调用");
        Check(SegmentContains(mtrp_src, B_MTRP, E_MTRP,
                              "return row_pool.ReleaseDeferred(allocation.row_index, touch_serial);"),
              "PT-6c6 受理后走本池自己的回收域，不退化为立即归还");
        Check(SegmentLacks(mtrp_src, B_MTRP, E_MTRP, "row_pool.ReleaseByEvidence("),
              "PT-6c7 引用池不得转调会退化成 UINT64_MAX 的通用入口");

        Check(ContainsToken(row_pool_hdr, "bool ReleaseByEvidence(RowID id);"),
              "PT-6c8 行池单行按记账释放入口存在");
        Check(ContainsToken(row_pool_hdr, "bool ReleaseRunByEvidence(RowID first, uint32_t count);"),
              "PT-6c9 行池连续区间按记账释放入口存在");
        Check(SegmentContains(row_pool_src, B_ONE, E_ONE,
                              "return Release(id, touch == UnknownTouchSerial ? UINT64_MAX : touch);"),
              "PT-6c10 单行无记账时永久 pin");
        Check(SegmentContains(row_pool_src, B_RUN, E_RUN, "if (count == 0)"),
              "PT-6c11 空区间拒绝");
        Check(SegmentContains(row_pool_src, B_RUN, E_RUN, "return ReleaseRun(first, count, UINT64_MAX);"),
              "PT-6c12 越界区间永久 pin 而不是立即归还");
        Check(SegmentContains(row_pool_src, B_RUN, E_RUN, "if (touch == UnknownTouchSerial)"),
              "PT-6c13 区间内任一行无记账即整段永久 pin");
        Check(OrderedAfter(row_pool_src, B_RUN, "if (touch == UnknownTouchSerial)",
                           "return ReleaseRun(first, count, ready_epoch);"),
              "PT-6c13b 无记账拒绝门先于按水位释放");
        Check(SegmentContains(row_pool_src, B_RUN, E_RUN, "if (touch > ready_epoch)"),
              "PT-6c14 区间水位逐行取最大值");
        Check(SegmentContains(row_pool_src, B_RUN, E_RUN, "ready_epoch = touch;"),
              "PT-6c14b 更大触摸序号抬高区间水位");
        Check(OrderedAfter(row_pool_src, B_RUN, "ready_epoch = touch;",
                           "return ReleaseRun(first, count, ready_epoch);"),
              "PT-6c14c 取最大值完成后才按该水位释放");

        Check(SegmentContains(global_ssbo_hdr, B_EVID, E_EVID, "pool->ReleaseRunByEvidence(first, count)"),
              "PT-6c15 全局注册表的按记账退休只转发到行池");
        Check(ContainsToken(ssbo_hdr, "bool RetireMaterialTextureConfigurationByEvidence("),
              "PT-6c16 纹理配置行提供按记账退休入口");
        Check(ContainsToken(ssbo_hdr, "void CollectRetiredMaterialTextureConfigurations(uint64_t completed_epoch);"),
              "PT-6c17 收割以已完成水位为参数");
        Check(ContainsToken(ssbo_hdr, "bool NoteMaterialTextureConfigurationReferenced("),
              "PT-6c18 引用记账入口存在（ByEvidence 的前提）");
    }

    // ── PT-6 D 族：CPU 侧 / 静默期刻意不带 token，且关闭序列有序 ────────────
    void TestCpuOnlyRetireEntries(const AnsiString &geometry_hdr, const AnsiString &target_hdr,
                                  const AnsiString &font_hdr, const AnsiString &bindless_src,
                                  const AnsiString &ctx_src)
    {
        const char *B_CLR = "void BindlessTextureManager::ClearSamplerHandles()";
        const char *E_CLR = "bool BindlessTextureManager::RegisterSamplers(";

        Check(ContainsToken(geometry_hdr, "bool BeginRetire(GeometryAsset *asset,const char *reason);"),
              "PT-6d1 几何资产走两阶段退休（BeginRetire + Pump）");
        Check(ContainsToken(geometry_hdr, "int PumpGeometryRetirement(int max_records = INT_MAX);"),
              "PT-6d2 几何退休由收割推进");
        // S3（rh7-open-geometry-gate）起几何域毕业出「CPU 侧刻意不带 token」这一族。
        // 原 PT-6d3 断言几何头不得出现 GpuSubmissionToken，那是 S1 的口径：当时唯一可用的
        // 运行期证据是每队列提交水位，而水位覆盖不了「已录制未提交」，所以宁可全域 pin。
        // S3 换成了不可变提交 token + 完成证明（oracle 逐条查询），这正是 S1 注释里指定的
        // 解禁前提，故契约随实现一起演进为「必须提供凭据 scoped 入口」。
        Check(ContainsToken(geometry_hdr, "bool RetireGeometryAssetByCredential("),
              "PT-6d3 几何注册表提供凭据 scoped 退休入口（S3 取代 S1 的「刻意不带 token」）");
        Check(ContainsToken(geometry_hdr, "hgl::atom_bool   geometry_unload_gate_open {false};"),
              "PT-6d3b 全局卸载门禁仍默认关：凭据不得升级成全局开闸");
        Check(!ContainsToken(geometry_hdr, "RetireSampler"),
              "PT-6d4 几何注册表不越权退役采样器");

        Check(ContainsToken(target_hdr, "void DrainDeferredTargets();"),
              "PT-6d5 渲染目标走静默期收割");
        Check(ContainsToken(target_hdr, "RenderTargetBorrow BorrowRenderTarget(const RenderTargetHandle handle)"),
              "PT-6d6 借用计数是在用判据");
        // 754a066c 起允许调用方提供覆盖其他目标命令缓冲使用的真实凭据；
        // 默认路径仍只认目标自身最近提交或设备静默证明，不持有第二份每目标凭据。
        const char *target_token = strstr(target_hdr.c_str(), "GpuSubmissionToken");
        Check(target_token != nullptr
                  && strstr(target_token + strlen("GpuSubmissionToken"), "GpuSubmissionToken") == nullptr
                  && ContainsToken(target_hdr, "bool Destroy(::hgl::render::vulkan::IRenderTarget *rt, const ::hgl::render::vulkan::GpuSubmissionToken *usage_token = nullptr);")
                  && ContainsToken(target_hdr, "int PumpRenderTargetRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);"),
              "PT-6d7 渲染目标管理器保留可选外部真实凭据，退休只走完成证明或设备静默");

        Check(ContainsToken(font_hdr, "void DrainFontSourceDestroy();"),
              "PT-6d8 字形数据走 CPU 侧收割");
        Check(ContainsToken(font_hdr, "uint32 PendingFontSourceDestroyCount();"),
              "PT-6d9 待销毁字形数可观测");
        Check(!ContainsToken(font_hdr, "GpuSubmissionToken"),
              "PT-6d10 CPU 侧字形数据刻意不加提交凭据");

        Check(SegmentContains(bindless_src, B_CLR, E_CLR, "samplers_.Clear();"),
              "PT-6d11 摘描述符引用只清登记表");
        Check(SegmentContains(bindless_src, B_CLR, E_CLR, "samplers_owned_ = false;"),
              "PT-6d12 摘引用同时放弃所有权标记");
        Check(SegmentLacks(bindless_src, B_CLR, E_CLR, "vkDestroySampler"),
              "PT-6d13 摘引用绝不越权销毁采样器（句柄归 SamplerManager）");
        Check(!ContainsToken(bindless_src, "RetireSampler("),
              "PT-6d14 不新增无调用方的按凭据退役采样器入口");

        Check(OrderedAfter(ctx_src, "geometry_asset_registry_.PumpGeometryRetirement();",
                           "bindless_texture_manager_->ClearSamplerHandles();",
                           "SAFE_CLEAR(module_manager)"),
              "PT-6d15 关闭序列：先摘描述符引用，再销毁模块管理器");
        Check(OrderedAfter(ctx_src, "SAFE_CLEAR(module_manager)",
                           "rt_manager->DrainDeferredTargets();",
                           "DrainFontSourceDestroy();"),
              "PT-6d16 关闭序列：渲染目标静默收割先于字形数据收割");
        Check(ContainsToken(ctx_src, "geometry_asset_registry_.PumpGeometryRetirement();"),
              "PT-6d17 几何退休在关闭序列中确有驱动者");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestProductionTokenContract"));

    AnsiString use_set_src, use_set_hdr, cb_hdr, queue_src;
    AnsiString ring_hdr, deferred_hdr;
    AnsiString buffer_hdr, program_hdr, pass_hdr, texture_hdr, texture_table_hdr;
    AnsiString global_ssbo_hdr, material_data_hdr, template_hdr;
    AnsiString mtrp_hdr, mtrp_src, ssbo_hdr, row_pool_hdr, row_pool_src;
    AnsiString geometry_hdr, target_hdr, font_hdr, bindless_src, ctx_src;

    if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKResourceUseSet.cpp"), use_set_src)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKResourceUseSet.h"), use_set_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/CommandBuffer.h"), cb_hdr)
        || !ReadSource(OS_TEXT("src/Render/Vulkan/VKQueue.cpp"), queue_src)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/ResourceRetirementRing.h"), ring_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/DeferredRetirementQueue.h"), deferred_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/BufferManager.h"), buffer_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/ShaderProgramManager.h"), program_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKRenderPass.h"), pass_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/TextureManager.h"), texture_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/TextureAssetTable.h"), texture_table_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"), global_ssbo_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/MaterialDataBlockAsset.h"), material_data_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/ModelTemplateManager.h"), template_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/MaterialTextureReferencePool.h"), mtrp_hdr)
        || !ReadSource(OS_TEXT("src/Scene/module/MaterialTextureReferencePool.cpp"), mtrp_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/SSBOBufferRegistry.h"), ssbo_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/ActiveRowPool.h"), row_pool_hdr)
        || !ReadSource(OS_TEXT("src/Render/Vulkan/buffer/ActiveRowPool.cpp"), row_pool_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h"), geometry_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/RenderTargetManager.h"), target_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/font/FontSource.h"), font_hdr)
        || !ReadSource(OS_TEXT("src/Render/Vulkan/VKBindlessTextureManager.cpp"), bindless_src)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src))
    {
        GLogError(u8"TestProductionTokenContract: 源文件必须可读（从仓库根运行本测试）");
        return 1;
    }

    TestRecordingGate(use_set_src, cb_hdr, use_set_hdr);
    TestSubmitAllOrNothing(queue_src, use_set_src, use_set_hdr);
    TestUnsubmittedCancel(queue_src, use_set_src, cb_hdr);
    TestUnknownQuarantine(queue_src, use_set_src, use_set_hdr);
    TestRetirementCredential(ring_hdr, deferred_hdr);
    TestTokenRetireEntries(buffer_hdr, program_hdr, pass_hdr, texture_hdr, texture_table_hdr);
    TestEpochRetireEntries(global_ssbo_hdr, material_data_hdr, template_hdr);
    TestEvidenceRetireEntries(mtrp_hdr, mtrp_src, ssbo_hdr, row_pool_hdr, row_pool_src, global_ssbo_hdr);
    TestCpuOnlyRetireEntries(geometry_hdr, target_hdr, font_hdr, bindless_src, ctx_src);

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestProductionTokenContract: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestProductionTokenContract: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
