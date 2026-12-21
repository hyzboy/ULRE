// TestSlotMapCapacity.cpp —— R1-4：槽位耗尽、扩容稳定性与清理对账
//
// 背景：句柄可表达 2^24 个槽位，但真实表可能被容量、内存或业务上限卡住。
// 三条底线必须确定：
//   C1 耗尽时必须**显式拒绝**（返回无效句柄并计数），绝不静默回绕索引；
//   C2 扩容（ValueArray 重新分配）不得让任何已发出的句柄失效 —— 句柄是索引，
//      不是指针，这条是「稳定控制块」的前提；
//   C3 清理（Release / InvalidateAll / 重复清理）必须准确对账：live 归零、
//      空闲计数正确、封存槽不进空闲表、统计不重复累加。
//
// 纯 CPU：不依赖设备。
// 运行：`TestSlotMapCapacity`，退出码 0 = 全部通过。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using GeoBorrow = ResourceBorrow<GeometryAssetTag, Payload>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestSlotMapCapacity 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    uint64 NewDomain()
    {
        return GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
    }

    void InitMap(GeoMap &map)
    {
        map.BindDomain(NewDomain());
    }

    // ── C1：容量上限耗尽必须显式拒绝 ─────────────────────────────────────
    void TestCapacityExhaustionIsExplicit()
    {
        GeoMap map; InitMap(map);

        Check(map.SetSlotCapacityForTesting(3), "C1 分配前必须可收缩容量上限");
        Check(map.SlotCapacityLimit() == 3, "C1 上限必须已生效");

        Payload payload;
        ValueArray<GeometryHandle> handles;

        for (uint32 i = 0; i < 3; ++i)
        {
            const GeometryHandle h = map.Acquire(&payload);
            Check(h.IsValid(), "C1 上限内必须全部分配成功");
            handles.Add(h);
        }

        const GeometryHandle overflow = map.Acquire(&payload);
        Check(!overflow.IsValid(), "C1 超出上限必须返回无效句柄");
        Check(map.GetStats().reject_count == 1, "C1 超限必须计入拒绝");

        // 上限内已发出的句柄全部仍然有效（拒绝不得破坏既有身份）。
        for (int i = 0; i < handles.GetCount(); ++i)
            Check(map.PeekForDiagnostics(handles[i]) == &payload,
                  "C1 超限拒绝不得让已发出的句柄失效");

        Check(3u == map.GetStats().live_count, "C1 存活数必须恰好等于已分配数");
        Check(3u == map.GetStats().slot_count, "C1 不得为被拒请求创建槽位");

        // 分配后不得再改上限（否则既有句柄可能指向上限之外）。
        Check(!map.SetSlotCapacityForTesting(2), "C1 已分配后不得收缩上限");
        Check(!map.SetSlotCapacityForTesting(0), "C1 上限不得为 0");
    }

    // ── C2：扩容不得让已有句柄失效 ───────────────────────────────────────
    void TestGrowthKeepsHandlesValid()
    {
        GeoMap map; InitMap(map);

        // ValueArray 的小容量起步，分配足够多会触发多次重分配。
        constexpr uint32 kCount = 200;

        Payload payloads[kCount];
        ValueArray<GeometryHandle> handles;

        for (uint32 i = 0; i < kCount; ++i)
        {
            payloads[i].tag = i;
            const GeometryHandle h = map.Acquire(&payloads[i]);
            if (!Check(h.IsValid(), "C2 扩容过程中分配必须成功"))
                return;
            handles.Add(h);
        }

        for (int i = 0; i < handles.GetCount(); ++i)
        {
            if (!Check(map.PeekForDiagnostics(handles[i]) == &payloads[i],
                       "C2 扩容后每个句柄必须仍解析到原载荷"))
                return;
        }

        Check(static_cast<uint32>(handles.GetCount()) == kCount, "C2 必须分配满 kCount 个");
        Check(kCount == map.GetStats().live_count, "C2 存活数必须与分配数一致");
    }

    // ── C3：Release 对账（含重复释放）────────────────────────────────────
    void TestReleaseAccounting()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);

        Check(map.Release(ha) == &a, "C3 释放必须交还载荷");

        GeoMap::Stats s = map.GetStats();
        Check(1u == s.live_count, "C3 释放一个后存活数必须为 1");
        Check(1u == s.free_count, "C3 空闲数必须为 1");
        Check(1ull == s.total_released, "C3 释放计数必须为 1");

        Check(map.Release(ha) == nullptr, "C3 重复释放必须返回 nullptr");

        s = map.GetStats();
        Check(1u == s.live_count, "C3 重复释放不得再减存活数");
        Check(1ull == s.total_released, "C3 重复释放不得再累加释放计数");
        Check(1ull == s.reject_count, "C3 重复释放必须计入拒绝");

        Check(map.PeekForDiagnostics(hb) == &b, "C3 未释放的句柄不得受影响");
    }

    // ── C3：InvalidateAll 对账（含重复调用）───────────────────────────────
    void TestInvalidateAllAccounting()
    {
        GeoMap map; InitMap(map);
        Payload a, b, c;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);
        const GeometryHandle hc = map.Acquire(&c);
        map.Release(hb);

        map.InvalidateAll();

        GeoMap::Stats s = map.GetStats();
        Check(0u == s.live_count, "C3 InvalidateAll 后存活数必须归零");
        // 已发生的 Release(hb) 计 1 次，InvalidateAll 计仍存活的 2 个 ⇒ 合计 3。
        Check(3u == s.total_released, "C3 InvalidateAll 只能计仍存活的 2 个（加上已释放的 hb 共 3 次）");
        Check(3u == s.free_count, "C3 三个槽位都应可复用");

        Check(nullptr == map.PeekForDiagnostics(ha), "C3 InvalidateAll 后 ha 必须失效");
        Check(nullptr == map.PeekForDiagnostics(hc), "C3 InvalidateAll 后 hc 必须失效");

        // 重复调用不得重复计数、不得把空闲表塞重复项。
        map.InvalidateAll();
        s = map.GetStats();
        Check(0u == s.live_count, "C3 重复 InvalidateAll 不得改变存活数");
        Check(3u == s.total_released, "C3 重复 InvalidateAll 不得重复累加释放数");
        Check(3u == s.free_count, "C3 重复 InvalidateAll 不得重复登记空闲槽");

        // 复用后必须仍能正常工作。
        Payload d;
        const GeometryHandle hd = map.Acquire(&d);
        Check(hd.IsValid() && map.PeekForDiagnostics(hd) == &d, "C3 清理后必须可重新分配");
        Check(hd != ha && hd != hc, "C3 复用必须产生新代际的句柄");
    }

    // ── C3：封存槽不得进入空闲表 ─────────────────────────────────────────
    void TestSealedSlotIsNotFree()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle first = map.Acquire(&a);
        const uint32 index = first.Index();
        map.Release(first);

        Check(map.SetFreeSlotGenerationForTesting(index, 0xFFFFFFFFu),
              "C3 必须能把空闲槽推到代际末尾");

        // 封存槽只影响它自己：本次分配必须继续找一个可用槽并成功。
        const GeometryHandle next = map.Acquire(&b);
        Check(next.IsValid(), "C3 封存后必须继续在其它槽位分配成功");
        Check(next.Index() != index, "C3 封存槽绝不能被再次分配");

        GeoMap::Stats s = map.GetStats();
        Check(1u == s.sealed_count, "C3 封存槽必须被计数");
        Check(2u == s.slot_count, "C3 必须新增一个槽位");
        Check(1u == s.generation_wrap_count, "C3 代际回绕必须计数");
        Check(0u == s.reject_count, "C3 跳过封存槽不算拒绝");

        Check(nullptr == map.PeekForDiagnostics(first), "C3 封存槽的旧句柄必须仍然失效");
    }

    // ── C4：测试注入不得篡改活租约 ───────────────────────────────────────
    void TestInjectionCannotTouchLiveLease()
    {
        GeoMap map; InitMap(map);
        Payload a;

        const GeometryHandle h = map.Acquire(&a);

        // 存活槽：注入必须失败。
        Check(!map.SetFreeSlotGenerationForTesting(h.Index(), 0xFFFFFFFFu),
              "C4 存活槽不得被测试注入改代际");

        // 借用中：注入同样必须失败（否则会把借用看到的身份改掉）。
        GeoBorrow borrow(map, h);
        Check(borrow.IsValid(), "C4 前置：借用必须成功");

        map.Release(h);   // 有借用 ⇒ release_pending
        Check(!map.SetFreeSlotGenerationForTesting(h.Index(), 0xFFFFFFFFu),
              "C4 待释放且仍有借用的槽不得被注入改代际");

        borrow.Reset();
        Check(map.GetStats().deferred_released == 1,
              "C4 归还后必须完成推迟释放");
    }

    // ── C7：物理销毁前的「必须失效」释放 —— 不分配、不悬空 ─────────────
    void TestGuaranteedRelease()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "C7 前置：分配必须成功");

        // 空闲表预留失败：常规 ReleaseSlot 会回滚成 Alive（载荷已销毁就成悬空），
        // 保证释放必须改为封存槽位并把载荷交出。
        map.SetFaultInjectionForTesting(false, true, false);

        Payload *released = nullptr;
        Check(map.ReleaseSlotGuaranteed(handle, released) == GeoMap::ReleaseResult::Released,
              "C7 空闲表预留失败时保证释放仍必须成功");
        Check(released == &payload, "C7 保证释放必须交出载荷");
        Check(!map.IsAlive(handle), "C7 保证释放后身份必须失效");

        GeoMap::Stats s = map.GetStats();
        Check(s.live_count == 0, "C7 保证释放必须清除存活计数");
        Check(s.sealed_count == 1, "C7 空闲表收不下时必须封存槽位");
        Check(s.total_released == 1, "C7 保证释放必须只计一次释放");

        map.SetFaultInjectionForTesting(false, false, false);

        // 封存槽不得被复用：后续分配必须换槽，且旧句柄仍然失效。
        Payload other;
        const GeometryHandle next = map.Acquire(&other);
        Check(next.IsValid() && next.Index() != handle.Index(),
              "C7 封存槽绝不能被再次分配");
        Check(nullptr == map.PeekForDiagnostics(handle), "C7 旧身份必须保持失效");

        // 有借用时不得交出载荷：调用方必须保留所有权。
        Payload borrowed_payload;
        const GeometryHandle borrowed = map.Acquire(&borrowed_payload);
        GeoBorrow borrow(map, borrowed);
        Check(borrow.IsValid(), "C7 前置：借用必须成功");

        Payload *not_released = nullptr;
        Check(map.ReleaseSlotGuaranteed(borrowed, not_released) == GeoMap::ReleaseResult::DeferredUses,
              "C7 仍有借用时必须返回 DeferredUses");
        Check(not_released == nullptr, "C7 有借用时不得交出载荷");
        Check(map.IsAlive(borrowed), "C7 有借用时身份不得被单方面失效");

        borrow.Reset();
        Check(map.ReleaseSlotGuaranteed(borrowed, not_released) == GeoMap::ReleaseResult::Released,
              "C7 借用归还后保证释放必须成功");
        Check(not_released == &borrowed_payload, "C7 借用归还后必须交出原载荷");
    }

    // IdentityOnly rebinding must remove a previously published live resolver.
    void TestResolvableToIdentityOnlyTransition()
    {
        ResourceDomainRegistry &domains = GetResourceDomainRegistry();
        const uint64 domain = NewDomain();

        {
            GeoMap map;
            Check(map.BindDomain(domain), "C8 初次绑定必须默认可解析");

            Payload payload;
            const GeometryHandle handle = map.Acquire(&payload);
            Check(handle.IsValid(), "C8 前置：可解析表必须能分配身份");
            Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == &payload,
                  "C8 初次绑定必须登记活目录解析器");

            Check(map.BindDomain(domain, GeoMap::AuthorityMode::IdentityOnly),
                  "C8 同域切换到 IdentityOnly 必须成功");
            Check(map.GetAuthorityMode() == GeoMap::AuthorityMode::IdentityOnly,
                  "C8 切换后必须报告 IdentityOnly");
            Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == nullptr,
                  "C8 IdentityOnly 切换必须注销旧活目录解析器");
        }

        domains.BeginClose(domain);
        domains.MarkClosed(domain);
    }

    // ── C6：三个分配点故障注入都必须「状态不变、不丢载荷」──────────────
    void TestAllocationFaultInjection()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        // ① Acquire 的索引预留失败：不得创建半登记槽位，载荷仍归调用方。
        map.SetFaultInjectionForTesting(true, false, false);
        const GeometryHandle failed = map.Acquire(&payload);
        Check(!failed.IsValid(), "C6 索引预留失败必须拒绝分配");
        Check(map.Capacity() == 0, "C6 失败不得留下索引槽位");
        Check(map.GetStats().live_count == 0, "C6 失败不得计入存活");
        Check(map.GetStats().reject_count == 1, "C6 失败必须计入拒绝");
        map.SetFaultInjectionForTesting(false, false, false);

        // 分配点恢复后必须可以正常登记（证明失败没有污染状态）。
        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "C6 注入解除后必须可正常分配");
        Check(map.PeekForDiagnostics(handle) == &payload, "C6 载荷归属不得被失败路径改动");

        // ② Release 的空闲表预留失败：资源必须仍 Alive、所有权不变。
        map.SetFaultInjectionForTesting(false, true, false);

        Payload *released = nullptr;
        Check(map.ReleaseSlot(handle, released) == GeoMap::ReleaseResult::Failed,
              "C6 空闲表预留失败必须返回 Failed");
        Check(released == nullptr, "C6 失败不得交出载荷");
        Check(map.IsAlive(handle), "C6 失败后句柄必须仍然有效（资源仍 Alive）");
        Check(map.GetStats().live_count == 1, "C6 失败不得改变存活计数");
        map.SetFaultInjectionForTesting(false, false, false);

        // ③ 借用存在时推迟释放表预留失败：必须回滚为 Alive，借用仍然有效。
        GeoBorrow borrow(map, handle);
        Check(borrow.IsValid(), "C6 前置：借用必须成功");

        map.SetFaultInjectionForTesting(false, false, true);
        Check(map.ReleaseSlot(handle, released) == GeoMap::ReleaseResult::Failed,
              "C6 推迟释放表预留失败必须返回 Failed");
        Check(map.IsAlive(handle), "C6 推迟表失败必须回滚为 Alive");
        Check(map.GetStats().blocked_release_count == 0,
              "C6 失败不得计入推迟释放");
        Check(borrow.Get() == &payload, "C6 失败不得让借用载荷失效");
        map.SetFaultInjectionForTesting(false, false, false);

        // ④ 恢复后正常释放必须成功，且载荷恰好交出一次。
        borrow.Reset();
        Check(map.ReleaseSlot(handle, released) == GeoMap::ReleaseResult::Released,
              "C6 注入解除后释放必须成功");
        Check(released == &payload, "C6 成功释放必须交出原载荷");
        Check(!map.IsAlive(handle), "C6 成功释放后句柄必须失效");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSlotMapCapacity"));

    TestCapacityExhaustionIsExplicit();
    TestGrowthKeepsHandlesValid();
    TestReleaseAccounting();
    TestInvalidateAllAccounting();
    TestSealedSlotIsNotFree();
    TestInjectionCannotTouchLiveLease();
    TestAllocationFaultInjection();
    TestGuaranteedRelease();
    TestResolvableToIdentityOnlyTransition();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestSlotMapCapacity: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestSlotMapCapacity: %d 项全部通过 ===", g_passed);
    return 0;
}
