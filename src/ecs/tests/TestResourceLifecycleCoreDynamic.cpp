// TestResourceLifecycleCoreDynamic.cpp —— R4-LC：生命周期核心动态容量、闭入与事务边界
//
// 纯 CPU：不依赖图形设备。运行 `TestResourceLifecycleCoreDynamic`，退出码 0 = 通过。

#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceOrphanLedger.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/sync/Atomic.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>

#include "TestThreadTeardown.h"

using namespace hgl;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;
using hgl::test::StopThreadOrExit;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using Book   = ResourceRetireBook<GeometryAssetTag>;
    using Handle = GeometryHandle;
    using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceLifecycleCoreDynamic 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    uint64 InitMap(GeoMap &map)
    {
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);
        return domain;
    }

    struct RetireCtx
    {
        GeoMap *map = nullptr;
        int calls   = 0;
    };

    RetireExecuteStatus RetireAndRelease(void *owner, Handle handle, void *)
    {
        RetireCtx *const ctx = static_cast<RetireCtx *>(owner);
        ++ctx->calls;

        if (ctx->map && ctx->map->Release(handle))
            return RetireExecuteStatus::Retired;

        return RetireExecuteStatus::Waiting;
    }

    // ── 容量契约：默认动态、显式 0 与小预算、独立清除、预算原作用域 ─────────
    void TestCapacityContract()
    {
        GeoMap map; InitMap(map);
        Payload pa, pb, pc, pd;
        const Handle a = map.Acquire(&pa);
        const Handle b = map.Acquire(&pb);
        const Handle c = map.Acquire(&pc);
        const Handle d = map.Acquire(&pd);

        {
            ResourceDependencyGraph graph;
            Book book(graph);

            Check(!book.HasCapacityLimit(), "默认不得启用测试硬预算");
            Check(book.CapacityLimit() == 0, "未启用预算时 CapacityLimit 必须报告 0");
            Check(Book::kDefaultCapacity == 1024, "历史兼容常量必须保持 1024 源码语义");

            Check(book.Request(a) == RetireAcceptStatus::Accepted,
                  "默认动态预算必须允许直接受理");
            Check(book.PendingCount() == 1, "默认收件必须留下一条记录");

            Check(book.SetCapacityLimitForTesting(1), "显式小预算必须可设置");
            Check(book.HasCapacityLimit() && book.CapacityLimit() == 1, "小预算必须可查询");
            Check(book.Request(b) == RetireAcceptStatus::RejectedCapacity,
                  "显式小预算超限必须拒绝新增直接请求");
            Check(!book.IsClosing(b), "超限拒绝不得改变身份状态");

            book.ClearCapacityLimitForTesting();
            Check(!book.HasCapacityLimit(), "清除预算后必须恢复默认动态语义");
            Check(book.Request(b) == RetireAcceptStatus::Accepted,
                  "清除预算后同一请求必须可受理");
            Check(book.PendingCount() == 2, "恢复预算后记录数必须增加");
        }

        {
            ResourceDependencyGraph graph;
            Book book(graph);

            Check(book.SetCapacityLimitForTesting(0), "显式零预算必须可设置");
            Check(book.HasCapacityLimit() && book.CapacityLimit() == 0,
                  "显式零预算必须与未启用预算区分");

            Check(book.Register(c) == RetireAcceptStatus::Accepted,
                  "直接请求预算不得扩大到 Register()");
            Check(book.RequestRetirement(c) == RetireAcceptStatus::Accepted,
                  "直接请求预算不得扩大到 RequestRetirement()");
            Check(book.Request(d) == RetireAcceptStatus::RejectedCapacity,
                  "显式零预算必须拒绝新增直接 Request()");
            Check(!book.IsClosing(d), "零预算拒绝不得留下闭入标记");

            book.ClearCapacityLimitForTesting();
            Check(book.Request(d) == RetireAcceptStatus::Accepted,
                  "清除零预算后新增直接 Request() 必须可受理");
        }

        {
            ResourceDependencyGraph graph;
            Book book(graph);

            Check(book.Register(a) == RetireAcceptStatus::Accepted,
                  "前置：登记第一条记录");
            Check(book.Register(b) == RetireAcceptStatus::Accepted,
                  "前置：登记第二条记录");
            Check(!book.SetCapacityLimitForTesting(1),
                  "预算不得收缩到当前记录数以下");
            Check(!book.HasCapacityLimit(), "被拒绝的预算设置不得改变默认状态");

            Check(book.SetCapacityLimitForTesting(Book::kDefaultCapacity),
                  "历史常量作为显式预算必须可设置");
            Check(book.HasCapacityLimit() &&
                  book.CapacityLimit() == Book::kDefaultCapacity,
                  "旧 1024 恢复值必须是显式有限预算而非无上限");
            book.ClearCapacityLimitForTesting();
            Check(!book.HasCapacityLimit(), "清除历史常量预算后必须不再有限制");
        }
    }

    // ── 双表预配、两处故障点及已登记路径不扩容 ───────────────────────────────
    void TestPreallocationAndFaults()
    {
        GeoMap map; InitMap(map);
        Payload pa, pb, pc;
        const Handle a = map.Acquire(&pa);
        const Handle b = map.Acquire(&pb);
        const Handle c = map.Acquire(&pc);

        ResourceDependencyGraph graph;
        Book book(graph);

        book.SetPreallocationFailureForTesting(true, false);
        Check(!book.Reserve(), "记录预配故障必须拒绝 Reserve()");
        Check(book.Register(a) == RetireAcceptStatus::RejectedCapacity,
              "记录预配故障必须拒绝 Register()");
        Check(book.RecordCount() == 0, "记录预配失败不得留下记录");
        Check(book.Request(a) == RetireAcceptStatus::RejectedCapacity,
              "记录预配故障必须拒绝直接 Request()");
        Check(book.PendingCount() == 0, "记录预配失败不得留下直接请求记录");

        book.SetPreallocationFailureForTesting(false, true);
        Check(!book.Reserve(), "闭入预配故障必须拒绝 Reserve()");
        Check(book.Register(a) == RetireAcceptStatus::RejectedCapacity,
              "闭入预配故障必须拒绝 Register()");
        Check(book.RecordCount() == 0, "闭入预配失败不得留下记录");
        Check(book.Request(a) == RetireAcceptStatus::RejectedCapacity,
              "闭入预配故障必须拒绝直接 Request()");
        Check(book.PendingCount() == 0, "闭入预配失败不得留下直接请求记录");

        book.SetPreallocationFailureForTesting(false, false);
        Check(book.Reserve(), "关闭故障后 Reserve() 必须恢复");
        Check(book.Register(a) == RetireAcceptStatus::Accepted,
              "关闭故障后 Register(a) 必须成功");
        Check(book.Register(b) == RetireAcceptStatus::Accepted,
              "跨 Reserve/Register 必须重新核对容量，不把预留当排他槽位");
        Check(book.RecordCount() == 2, "两条登记必须都保留");

        // 预配故障保持启用：已登记路径与批量闭入不进入本簿扩容点。
        book.SetPreallocationFailureForTesting(true, true);
        Check(book.RequestRetirement(a) == RetireAcceptStatus::Accepted,
              "预配故障保持启用时已登记退休仍必须不分配地受理");
        Check(book.RequestRetirement(b) == RetireAcceptStatus::Accepted,
              "预配故障保持启用时第二条退休仍必须不分配地受理");
        Check(book.PendingCount() == 2, "两条已登记退休记录必须保留");
        Check(!book.Reserve(), "预配故障仍必须保持可观测");
        Check(book.Register(c) == RetireAcceptStatus::RejectedCapacity,
              "预配故障保持启用时新增登记仍必须进入预配失败点");
        book.SetPreallocationFailureForTesting(false, false);

        {
            constexpr int kBatchClose = 300;
            GeoMap batch_map; InitMap(batch_map);
            ValueArray<Payload> batch_payloads;
            batch_payloads.Resize(kBatchClose + 1);
            ValueArray<Handle> batch_handles;

            for (int i = 0; i < kBatchClose + 1; ++i)
                batch_handles.Add(batch_map.Acquire(&batch_payloads[i]));

            ResourceDependencyGraph batch_graph;
            Book batch_book(batch_graph);

            bool registered = true;
            for (int i = 0; i < kBatchClose; ++i)
                if (batch_book.Register(batch_handles[i]) != RetireAcceptStatus::Accepted)
                    registered = false;
            Check(registered, "批量闭入预配故障前置：登记必须全部成功");

            batch_book.SetPreallocationFailureForTesting(true, true);
            Check(batch_book.BeginClose() == kBatchClose,
                  "预配故障保持启用时批量闭入必须不分配地受理");
            Check(batch_book.PendingCount() == kBatchClose,
                  "预配故障保持启用时批量闭入必须保留全部记录");
            Check(!batch_graph.Add(ResourceRef::Of(batch_handles[kBatchClose]),
                                   ResourceRef::Of(batch_handles[0]),
                                   "r4lc-batch-prealloc-fault"),
                  "预配故障保持启用时批量闭入仍必须拒绝新依赖");
            batch_book.SetPreallocationFailureForTesting(false, false);
        }
    }

    // ── 闭入、注销与重登记交错 ───────────────────────────────────────────────
    void TestClosingForgetReregisterInterleave()
    {
        GeoMap map; InitMap(map);
        Payload pa, pb, pc;
        const Handle a = map.Acquire(&pa);
        const Handle b = map.Acquire(&pb);
        const Handle c = map.Acquire(&pc);

        ResourceDependencyGraph graph;
        Book book(graph);

        Check(book.Register(a) == RetireAcceptStatus::Accepted, "交错前置：登记 a");
        Check(book.Register(b) == RetireAcceptStatus::Accepted, "交错前置：登记 b");
        Check(book.RequestRetirement(a) == RetireAcceptStatus::Accepted, "交错前置：闭入 a");

        Check(!book.Forget(a), "已闭入记录不得被 Forget 注销");
        Check(book.IsClosing(a), "Forget 失败不得撤掉闭入状态");

        Check(book.Forget(b), "未闭入记录必须可注销");
        Check(!book.IsRegistered(b), "注销后不得仍报告已登记");
        Check(book.Register(b) == RetireAcceptStatus::Accepted, "同一句柄必须可重新登记");
        Check(!book.IsClosing(b), "重新登记不得继承旧的注销前状态");
        Check(graph.Add(ResourceRef::Of(c), ResourceRef::Of(b), "r4lc-reregister-open"),
              "重登记身份必须仍可接受依赖");
        Check(!graph.Add(ResourceRef::Of(c), ResourceRef::Of(a), "r4lc-closing-still-closed"),
              "同批注销/重登记不得打开仍闭入的目标");

        Check(book.RequestRetirement(b) == RetireAcceptStatus::Accepted,
              "重登记身份必须可再次闭入");
        Check(book.PendingCount() == 2, "闭入交错后两条记录必须都在");

        Check(map.Release(a) == &pa, "交错清理：释放 a");
        Check(map.Release(b) == &pb, "交错清理：释放 b");
        Check(book.Clear() == 2 && book.IsClean(), "身份失效后记录必须全部回收");

        Payload pd;
        const Handle d = map.Acquire(&pd);
        Check(d.IsValid(), "换代回收前置：重新取得句柄");
        Check(book.Register(d) == RetireAcceptStatus::Accepted,
              "换代回收后必须可重新登记");
        Check(!book.IsClosing(d), "换代回收后不得残留旧闭入标记");
        Check(graph.Add(ResourceRef::Of(c), ResourceRef::Of(d), "r4lc-cycle-reregister-open"),
              "换代重登记后必须可接边");
    }

    // ── 直接 Request 的事务边界与孤儿凭据恰好一次结算 ───────────────────────
    void TestDirectRequestTransactionAndReservation()
    {
        GeoMap map; InitMap(map);
        Payload pa, pb, pc, pd;
        const Handle a = map.Acquire(&pa);
        const Handle b = map.Acquire(&pb);
        const Handle c = map.Acquire(&pc);
        const Handle d = map.Acquire(&pd);

        ResourceDependencyGraph graph;
        Book book(graph);

        int user_a = 0;
        int user_b = 0;
        const uint64 owner = 9001;
        const uint32 reserved_before = Ledger::Instance().ReservedCount();

        OrphanReservation token = Ledger::Instance().ReserveResponsibility();
        Check(token != 0, "前置：必须取得孤儿责任凭据");
        Check(Ledger::Instance().ReservedCount() == reserved_before + 1,
              "前置：凭据必须占用一份台账预留");

        Check(graph.SetClosingCapacityForTesting(0), "前置：关闭图准入票据容量");
        Check(book.Request(a, &user_a, owner, token) == RetireAcceptStatus::RejectedCapacity,
              "图票据失败必须拒绝直接请求");
        Check(book.RecordCount() == 0 && book.PendingCount() == 0 && !book.IsClosing(a),
              "图票据失败必须回撤临时记录与闭入标记");
        Check(Ledger::Instance().ReservedCount() == reserved_before + 1,
              "图票据失败不得释放仍属调用方的孤儿凭据");

        ResourceDependencyLease lease;
        Check(graph.Acquire(ResourceRef::Of(b), ResourceRef::Of(a), "r4lc-rollback", lease),
              "图票据失败回撤后目标必须仍可接受普通依赖租约");
        Check(lease.Release(), "前置：归还依赖租约");

        Check(graph.SetClosingCapacityForTesting(1), "前置：恢复一张关闭票据");
        Check(book.Request(a, &user_a, owner, token) == RetireAcceptStatus::Accepted,
              "图票据恢复后直接请求必须成功");
        Check(book.PendingCount() == 1 && book.IsClosing(a),
              "成功直接请求必须保留记录与闭入状态");
        Check(Ledger::Instance().ReservedCount() == reserved_before + 1,
              "成功受理后凭据必须随记录接管而非提前释放");

        Check(book.Request(a, &user_a, owner, token) == RetireAcceptStatus::AlreadyPending,
              "相同上下文重复直接请求必须幂等");
        Check(Ledger::Instance().ReservedCount() == reserved_before + 1,
              "幂等重复请求不得重复消费凭据");

        OrphanReservation conflict_token = Ledger::Instance().ReserveResponsibility();
        Check(conflict_token != 0, "前置：取得冲突测试凭据");
        Check(Ledger::Instance().ReservedCount() == reserved_before + 2,
              "前置：冲突凭据占用预留");
        Check(book.Request(a, &user_a, owner, conflict_token) == RetireAcceptStatus::ContextConflict,
              "不同孤儿凭据必须按上下文冲突拒绝");
        Check(Ledger::Instance().ReservedCount() == reserved_before + 2,
              "上下文冲突不得释放或吞掉调用方凭据");
        Ledger::Instance().ReleaseReservation(conflict_token);
        Check(Ledger::Instance().ReservedCount() == reserved_before + 1,
              "冲突凭据必须仍可由调用方单独归还");

        RetireCtx ctx;
        ctx.map = &map;
        Check(book.Pump(&ctx, RetireAndRelease) == 1 && ctx.calls == 1,
              "已受理直接请求必须可退休一次");
        Check(book.IsClean(), "退休后记录必须清空");
        Check(Ledger::Instance().ReservedCount() == reserved_before,
              "退休移除记录必须恰好释放一次孤儿凭据");

        // 显式零预算失败同样不得消耗仍属调用方的凭据。
        OrphanReservation zero_token = Ledger::Instance().ReserveResponsibility();
        Check(zero_token != 0, "前置：取得零预算测试凭据");
        const uint32 zero_reserved = Ledger::Instance().ReservedCount();
        Check(book.SetCapacityLimitForTesting(0), "前置：设置显式零预算");
        Check(book.Request(b, &user_b, owner, zero_token) == RetireAcceptStatus::RejectedCapacity,
              "显式零预算必须拒绝直接请求");
        Check(Ledger::Instance().ReservedCount() == zero_reserved,
              "预算拒绝不得消费调用方凭据");
        Check(book.PendingCount() == 0 && !book.IsClosing(b),
              "预算拒绝不得创建记录或闭入标记");
        book.ClearCapacityLimitForTesting();
        Check(book.Request(b, &user_b, owner, zero_token) == RetireAcceptStatus::Accepted,
              "清除预算后同一请求必须可受理");
        Check(book.Pump(&ctx, RetireAndRelease) == 1,
              "清除预算后的请求必须可退休");
        Check(Ledger::Instance().ReservedCount() == zero_reserved - 1,
              "退休后零预算测试凭据必须恰好结算一次");

        // 无凭据受理后再由幂等请求绑定凭据，退休时仍只结算一次。
        OrphanReservation bind_token = Ledger::Instance().ReserveResponsibility();
        Check(bind_token != 0, "前置：取得绑定测试凭据");
        const uint32 bind_reserved = Ledger::Instance().ReservedCount();
        Check(book.Request(c, &user_a, owner) == RetireAcceptStatus::Accepted,
              "前置：无凭据直接受理");
        Check(book.Request(c, &user_a, owner, bind_token) == RetireAcceptStatus::AlreadyPending,
              "幂等请求必须可把凭据绑定到既有记录");
        Check(Ledger::Instance().ReservedCount() == bind_reserved,
              "绑定后凭据仍只占一份预留");
        Check(book.Pump(&ctx, RetireAndRelease) == 1,
              "绑定凭据记录必须退休");
        Check(Ledger::Instance().ReservedCount() == bind_reserved - 1,
              "绑定凭据必须恰好释放一次");

        // 无凭据的第四个身份用于确认此路径无残留。
        Check(book.Request(d, &user_b, owner) == RetireAcceptStatus::Accepted,
              "清理路径前置：无凭据直接受理");
        Check(book.Pump(&ctx, RetireAndRelease) == 1 && book.IsClean(),
              "清理路径必须完整收敛");
    }

    // ── 超过旧 256 上限的闭入与批量 BeginClose 缺票据重试 ────────────────────
    void TestDynamicClosingAndBeginClose()
    {
        constexpr int kCloseCount = 300;
        constexpr int kExtra = 3;

        {
            GeoMap map; InitMap(map);
            ValueArray<Payload> payloads;
            payloads.Resize(kCloseCount + kExtra);
            ValueArray<Handle> handles;

            for (int i = 0; i < kCloseCount + kExtra; ++i)
            {
                payloads[i].tag = static_cast<uint32>(i);
                handles.Add(map.Acquire(&payloads[i]));
            }

            ResourceDependencyGraph graph;
            Book book(graph);

            bool registered = true;
            for (int i = 0; i < kCloseCount + 2; ++i)
                if (book.Register(handles[i]) != RetireAcceptStatus::Accepted)
                    registered = false;
            Check(registered, "超过 256 的登记必须全部成功");

            bool retired_requests = true;
            for (int i = 0; i < kCloseCount; ++i)
                if (book.RequestRetirement(handles[i]) != RetireAcceptStatus::Accepted)
                    retired_requests = false;
            Check(retired_requests, "超过 256 条登记退休请求必须全部受理");
            Check(book.PendingCount() == kCloseCount, "超过 256 条闭入必须完整计数");
            Check(graph.GetStats().closing_count == kCloseCount,
                  "超过 256 条图准入关闭必须全部建立");

            Check(!graph.Add(ResourceRef::Of(handles[kCloseCount]),
                             ResourceRef::Of(handles[0]), "r4lc-closed-300"),
                  "闭入身份超过 256 后仍必须拒绝新依赖");
            Check(graph.Add(ResourceRef::Of(handles[kCloseCount + 1]),
                            ResourceRef::Of(handles[kCloseCount]), "r4lc-open-unrelated"),
                  "超过 256 闭入后无关身份必须仍可建立依赖");
        }

        {
            GeoMap map; InitMap(map);
            ValueArray<Payload> payloads;
            payloads.Resize(kCloseCount + 1);
            ValueArray<Handle> handles;

            for (int i = 0; i < kCloseCount + 1; ++i)
            {
                payloads[i].tag = static_cast<uint32>(i);
                handles.Add(map.Acquire(&payloads[i]));
            }

            ResourceDependencyGraph graph;
            Book book(graph);

            bool registered = true;
            for (int i = 0; i < kCloseCount; ++i)
                if (book.Register(handles[i]) != RetireAcceptStatus::Accepted)
                    registered = false;
            Check(registered, "批量闭入前置：登记必须全部成功");

            Check(graph.SetClosingCapacityForTesting(0), "前置：关闭图关闭票据容量");
            Check(book.BeginClose() == kCloseCount, "批量闭入必须标记全部存活记录");
            Check(book.PendingCount() == kCloseCount, "批量闭入必须保留全部待交割记录");
            Check(!graph.Add(ResourceRef::Of(handles[kCloseCount]),
                             ResourceRef::Of(handles[0]), "r4lc-batch-no-ticket"),
                  "批量闭入缺图票据时仍必须拒绝新依赖");

            Check(graph.SetClosingCapacityForTesting(kCloseCount),
                  "恢复批量闭入所需的图关闭票据容量");
            RetireCtx ctx;
            ctx.map = &map;
            Check(book.Pump(&ctx, RetireAndRelease) == kCloseCount,
                  "批量闭入恢复票据后必须完整退休");
            Check(book.IsClean() && graph.GetStats().closing_count == 0,
                  "批量闭入重试后不得留下记录或图关闭票据");

            Payload reuse_payload;
            const Handle reused = map.Acquire(&reuse_payload);
            Check(reused.IsValid(), "批量退休后必须可复用身份槽位");
        }
    }

    // ── 1025 与 10000 条登记、1025 条直接受理及换代隔离 ─────────────────────
    void TestHighScale()
    {
        {
            constexpr int kRegisterCount = 10000;
            constexpr int kRegisterCheckpoint = 1025;
            GeoMap map; InitMap(map);
            ValueArray<Payload> payloads;
            payloads.Resize(kRegisterCount);
            ValueArray<Handle> handles;

            for (int i = 0; i < kRegisterCount; ++i)
            {
                payloads[i].tag = static_cast<uint32>(i);
                handles.Add(map.Acquire(&payloads[i]));
            }

            ResourceDependencyGraph graph;
            Book book(graph);
            const double start = GetTimeSec();

            bool all_ok = true;
            for (int i = 0; i < kRegisterCount; ++i)
            {
                if (book.Register(handles[i]) != RetireAcceptStatus::Accepted)
                {
                    all_ok = false;
                    break;
                }

                if (i + 1 == kRegisterCheckpoint)
                {
                    Check(book.RecordCount() == kRegisterCheckpoint,
                          "1025 条动态登记必须全部保留");
                    Check(!book.HasCapacityLimit(),
                          "1025 条动态登记不得受旧 1024 默认预算限制");
                }
            }

            const double elapsed = GetTimeSec() - start;
            Check(all_ok, "10000 条登记必须全部成功");
            Check(book.RecordCount() == kRegisterCount, "10000 条登记计数必须精确");
            GLogInfo(u8"R4-LC scale register N=%d elapsed=%.3fs", kRegisterCount, elapsed);
        }

        {
            constexpr int kRequestCount = 1025;
            constexpr int kExtra = 3;
            GeoMap map; InitMap(map);
            ValueArray<Payload> payloads;
            payloads.Resize(kRequestCount + kExtra);
            ValueArray<Handle> handles;

            for (int i = 0; i < kRequestCount + kExtra; ++i)
            {
                payloads[i].tag = static_cast<uint32>(i);
                handles.Add(map.Acquire(&payloads[i]));
            }

            ResourceDependencyGraph graph;
            Book book(graph);
            const double start = GetTimeSec();

            bool all_ok = true;
            for (int i = 0; i < kRequestCount; ++i)
            {
                if (book.Request(handles[i]) != RetireAcceptStatus::Accepted)
                {
                    all_ok = false;
                    break;
                }
            }

            const double elapsed = GetTimeSec() - start;
            Check(all_ok, "超过旧 1024 上限的直接受理必须全部成功");
            Check(book.PendingCount() == kRequestCount, "1025 条直接受理计数必须精确");
            Check(graph.GetStats().closing_count == kRequestCount,
                  "1025 条直接受理必须全部取得图关闭票据");
            Check(!graph.Add(ResourceRef::Of(handles[kRequestCount]),
                             ResourceRef::Of(handles[0]), "r4lc-direct-closed"),
                  "直接受理超过 1024 后仍必须拒绝目标新依赖");
            Check(graph.Add(ResourceRef::Of(handles[kRequestCount + 1]),
                            ResourceRef::Of(handles[kRequestCount]), "r4lc-direct-open"),
                  "直接受理超过 1024 后无关身份必须仍可接边");

            GLogInfo(u8"R4-LC scale direct-request N=%d elapsed=%.3fs",
                     kRequestCount, elapsed);

            const Payload *const old_payload = map.Release(handles[0]);
            Check(old_payload == &payloads[0], "前置：释放旧代际目标");
            Check(book.Clear() == 1, "旧代际失效后 Clear 必须只清理该记录");
            Payload reused_payload;
            const Handle reused = map.Acquire(&reused_payload);
            Check(reused.IsValid() && reused.Index() == handles[0].Index() &&
                  reused != handles[0], "前置：同槽换代身份必须不同");
            Check(!book.IsClosing(reused), "同槽新代际不得继承旧闭入标记");
            Check(graph.Add(ResourceRef::Of(handles[kRequestCount + 1]),
                            ResourceRef::Of(reused), "r4lc-direct-reuse"),
                  "同槽新代际必须可接受无关依赖");
        }
    }

    // ── 32 周期 × 300 身份回收审计 ─────────────────────────────────────────
    void TestRecycleCycles()
    {
        constexpr int kCycles = 32;
        constexpr int kPerCycle = 300;

        GeoMap map; InitMap(map);
        ValueArray<Payload> payloads;
        payloads.Resize(kPerCycle);

        ResourceDependencyGraph graph;
        Book book(graph);

        bool all_ok = true;

        for (int cycle = 0; cycle < kCycles; ++cycle)
        {
            ValueArray<Handle> handles;

            for (int i = 0; i < kPerCycle; ++i)
            {
                const Handle handle = map.Acquire(&payloads[i]);

                if (!handle.IsValid() ||
                    book.Register(handle) != RetireAcceptStatus::Accepted)
                    all_ok = false;

                handles.Add(handle);
            }

            for (int i = 0; i < kPerCycle; ++i)
                if (book.RequestRetirement(handles[i]) != RetireAcceptStatus::Accepted)
                    all_ok = false;

            RetireCtx ctx;
            ctx.map = &map;

            if (book.Pump(&ctx, RetireAndRelease) != kPerCycle)
                all_ok = false;

            if (!book.IsClean() || graph.GetStats().closing_count != 0)
                all_ok = false;

            Payload qa_payload, qb_payload;
            const Handle qa = map.Acquire(&qa_payload);
            const Handle qb = map.Acquire(&qb_payload);
            const bool open_edge = graph.Add(ResourceRef::Of(qb), ResourceRef::Of(qa), "r4lc-cycle-open");

            if (!open_edge)
                all_ok = false;

            if (open_edge)
                graph.Remove(ResourceRef::Of(qb), ResourceRef::Of(qa), "r4lc-cycle-open");

            map.Release(qb);
            map.Release(qa);
        }

        Check(all_ok, "32 周期×300 身份登记/闭入/退休必须全部成功且无残留");
        Check(book.IsClean(), "多周期回收后本簿记录必须为空");
        Check(book.GetStats().executed ==
              static_cast<uint64>(kCycles) * static_cast<uint64>(kPerCycle),
              "多周期退休计数必须精确");
    }

    // ── 并发探针：闭入期间目标拒绝、无关身份仍可登记 ─────────────────────────
    struct ProbeWorkerCtx
    {
        ResourceDependencyGraph *graph = nullptr;
        Handle dependent;
        Handle target;
        atom<int> attempts{0};
        atom<int> accepted{0};
    };

    class ProbeWorker final : public Thread
    {
        ProbeWorkerCtx *ctx = nullptr;

    public:
        explicit ProbeWorker(ProbeWorkerCtx *c) : ctx(c) {}

        bool Execute() override
        {
            if (!ctx || !ctx->graph)
                return false;

            for (int i = 0; i < 4000; ++i)
            {
                ++ctx->attempts;

                if (ctx->graph->Add(ResourceRef::Of(ctx->dependent),
                                    ResourceRef::Of(ctx->target), "r4lc-probe-race"))
                {
                    ++ctx->accepted;
                    ctx->graph->Remove(ResourceRef::Of(ctx->dependent),
                                       ResourceRef::Of(ctx->target), "r4lc-probe-race");
                }
            }

            return false;
        }
    };

    void TestConcurrentProbeBeyondLimit()
    {
        constexpr int kCloseCount = 300;
        constexpr int kExtra = 2;

        GeoMap map; InitMap(map);
        ValueArray<Payload> payloads;
        payloads.Resize(kCloseCount + kExtra);
        ValueArray<Handle> handles;

        for (int i = 0; i < kCloseCount + kExtra; ++i)
        {
            payloads[i].tag = static_cast<uint32>(i);
            handles.Add(map.Acquire(&payloads[i]));
        }

        ResourceDependencyGraph graph;
        Book book(graph);

        for (int i = 0; i < kCloseCount + kExtra; ++i)
            Check(book.Register(handles[i]) == RetireAcceptStatus::Accepted,
                  "并发探针前置：登记必须成功");

        ProbeWorkerCtx closing_ctx;
        closing_ctx.graph = &graph;
        closing_ctx.dependent = handles[kCloseCount];
        closing_ctx.target = handles[0];
        ProbeWorker closing_worker(&closing_ctx);

        ProbeWorkerCtx open_ctx;
        open_ctx.graph = &graph;
        open_ctx.dependent = handles[kCloseCount + 1];
        open_ctx.target = handles[kCloseCount];
        ProbeWorker open_worker(&open_ctx);

        Check(closing_worker.Start(), "并发探针目标线程必须启动");
        Check(open_worker.Start(), "并发探针无关线程必须启动");

        bool closed_ok = true;
        for (int i = 0; i < kCloseCount; ++i)
            if (book.RequestRetirement(handles[i]) != RetireAcceptStatus::Accepted)
                closed_ok = false;

        Check(closed_ok, "并发探针期间超过 256 条闭入必须全部受理");

        StopThreadOrExit(closing_worker, "并发探针目标线程必须退出");
        StopThreadOrExit(open_worker, "并发探针无关线程必须退出");

        Check(closing_ctx.attempts.load() > 0, "并发目标线程必须实际运行");
        Check(open_ctx.attempts.load() > 0 && open_ctx.accepted.load() > 0,
              "并发无关线程必须实际成功登记");
        Check(!graph.Add(ResourceRef::Of(handles[kCloseCount]),
                         ResourceRef::Of(handles[0]), "r4lc-probe-final-closed"),
              "并发探针结束后闭入目标必须继续拒绝新依赖");
        Check(graph.Add(ResourceRef::Of(handles[kCloseCount + 1]),
                        ResourceRef::Of(handles[kCloseCount]), "r4lc-probe-final-open"),
              "并发探针结束后无关身份必须仍可接边");
    }

}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceLifecycleCoreDynamic"));

    TestCapacityContract();
    TestPreallocationAndFaults();
    TestClosingForgetReregisterInterleave();
    TestDirectRequestTransactionAndReservation();
    TestDynamicClosingAndBeginClose();
    TestHighScale();
    TestRecycleCycles();
    TestConcurrentProbeBeyondLimit();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceLifecycleCoreDynamic: %d 项失败 / %d 项检查 ===",
                  g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceLifecycleCoreDynamic: %d 项全部通过 ===", g_passed);
    return 0;
}
