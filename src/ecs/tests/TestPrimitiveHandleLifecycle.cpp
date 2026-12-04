// TestPrimitiveHandleLifecycle.cpp —— P2-2：图元资产引用从裸指针迁到代际句柄
//
// 判据分两类：
//   1) 结构契约（编译期）：`GeometryData` 的跨帧身份是 `PrimitiveHandle`；
//      `GetPrimitiveAsset()` 仍是唯一读取入口（返回解析结果，不缓存裸指针）。
//   2) 失效行为（运行期，无需设备）：
//      · 内联资产（示例里成员自持的 `PrimitiveAsset`）语义必须与改造前**完全一致**；
//      · 有句柄但**没有注册表可解析**时必须返回 nullptr —— 这正是 fail-closed：
//        宁可不画，也不拿一个无法证明有效的指针去解引用。
//
// 运行：`TestPrimitiveHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/components/GeometryData.h>
#include <hgl/graph/asset/PrimitiveAssetRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestPrimitiveHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 结构契约（编译期）────────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(((const GeometryData *)nullptr)->GetPrimitiveHandle()),
                                 PrimitiveHandle>,
                  "P2-2 GeometryData 对外的资产身份必须是 PrimitiveHandle");

    static_assert(!std::is_pointer_v<decltype(((const GeometryData *)nullptr)->GetPrimitiveHandle())>,
                  "P2-2 资产身份不得再以裸指针形式暴露");

    static_assert(std::is_same_v<decltype(((const GeometryData *)nullptr)->GetPrimitiveAsset()),
                                 const hgl::graph::PrimitiveAsset *>,
                  "P2-2 GetPrimitiveAsset 仍是唯一读取入口（返回解析结果）");

    static_assert(PrimitiveHandle::Kind == ResourceKind::Primitive,
                  "P2-2 PrimitiveHandle 的 kind 必须是 Primitive");

    // ── 内联资产：语义必须与改造前一致 ───────────────────────────────────
    void TestInlineAssetPath()
    {
        // 无 owner/context ⇒ 只能是内联资产路径（示例的绝大多数用法）。
        hgl::graph::PrimitiveAsset asset;

        GeometryData data;

        Check(nullptr == data.GetPrimitiveAsset(), "P2-2 新组件不得有资产");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 新组件的句柄必须无效");

        data.SetPrimitiveAsset(&asset);
        Check(data.GetPrimitiveAsset() == &asset, "P2-2 内联资产必须原样可读");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 内联资产不得产生句柄");

        data.ClearPrimitiveAsset();
        Check(nullptr == data.GetPrimitiveAsset(), "P2-2 解绑后必须读不到资产");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 解绑后句柄必须仍无效");
    }

    // ── 句柄路径：没有可解析的注册表时必须 fail-closed ────────────────────
    void TestHandleWithoutRegistryFailsClosed()
    {
        GeometryData data;

        const PrimitiveHandle handle = PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{2, 5});
        data.SetPrimitiveAssetHandle(handle);

        Check(data.GetPrimitiveHandle() == handle, "P2-2 显式设置的句柄必须原样保存");

        // 关键判据：拿不到注册表 ⇒ 无法证明句柄仍有效 ⇒ 必须返回 nullptr。
        // 若这里返回非空，说明实现里回退到了某个缓存的裸指针（悬空风险回来了）。
        Check(nullptr == data.GetPrimitiveAsset(),
              "P2-2 无注册表可解析时必须返回 nullptr（fail-closed，不得回退到缓存指针）");

        data.ClearPrimitiveAsset();
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 清除必须同时清空句柄");
    }

    // ── 注册表句柄机制 ───────────────────────────────────────────────────
    void TestRegistryHandleMechanics()
    {
        hgl::graph::PrimitiveAssetRegistry registry;

        Check(0 == registry.GetCount(), "P2-2 新注册表必须为空");

        hgl::graph::PrimitiveAsset foreign;

        Check(!registry.HandleOf(nullptr).IsValid(), "P2-2 空指针反查必须无效");
        Check(!registry.HandleOf(&foreign).IsValid(), "P2-2 表外资产反查必须无效");
        Check(nullptr == registry.Resolve(PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{0, 1})),
              "P2-2 空表必须拒绝解析（不存在凭空有效的句柄）");
        Check(1u == registry.GetHandleStats().stale_resolve_count,
              "P2-2 失败解析必须计入失配拦截");

        registry.Clear(); // 空表 Clear 必须安全（关闭路径会走到）
        Check(0 == registry.GetCount(), "P2-2 空表 Clear 后仍为空");
    }

    // ── R3-E：句柄域必须走准入关闭，而不是析构里的违约兜底 ────────────────
    //
    // 缺陷背景：`Clear()` 只让句柄失效并销毁条目，**不关闭域**；域此前一直由
    // `~GenerationalSlotMap` 兜底关闭，那条路径不做任何占用准入。于是设备可以在
    // 资源域仍被占用时判 Closed，域随后被静默关掉并记一次违约。
    void TestRegistryDomainAdmittedClose()
    {
        using SlotMap = hgl::graph::PrimitiveAssetRegistry::HandleSlotMap;

        hgl::graph::PrimitiveAssetRegistry registry;

        Check(0 != registry.GetHandleDomain(), "R3-E 注册表构造时必须建域");
        Check(!registry.HandlesClosedViaAdmission(), "R3-E 新表不得被记为已准入关闭");

        // 只读普查：不得进入 Closing，也不得改变任何状态
        SlotMap::CloseBlockers peek;
        registry.SampleHandleOccupancy(peek);
        Check(!peek.Any(), "R3-E 空表不得有占用");
        Check(0u == peek.borrow_slots && 0u == peek.pending_release_tasks &&
              0u == peek.dependency_leases && 0u == peek.dependency_edges,
              "R3-E 空表四项占用必须全零");
        Check(!registry.HandlesClosedViaAdmission(), "R3-E 只读普查不得关闭域");

        // 关键判据：Clear() ≠ 关域。这正是此前只能靠违约兜底收场的原因。
        registry.Clear();
        Check(!registry.HandlesClosedViaAdmission(),
              "R3-E Clear() 不得被当作准入关闭（否则占用会被静默抹掉）");

        SlotMap::CloseBlockers blockers;
        const SlotMap::CloseResult first = registry.CloseHandles(nullptr, &blockers);
        Check(SlotMap::CloseResult::Closed == first, "R3-E 干净域必须准入关闭成功");
        Check(!blockers.Any(), "R3-E 成功关闭时占用归因必须为空");
        Check(registry.HandlesClosedViaAdmission(),
              "R3-E 生产侧句柄域必须由 TryClose 准入关闭");

        // 幂等：设备关闭协议可能重入清域阶段
        const SlotMap::CloseResult again = registry.CloseHandles(nullptr, &blockers);
        Check(SlotMap::CloseResult::AlreadyClosed == again, "R3-E 重复清域必须幂等");
        Check(registry.HandlesClosedViaAdmission(), "R3-E 幂等重入不得撤销已准入事实");

        // 关闭后仍 fail-closed：句柄解析不得回退到缓存裸指针
        Check(nullptr == registry.Resolve(PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{0, 1})),
              "R3-E 关域后解析必须仍返回 nullptr");

        // 关域之后再 Clear() 必须安全（宿主收尾顺序可能是先清域后清表）
        registry.Clear();
        Check(0 == registry.GetCount(), "R3-E 关域后 Clear 仍必须安全");
        Check(registry.HandlesClosedViaAdmission(), "R3-E Clear 不得撤销已准入事实");
    }

    // ── R3-E：占用未清时准入关闭必须被拒（域不得被静默抹掉）────────────────
    void TestRegistryDomainCloseRefusesOccupancy()
    {
        using SlotMap = hgl::graph::PrimitiveAssetRegistry::HandleSlotMap;

        // 注册表的槽表是私有的，这里用同一份底层契约验证「有借用 ⇒ 拒绝关闭」，
        // 与 PrimitiveAssetRegistry::CloseHandles 委托的正是同一个 TryClose。
        SlotMap slots;
        Check(slots.BindDomain(GetResourceDomainRegistry().Allocate(
                  ResourceDomainDesc::CpuOnly(ResourceKind::Primitive))),
              "R3-E 槽表建域必须成功");

        hgl::graph::PrimitiveAsset asset;
        const PrimitiveHandle handle = slots.Acquire(&asset);
        Check(handle.IsValid(), "R3-E 入表必须给出有效句柄");

        hgl::graph::PrimitiveAsset *borrowed = nullptr;
        Check(slots.TryBorrow(handle, borrowed) == BorrowStatus::Ok && borrowed == &asset,
              "R3-E 借用必须成功");

        SlotMap::CloseBlockers peek;
        peek = slots.PeekCloseBlockers();
        Check(1u == peek.borrow_slots, "R3-E 只读普查必须看到未归还的借用");
        Check(!slots.ClosedViaAdmission(), "R3-E 只读普查不得关闭域");

        SlotMap::CloseBlockers blockers;
        Check(SlotMap::CloseResult::BlockedByUses == slots.TryClose(nullptr, &blockers),
              "R3-E 有借用未归还时必须拒绝准入关闭");
        Check(1u == blockers.borrow_slots, "R3-E 拒绝时必须归因到具体借用数");
        Check(!slots.ClosedViaAdmission(), "R3-E 被拒的域不得被记为已准入关闭");

        Check(slots.ReturnBorrow(handle), "R3-E 归还借用必须成功");
        Check(SlotMap::CloseResult::Closed == slots.TryClose(nullptr, &blockers),
              "R3-E 借用归还后必须准入关闭成功");
        Check(slots.ClosedViaAdmission(), "R3-E 归还后关域必须记为准入关闭");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPrimitiveHandleLifecycle"));

    TestInlineAssetPath();
    TestHandleWithoutRegistryFailsClosed();
    TestRegistryHandleMechanics();
    TestRegistryDomainAdmittedClose();
    TestRegistryDomainCloseRefusesOccupancy();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestPrimitiveHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestPrimitiveHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
