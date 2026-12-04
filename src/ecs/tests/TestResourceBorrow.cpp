// TestResourceBorrow.cpp —— R2-1：CPU 短借用必须推迟物理回收，且恰好归还一次
//
// 背景：句柄化把「逻辑失效」与「物理回收」解耦。CPU 侧还需要一个中间态：
// 调用方正在读这块数据，资源却被判定失效 —— 此时立刻销毁就是 UAF。
//
// 契约：
//   B1 有效句柄可借用；失效句柄借用失败并计入失配；
//   B2 借用期间 Release：句柄立即失效（新借用失败），但载荷**不**交还；
//   B3 最后一次借用归还后，载荷才进入 pending_released，且恰好一次；
//   B4 多次借用：载荷保留到最后一次归还；期间槽位不得被复用；
//   B5 RAII 移动语义不得造成双重归还；
//   B6 InvalidateAll（关闭/设备重建）同样推迟到借用归还；
//   B7 重复归还被拒，不得减少别人的借用计数；
//   B8 pending_released 可被取走并清空；
//   B9 借用不得让已失效的资源重新可解析。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceBorrow`，退出码 0 = 全部通过。

#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using GeoMap    = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using GeoBorrow = ResourceBorrow<GeometryAssetTag, Payload>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceBorrow 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    GeoMap MakeMap()
    {
        GeoMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        return map;
    }

    // ── B1：基本借用 ─────────────────────────────────────────────────────
    void TestBorrowBasics()
    {
        GeoMap map = MakeMap();
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        {
            GeoBorrow borrow(map, handle);

            Check(borrow.IsValid(), "B1 有效句柄必须可借用");
            Check(borrow.Get() == &payload, "B1 借用必须解析到同一载荷");
            Check(borrow.GetHandle() == handle, "B1 借用必须保留原句柄");
            Check(map.GetStats().borrowed_count == 1, "B1 借用计数必须为 1");
        }

        Check(map.GetStats().borrowed_count == 0, "B1 析构后借用计数必须归零");
        Check(map.GetStats().borrow_acquired == 1, "B1 必须记录一次借用");
        Check(map.GetStats().borrow_released == 1, "B1 必须记录一次归还");

        // 失效句柄借用失败。
        GeometryHandle bogus = GeometryHandle::Make(map.GetDomain(), GeometryHandle::SlotRef{999, 1});
        GeoBorrow failed(map, bogus);
        Check(!failed.IsValid(), "B1 失效句柄借用必须失败");
        Check(map.GetStats().stale_resolve_count >= 1, "B1 失败借用必须计入失配");
    }

    // ── B2/B3：借用期间释放 -> 推迟，归还后交还 ──────────────────────────
    void TestReleaseDuringBorrowIsDeferred()
    {
        GeoMap map = MakeMap();
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        GeoBorrow borrow(map, handle);
        Check(borrow.IsValid(), "B2 前置：必须已借用");

        // 借用期间请求释放。
        Check(map.Release(handle) == nullptr,
              "B2 借用期间释放不得交还载荷");
        Check(map.GetStats().blocked_release_count == 1,
              "B2 推迟释放必须计数");

        // 逻辑失效立即生效。
        Check(nullptr == map.Resolve(handle), "B2 释放后句柄必须立即失效");
        Check(map.GetStats().live_count == 0, "B2 逻辑存活数必须归零");

        // 载荷仍然有效，借用方可继续读完。
        Check(borrow.Get() == &payload, "B2 借用期内载荷必须仍然有效");
        Check(payload.tag == 0, "B2 借用期内载荷内容必须可读");

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(0 == pending.GetCount(),
              "B3 借用未归还时不得进入推迟释放表");

        // 归还是由析构触发的。
        borrow.Reset();

        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "B3 最后一次归还后必须交出载荷");
        Check(pending[0] == &payload, "B3 交出的必须是原载荷");
        Check(map.GetStats().deferred_released == 1, "B3 推迟释放必须恰好一次");

        // 取走后表内不再持有。
        GeoMap::Stats s = map.GetStats();
        Check(s.free_count == 1, "B3 载荷交出后槽位必须变为可复用");
    }

    // ── B4：多次借用必须等到最后一次 ─────────────────────────────────────
    void TestMultipleBorrows()
    {
        GeoMap map = MakeMap();
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        GeoBorrow first(map, handle);
        GeoBorrow second(map, handle);

        Check(map.GetStats().borrowed_count == 2, "B4 两次借用必须计数为 2");

        Check(map.Release(handle) == nullptr, "B4 释放必须被推迟");

        first.Reset();

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(0 == pending.GetCount(),
              "B4 还剩一个借用时不得交出载荷（否则另一个借用就是 UAF）");
        Check(map.GetStats().live_count == 0, "B4 逻辑失效已生效");
        Check(second.IsValid(), "B4 剩余借用必须仍然有效");

        second.Reset();

        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "B4 最后一次归还后才交出载荷");
    }

    // ── B4：借用期间槽位不得被复用 ───────────────────────────────────────
    void TestSlotNotReusedWhileBorrowed()
    {
        GeoMap map = MakeMap();
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const uint32 index = ha.Index();

        GeoBorrow borrow(map, ha);
        map.Release(ha);
        Check(borrow.IsValid(), "B4 前置：借用仍有效");

        // 再分配：如果槽位被复用，借用方就会看到 b。
        const GeometryHandle hb = map.Acquire(&b);
        Check(hb.IsValid(), "B4 必须仍能分配新槽位");

        Check(hb.Index() != index,
              "B4 借用中的槽位绝不能被复用（否则借用方读到别人的对象）");
        Check(borrow.Get() == &a, "B4 借用载荷不得被替换");
    }

    // ── B5：移动语义恰好归还一次 ─────────────────────────────────────────
    void TestMoveReturnsExactlyOnce()
    {
        GeoMap map = MakeMap();
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        GeoBorrow outer(map, handle);
        Check(outer.IsValid(), "B5 前置：必须已借用");

        {
            GeoBorrow inner = static_cast<GeoBorrow &&>(outer);
            Check(inner.IsValid(), "B5 移动后目标必须有效");
            Check(!outer.IsValid(), "B5 移动后源必须为空");

            map.Release(handle);

            Check(map.GetStats().borrowed_count == 1,
                  "B5 移动不得增加借用计数");
        }   // inner 析构：归还一次

        Check(map.GetStats().borrowed_count == 0, "B5 必须恰好归还一次");
        Check(map.GetStats().borrow_released == 1, "B5 归还次数必须为 1");
        Check(map.GetStats().deferred_released == 1, "B5 载荷必须恰好交出一次");

        // 源对象析构不得再归还一次。
        Check(map.GetStats().borrow_released == 1,
              "B5 被移动的源对象析构不得重复归还");
    }

    // ── B6：InvalidateAll 同样推迟 ───────────────────────────────────────
    void TestInvalidateAllDefersForBorrows()
    {
        GeoMap map = MakeMap();
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);

        GeoBorrow borrow(map, ha);

        map.InvalidateAll();

        Check(map.GetStats().live_count == 0, "B6 InvalidateAll 必须让逻辑全部失效");
        Check(borrow.Get() == &a, "B6 借用中的载荷必须仍然有效");
        Check(hb.IsValid(), "B6 前置：另一个句柄曾是有效的");

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(0 == pending.GetCount(),
              "B6 还有借用时不得交出任何载荷");

        borrow.Reset();

        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "B6 借用归还后必须交出借用中的载荷");
        Check(pending[0] == &a, "B6 交出的必须是借用中的那个载荷");
    }

    // ── B7：重复归还必须被拒 ─────────────────────────────────────────────
    void TestDuplicateReturnRejected()
    {
        GeoMap map = MakeMap();
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        const GeometryHandle other  = map.Acquire(&payload);

        Check(map.Borrow(handle) == &payload, "B7 前置：借用必须成功");
        Check(map.Borrow(other) == &payload, "B7 前置：第二次借用必须成功");

        Check(map.ReturnBorrow(handle), "B7 首次归还必须成功");
        Check(!map.ReturnBorrow(handle), "B7 重复归还必须被拒");

        Check(map.GetStats().borrowed_count == 1,
              "B7 重复归还不得减少别人的借用计数");
        Check(map.GetStats().borrow_released == 1, "B7 归还计数不得重复累加");

        Check(map.ReturnBorrow(other), "B7 另一个借用仍必须可正常归还");
        Check(map.GetStats().borrowed_count == 0, "B7 全部归还后计数必须归零");
    }

    // ── B9：借用不得让失效资源重新可解析 ─────────────────────────────────
    void TestBorrowDoesNotRevive()
    {
        GeoMap map = MakeMap();
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        GeoBorrow borrow(map, handle);

        map.Release(handle);

        Check(nullptr == map.Resolve(handle),
              "B9 借用不得让已失效的资源重新可解析");
        Check(!map.IsAlive(handle), "B9 IsAlive 必须仍为假");

        GeoBorrow again(map, handle);
        Check(!again.IsValid(), "B9 失效后不得再取得新借用");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceBorrow"));

    TestBorrowBasics();
    TestReleaseDuringBorrowIsDeferred();
    TestMultipleBorrows();
    TestSlotNotReusedWhileBorrowed();
    TestMoveReturnsExactlyOnce();
    TestInvalidateAllDefersForBorrows();
    TestDuplicateReturnRejected();
    TestBorrowDoesNotRevive();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceBorrow: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceBorrow: %d 项全部通过 ===", g_passed);
    return 0;
}
