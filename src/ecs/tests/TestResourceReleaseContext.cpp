// TestResourceReleaseContext.cpp —— rh2-release-context
//
// 契约：
//   C1 身份稳定：ID 单调递增、不等于 this；同址重建不串号；
//   C2 正常路径：Reserved → Submitted → Accepted，重复结果被拒；
//   C3 迟到结果版本不符被拒，且不得把请求伪装成完成；
//   C4 容量拒绝不改变任何状态，也不消耗资源所有权；
//   C5 取消不是完成：Cancelled 票据不得被当成完成证据；
//   C6 Lost 不是完成；
//   C7 上下文析构后迟到结果只凭 ID 查找并安全拒绝（不 UAF）；
//   C8 伪造/过期票据被拒（上下文、槽位代际、请求序）。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceReleaseContext`，退出码 0 = 全部通过。

#include <hgl/core/ResourceReleaseContext.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceReleaseContext 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── C1：身份稳定 ─────────────────────────────────────────────────────
    void TestStableIdentity()
    {
        uint64 first_id  = 0;
        uint64 second_id = 0;

        {
            AutoDelete<ResourceReleaseContext> first(new ResourceReleaseContext(4));
            first_id = first->GetId();

            Check(first_id != 0, "C1 上下文必须有稳定 ID");
            Check(first_id != reinterpret_cast<uint64>(static_cast<ResourceReleaseContext *>(first)),
                  "C1 身份不得使用裸 this 地址");
            Check(first->IsAlive(), "C1 新上下文必须存活");
        }

        {
            AutoDelete<ResourceReleaseContext> second(new ResourceReleaseContext(4));
            second_id = second->GetId();
        }

        Check(second_id != first_id, "C1 同址重建的上下文必须得到不同 ID");
        Check(second_id > first_id, "C1 ID 必须单调递增");

        // 旧 ID 已注销：迟到结果不可能命中已消亡上下文。
        Check(GetReleaseContextDirectory().Find(first_id).valid() == false,
              "C1 析构后目录条目必须注销");
    }

    // ── C2：正常路径与重复结果 ───────────────────────────────────────────
    void TestNormalPathAndDuplicate()
    {
        ResourceReleaseContext context(4);

        ReleaseTicket ticket;
        Check(context.Reserve(7, ticket), "C2 预留必须成功");
        Check(ticket.IsValid(), "C2 票据必须有效");
        Check(ticket.context_id == context.GetId(), "C2 票据必须带上下文 ID");

        Check(context.Submit(ticket), "C2 提交必须成功");
        Check(context.AcceptResult(ticket, 7) == ReleaseResultCode::Accepted,
              "C2 版本一致的结果必须被接受");
        Check(context.GetStats().completed == 1, "C2 完成计数必须为 1");
        Check(context.GetStats().pending == 0, "C2 完成后不得再有挂起请求");

        Check(context.AcceptResult(ticket, 7) == ReleaseResultCode::DuplicateResult,
              "C2 重复结果必须被拒");
        Check(context.GetStats().completed == 1, "C2 重复结果不得增加完成计数");
    }

    // ── C3：迟到结果版本不符 ─────────────────────────────────────────────
    void TestStaleVersionRejected()
    {
        ResourceReleaseContext context(4);

        ReleaseTicket ticket;
        Check(context.Reserve(7, ticket), "C3 前置：预留必须成功");

        Check(context.AcceptResult(ticket, 8) == ReleaseResultCode::RejectedStaleVersion,
              "C3 版本不符的迟到结果必须被拒");
        Check(context.GetStats().completed == 0, "C3 被拒结果不得计为完成");
        Check(context.GetStats().pending == 1, "C3 被拒结果不得清掉挂起状态");

        // 正确版本仍可完成（迟到结果不污染后续）。
        Check(context.AcceptResult(ticket, 7) == ReleaseResultCode::Accepted,
              "C3 正确版本的结果必须仍可接受");
    }

    // ── C4：容量拒绝不改变状态 ───────────────────────────────────────────
    void TestCapacityRejection()
    {
        ResourceReleaseContext context(1);

        ReleaseTicket first;
        Check(context.Reserve(1, first), "C4 第一个请求必须成功");

        ReleaseTicket second;
        Check(!context.Reserve(2, second), "C4 容量耗尽必须拒绝");
        Check(!second.IsValid(), "C4 被拒票据必须无效");
        Check(context.GetStats().rejected_capacity == 1, "C4 必须计入容量拒绝");
        Check(context.GetStats().pending == 1, "C4 拒绝不得改变挂起数");

        // 第一个请求不受影响。
        Check(context.AcceptResult(first, 1) == ReleaseResultCode::Accepted,
              "C4 既有请求必须仍然可用");
        Check(context.AcceptResult(second, 2) == ReleaseResultCode::RejectedUnknown,
              "C4 被拒票据不得被接受");
    }

    // ── C5/C6：取消与 Lost 都不是完成 ────────────────────────────────────
    void TestCancelAndLostAreNotCompletion()
    {
        ResourceReleaseContext context(4);

        ReleaseTicket cancelled;
        Check(context.Reserve(3, cancelled), "C5 前置：预留必须成功");
        Check(context.Submit(cancelled), "C5 前置：提交必须成功");
        Check(context.Cancel(cancelled), "C5 取消必须成功");
        Check(context.GetStats().cancelled == 1, "C5 取消必须计数");
        Check(context.GetStats().completed == 0, "C5 取消不得计入完成");

        Check(context.AcceptResult(cancelled, 3) == ReleaseResultCode::RejectedCancelled,
              "C5 已取消票据的结果必须被拒（不得冒充完成）");
        Check(context.GetStats().completed == 0, "C5 被拒结果不得计为完成");

        ReleaseTicket lost;
        Check(context.Reserve(4, lost), "C6 前置：预留必须成功");
        Check(context.MarkLost(lost), "C6 标记 Lost 必须成功");
        Check(context.GetStats().lost == 1, "C6 Lost 必须计数");
        Check(context.AcceptResult(lost, 4) == ReleaseResultCode::RejectedLost,
              "C6 Lost 票据不得被当成完成");
        Check(context.GetStats().completed == 0, "C6 Lost 不得计入完成");
    }

    // ── C7：上下文析构后的迟到结果 ───────────────────────────────────────
    void TestLateResultAfterOwnerDestruction()
    {
        uint64      context_id = 0;
        ReleaseTicket ticket;

        {
            AutoDelete<ResourceReleaseContext> owner(new ResourceReleaseContext(4));
            context_id = owner->GetId();

            Check(owner->Reserve(11, ticket), "C7 前置：预留必须成功");
            Check(owner->Submit(ticket), "C7 前置：提交必须成功");
        }

        // 只凭 ID 查找：不得解引用已析构的上下文。
        Check(ApplyLateReleaseResult(context_id, ticket, 11)
                  == ReleaseResultCode::RejectedUnknown,
              "C7 owner 析构后的迟到结果必须安全拒绝");
        Check(!GetReleaseContextDirectory().Find(context_id).valid(),
              "C7 目录条目必须已注销");
    }

    // ── C8：伪造/过期票据 ────────────────────────────────────────────────
    void TestForgedTicketsRejected()
    {
        ResourceReleaseContext context(4);

        ReleaseTicket ticket;
        Check(context.Reserve(5, ticket), "C8 前置：预留必须成功");

        ReleaseTicket forged = ticket;
        forged.context_id = ticket.context_id + 1;
        Check(context.AcceptResult(forged, 5) == ReleaseResultCode::RejectedUnknown,
              "C8 上下文不符的票据必须被拒");

        forged = ticket;
        forged.request_id += 1;
        Check(context.AcceptResult(forged, 5) == ReleaseResultCode::RejectedUnknown,
              "C8 请求序不符的票据必须被拒");

        forged = ticket;
        forged.generation += 1;
        Check(context.AcceptResult(forged, 5) == ReleaseResultCode::RejectedUnknown,
              "C8 槽位代际不符的票据必须被拒");

        Check(context.AcceptResult(ticket, 5) == ReleaseResultCode::Accepted,
              "C8 原票据必须仍然可用");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceReleaseContext"));

    TestStableIdentity();
    TestNormalPathAndDuplicate();
    TestStaleVersionRejected();
    TestCapacityRejection();
    TestCancelAndLostAreNotCompletion();
    TestLateResultAfterOwnerDestruction();
    TestForgedTicketsRejected();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceReleaseContext: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceReleaseContext: %d 项全部通过 ===", g_passed);
    return 0;
}
