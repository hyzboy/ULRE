/**
 * TestSubmissionEvidenceChain —— S3-A：生产提交凭据链的**端到端契约**。
 *
 * ── 为什么是源码契约 ────────────────────────────────────────────────────────
 *
 * 这条链的每一环都要求真实 VkDevice / VkQueue / Fence，而 `src/ecs/tests` 下
 * 没有图形设备（同 `TestRetirementCredentialClock` 的限制）。但 S3-A 要回答的
 * 问题不是「设备怎么工作」，而是「**凭据是不是只由真实成功提交产生、并且只在
 * 能证明完成时才被消费**」。这两件事在源码层面是可判定的：任何一处被改回
 * 「提交返回后重新采样队列状态」或「拿不到证据就当成功」，本测试立刻失败。
 *
 * 钉住的四环（VKQueue → SubmissionTracker → RenderTargetData → ClusterSelectionSlot）：
 *
 * A. 产生：token 只在 vkQueueSubmit2 成功瞬间由 CommitSubmission 写出；
 *    失败分支一律 AbandonSubmission 且不交出 token；绑定失败判 Unknown。
 * B. 消费：IsSubmissionComplete 必须先校验 queue_instance / device_generation，
 *    再经 tracker 判定；任一不匹配、环未注册、记录已回收都只能是 false。
 * C. 事务：RenderTarget 先预留再提交，绑定本次 res.token；可能已发出的失败
 *    冻结为 Unknown，只有确定性未提交才允许取消预留。
 * D. 选择槽：TryRetire 只在 IsSubmissionComplete 为真时清除凭据；作废批次
 *    在途未退役时禁止重置/复用。
 *
 * 本文件**不改变任何生产行为**：它只是把 S3-B 将要依赖的前提固定下来。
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
            GLogError(u8"TestSubmissionEvidenceChain 失败: %s", what);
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
            // 源文件是 CRLF；统一成 LF，契约 needle 只需按 \n 书写。
            int f = 0;
            for (int64 i = 0; i < got; ++i)
            {
                if (chunk[i] != '\r')
                    filtered[f++] = chunk[i];
            }
            if (f > 0)
                out_text.Strcat(filtered, f);
        }

        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    /// 在 [begin_needle, end_needle) 这段源码里找 needle。
    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    /// first 必须出现在 second 之前（都从 anchor 之后开始找）。
    bool OrderedAfter(const AnsiString &src, const char *anchor,
                      const char *first, const char *second)
    {
        const char *base = strstr(src.c_str(), anchor);
        if (!base)
            return false;

        const char *p1 = strstr(base, first);
        if (!p1)
            return false;

        const char *p2 = strstr(base, second);
        if (!p2)
            return false;

        return p1 < p2;
    }

    /// A：token 的产生口 —— vkQueueSubmit2 成功才写，失败绝不交出旧值。
    void TestTokenProduction(const AnsiString &queue_src)
    {
        // 两个 Submit 重载都必须在入口清空 out_token，避免把上一次的凭据带出去。
        Check(ContainsToken(queue_src, "if (out_token)\n        out_token->Reset();"),
              "Submit 必须在入口 Reset(out_token)（失败路径不得留下上一次凭据）");

        // 只在 IsSubmitted 时成对交出 token（status 与 token 同源）。
        Check(ContainsToken(queue_src, "if (result.IsSubmitted() && out_token)\n        *out_token = result.token;"),
              "只有 IsSubmitted 才允许把本次 token 交给调用方");

        // 成功路径顺序：先 MarkFenceSubmitted（认领 fence），再 CommitSubmission（写 token）。
        Check(OrderedAfter(queue_src, "Queue::SubmitDetailed(const VkCommandBuffer *cmd_buf,const uint32_t cb_count,",
                           "tracker->MarkFenceSubmitted(instance_id,fence_slot);",
                           "if(!tracker->CommitSubmission(instance_id,submit_serial,fence_slot,&new_token))"),
              "成功路径必须先 MarkFenceSubmitted 再 CommitSubmission");

        // 驱动成功但绑定失败 ⇒ Unknown（不可判定），且 token 必须重置。
        Check(SegmentContains(queue_src, "if(!tracker->CommitSubmission(instance_id,submit_serial,fence_slot,&new_token))",
                              "return SubmitResult::Unknown(instance_id,\"commit-binding-failed\");",
                              "new_token.Reset();"),
              "绑定失败必须 new_token.Reset()（不交出无法证明的凭据）");
        Check(ContainsToken(queue_src, "return SubmitResult::Unknown(instance_id,\"commit-binding-failed\");"),
              "驱动已接受但绑定失败必须判 Unknown，绝不判 Success");

        // 驱动返回错误 ⇒ Failed（可能已部分入队），绝不判 NotSubmitted。
        Check(ContainsToken(queue_src, "return SubmitResult::Failed(instance_id,\"vkqueuesubmit2-failed\");"),
              "vkQueueSubmit2 返回错误必须判 Failed（可能已发出）");

        // 预留/fence 复用失败发生在驱动调用之前 ⇒ 才允许 NotSubmitted。
        Check(SegmentContains(queue_src, "if(recycle==VK_ERROR_DEVICE_LOST)",
                              "if(SubmissionFaults::Consume(kSubmissionFaultSubmitDriverFail))",
                              "return SubmitResult::NotSubmitted(instance_id,\"fence-slot-recycle-failed\");"),
              "fence 槽复用失败发生在提交前 => 只能是 NotSubmitted");
    }

    /// B：token 的消费口 —— 身份/代际先校验，再由 tracker 判定完成。
    void TestTokenConsumption(const AnsiString &queue_src)
    {
        const char *kBegin = "bool Queue::IsSubmissionComplete(const GpuSubmissionToken &token) const";

        Check(SegmentContains(queue_src, kBegin, "bool Queue::WaitSubmissionComplete",
                              "if (!token.IsValid())"),
              "IsSubmissionComplete 必须先拒绝无效 token");

        Check(OrderedAfter(queue_src, kBegin,
                           "if (!token.IsValid())",
                           "if (token.queue_instance != instance_id || token.device_generation != device_generation)"),
              "必须校验 queue_instance/device_generation（旧队列/旧设备的凭据不得证明本代完成）");
        Check(OrderedAfter(queue_src, kBegin,
                           "if (token.queue_instance != instance_id || token.device_generation != device_generation)",
                           "if (!ring_registered || tracker==nullptr)"),
              "身份校验必须先于环就绪检查");
        Check(OrderedAfter(queue_src, kBegin,
                           "if (!ring_registered || tracker==nullptr)",
                           "return tracker->QueryToken(token)==SubmissionQueryResult::Complete;"),
              "最终判定必须落到 tracker 的 QueryToken，且只有 Complete 才算完成");

        Check(SegmentContains(queue_src, "bool Queue::WaitSubmissionComplete(const GpuSubmissionToken &token, const uint64_t time_out)",
                              "bool Queue::IsSubmissionComplete(const uint64_t submit_serial",
                              "if (!token.IsValid() || device_lost)"),
              "WaitSubmissionComplete 必须同时拒绝 device_lost（不得等待已丢失设备）");

        // 没有「按序号/时间猜完成」的旁路：旧接口也必须走同一凭据判定。
        Check(SegmentContains(queue_src, "bool Queue::IsSubmissionComplete(const uint64_t submit_serial,const uint32_t fence_index) const",
                              "uint32_t Queue::GetCurrentFenceIndex",
                              "return tracker->QueryToken(token)==SubmissionQueryResult::Complete;"),
              "序号式查询也必须落到 tracker 的凭据判定，不得自行比较水位");
    }

    /// C：tracker 的判定 —— 未知一律 Invalid，绝不猜 Complete。
    void TestTrackerQuery(const AnsiString &tracker_src)
    {
        const char *kBegin = "SubmissionQueryResult SubmissionTracker::QueryToken(const GpuSubmissionToken &token) const";

        Check(SegmentContains(tracker_src, kBegin, "if(not probe_needed)",
                              "if(closed)\n            return SubmissionQueryResult::Error;"),
              "tracker 关闭时必须返回 Error（不得用旧记录给出完成结论）");

        Check(ContainsToken(tracker_src, "if(not token.IsValid() || token.device_generation!=device_generation)\n            return SubmissionQueryResult::Invalid;"),
              "代际不匹配必须 Invalid（旧设备的凭据不能证明本代完成）");

        Check(SegmentContains(tracker_src, kBegin, "if(not probe_needed)",
                              "if(ring==nullptr)\n            return SubmissionQueryResult::Invalid;"),
              "队列环不存在必须 Invalid");

        Check(SegmentContains(tracker_src, kBegin, "if(not probe_needed)",
                              "if(token.fence_index>=ring->fence_count || token.submit_serial>ring->submit_count)\n            return SubmissionQueryResult::Invalid;"),
              "序号/槽位越界必须 Invalid");

        Check(SegmentContains(tracker_src, kBegin, "if(not probe_needed)",
                              "if(((token.submit_serial-1u)%ring->fence_count)!=token.fence_index)\n            return SubmissionQueryResult::Invalid;"),
              "槽位与序号的对应关系不符必须 Invalid（防伪造/串用凭据）");

        Check(SegmentContains(tracker_src, "if(not found)", "if(ring->fences!=nullptr)",
                              "return SubmissionQueryResult::Invalid;"),
              "记录被回收必须 Invalid，不能凭相似序号猜完成");

        // 默认后端：只有 VK_SUCCESS 能给出 Complete。
        Check(OrderedAfter(tracker_src, "if(status==VK_SUCCESS)",
                           "local_backend=SubmissionQueryResult::Complete;",
                           "else if(status==VK_NOT_READY)"),
              "Complete 只能绑定 VK_SUCCESS");
        Check(OrderedAfter(tracker_src, "else if(status==VK_NOT_READY)",
                           "local_backend=SubmissionQueryResult::Pending;",
                           "else if(status==VK_ERROR_DEVICE_LOST)"),
              "VK_NOT_READY 只能给出 Pending");
        Check(OrderedAfter(tracker_src, "else if(status==VK_ERROR_DEVICE_LOST)",
                           "local_backend=SubmissionQueryResult::DeviceLost;",
                           "MLogErrorF("),
              "VK_ERROR_DEVICE_LOST 必须给出 DeviceLost（不是 Pending/Complete）");
    }

    /// D：RenderTarget 事务 —— 先预留后提交，可能已发出的失败冻结为 Unknown。
    void TestRenderTargetTransaction(const AnsiString &rt_src)
    {
        const char *kBegin = "SubmitResult RenderTargetData::SubmitDetailed(const SemaphoreSubmit *extra_waits,";
        const char *kSubmit = "const SubmitResult res = queue->SubmitDetailed(cmd_buf,waits,wait_count,";

        Check(OrderedAfter(rt_src, kBegin,
                           "const FrameDiag pd = tx->PrepareSubmit(reservation);",
                           kSubmit),
              "必须先 PrepareSubmit 预留，再调用驱动提交");

        Check(ContainsToken(rt_src, "tx->CommitSubmitted(reservation,res.token);"),
              "事务必须绑定本次调用产生的 token（禁双采样）");

        Check(OrderedAfter(rt_src, kSubmit,
                           "if(res.IsSubmitted())",
                           "tx->AddConsumer(res.token.queue_instance);"),
              "提交成功后必须登记消费者（可观测性）");

        // 确定性未提交 ⇒ 取消预留；Failed/Unknown ⇒ 冻结，绝不取消。
        Check(SegmentContains(rt_src, "else if(res.IsDeterministicNotSubmitted())",
                              "return res;",
                              "tx->CancelReservation(reservation,res.reason);"),
              "只有 IsDeterministicNotSubmitted 才允许取消预留");
        Check(SegmentContains(rt_src, "else if(res.IsDeterministicNotSubmitted())",
                              "return res;",
                              "tx->MarkSubmitUnknown(res.reason);"),
              "Failed/Unknown 必须冻结事务（可能已发出，不可回退为未提交）");

        Check(ContainsToken(rt_src, "if(out_token)\n            *out_token = res.token;"),
              "out_token 只能在已提交分支内赋值");
        Check(OrderedAfter(rt_src, kBegin,
                           "CommitLaneSignalValue(signal_value);",
                           "if(out_token)\n            *out_token = res.token;"),
              "车道信号值生效后才交出凭据（顺序与提交事实一致）");

        // 预留被拒 ⇒ 硬阻塞，不触碰 vkQueueSubmit。
        Check(SegmentContains(rt_src, "SubmitReservation  reservation;", kSubmit,
                              "return(SubmitResult::NotSubmitted(qid,pd.reason));"),
              "预留被拒必须直接返回，不得调用驱动提交");
    }

    /// E：选择槽 —— 只有证明完成才清凭据；在途作废批次不得重置。
    void TestSelectionSlotDiscipline(const AnsiString &slot_src)
    {
        const char *kRetire = "bool ClusterSelectionSlot::TryRetire(::hgl::render::vulkan::Queue &queue, AnsiString &error)";

        Check(SegmentContains(slot_src, kRetire, "bool ClusterSelectionSlot::Cancel",
                              "if (!queue.IsSubmissionComplete(token_))"),
              "TryRetire 必须用真实队列凭据判定完成");

        Check(OrderedAfter(slot_src, kRetire,
                           "if (!queue.IsSubmissionComplete(token_))",
                           "token_.Reset();"),
              "只有 IsSubmissionComplete 为真之后才允许清除凭据");

        Check(SegmentContains(slot_src, "bool ClusterSelectionSlot::ResetInvalid(AnsiString &error)",
                              "state_ = ClusterSelectionSlotState::Idle;",
                              "if (token_.IsValid())"),
              "作废批次在途未退役时必须拒绝重置");

        Check(OrderedAfter(slot_src, "bool ClusterSelectionSlot::Cancel",
                           "if (state_ == ClusterSelectionSlotState::Submitted)",
                           "return false;"),
              "已提交批次不得取消（必须等 token 完成）");

        Check(SegmentContains(slot_src, "bool ClusterSelectionSlot::BindSubmission(const ::hgl::render::vulkan::GpuSubmissionToken &token, AnsiString &error)",
                              "token_ = token;",
                              "if (!token.IsValid())"),
              "绑定入口必须拒绝无效 token（不接收未提交凭据）");

        Check(SegmentContains(slot_src, "bool ClusterSelectionSlot::BindSubmission(const ::hgl::render::vulkan::GpuSubmissionToken &token, AnsiString &error)",
                              "token_ = token;",
                              "if (state_ != ClusterSelectionSlotState::Recorded)"),
              "只能从 Recorded 绑定提交（Prepared/Recording 不得跳过录制）");
    }

    /// F：凭据自身的有效性判据（四元身份 + submitted）。
    void TestTokenShape(const AnsiString &token_hdr)
    {
        Check(SegmentContains(token_hdr, "bool IsValid() const", "void Reset()",
                              "submitted != 0"),
              "IsValid 必须要求 submitted != 0");
        Check(SegmentContains(token_hdr, "bool IsValid() const", "void Reset()",
                              "queue_instance != 0"),
              "IsValid 必须要求 queue_instance != 0");
        Check(SegmentContains(token_hdr, "bool IsValid() const", "void Reset()",
                              "device_generation != 0"),
              "IsValid 必须要求 device_generation != 0");
        Check(SegmentContains(token_hdr, "bool IsValid() const", "void Reset()",
                              "submit_serial != 0"),
              "IsValid 必须要求 submit_serial != 0");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestSubmissionEvidenceChain"));

    AnsiString queue_src, tracker_src, rt_src, slot_src, token_hdr;

    if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKQueue.cpp"), queue_src)
        || !ReadSource(OS_TEXT("src/Render/Vulkan/VKSubmissionTracker.cpp"), tracker_src)
        || !ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderTargetData.cpp"), rt_src)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterSelectionSlot.cpp"), slot_src)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKSubmissionToken.h"), token_hdr))
    {
        GLogError(u8"TestSubmissionEvidenceChain: 源文件必须可读（从仓库根运行本测试）");
        return 1;
    }

    TestTokenProduction(queue_src);
    TestTokenConsumption(queue_src);
    TestTrackerQuery(tracker_src);
    TestRenderTargetTransaction(rt_src);
    TestSelectionSlotDiscipline(slot_src);
    TestTokenShape(token_hdr);

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSubmissionEvidenceChain: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestSubmissionEvidenceChain: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
