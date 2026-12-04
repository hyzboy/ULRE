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
//   C8 伪造/过期票据被拒（上下文、槽位代际、请求序）；
//   C9 Reserved 不等于 Submitted：未提交的请求不得被当成完成；
//   C10 来源隔离：设备/分配器/线程身份不符的预留与结果一律拒收；
//   C11 强引用并发关闭：即使回调还握着状态块强引用，关闭后也不得写成完成；
//   C12 显式关闭可判定（首次成功 / 重复可辨），关闭后一切作废；
//   C13 目录注册与注销失败显式可判定并可归因。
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
        Check(context.Submit(ticket), "C3 前置：提交必须成功");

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
        Check(context.Submit(first), "C4 前置：提交第一个请求");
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
        Check(context.Submit(ticket), "C8 前置：提交必须成功");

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
    // ── C9：Reserved 不能冒充「已提交后完成」───────────────────────────────
    void TestReservedIsNotSubmitted()
    {
        ResourceReleaseContext context(4);

        ReleaseTicket ticket;
        Check(context.Reserve(9, ticket), "C9 前置：预留必须成功");

        Check(context.AcceptResult(ticket, 9) == ReleaseResultCode::RejectedNotSubmitted,
              "C9 只预留未提交的结果必须被拒");
        Check(context.GetStats().completed == 0, "C9 未提交不得计入完成");
        Check(context.GetStats().pending == 1, "C9 被拒不得清掉在途任务");
        Check(context.GetStats().rejected_not_submitted == 1, "C9 拒绝必须可归因");

        Check(context.Submit(ticket), "C9 提交必须成功");
        Check(context.AcceptResult(ticket, 9) == ReleaseResultCode::Accepted,
              "C9 提交后的结果必须被接受");
        Check(context.GetStats().completed == 1, "C9 完成只计一次");
    }

    // ── C10：设备 / 分配器 / 线程来源隔离 ────────────────────────────────
    void TestOriginIsolation()
    {
        ResourceReleaseContext context(4);

        const ReleaseOrigin bound   {11, 21, 31};
        const ReleaseOrigin other_dev{12, 21, 31};   // 换了设备
        const ReleaseOrigin other_thr{11, 21, 32};   // 换了线程

        // 有在途请求时不得改绑，否则已发出的请求无法判定合法来源。
        ReleaseTicket warm;
        Check(context.Reserve(1, warm), "C10 前置：预留必须成功");
        Check(!context.BindLifetime(bound), "C10 有在途请求时不得绑定寿命域");
        Check(context.Cancel(warm), "C10 清理前置请求");
        Check(!context.BindLifetime(ReleaseOrigin()), "C10 全零身份不得当作绑定");

        Check(context.BindLifetime(bound), "C10 空闲时必须能绑定寿命域");
        ReleaseOrigin readback;
        Check(context.GetBinding(readback) && readback.Matches(bound),
              "C10 绑定必须能原样读回");

        // 别的设备发起的预留必须被拒，且不占用槽位。
        ReleaseTicket wrong;
        Check(!context.Reserve(2, wrong, other_dev), "C10 别的设备的预留必须被拒");
        Check(!wrong.IsValid(), "C10 被拒票据必须无效");
        Check(context.GetStats().rejected_wrong_origin == 1, "C10 来源拒绝必须可归因");
        Check(context.GetStats().pending == 0, "C10 被拒预留不得占用槽位");

        ReleaseTicket ticket;
        Check(context.Reserve(3, ticket), "C10 同域预留必须成功");
        Check(context.Submit(ticket), "C10 前置：提交必须成功");

        // 迟到结果按上下文 ID 回流，来源不符同样不算完成。
        Check(ApplyLateReleaseResult(context.GetId(), ticket, 3, other_thr)
                  == ReleaseResultCode::RejectedWrongOrigin,
              "C10 别的线程的结果不得算完成");
        Check(ApplyLateReleaseResult(context.GetId(), ticket, 3, other_dev)
                  == ReleaseResultCode::RejectedWrongOrigin,
              "C10 别的设备/分配器的结果不得算完成");
        Check(context.GetStats().completed == 0, "C10 来源不符不得计入完成");
        Check(context.GetStats().pending == 1, "C10 来源不符不得清掉在途任务");

        Check(context.AcceptResult(ticket, 3, bound) == ReleaseResultCode::Accepted,
              "C10 同域结果必须被接受");
        Check(context.GetStats().completed == 1, "C10 完成只计一次");
    }

    // ── C11：强引用并发关闭 —— 对象已死也不得写成完成 ────────────────────
    void TestStrongRefAcrossClose()
    {
        uint64        context_id = 0;
        ReleaseTicket ticket;
        SharedPtr<ReleaseContextStore> held;

        {
            ResourceReleaseContext context(4);
            context_id = context.GetId();

            Check(context.Reserve(21, ticket), "C11 前置：预留必须成功");
            Check(context.Submit(ticket), "C11 前置：提交必须成功");

            // 模拟在途回调：已经拿到状态块的强引用，对象内存此刻仍然有效。
            held = GetReleaseContextDirectory().Find(context_id);
            Check(held.valid(), "C11 前置：目录必须能查到状态块");
        }

        Check(held.valid() && !held->IsAlive(),
              "C11 上下文析构必须封口，即使强引用还活着");
        Check(held->AcceptResult(ticket, 21) == ReleaseResultCode::RejectedClosed,
              "C11 关闭后凭强引用写入的结果必须拒收");
        Check(held->GetStats().completed == 0, "C11 关闭后不得计入完成");
        Check(held->GetStats().pending == 0, "C11 未完成任务必须结清");
        Check(held->GetStats().lost == 1, "C11 未完成任务必须可归因为 Lost");

        held = SharedPtr<ReleaseContextStore>();
        Check(ApplyLateReleaseResult(context_id, ticket, 21)
                  == ReleaseResultCode::RejectedUnknown,
              "C11 注销后按 ID 查找必须安全拒绝");
    }

    // ── C12：显式关闭可判定，关闭后一切作废 ─────────────────────────────
    void TestExplicitClose()
    {
        ResourceReleaseContext context(4);
        ReleaseTicket ticket;

        Check(context.Reserve(31, ticket), "C12 前置：预留必须成功");
        Check(context.Submit(ticket), "C12 前置：提交必须成功");

        Check(context.Close(), "C12 首次关闭必须成功");
        Check(!context.IsAlive(), "C12 关闭后不得报告存活");
        Check(!context.IsUsable(), "C12 关闭后不得可用于新预留");
        Check(context.GetStats().pending == 0, "C12 关闭后不得剩在途任务");
        Check(context.GetStats().lost == 1, "C12 未完成任务必须记 Lost");
        Check(context.AcceptResult(ticket, 31) == ReleaseResultCode::RejectedClosed,
              "C12 关闭后的结果必须拒收");

        ReleaseTicket again;
        Check(!context.Reserve(32, again), "C12 关闭后不得再预留");
        Check(context.GetStats().rejected_closed >= 1, "C12 关闭后的拒绝必须可归因");
        Check(!context.Close(), "C12 重复关闭必须可判定");
    }

    // ── C13：目录注册 / 注销失败必须显式可判定 ──────────────────────────
    void TestDirectoryFailuresObservable()
    {
        ReleaseContextDirectory &dir = GetReleaseContextDirectory();

        const uint32 before_count = dir.Count();
        const uint64 before_fail  = dir.RegisterFailureCount();

        Check(!dir.Register(SharedPtr<ReleaseContextStore>()), "C13 空状态块注册必须失败");
        Check(!dir.Unregister(0), "C13 ID 0 注销必须报告失败");

        const SharedPtr<ReleaseContextStore> store(new ReleaseContextStore(2));
        Check(dir.Register(store), "C13 注册必须成功");
        Check(dir.IsRegistered(store->GetId()), "C13 注册后必须可判定为已登记");
        Check(!dir.Register(store), "C13 重复注册必须失败");
        Check(dir.RegisterFailureCount() == before_fail + 2, "C13 注册失败必须逐项计数");

        Check(dir.Unregister(store->GetId()), "C13 注销必须报告成功");
        Check(!dir.IsRegistered(store->GetId()), "C13 注销后不得再查到");
        Check(!dir.Unregister(store->GetId()), "C13 重复注销必须报告失败");
        Check(dir.Count() == before_count, "C13 登记数必须回到原值");

        // 目录满：新上下文登记不上 ⇒ 立即判定不可用，预留被拒且可归因。
        SharedPtr<ReleaseContextStore> pool[ReleaseContextDirectory::kMaxEntries];
        const uint32 room = ReleaseContextDirectory::kMaxEntries - before_count;

        for (uint32 i = 0; i < room; ++i)
        {
            pool[i] = SharedPtr<ReleaseContextStore>(new ReleaseContextStore(1));
            Check(dir.Register(pool[i]), "C13 填满目录的注册必须成功");
        }

        Check(dir.Count() == ReleaseContextDirectory::kMaxEntries, "C13 目录必须被填满");

        {
            ResourceReleaseContext overflow(1);
            Check(!overflow.IsRegistered(), "C13 目录满时注册必须可判定为失败");
            Check(!overflow.IsUsable(), "C13 未登记的上下文不得可用");

            ReleaseTicket ticket;
            Check(!overflow.Reserve(1, ticket), "C13 未登记的上下文不得预留");
            Check(!ticket.IsValid(), "C13 被拒票据必须无效");
            Check(overflow.GetStats().rejected_unregistered == 1,
                  "C13 未登记拒绝必须可归因");
        }

        for (uint32 i = 0; i < room; ++i)
            if (pool[i].valid())
                dir.Unregister(pool[i]->GetId());

        Check(dir.Count() == before_count, "C13 清理后登记数必须复原");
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
    TestReservedIsNotSubmitted();
    TestOriginIsolation();
    TestStrongRefAcrossClose();
    TestExplicitClose();
    TestDirectoryFailuresObservable();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceReleaseContext: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceReleaseContext: %d 项全部通过 ===", g_passed);
    return 0;
}
