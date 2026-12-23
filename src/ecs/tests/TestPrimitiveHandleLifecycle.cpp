// TestPrimitiveHandleLifecycle.cpp —— P2-2：图元资产引用从裸指针迁到代际句柄
#include <hgl/scene/geo/GeometryFactory.h>
//
// 判据分两类：
//   1) 结构契约（编译期）：`GeometryData` 的跨帧身份是 `PrimitiveHandle`；
//      `BorrowPrimitiveAsset()` 是唯一读取入口（返回瞬态视图，不缓存裸指针）。
//   2) 失效行为（运行期，无需设备）：
//      · 内联资产（示例里成员自持的 `PrimitiveAsset`）语义必须与改造前**完全一致**；
//      · 有句柄但**没有注册表可解析**时必须给出空视图（Get()==nullptr）—— 这正是 fail-closed：
//        宁可不画，也不拿一个无法证明有效的指针去解引用。
//
// 运行：`TestPrimitiveHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/world/assembly/LevelLoader.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <type_traits>
#include <utility>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using hgl::scene::PrimitiveAssetRegistryTestAccess;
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

    static_assert(std::is_same_v<decltype(((const GeometryData *)nullptr)->BorrowPrimitiveAsset()),
                                 GeometryData::PrimitiveAssetView>,
                  "PC4D BorrowPrimitiveAsset 是唯一读取入口（返回瞬态视图）");

    static_assert(std::is_same_v<decltype(((GeometryData::PrimitiveAssetView *)nullptr)->Get()),
                                 const hgl::scene::PrimitiveAsset *>,
                  "PC4D 视图解包必须是 const 图元载荷指针");

    static_assert(!std::is_copy_constructible_v<GeometryData::PrimitiveAssetView>
                  && !std::is_copy_assignable_v<GeometryData::PrimitiveAssetView>,
                  "PC4D 租约视图不得拷贝（防双重归还/悬空）");

    static_assert(std::is_move_constructible_v<GeometryData::PrimitiveAssetView>
                  && std::is_move_assignable_v<GeometryData::PrimitiveAssetView>,
                  "PC4D 租约视图必须可移动（消费端 auto 持有）");

    static_assert(PrimitiveHandle::Kind == ResourceKind::Primitive,
                  "P2-2 PrimitiveHandle 的 kind 必须是 Primitive");

    static_assert(std::is_same_v<decltype(((const hgl::scene::PrimitiveAsset *)nullptr)->GetGeometryHandle()),
                                 GeometryHandle>,
                  "PC4B PrimitiveAsset 携带的几何身份必须是代际句柄（不是裸指针）");

    static_assert(std::is_trivially_copyable_v<hgl::scene::PrimitiveVariant>,
                  "PC4F PrimitiveVariant 必须平凡可拷贝（ValueArray 元素约束，自持存储的前提）");
    static_assert(!std::is_nothrow_move_constructible_v<hgl::scene::PrimitiveAsset>,
                  "PC4F ValueArray 无缓冲窃取移动 ⇒ MoveFrom 会分配 ⇒ 移动不得是 noexcept");

    // ── 内联资产：语义必须与改造前一致 ───────────────────────────────────
    void TestInlineAssetPath()
    {
        // 无 owner/context ⇒ 只能是内联资产路径（示例的绝大多数用法）。
        hgl::scene::PrimitiveAsset asset;

        GeometryData data;

        Check(nullptr == data.BorrowPrimitiveAsset().Get(), "P2-2 新组件不得有资产");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 新组件的句柄必须无效");

        data.SetPrimitiveAsset(&asset);
        Check(data.BorrowPrimitiveAsset().Get() == &asset, "P2-2 内联资产必须原样可读");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 内联资产不得产生句柄");

        data.ClearPrimitiveAsset();
        Check(nullptr == data.BorrowPrimitiveAsset().Get(), "P2-2 解绑后必须读不到资产");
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
        Check(nullptr == data.BorrowPrimitiveAsset().Get(),
              "P2-2 无注册表可解析时必须返回 nullptr（fail-closed，不得回退到缓存指针）");

        data.ClearPrimitiveAsset();
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 清除必须同时清空句柄");
    }

    // ── 注册表句柄机制 ───────────────────────────────────────────────────
    void TestRegistryHandleMechanics()
    {
        hgl::scene::PrimitiveAssetRegistry registry;

        Check(0 == registry.GetCount(), "P2-2 新注册表必须为空");

        hgl::scene::PrimitiveAsset foreign;

        Check(!registry.HandleOf(nullptr).IsValid(), "P2-2 空指针反查必须无效");
        Check(!registry.HandleOf(&foreign).IsValid(), "P2-2 表外资产反查必须无效");
        Check(nullptr == registry.Resolve(PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{0, 1})),
              "P2-2 空表必须拒绝解析（不存在凭空有效的句柄）");
        Check(1u == registry.GetHandleStats().stale_resolve_count,
              "P2-2 失败解析必须计入失配拦截");

        PrimitiveAssetRegistryTestAccess::Clear(registry); // 空表 Clear 必须安全（关闭路径会走到）
        Check(0 == registry.GetCount(), "P2-2 空表 Clear 后仍为空");
    }

    // ── R3-E：句柄域必须走准入关闭，而不是析构里的违约兜底 ────────────────
    //
    // 缺陷背景：`Clear()` 只让句柄失效并销毁条目，**不关闭域**；域此前一直由
    // `~GenerationalSlotMap` 兜底关闭，那条路径不做任何占用准入。于是设备可以在
    // 资源域仍被占用时判 Closed，域随后被静默关掉并记一次违约。
    void TestRegistryDomainAdmittedClose()
    {
        using SlotMap = hgl::scene::PrimitiveAssetRegistry::HandleSlotMap;

        hgl::scene::PrimitiveAssetRegistry registry;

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
        PrimitiveAssetRegistryTestAccess::Clear(registry);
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
        PrimitiveAssetRegistryTestAccess::Clear(registry);
        Check(0 == registry.GetCount(), "R3-E 关域后 Clear 仍必须安全");
        Check(registry.HandlesClosedViaAdmission(), "R3-E Clear 不得撤销已准入事实");
    }

    // ── R3-E：占用未清时准入关闭必须被拒（域不得被静默抹掉）────────────────
    void TestRegistryDomainCloseRefusesOccupancy()
    {
        using SlotMap = hgl::scene::PrimitiveAssetRegistry::HandleSlotMap;

        // 注册表的槽表是私有的，这里用同一份底层契约验证「有借用 ⇒ 拒绝关闭」，
        // 与 PrimitiveAssetRegistry::CloseHandles 委托的正是同一个 TryClose。
        SlotMap slots;
        Check(slots.BindDomain(GetResourceDomainRegistry().Allocate(
                  ResourceDomainDesc::CpuOnly(ResourceKind::Primitive))),
              "R3-E 槽表建域必须成功");

        hgl::scene::PrimitiveAsset asset;
        const PrimitiveHandle handle = slots.Acquire(&asset);
        Check(handle.IsValid(), "R3-E 入表必须给出有效句柄");

        hgl::scene::PrimitiveAsset *borrowed = nullptr;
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

    /* ── rh4-pc-3：图元→几何的权威持久依赖 ────────────────────────────────
     * 依赖边不是装饰：它是几何卸载/退休的**否决权**。下面三层判据分别钉住
     *   · 普查运行期：有图元依赖者时几何必须拒绝退休，且拒绝不留半移交状态；
     *   · 登记原子性：身份与依赖边同时成立，死依赖整条拒绝；
     *   · 源码契约：只有接上真宿主才能观察的接线与顺序。
     */

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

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

    bool OrderedBefore(const AnsiString &src, const char *first, const char *second)
    {
        const char *a = strstr(src.c_str(), first);

        if (!a)
            return false;

        return strstr(a, second) != nullptr;
    }

    /// 建一个真实存活的图元身份（依赖边的 dependent 端必须探得活）
    bool BindPrimitiveSlots(hgl::scene::PrimitiveAssetRegistry::HandleSlotMap &slots)
    {
        return slots.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Primitive)));
    }

    // ── WD1：错域拒绝（同 kind 两张表，句柄不得跨表认亲）─────────────────────
    // inventory 缺口：Primitive「错域拒绝未覆盖」。同 ResourceKind 的两个注册表
    // 各持独立域；最危险形态是「同槽同代、仅域不同」—— 域检查若缺失，B 表会把
    // A 表的句柄静默解析成自己的载荷（跨表 ABA）。本用例钉住该形态必须 fail-closed。
    void TestWrongDomainRejected()
    {
        using SlotMap = hgl::scene::PrimitiveAssetRegistry::HandleSlotMap;
        using PrimitiveBorrow = hgl::scene::PrimitiveAssetRegistry::PrimitiveBorrow;

        // 1) 真实注册表：同 kind 两表必须各持独立非零域。
        hgl::scene::PrimitiveAssetRegistry registry_a;
        hgl::scene::PrimitiveAssetRegistry registry_b;
        Check(registry_a.GetHandleDomain() != 0 && registry_b.GetHandleDomain() != 0,
              "WD1 注册表构造即须绑定非零域");
        Check(registry_a.GetHandleDomain() != registry_b.GetHandleDomain(),
              "WD1 同 kind 两表不得共享域");

        // 2) 槽表级（BorrowPrimitive 委托的同一份底层契约）：两表各入表一个载荷，
        //    构造「同槽同代、仅域不同」的危险形态。
        SlotMap slots_a, slots_b;
        if (!Check(BindPrimitiveSlots(slots_a), "WD1 A 表建域必须成功")
            || !Check(BindPrimitiveSlots(slots_b), "WD1 B 表建域必须成功"))
            return;

        hgl::scene::PrimitiveAsset asset_a, asset_b;
        const PrimitiveHandle handle_a = slots_a.Acquire(&asset_a);
        const PrimitiveHandle handle_b = slots_b.Acquire(&asset_b);
        Check(handle_a.IsValid() && handle_b.IsValid(), "WD1 入表必须给出有效句柄");
        Check(handle_a.Domain() != handle_b.Domain(), "WD1 两表句柄必须携带不同域");
        Check(handle_a.Index() == handle_b.Index() && handle_a.Generation() == handle_b.Generation(),
              "WD1 用例必须构造出同槽同代（仅域不同）的危险形态");

        // 3) 诊断窥探：B 不得把 A 的句柄解析成 B 的载荷。
        Check(slots_b.PeekForDiagnostics(handle_a) == nullptr,
              "WD1 跨域窥探必须返回 nullptr（不得解析到本表同槽载荷）");
        Check(1u == slots_b.GetStats().stale_resolve_count,
              "WD1 跨域窥探必须计入陈旧解析统计");

        // 4) 借用：跨域必须以 StaleIdentity 失败（不是 Closing），且不交出载荷。
        hgl::scene::PrimitiveAsset *wrong = nullptr;
        Check(slots_b.TryBorrow(handle_a, wrong) == BorrowStatus::StaleIdentity,
              "WD1 跨域借用必须归因为身份陈旧");
        Check(wrong == nullptr, "WD1 被拒借用不得交出载荷");
        Check(1u == slots_b.GetStats().borrow_rejected
              && 1u == slots_b.GetStats().borrow_rejected_stale
              && 0u == slots_b.GetStats().borrow_rejected_closing,
              "WD1 跨域拒绝必须计入 stale 而非 closing");

        {
            const auto lease = PrimitiveBorrow::Borrow(slots_b, handle_a);
            Check(!lease.IsValid() && lease.Get() == nullptr,
                  "WD1 跨域 RAII 租约必须失败");
            Check(lease.GetStatus() == BorrowStatus::StaleIdentity,
                  "WD1 跨域租约失败必须归因为身份陈旧");
        }
        Check(2u == slots_b.GetStats().borrow_rejected
              && 2u == slots_b.GetStats().borrow_rejected_stale,
              "WD1 每次被拒借用都必须留痕");
        Check(0u == slots_b.PeekCloseBlockers().borrow_slots,
              "WD1 被拒借用不得留下租约");

        // 对称：A 同样不得认 B 的句柄。
        Check(slots_a.PeekForDiagnostics(handle_b) == nullptr,
              "WD1 反向跨域窥探必须同样返回 nullptr");
        Check(slots_a.TryBorrow(handle_b, wrong) == BorrowStatus::StaleIdentity && wrong == nullptr,
              "WD1 反向跨域借用必须同样被拒");

        // 5) 拒绝不得污染任何一张表：各自身份仍正常解析/借用。
        Check(slots_a.PeekForDiagnostics(handle_a) == &asset_a,
              "WD1 拒绝后 A 表自身身份必须仍解析到自己的载荷");
        {
            const auto lease = PrimitiveBorrow::Borrow(slots_b, handle_b);
            Check(lease.IsValid() && lease.Get() == &asset_b,
                  "WD1 拒绝后 B 表自身身份必须仍正常借用");
        }

        // 6) 真实注册表失败路径：伪造 A 域句柄在 B 上必须 fail-closed 且留痕。
        const PrimitiveHandle foreign = PrimitiveHandle::Make(
            registry_a.GetHandleDomain(), PrimitiveHandle::SlotRef{0, 1});
        Check(foreign.IsValid(), "WD1 错域用例句柄必须结构有效");
        Check(registry_b.Resolve(foreign) == nullptr,
              "WD1 真实注册表跨域解析必须返回 nullptr");
        Check(1u == registry_b.GetHandleStats().stale_resolve_count,
              "WD1 真实注册表跨域解析必须计入陈旧统计");
        {
            const auto rejected = registry_b.BorrowPrimitive(foreign);
            Check(!rejected.IsValid() && rejected.Get() == nullptr,
                  "WD1 真实注册表跨域借用必须失败");
        }
        Check(1u == registry_b.GetHandleStats().borrow_rejected
              && 1u == registry_b.GetHandleStats().borrow_rejected_stale
              && 0u == registry_b.GetHandleStats().borrow_rejected_closing,
              "WD1 真实注册表跨域借用必须计入拦截统计");
        Check(0u == registry_a.GetHandleStats().borrow_rejected
              && 0u == registry_a.GetHandleStats().stale_resolve_count,
              "WD1 跨域拒绝不得污染来源表统计");
    }

    // ── 层 1：有图元依赖者时几何退休必须被拒，且不留下任何半移交状态 ────────
    void TestGeometryUnloadCensusBlocksDependents()
    {
        ResourceDependencyGraph graph;

        hgl::scene::GeometryAssetRegistry registry;
        registry.OpenGeometryUnloadGate();
        registry.SetDependencyGraph(&graph);
        Check(registry.GetDependencyGraph() == &graph, "PC3 几何表必须持有接线后的依赖图");

        hgl::scene::GeometryAsset *asset = new hgl::scene::GeometryAsset(&registry, nullptr, nullptr);

        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(registry,asset), "PC3 无设备入表必须成功"))
            return;

        const GeometryHandle geo_handle = registry.HandleOf(asset);
        Check(geo_handle.IsValid(), "PC3 入表几何必须拿到有效身份");

        const ResourceRef geo_ref = ResourceRef::Of(geo_handle);

        Check(registry.ProbeUnloadAdmission(asset) == UnloadAdmission::Allowed,
              "PC3 没有依赖者时必须放行（普查不得凭空拒绝）");

        hgl::scene::PrimitiveAsset prim;
        hgl::scene::PrimitiveAssetRegistry::HandleSlotMap slots;

        if (!Check(BindPrimitiveSlots(slots), "PC3 图元槽表建域必须成功"))
            return;

        const PrimitiveHandle prim_handle = slots.Acquire(&prim);
        Check(prim_handle.IsValid(), "PC3 图元身份必须有效");

        const ResourceRef prim_ref = ResourceRef::Of(prim_handle);

        Check(graph.Add(prim_ref, geo_ref, "primitive.geometry"),
              "PC3 图元→几何依赖边必须登记成功");

        Check(registry.ProbeUnloadAdmission(asset) == UnloadAdmission::BlockedByDependents,
              "PC3 只读普查必须归因到「仍有依赖者」");
        Check(!registry.BeginRetire(asset, "test.dependents"),
              "PC3 仍有图元依赖者时退休必须被拒");
        Check(0 == registry.GetRetiringCount(), "PC3 被拒的退休不得留下退休记录");
        Check(registry.IsGeometryHandleAlive(geo_handle),
              "PC3 被拒的退休不得让几何身份失效");
        Check(1 == registry.GetRefusedDependentsCount(), "PC3 拒绝必须计入依赖否决计数");
        Check(1u == graph.DependentCount(geo_ref), "PC3 拒绝不得改动依赖图");
        Check(registry.HandleOf(asset) == geo_handle, "PC3 拒绝后资产仍在表内");

        // 依赖解除后同一条路径必须放行 —— 否则普查就成了永久拒绝
        Check(graph.Remove(prim_ref, geo_ref), "PC3 解除依赖边必须成功");
        Check(registry.ProbeUnloadAdmission(asset) == UnloadAdmission::Allowed,
              "PC3 依赖清空后必须放行");
        Check(registry.BeginRetire(asset, "test.released"),
              "PC3 依赖清空后退休必须受理");
        // 本用例的资产无池资源 ⇒ 受理末尾的泵当轮就把它回收，故判据落在身份上而非记录数
        Check(!registry.IsGeometryHandleAlive(geo_handle),
              "PC3 受理后几何身份必须失效（不再可被任何消费者解析）");
        Check(1 == registry.GetRefusedDependentsCount(), "PC3 放行不得重复计入否决计数");
    }

    // ── 层 1b：等量替换依赖者仍必须被拒（指纹复核，不是只数条数）────────────
    void TestUnloadAdmissionRejectsEqualCountSwap()
    {
        ResourceDependencyGraph graph;

        hgl::scene::GeometryAssetRegistry registry;
        registry.OpenGeometryUnloadGate();
        registry.SetDependencyGraph(&graph);

        hgl::scene::GeometryAsset *asset = new hgl::scene::GeometryAsset(&registry, nullptr, nullptr);

        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(registry,asset), "PC3 等量替换用例入表必须成功"))
            return;

        const ResourceRef geo_ref = ResourceRef::Of(registry.HandleOf(asset));

        hgl::scene::PrimitiveAsset first, second;
        hgl::scene::PrimitiveAssetRegistry::HandleSlotMap slots;

        if (!Check(BindPrimitiveSlots(slots), "PC3 等量替换用例建域必须成功"))
            return;

        const ResourceRef first_ref  = ResourceRef::Of(slots.Acquire(&first));
        const ResourceRef second_ref = ResourceRef::Of(slots.Acquire(&second));

        Check(graph.Add(first_ref, geo_ref, "primitive.geometry"), "PC3 首个依赖者必须登记成功");

        ResourceUnloadAdmission admission(graph);
        UnloadAdmission         verdict = UnloadAdmission::Allowed;

        const ResourceDependencyGraph::DependencySet prepared =
            admission.PrepareSet(geo_ref, verdict);

        Check(verdict == UnloadAdmission::BlockedByDependents && prepared.valid && 1u == prepared.count,
              "PC3 预检必须给出可复核的依赖快照");

        Check(graph.Remove(first_ref, geo_ref) && graph.Add(second_ref, geo_ref, "primitive.geometry"),
              "PC3 等量替换必须能构造出来");
        Check(1u == graph.DependentCount(geo_ref), "PC3 替换后条数确实不变");

        Check(admission.CommitSet(geo_ref, prepared) == UnloadAdmission::Revalidated,
              "PC3 条数不变但依赖者换人时提交必须被否决");
        Check(registry.ProbeUnloadAdmission(asset) == UnloadAdmission::BlockedByDependents,
              "PC3 替换后的新依赖者同样必须挡住卸载");
        Check(!registry.BeginRetire(asset, "test.swap"), "PC3 替换后退休必须仍被拒");

        Check(graph.Remove(second_ref, geo_ref), "PC3 收尾解除依赖必须成功");
    }

    // ── 层 2：身份与依赖边原子登记；死依赖整条拒绝，零边零槽 ────────────────
    void TestRegistrationWiresDependencyAtomically()
    {
        ResourceDependencyGraph graph;

        hgl::scene::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        geo.SetDependencyGraph(&graph);

        hgl::scene::GeometryAsset *asset = new hgl::scene::GeometryAsset(&geo, nullptr, nullptr);

        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,asset), "PC3 原子登记用例入表必须成功"))
            return;

        const GeometryHandle geo_handle = geo.HandleOf(asset);
        const ResourceRef    geo_ref    = ResourceRef::Of(geo_handle);

        hgl::scene::PrimitiveAsset prim;
        hgl::scene::PrimitiveAssetRegistry::HandleSlotMap slots;

        if (!Check(BindPrimitiveSlots(slots), "PC3 原子登记用例建域必须成功"))
            return;

        ResourceDependencySpec spec;
        spec.dependency = geo_ref;
        spec.reason     = "primitive.geometry";

        // 与 PrimitiveAssetRegistry::RegisterEntry 完全同一调用形态
        ResourceRegistryTransaction<PrimitiveAssetTag, hgl::scene::PrimitiveAsset> tx;

        Check(tx.PrepareUnnamed(slots, &prim, &graph, &spec, 1) == RegistryPrepareResult::Ok,
              "PC3 带几何依赖的身份预留必须成功");

        const PrimitiveHandle prim_handle = tx.Commit();

        Check(prim_handle.IsValid(), "PC3 带依赖的身份提交必须成功");
        Check(1u == graph.DependentCount(geo_ref), "PC3 提交后几何必须恰有一个依赖者");
        Check(1u == graph.DependencyCount(ResourceRef::Of(prim_handle)),
              "PC3 提交后图元必须恰有一条出边");
        Check(geo.ProbeUnloadAdmission(asset) == UnloadAdmission::BlockedByDependents,
              "PC3 登记出来的边必须立刻具备卸载否决权");
        Check(!geo.BeginRetire(asset, "test.atomic"), "PC3 登记后几何退休必须被拒");

        const uint32 edges_after_ok = graph.GetEdges().GetCount();

        // 结构有效但探不活的几何身份（同域、同槽、代不匹配）⇒ 整条拒绝
        const GeometryHandle dead = GeometryHandle::Make(
            geo_handle.Domain(),
            GeometryHandle::SlotRef{geo_handle.Index(), geo_handle.Generation() + 1});

        Check(dead.IsValid(), "PC3 死依赖用例的句柄必须结构有效");

        ResourceDependencySpec dead_spec;
        dead_spec.dependency = ResourceRef::Of(dead);
        dead_spec.reason     = "primitive.geometry";

        hgl::scene::PrimitiveAsset orphan;
        ResourceRegistryTransaction<PrimitiveAssetTag, hgl::scene::PrimitiveAsset> bad;

        Check(bad.PrepareUnnamed(slots, &orphan, &graph, &dead_spec, 1) != RegistryPrepareResult::Ok,
              "PC3 依赖已死的几何身份时预留必须失败");
        Check(edges_after_ok == graph.GetEdges().GetCount(),
              "PC3 被拒的登记不得留下任何新边");
        Check(1u == graph.DependentCount(geo_ref), "PC3 被拒的登记不得改动既有边");

        Check(graph.Remove(ResourceRef::Of(prim_handle), geo_ref), "PC3 收尾摘边必须成功");
    }

    // ── rh4-pc-4b：PrimitiveAsset 携带几何代际身份（只携带，不改门禁）─────────
    void TestGeometryHandleCarry()
    {
        ResourceDependencyGraph graph;

        hgl::scene::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        geo.SetDependencyGraph(&graph);

        hgl::scene::GeometryAsset *asset = new hgl::scene::GeometryAsset(&geo, nullptr, nullptr);

        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,asset), "PC4B 用例入表必须成功"))
            return;

        const GeometryHandle geo_handle = geo.HandleOf(asset);

        hgl::mtl::MaterialRecipe recipe;
        hgl::scene::PrimitiveVariant variant{};
        variant.material_recipe = &recipe;

        // 1) 5 参构造对**入表**资产经既有 GetRegistry() 观察面回填身份
        hgl::scene::PrimitiveAsset prim(asset->GetGeometry(), asset, &variant, 1);

        Check(prim.GetGeometryHandle().IsValid(), "PC4B 入表资产的构造必须携带有效几何身份");
        Check(prim.GetGeometryHandle() == geo_handle, "PC4B 携带的身份必须与表内权威身份同源");

        // 2) 拷贝 / 移动按值语义传递身份
        hgl::scene::PrimitiveAsset copy(prim);
        Check(copy.GetGeometryHandle() == geo_handle, "PC4B 拷贝必须携带同一几何身份");

        hgl::scene::PrimitiveAsset moved(std::move(prim));
        Check(moved.GetGeometryHandle() == geo_handle, "PC4B 移动必须携带同一几何身份");
        Check(!prim.GetGeometryHandle().IsValid(), "PC4B 移动后源对象身份必须清空");

        // 3) 同步手工来源（default / recipe 构造）没有几何身份 —— 行为不变
        hgl::scene::PrimitiveAsset manual;
        Check(!manual.GetGeometryHandle().IsValid(), "PC4B 默认构造不得凭空产生几何身份");

        hgl::scene::PrimitiveAsset recipe_asset(nullptr, &recipe);
        Check(!recipe_asset.GetGeometryHandle().IsValid(), "PC4B recipe 构造不得产生几何身份");

        // 4) 未入表（栈上）资产 ⇒ registry 为空 ⇒ 句柄无效，行为与改造前一致
        hgl::scene::GeometryAsset stack_asset(nullptr, nullptr, nullptr);
        hgl::scene::PrimitiveAsset stack_prim(nullptr, &stack_asset, &variant, 1);
        Check(!stack_prim.GetGeometryHandle().IsValid(), "PC4B 未入表资产不得产生几何身份");

        // 5) 代不匹配的句柄确定失配（同域同槽、代 +1）
        const GeometryHandle dead = GeometryHandle::Make(
            geo_handle.Domain(),
            GeometryHandle::SlotRef{geo_handle.Index(), geo_handle.Generation() + 1});
        Check(!geo.IsGeometryHandleAlive(dead), "PC4B 换代后的旧身份必须探不活");

        // 6) 几何退休后，携带的身份确定失配。
        //    注意：此后**不得**再经 copy/moved 的观察指针解引用（那正是 4c 要消除的
        //    裸逃逸）；本判据只经注册表探活，验证句柄身份的失效确定性。
        Check(geo.BeginRetire(asset, "test.pc4b.carry"), "PC4B 无依赖者的几何退休必须成功");
        Check(!geo.IsGeometryHandleAlive(geo_handle), "PC4B 退休后权威身份必须失效");
        Check(!geo.IsGeometryHandleAlive(moved.GetGeometryHandle()), "PC4B 退休后携带身份必须失效（移动副本）");
        Check(!geo.IsGeometryHandleAlive(copy.GetGeometryHandle()), "PC4B 退休后携带身份必须失效（拷贝副本）");

        // 7) 源码契约：权威装配定格 + 拷贝/移动同步携带
        AnsiString prim_src, asset_hdr;

        if (!ReadSource(OS_TEXT("src/Scene/vulkan/assets/PrimitiveAssetRegistry.cpp"), prim_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAsset.h"), asset_hdr))
        {
            Check(false, "PC4B 相关源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(OrderedBefore(prim_src, "entry->geometry_handle=geometry_registry->HandleOf(geometry_asset);",
                            "entry->asset.SetGeometryHandle(entry->geometry_handle);"),
              "PC4B 装配必须先取权威身份再携带进资产本体");
        Check(ContainsToken(asset_hdr, "geometry_handle_ = src.geometry_handle_;"),
              "PC4B CopyFrom 必须携带几何身份");
        Check(ContainsToken(asset_hdr, "src.geometry_handle_ = {};"),
              "PC4B MoveFrom 必须清空源对象几何身份");
    }

    // ── 4c：安全就绪门禁（消费边界作用域借用，§23.3 / §23.7）──────────────
    void TestSafeGeometryGate()
    {
        ResourceDependencyGraph graph;

        hgl::scene::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        geo.SetDependencyGraph(&graph);

        hgl::scene::GeometryAsset *asset = new hgl::scene::GeometryAsset(&geo, nullptr, nullptr);
        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,asset), "PC4C 用例入表必须成功"))
            return;

        // 发布一份无设备几何 ⇒ Resident（析构走 NothingToRelease，不碰 GPU）。
        hgl::scene::Geometry *geo_obj = hgl::scene::GeometryFactory::Create(AnsiString("PC4C/Ready"), nullptr);
        if (!Check(asset->CommitGeometry(geo_obj),
                   "PC4C 无设备几何提交必须成功"))
            return;
        Check(asset->IsReady(), "PC4C 提交后几何资产必须就绪");

        const GeometryHandle handle = geo.HandleOf(asset);

        hgl::mtl::MaterialRecipe recipe;
        hgl::scene::PrimitiveVariant variant{};
        variant.material_recipe = &recipe;
        hgl::scene::PrimitiveAsset prim(asset->GetGeometry(), asset, &variant, 1);
        Check(prim.GetGeometryHandle() == handle, "PC4C 图元必须携带表内权威几何身份");
        Check(prim.GetGeometry() != nullptr, "PC4C 就绪图元的裸几何观察面非空（对照用）");

        // 1) 借用成功且载荷就绪 ⇒ 放行
        Check(hgl::scene::IsPrimitiveGeometryReady(prim, &geo),
              "PC4C 借用成功且就绪必须放行");

        // 2) 无注册表上下文 ⇒ fail-closed（即便裸观察面非空、载荷本身就绪）
        Check(!hgl::scene::IsPrimitiveGeometryReady(prim, nullptr),
              "PC4C 有效身份但无注册表必须 fail-closed，不得回退裸指针");

        // 3) 借用是作用域内的：上面两次调用归还后，退休必须可立即推进（无残留租约）
        Check(geo.BeginRetire(asset, "test.pc4c.gate"),
              "PC4C 借用归还后退休必须可立即推进");
        Check(!geo.IsGeometryHandleAlive(handle), "PC4C 退休后权威身份必须失效");

        // 4) 退休后借用失败 ⇒ fail-closed。prim 仍携带（已失效的）身份与非空裸观察面，
        //    门禁只经句柄借用判活，绝不回退解引用可能已退休的观察指针。
        Check(!hgl::scene::IsPrimitiveGeometryReady(prim, &geo),
              "PC4C 退休后借用失败必须 fail-closed（不回退裸几何指针）");
        Check(!hgl::scene::IsPrimitiveGeometryReady(prim, nullptr),
              "PC4C 退休后无注册表同样 fail-closed");

        // 5) 同步手工来源（无几何身份）行为不变：沿用 IsGeometryReady。
        hgl::scene::Geometry *inline_geo = hgl::scene::GeometryFactory::Create(AnsiString("PC4C/Inline"), nullptr);
        hgl::scene::PrimitiveAsset inline_prim(inline_geo, &recipe);
        Check(!inline_prim.GetGeometryHandle().IsValid(), "PC4C 内联来源不得产生几何身份");
        Check(hgl::scene::IsPrimitiveGeometryReady(inline_prim, &geo) == inline_prim.IsGeometryReady(),
              "PC4C 内联来源门禁必须与 IsGeometryReady 一致（有几何即就绪）");
        Check(hgl::scene::IsPrimitiveGeometryReady(inline_prim, nullptr),
              "PC4C 内联就绪来源无注册表也放行（合法同步来源，非 fail-closed 对象）");

        hgl::scene::PrimitiveAsset empty_prim;
        Check(!hgl::scene::IsPrimitiveGeometryReady(empty_prim, &geo),
              "PC4C 空占位（无几何无身份）必须不就绪");

        // 6) 未入表栈资产（身份无效）⇒ 过渡观察路径，行为与改造前一致。
        hgl::scene::GeometryAsset stack_asset(nullptr, nullptr, nullptr);
        hgl::scene::PrimitiveAsset stack_prim(nullptr, &stack_asset, &variant, 1);
        Check(!stack_prim.GetGeometryHandle().IsValid(), "PC4C 栈资产不得产生几何身份");
        Check(hgl::scene::IsPrimitiveGeometryReady(stack_prim, &geo) == stack_prim.IsGeometryReady(),
              "PC4C 栈资产门禁必须沿用 IsGeometryReady（过渡观察）");

        // 7) 源码契约：门禁 helper 存在且经借用解析，消费门禁已接入。
        AnsiString asset_hdr, prim_state, smi, mss;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAsset.h"), asset_hdr)
            || !ReadSource(OS_TEXT("src/ecs/support/pipeline/PrimitiveState.cpp"), prim_state)
            || !ReadSource(OS_TEXT("src/ecs/support/assembly/StaticMeshModelInstance.cpp"), smi)
            || !ReadSource(OS_TEXT("src/ecs/systems/render/streaming/ModelStreamingSystem.cpp"), mss))
        {
            Check(false, "PC4C 相关源文件必须可读（从仓库根运行本测试）");
            return;
        }
        Check(ContainsToken(asset_hdr, "inline bool IsPrimitiveGeometryReady"),
              "PC4C 必须提供消费边界就绪门禁 helper");
        Check(ContainsToken(asset_hdr, "registry->BorrowGeometry(handle)"),
              "PC4C 门禁必须经注册表作用域借用解析几何");
        Check(ContainsToken(prim_state, "scene::IsPrimitiveGeometryReady"),
              "PC4C PrimitiveState 门禁必须接入安全解析");
        Check(ContainsToken(smi, "scene::IsPrimitiveGeometryReady"),
              "PC4C StaticMeshModelInstance 门禁必须接入安全解析");
        Check(ContainsToken(mss, "scene::IsPrimitiveGeometryReady"),
              "PC4C ModelStreamingSystem 门禁必须接入安全解析");
    }

    // ── 层 3：接线与顺序的源码契约（只有接上真宿主才能观察的部分）────────────
    void TestDependencyWireSourceContract()
    {
        AnsiString prim_src, prim_hdr, geo_src, geo_hdr, ctx_src, ctx_hdr;

        if (!ReadSource(OS_TEXT("src/Scene/vulkan/assets/PrimitiveAssetRegistry.cpp"), prim_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h"), prim_hdr)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"), geo_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h"), geo_hdr)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr))
        {
            Check(false, "PC3 依赖接线相关源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // 装配期取几何身份，登记期把边与身份放进同一笔事务
        Check(ContainsToken(prim_src, "entry->geometry_handle=geometry_registry->HandleOf(geometry_asset);"),
              "PC3 条目装配必须记下几何身份（而不是只留裸指针）");
        Check(SegmentContains(prim_src, "bool PrimitiveAssetRegistry::RegisterEntry",
                              "entries.Add(entry);", "\"primitive.geometry\""),
              "PC3 登记边必须带可归因的 reason");
        Check(SegmentContains(prim_src, "bool PrimitiveAssetRegistry::RegisterEntry",
                              "entries.Add(entry);", "dependency_graph,&geometry_spec,dependency_count"),
              "PC3 依赖边必须走身份事务的原子预留，不得事后补边");

        // Clear：先摘出边，再让身份失效 —— 反了会在图里留下探不活的 dependent
        Check(OrderedBefore(prim_src, "dependency_graph->RemoveAllAsDependent",
                            "slot_map.InvalidateAll()"),
              "PC3 清表必须先摘出边再失效身份");

        // 几何退休：预检在闸门之后、任何移交之前；提交复核紧贴身份失效之前
        const char *begin_retire = "bool GeometryAssetRegistry::BeginRetire";

        Check(SegmentContains(geo_src, begin_retire, "if(!RetireAllowed(reason))",
                              "unload_admission.PrepareSet"),
              "PC3 退休预检必须排在准入闸门之前（拒绝要能归因到依赖者）");
        Check(SegmentContains(geo_src, begin_retire, "asset->DetachGeometryForRetire()",
                              "unload_admission.CommitSet"),
              "PC3 提交复核必须排在任何移交动作之前");
        Check(SegmentContains(geo_src, begin_retire, "asset->DetachGeometryForRetire()",
                              "InvalidateAssetIdentity(asset)"),
              "PC3 身份失效必须排在移交之前");
        Check(ContainsToken(geo_hdr, "bool SetDependencyGraph(ResourceDependencyGraph *graph)"),
              "PC3 几何表必须暴露依赖图接线入口，并可报告绑定失败");

        // 宿主：图必须比两张表活得久（声明在前 ⇒ 逆序析构时最后亡）
        Check(OrderedBefore(ctx_hdr, "ResourceDependencyGraph resource_dependency_graph_;",
                            "GeometryAssetRegistry geometry_asset_registry_;"),
              "PC3 依赖图必须声明在几何表之前（析构时最后销毁）");
        Check(ContainsToken(ctx_src, "geometry_asset_registry_.SetDependencyGraph(&resource_dependency_graph_);")
              && ContainsToken(ctx_src, "primitive_asset_registry_.SetDependencyGraph(&resource_dependency_graph_);"),
              "PC3 宿主必须把同一张图接给几何域与图元域");
        Check(ContainsToken(ctx_src, "SampleHandleOccupancy(blockers,&resource_dependency_graph_)"),
              "PC3 占用普查必须带上依赖图（否则看不见跨域边）");
        Check(ContainsToken(ctx_src, "CloseHandles(&resource_dependency_graph_,&blockers)"),
              "PC3 关域必须带上依赖图做准入");
        Check(!ContainsToken(ctx_src, "CloseHandles(nullptr,&blockers)"),
              "PC3 关域不得再退回「无图」路径");
        Check(OrderedBefore(ctx_src, "primitive_asset_registry_.SetSources(nullptr, nullptr);",
                            "primitive_asset_registry_.SetDependencyGraph(nullptr);"),
              "PC3 关闭序必须先断来源再断依赖图");
    }
    // ── PC4D：图元借用租约（注册表失败路径 + 槽表级 RAII 契约）──────────────
    // 无设备无法经 GetOrCreate 装配图元条目（几何侧 CreateUniqueFromSpec 需 device），
    // 故成功路径用与 BorrowPrimitive 同一份底层契约（槽表 + ResourceBorrow 静态工厂）
    // 直测；真实注册表只测可直测的失败路径。集成成功路径由 Step 5 GPU 验收兜底。
    void TestPrimitiveBorrowLease()
    {
        using SlotMap = hgl::scene::PrimitiveAssetRegistry::HandleSlotMap;
        using PrimitiveBorrow = hgl::scene::PrimitiveAssetRegistry::PrimitiveBorrow;

        // 1) 真实注册表：无效句柄借用必须 fail-closed 且计入拦截统计。
        hgl::scene::PrimitiveAssetRegistry registry;
        const PrimitiveHandle bogus = PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{3, 7});
        {
            const auto rejected = registry.BorrowPrimitive(bogus);
            Check(!rejected.IsValid(), "PC4D 无效句柄借用必须失败");
            Check(rejected.Get() == nullptr, "PC4D 失败借用不得交出载荷");
        }
        Check(1u == registry.GetHandleStats().borrow_rejected,
              "PC4D 被拒借用必须计入拦截统计");

        // 2) 槽表级：BorrowPrimitive 委托的正是 PrimitiveBorrow::Borrow(slot_map,handle)。
        SlotMap slots;
        Check(BindPrimitiveSlots(slots), "PC4D 槽表建域必须成功");

        hgl::scene::PrimitiveAsset asset;
        const PrimitiveHandle handle = slots.Acquire(&asset);
        Check(handle.IsValid(), "PC4D 入表必须给出有效句柄");

        SlotMap::CloseBlockers blockers;
        {
            const auto lease = PrimitiveBorrow::Borrow(slots, handle);
            Check(lease.IsValid(), "PC4D 有效句柄借用必须成功");
            Check(lease.Get() == &asset, "PC4D 借用必须解析到表内载荷");
            Check(lease.GetHandle() == handle, "PC4D 租约必须携带被借身份");
            Check(lease.GetStatus() == BorrowStatus::Ok, "PC4D 成功借用状态必须为 Ok");

            // 嵌套借用（计数制）：同一句柄的第二份租约也必须成功，占用按槽位计。
            {
                const auto nested = PrimitiveBorrow::Borrow(slots, handle);
                Check(nested.IsValid(), "PC4D 嵌套借用必须成功（计数制租约）");
                Check(1u == slots.PeekCloseBlockers().borrow_slots,
                      "PC4D 嵌套借用占用同一槽位（普查按槽计）");
            }

            Check(1u == slots.PeekCloseBlockers().borrow_slots,
                  "PC4D 未归还租约必须被普查看见");
            Check(SlotMap::CloseResult::BlockedByUses == slots.TryClose(nullptr, &blockers),
                  "PC4D 租约未归还时必须拒绝关域");
        }
        // 3) 出作用域 ⇒ 租约自动归还 ⇒ 关域准入。
        Check(0u == slots.PeekCloseBlockers().borrow_slots,
              "PC4D 租约出作用域必须自动归还");
        Check(SlotMap::CloseResult::Closed == slots.TryClose(nullptr, &blockers),
              "PC4D 租约归还后必须准入关域");

        // 4) 关域后借用必须 fail-closed（槽位已失效）。
        const auto after_close = PrimitiveBorrow::Borrow(slots, handle);
        Check(!after_close.IsValid(), "PC4D 关域后借用必须失败");
    }

    // ── PC4D：GeometryData 视图语义（inline 转发 / fail-closed / 移动）────────
    void TestPrimitiveAssetViewSemantics()
    {
        hgl::scene::PrimitiveAsset asset;
        GeometryData data;
        data.SetPrimitiveAsset(&asset);

        // inline 转发：无 owner/context ⇒ 自持指针路径，行为与改造前一致。
        {
            const auto view = data.BorrowPrimitiveAsset();
            Check(view.Get() == &asset, "PC4D inline 视图必须原样转发内联资产");
            Check(static_cast<bool>(view), "PC4D 非空视图 bool 必须为真");
            Check(view->GetPrimitiveType() == asset.GetPrimitiveType(),
                  "PC4D 视图 operator-> 必须直达载荷");
        }

        // 移动构造：目标接管，源置空。
        {
            auto src = data.BorrowPrimitiveAsset();
            const auto dst = std::move(src);
            Check(dst.Get() == &asset, "PC4D 移动目标必须接管载荷");
            Check(src.Get() == nullptr, "PC4D 移动源必须置空");
        }

        // 移动赋值：同样接管 + 置空。
        {
            auto src = data.BorrowPrimitiveAsset();
            GeometryData::PrimitiveAssetView dst;
            dst = std::move(src);
            Check(dst.Get() == &asset, "PC4D 移动赋值目标必须接管载荷");
            Check(src.Get() == nullptr, "PC4D 移动赋值源必须置空");
        }

        // 空视图：默认构造 ⇒ Get() 空、bool 假。
        {
            const GeometryData::PrimitiveAssetView empty;
            Check(empty.Get() == nullptr, "PC4D 默认视图必须为空");
            Check(!static_cast<bool>(empty), "PC4D 空视图 bool 必须为假");
        }

        // 句柄失效 / 无注册表 ⇒ 空视图 fail-closed。
        GeometryData handle_data;
        handle_data.SetPrimitiveAssetHandle(
            PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{2, 5}));
        Check(handle_data.BorrowPrimitiveAsset().Get() == nullptr,
              "PC4D 无注册表句柄必须给出空视图（fail-closed）");
    }

    // ── PC4D：消费端迁移的源码契约（零裸 getter 持 + 视图借用）────────────────
    void TestConsumerBorrowSourceContract()
    {
        AnsiString reg_hdr, geo_hdr, geo_src, adapter_src;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h"), reg_hdr)
            || !ReadSource(OS_TEXT("inc/hgl/ecs/components/GeometryData.h"), geo_hdr)
            || !ReadSource(OS_TEXT("src/ecs/components/GeometryData.cpp"), geo_src)
            || !ReadSource(OS_TEXT("src/ecs/support/render/GeometryBindingAdapter.cpp"), adapter_src))
        {
            Check(false, "PC4D 核心源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(ContainsToken(reg_hdr, "PrimitiveBorrow BorrowPrimitive(const PrimitiveHandle handle)"),
              "PC4D 注册表必须暴露带租约借用入口");
        Check(ContainsToken(reg_hdr, "PrimitiveBorrow::Borrow(slot_map,handle)"),
              "PC4D BorrowPrimitive 必须委托槽表租约");
        Check(!ContainsToken(geo_hdr, "PrimitiveAsset *GetPrimitiveAsset()"),
              "PC4D GeometryData 必须移除裸 getter 声明");
        Check(ContainsToken(geo_hdr, "PrimitiveAssetView BorrowPrimitiveAsset() const"),
              "PC4D GeometryData 必须暴露视图读取入口");
        // R3-a/R31：份额凭据借用已移至世界执行适配；普通句柄入口仍在，
        // 但生产路径必须经适配器持有的既有份额凭据借用。
        Check(ContainsToken(adapter_src, "registry->BorrowPrimitiveForShare(handle, (*entry)->share)"),
              "PC4D 句柄路径必须经注册表的份额凭据借用入口（执行适配）");
        Check(ContainsToken(reg_hdr, "PrimitiveBorrow BorrowPrimitiveForShare("),
              "R3-a 注册表必须暴露既有份额持有者的借用入口");
        Check(ContainsToken(geo_src, "const auto view = BorrowPrimitiveAsset();"),
              "PC4D 值方法必须在视图作用域内解包");

        // 5 个消费文件：全部经 BorrowPrimitiveAsset 或其统一解析助手，零裸 getter。
        // RenderCollectSystem.cpp 不再直接借用图元，统一消费经 collect 内部解析助手。
        const OSString paths[] = {
            OS_TEXT("src/ecs/support/pipeline/PrimitiveState.cpp"),
            OS_TEXT("src/ecs/support/hierarchy2d/Sprite2DSyncSystem.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollectInternal.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_PrimitiveNormalize.cpp"),
            OS_TEXT("src/ecs/support/debug/DebugViewPass.cpp"),
        };
        for (const OSString &path : paths)
        {
            AnsiString src;
            if (!ReadSource(path, src))
            {
                Check(false, "PC4D 消费端源文件必须可读（从仓库根运行本测试）");
                continue;
            }
            Check(ContainsToken(src, "BorrowPrimitiveAsset(")
                  || ContainsToken(src, "BorrowPrimitiveAssetForResolution("),
                  "PC4D 消费端必须经视图借用");
            Check(!ContainsToken(src, "GetPrimitiveAsset("),
                  "PC4D 消费端必须零裸 getter 持");
        }
    }

    void TestGeometryObservationRetired()
    {
        AnsiString asset_hdr, mss;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAsset.h"), asset_hdr)
            || !ReadSource(OS_TEXT("src/ecs/systems/render/streaming/ModelStreamingSystem.cpp"), mss))
        {
            Check(false, "PC4E 核心源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // 观察指针退役：PrimitiveAsset 不再携带 geometry_asset_ / GetGeometryAsset()。
        Check(!ContainsToken(asset_hdr, "geometry_asset_"),
              "PC4E PrimitiveAsset 必须零 geometry_asset_ 观察指针");
        Check(!ContainsToken(asset_hdr, "GetGeometryAsset()"),
              "PC4E PrimitiveAsset 必须移除 GetGeometryAsset() 裸观察入口");

        // geometry_ 是 GetGeometry() 的承载字段（§23.5 保留至 rh4-model-owner）。
        Check(ContainsToken(asset_hdr, "Geometry *GetGeometry() const { return geometry_; }"),
              "PC4E GetGeometry 必须直接返回承载字段 geometry_");
        Check(ContainsToken(asset_hdr, "bool IsGeometryReady() const { return GetGeometry() != nullptr; }"),
              "PC4E IsGeometryReady 必须简化为同步手工来源判定");

        // 流式终态检测经几何代际身份借用读载荷状态，不再经观察指针。
        Check(!ContainsToken(mss, "GetGeometryAsset()"),
              "PC4E 流式终态检测必须零 GetGeometryAsset() 观察");
        Check(ContainsToken(mss, "geometry_registry->BorrowGeometry(geo_handle)"),
              "PC4E 流式终态检测必须经注册表借用几何");
        Check(ContainsToken(mss, "geo_borrow->GetPayloadState()"),
              "PC4E 流式终态检测必须经借用载荷读状态");
    }

    // ── 4f：变体自持存储（拷贝/移动按值，外部数组销毁后仍可读）──────────────
    void TestVariantSelfOwnership()
    {
        hgl::mtl::MaterialRecipe recipe_a;
        hgl::mtl::MaterialRecipe recipe_b;

        // 1) 外部变体数组销毁后资产仍可读 —— 自持存储消除寿命依赖（4f 核心）。
        //    改造前 variants_ 裸借此栈数组，出作用域即悬垂；改造后构造时已复制。
        hgl::scene::PrimitiveAsset prim;
        {
            hgl::scene::PrimitiveVariant arr[2]{};
            arr[0].material_recipe = &recipe_a;
            arr[0].purpose = hgl::scene::PrimitiveVariantPurpose::Surface;
            arr[1].material_recipe = &recipe_b;
            arr[1].purpose = hgl::scene::PrimitiveVariantPurpose::ShadowCaster;
            prim = hgl::scene::PrimitiveAsset(nullptr, arr, 2);
        }
        Check(prim.GetVariantCount() == 2, "PC4F 外部数组销毁后变体计数必须保持");
        Check(prim.GetVariant(0) != nullptr && prim.GetVariant(0)->material_recipe == &recipe_a,
              "PC4F 外部数组销毁后变体 0 必须仍可读（自持存储）");
        Check(prim.GetVariant(1) != nullptr && prim.GetVariant(1)->material_recipe == &recipe_b,
              "PC4F 外部数组销毁后变体 1 必须仍可读（自持存储）");
        Check(prim.GetVariant(99) == nullptr, "PC4F 越界索引必须返回 nullptr");

        // 2) 拷贝：变体可读、索引/用途一致，且缓冲独立（深拷贝，非共享裸指针）。
        hgl::scene::PrimitiveAsset copy(prim);
        Check(copy.GetVariantCount() == 2, "PC4F 拷贝必须保持变体计数");
        Check(copy.GetVariant(0) != nullptr
              && copy.GetVariant(0)->material_recipe == &recipe_a
              && copy.GetVariant(0)->purpose == hgl::scene::PrimitiveVariantPurpose::Surface,
              "PC4F 拷贝变体 0 配方/用途必须一致");
        Check(copy.GetVariant(1) != nullptr
              && copy.GetVariant(1)->material_recipe == &recipe_b
              && copy.GetVariant(1)->purpose == hgl::scene::PrimitiveVariantPurpose::ShadowCaster,
              "PC4F 拷贝变体 1 配方/用途必须一致");
        Check(copy.GetVariant(0) != prim.GetVariant(0),
              "PC4F 拷贝必须自持独立缓冲（不得与源共享变体地址）");

        // 3) purpose 查找回退链不变：精确命中 / 非 Surface 回退 Surface / preferred_index。
        Check(copy.FindVariantByPurpose(hgl::scene::PrimitiveVariantPurpose::ShadowCaster)
                  == copy.GetVariant(1),
              "PC4F FindVariantByPurpose 必须精确命中 ShadowCaster 变体");
        Check(copy.FindVariantByPurpose(hgl::scene::PrimitiveVariantPurpose::Picking)
                  == copy.GetVariant(0),
              "PC4F 无 Picking 变体时必须回退到 Surface");
        Check(copy.FindVariantByPurpose(hgl::scene::PrimitiveVariantPurpose::ShadowCaster, 1)
                  == copy.GetVariant(1),
              "PC4F preferred_index 命中时必须优先返回该变体");

        // 4) 移动：目标可读，源清空（ValueArray 深拷贝+清源）。
        hgl::scene::PrimitiveAsset moved(std::move(prim));
        Check(moved.GetVariantCount() == 2, "PC4F 移动后目标变体计数必须保持");
        Check(moved.GetVariant(0) != nullptr && moved.GetVariant(0)->material_recipe == &recipe_a,
              "PC4F 移动后目标变体必须可读");
        Check(prim.GetVariantCount() == 0 && prim.GetVariant(0) == nullptr,
              "PC4F 移动后源变体必须清空");

        // 5) 单配方构造：恰好 1 个 Surface 变体。
        hgl::scene::PrimitiveAsset recipe_asset(nullptr, &recipe_a);
        Check(recipe_asset.GetVariantCount() == 1, "PC4F 单配方构造必须产生 1 个变体");
        Check(recipe_asset.GetMaterialRecipe() == &recipe_a,
              "PC4F 单配方构造 GetMaterialRecipe 必须返回该配方");
        Check(recipe_asset.GetDefaultVariant() != nullptr
              && recipe_asset.GetDefaultVariant()->purpose == hgl::scene::PrimitiveVariantPurpose::Surface,
              "PC4F 单配方变体用途必须为 Surface");

        // 6) 空变体：计数 0、首变体空、IsValid/IsDeclared 假。
        hgl::scene::PrimitiveAsset empty(nullptr, nullptr, 0);
        Check(empty.GetVariantCount() == 0 && empty.GetVariant(0) == nullptr,
              "PC4F 空变体资产计数必须为 0 且首变体为空");
        Check(!empty.IsValid() && !empty.IsDeclared(),
              "PC4F 无变体资产必须判为无效/未声明");
    }

    void TestVariantOwnershipSourceContract()
    {
        AnsiString asset_hdr, reg_hdr;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAsset.h"), asset_hdr)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h"), reg_hdr))
        {
            Check(false, "PC4F 核心源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // 自持存储字段取代裸借指针 + 内联特判 + 外置计数。
        Check(ContainsToken(asset_hdr, "hgl::ValueArray<PrimitiveVariant> variants_;"),
              "PC4F 变体存储必须是自持 ValueArray");
        Check(ContainsToken(asset_hdr, "#include <hgl/type/ValueArray.h>"),
              "PC4F 必须引入 HGL ValueArray 头");
        Check(!ContainsToken(asset_hdr, "const PrimitiveVariant *variants_"),
              "PC4F 必须零外部变体裸借指针");
        Check(!ContainsToken(asset_hdr, "inline_variant_"),
              "PC4F 必须移除内联单变体特判字段");
        Check(!ContainsToken(asset_hdr, "variant_count_"),
              "PC4F 必须移除外置变体计数字段（计数由 ValueArray 自持）");

        // 构造即复制；拷贝深拷贝；移动清源。
        Check(ContainsToken(asset_hdr, "variants_.Add(variants, static_cast<int>(variant_count));"),
              "PC4F 数组构造必须复制入自持存储");
        Check(ContainsToken(asset_hdr, "variants_.Add(variant);"),
              "PC4F 单配方构造必须复制入自持存储");
        Check(ContainsToken(asset_hdr, "variants_ = src.variants_;"),
              "PC4F CopyFrom 必须按值深拷贝变体");
        Check(ContainsToken(asset_hdr, "src.variants_.ClearAndDeallocate();"),
              "PC4F MoveFrom 必须清空源变体存储");

        // 访问器经自持缓冲，不再经裸指针/外置计数。
        Check(ContainsToken(asset_hdr, "return static_cast<uint32_t>(variants_.GetCount());"),
              "PC4F GetVariantCount 必须取自持存储计数");
        Check(ContainsToken(asset_hdr, "return variants_.GetData() + index;"),
              "PC4F GetVariant 必须经自持缓冲寻址");

        // ValueArray 无缓冲窃取移动 ⇒ 移动会分配 ⇒ 不得标 noexcept。
        Check(ContainsToken(asset_hdr, "PrimitiveAsset(PrimitiveAsset &&src) { MoveFrom(src); }"),
              "PC4F 移动构造必须经 MoveFrom（深拷贝+清源）");
        Check(!ContainsToken(asset_hdr, "PrimitiveAsset(PrimitiveAsset &&src) noexcept"),
              "PC4F 移动构造不得标 noexcept（MoveFrom 会分配）");

        // 注册表 Entry::variants 仍是装配来源，但 asset 不再裸借（注释已精确化）。
        Check(!ContainsToken(reg_hdr, "asset 里存的是本数组的裸指针"),
              "PC4F Entry 注释不得再声称 asset 裸借本数组");
        Check(ContainsToken(reg_hdr, "asset 构造时复制进自持存储"),
              "PC4F Entry 注释必须说明 asset 构造时已复制");
    }

    // ── rh4-inline-callers：内联工厂口径与调用点所有权契约（§23.10）──────────
    // 行为面：句柄与内联两条来源必须互斥、确定性地互相覆盖。
    // 接线面：统一入口先试注册表 HandleOf 再落内联；生产/工具内联调用点全部
    // 是「成员自持」形态（从不入表 ⇒ 恒走内联），注册表来源则经 GetOrLoad 装配
    // 进统一入口 ⇒ 必然命中 HandleOf 升级为句柄。
    void TestInlineCallerBindingContract()
    {
        hgl::scene::PrimitiveAsset asset;
        GeometryData data;

        const PrimitiveHandle bogus =
            PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{9, 1});

        // 1) 内联→句柄：装载句柄后，句柄优先（无注册表 ⇒ 空视图，不读内联）。
        data.SetPrimitiveAsset(&asset);
        data.SetPrimitiveAssetHandle(bogus);
        Check(data.GetPrimitiveHandle().IsValid(),
              "IC 句柄装载后组件必须携带句柄身份");
        Check(data.BorrowPrimitiveAsset().Get() == nullptr,
              "IC 句柄在场时无注册表必须空视图，不得回退内联裸指针");

        // 2) 失效句柄清空路径：句柄无效 ⇒ 落内联分支；此刻内联必须已被互斥清零。
        data.SetPrimitiveAssetHandle(PrimitiveHandle());
        Check(!data.GetPrimitiveHandle().IsValid(),
              "IC 空句柄装载必须清掉旧句柄");
        Check(data.BorrowPrimitiveAsset().Get() == nullptr,
              "IC 句柄路径必须同时清零内联借用（两条来源互斥）");

        // 3) 句柄→内联：表外指针在无注册表上下文下确定落回内联，且旧句柄被清。
        data.SetPrimitiveAssetHandle(bogus);
        data.SetPrimitiveAsset(&asset);
        Check(!data.GetPrimitiveHandle().IsValid(),
              "IC 内联装载必须同时清掉旧句柄（两条来源互斥）");
        Check(data.BorrowPrimitiveAsset().Get() == &asset,
              "IC 内联回落后载荷必须可读");

        // 4) 统一入口的源码契约：先分类后落内联，且双路径各自保留去重短路。
        AnsiString geo_src, geo_hdr, adapter_src, adapter_hdr;
        if (!ReadSource(OS_TEXT("src/ecs/components/GeometryData.cpp"), geo_src)
            || !ReadSource(OS_TEXT("inc/hgl/ecs/components/GeometryData.h"), geo_hdr)
            || !ReadSource(OS_TEXT("src/ecs/support/render/GeometryBindingAdapter.cpp"), adapter_src)
            || !ReadSource(OS_TEXT("inc/hgl/ecs/support/render/GeometryBindingAdapter.h"), adapter_hdr))
        {
            Check(false, "IC GeometryData 源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(ContainsToken(adapter_src, "registry->HandleOf(asset)")
           && !ContainsToken(geo_src, "registry->HandleOf(asset)")
           && !ContainsToken(geo_src, "PrimitiveAssetRegistry"),
              "R33 注册表指针反查必须只存在于世界执行适配，GeometryData 保持单向内联入口");
        Check(SegmentContains(geo_src,
                              "void GeometryData::SetPrimitiveAsset(const hgl::scene::PrimitiveAsset *asset)",
                              "inline_asset = asset;",
                              "ResolveHandle(asset)"),
              "R33 显式分类探测必须发生在落内联之前");
        Check(OrderedBefore(geo_src, "if (handle.IsValid())", "inline_asset = asset;"),
              "IC 句柄命中必须短路，表内资产绝不写入内联字段");
        Check(ContainsToken(geo_src, "if (inline_asset == asset && !primitive_handle.IsValid())"),
              "IC 内联路径必须保留同指针去重（逐帧调用不得造假重建）");
        Check(ContainsToken(geo_src, "if (primitive_handle == handle && inline_asset == nullptr")
           && ContainsToken(geo_src, "&& (!handle.IsValid() || bindings.HasShare(entity_id, handle)))"),
              "IC 句柄路径去重必须以「已有份额证明」为前提（失败后可重试，不得吞掉重绑）");
        Check(ContainsToken(adapter_src, "registry->AcquireShare(requested, next_share)"),
              "C43D 句柄绑定必须取得消费者份额（跨帧持有不得无保护）");
        Check(ContainsToken(adapter_hdr, "hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> share;"),
              "R31 世界执行适配必须持有图元消费者份额");
        Check(!ContainsToken(geo_hdr, "primitive_share"),
              "R31 GeometryData 不得再持有注册表份额成员");
        Check(ContainsToken(geo_src, "bindings.BindRegistry(entity_id, handle)")
           && ContainsToken(geo_src, "GeometryBindings().BindInline(owner->GetEntityID(), asset)")
           && ContainsToken(adapter_src, "void GeometryBindingAdapter::BindInline")
           && ContainsToken(adapter_src, "NotifyBindingChanged(entity_id);"),
              "R31/R33 绑定、份额与失效通知必须委托世界执行适配");
        Check(ContainsToken(geo_hdr, "void SetPrimitiveAssetHandle("),
              "IC 头文件必须显式暴露句柄入口（需要注册表身份时的指定路径）");

        // 5) 内联调用点审计收口：生产/工具五处全部为成员自持形态。
        AnsiString env_src, sprite_src, picker_src, gizmo_inl, gizmo_res;
        if (!ReadSource(OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"), env_src)
            || !ReadSource(OS_TEXT("src/ecs/support/hierarchy2d/Sprite2DSyncSystem.cpp"), sprite_src)
            || !ReadSource(OS_TEXT("src/Tools/EnvSunPicker/EnvSunPicker.cpp"), picker_src)
            || !ReadSource(OS_TEXT("src/WorldAssembly/gizmo/GizmoUnified.AssetVisual.inl"), gizmo_inl)
            || !ReadSource(OS_TEXT("src/WorldAssembly/gizmo/GizmoResource.cpp"), gizmo_res))
        {
            Check(false, "IC 内联调用点源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(ContainsToken(env_src, "SetPrimitiveAsset(&sky_primitive)"),
              "IC 环境系统天空图元必须维持成员自持内联绑定");
        Check(ContainsToken(sprite_src, "SetPrimitiveAsset(&rect_asset)"),
              "IC Sprite2D 矩形图元必须维持成员自持内联绑定");
        Check(ContainsToken(picker_src, "SetPrimitiveAsset(&line_asset)"),
              "IC 太阳拾取射线必须维持成员自持内联绑定");
        Check(ContainsToken(gizmo_inl, "GetGizmoMeshAsset(shape)")
              && ContainsToken(gizmo_inl, "SetPrimitiveAsset(asset);"),
              "IC Gizmo 视觉必须经自持工厂取资产再内联绑定");
        Check(ContainsToken(gizmo_res, "return &(gizmo_mesh[size_t(shape)].asset);"),
              "IC Gizmo 资产工厂必须返回成员数组自持资产（来源②锚点）");

        // 6) 注册表来源接线：LevelLoader 的 primitive: 路径必须先 GetOrLoad 再进装配器
        //    （入表资产经统一入口必然升级为句柄，不得手工内联）。
        AnsiString loader_src;
        if (!ReadSource(OS_TEXT("src/WorldAssembly/asset/LevelLoader.cpp"), loader_src))
        {
            Check(false, "IC LevelLoader 源文件必须可读（从仓库根运行本测试）");
            return;
        }
        Check(SegmentContains(loader_src, "if (uses_primitive_asset)",
                              "builder.WithPrimitiveAssetHandle(primitive_handle);",
                              "registry->GetOrLoad(asset_path)"),
              "R33 关卡图元资产必须经注册表装载后以句柄进入装配器");
    }
    // ── PC4：绑定失败必须 fail-closed 并向上报告，不得留下「以为接好了」的表 ──
    // 图寿命信标拿不到时，裸指针不能保留：否则后续卸载普查/边登记会解引用一个
    // 没有寿命证明的地址。三种状态必须可区分：从未接入 / 接入失败 / 接入成功。
    void TestDependencyBindFailureIsReported()
    {
        ResourceDependencyGraph graph;

        hgl::scene::GeometryAssetRegistry geo;
        hgl::scene::PrimitiveAssetRegistry prim;

        // 从未接入：保持接入前行为，不要求准入。
        Check(!geo.IsDependencyAdmissionRequired() && !geo.HasDependencyAdmission(),
              "PC4 几何表未接入时不得声称有准入证明");
        Check(!prim.IsDependencyAdmissionRequired() && !prim.HasDependencyAdmission(),
              "PC4 图元表未接入时不得声称有准入证明");

        // 注入信标分配失败 ⇒ 绑定必须失败，并且不得保留裸指针。
        graph.SetFaultInjectionForTesting(false, false, false, true);

        Check(!geo.SetDependencyGraph(&graph),
              "PC4 几何表绑定失败必须返回 false（不得静默成功）");
        Check(geo.IsDependencyAdmissionRequired() && !geo.HasDependencyAdmission(),
              "PC4 几何表绑定失败必须记为「已要求但无证明」");
        Check(geo.GetDependencyGraph() == nullptr,
              "PC4 几何表绑定失败不得保留没有寿命证明的裸指针");

        Check(!prim.SetDependencyGraph(&graph),
              "PC4 图元表绑定失败必须返回 false（不得静默成功）");
        Check(prim.IsDependencyAdmissionRequired() && !prim.HasDependencyAdmission(),
              "PC4 图元表绑定失败必须记为「已要求但无证明」");
        Check(prim.GetDependencyGraph() == nullptr,
              "PC4 图元表绑定失败不得保留没有寿命证明的裸指针");

        // 失败之后，几何卸载普查必须拒绝，而不是当成「没有依赖者」。
        hgl::scene::GeometryAsset *asset =
            new hgl::scene::GeometryAsset(&geo, nullptr, nullptr);

        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,asset), "PC4 无设备入表必须成功"))
            return;

        Check(geo.ProbeUnloadAdmission(asset) == UnloadAdmission::InvalidTarget,
              "PC4 准入已要求但无证明时卸载普查必须拒绝");

        // 故障解除后必须能重新接入并恢复正常判定。
        graph.SetFaultInjectionForTesting(false, false, false, false);

        Check(geo.SetDependencyGraph(&graph), "PC4 故障解除后几何表必须可以重新接入");
        Check(geo.HasDependencyAdmission(), "PC4 重新接入后必须取得寿命证明");
        Check(geo.ProbeUnloadAdmission(asset) == UnloadAdmission::Allowed,
              "PC4 重新接入且无依赖者时必须放行");

        Check(prim.SetDependencyGraph(&graph), "PC4 故障解除后图元表必须可以重新接入");
        Check(prim.HasDependencyAdmission(), "PC4 重新接入后图元表必须取得寿命证明");

        // 显式解绑回到接入前行为：不再要求准入，也不报告证明。
        Check(geo.SetDependencyGraph(nullptr), "PC4 显式解绑必须成功");
        Check(!geo.IsDependencyAdmissionRequired() && !geo.HasDependencyAdmission(),
              "PC4 解绑后不得仍要求准入证明");
    }

    // ── c43b：单条退休与消费者份额（无设备可验证的部分）────────────────────
    void TestRetirementQueueBasics()
    {
        hgl::scene::PrimitiveAssetRegistry registry;

        // 未注入份额注册表 ⇒ 发行一律 fail-closed（不声称有证据）。
        ResourceHolderShare<PrimitiveAssetTag> share;
        Check(!registry.AcquireShare(PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{1, 1}), share),
              "C43B 未接线份额时发行必须 fail-closed");
        Check(!share.IsValid(), "C43B 被拒的发行不得交付有效份额");
        Check(!registry.HasShares(PrimitiveHandle()), "C43B 无效身份不得报有份额");
        Check(0u == registry.ShareCount(PrimitiveHandle()), "C43B 无效身份计数必须为 0");

        // 无效身份一律拒绝受理；空簿泵动不得做任何事。
        Check(RetireAcceptStatus::RejectedInvalid == registry.RequestRelease(PrimitiveHandle()),
              "C43B 无效身份必须拒绝受理退休");
        Check(RetireAcceptStatus::RejectedInvalid ==
                  registry.RequestRelease(PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{2, 3})),
              "C43B 不可解析身份必须拒绝受理退休（不得留下永远无法执行的记录）");
        Check(0u == registry.PumpRetirement(), "C43B 空簿泵动必须无事发生");
        Check(0u == registry.PendingRetirementCount(), "C43B 空簿不得残留待退休记录");
        Check(0u == registry.DeferredEntryCount(), "C43B 空簿不得残留推迟条目");
        Check(!registry.IsClosing(PrimitiveHandle()), "C43B 无效身份不得报 closing");
    }

    // ── c43b：结构契约（借用扣留的条目必须连同依赖边保活）──────────────────
    void TestRetirementSourceContract()
    {
        AnsiString hdr, cpp, ctx_hdr, ctx_cpp;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h"), hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/assets/PrimitiveAssetRegistry.cpp"), cpp)
                && ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_cpp),
                   "C43B-C0 必须能读到图元注册表与上下文源码（cwd = 仓库根）"))
            return;

        // ① 份额注册表必须由上下文持有，并声明在资产表之前（逆序析构更晚）。
        Check(ctx_hdr.Contains("ResourceHolderRegistry<PrimitiveAssetTag> primitive_holders_;")
           && OrderedBefore(ctx_hdr,
                            "ResourceHolderRegistry<PrimitiveAssetTag> primitive_holders_;",
                            "PrimitiveAssetRegistry primitive_asset_registry_;"),
              "C43B-C1 上下文必须先声明图元份额注册表，再声明图元资产表");
        Check(ctx_cpp.Contains("primitive_asset_registry_.SetHolders(&primitive_holders_);"),
              "C43B-C2 上下文必须把份额注册表接进图元资产表");

        // ② 不得装最后归还钩子（归零不代表退休；退休由 RequestRelease 发起）。
        Check(!SegmentContains(hdr, "void SetHolders(", "bool HasShares(",
                              "SetLastReturnHook("),
              "C43B-C3 图元份额不得安装「归零即退休」的最后归还钩子");
        Check(SegmentContains(hdr, "bool AcquireShare(", "RetireAcceptStatus RequestRelease(",
                              "WithdrawPendingReturn(handle)"),
              "C43B-C4 发行必须先撤销无退休意图的待交接占位");

        // ③ 借用扣留的条目必须单独保活：槽表扣的是成员地址，不保活 Entry。
        Check(hdr.Contains("struct DeferredEntry")
           && hdr.Contains("ValueArray<DeferredEntry> deferred_entries_"),
              "C43B-C5 必须有推迟条目表（槽表不保活 Entry 本体）");

        // ④ 销毁顺序：先摘边、再销毁；延迟条目以**存活身份**的真实借用数判活，
        //    并经同一个结算入口收敛（c43c：绝不能用已失效句柄的 BorrowCountOf）。
        Check(SegmentContains(cpp, "PrimitiveAssetRegistry::DestroyEntry(",
                              "PrimitiveAssetRegistry::ReapDeferredEntries(",
                              "DetachEdge(entry);")
           && SegmentContains(cpp, "PrimitiveAssetRegistry::DestroyEntry(",
                              "PrimitiveAssetRegistry::ReapDeferredEntries(",
                              "delete entry;"),
              "C43B-C6 销毁入口必须先摘 primitive.geometry 出边、再销毁条目");
        Check(SegmentContains(cpp, "PrimitiveAssetRegistry::ReapDeferredEntries(",
                              "PrimitiveAssetRegistry::SettleEntry(",
                              "slot_map.BorrowCountOf(deferred.handle) != 0")
           && SegmentContains(cpp, "PrimitiveAssetRegistry::ReapDeferredEntries(",
                              "PrimitiveAssetRegistry::SettleEntry(",
                              "SettleEntry(deferred.entry, true)")
           && SegmentContains(cpp, "PrimitiveAssetRegistry::ReapDeferredEntries(",
                              "PrimitiveAssetRegistry::SettleEntry(",
                              "deferred.identity_dead"),
              "C43C-C7 延迟条目必须以存活身份的真实借用数判活，并经同一结算入口收敛");

        // ⑤ Clear 必须与单条退休同一口径（不得直接 delete 借用中的条目）。
        Check(SegmentContains(cpp, "void PrimitiveAssetRegistry::Clear()",
                              "}//namespace hgl::scene",
                              "SettleEntry(entry, true)")
           && !SegmentContains(cpp, "void PrimitiveAssetRegistry::Clear()",
                               "}//namespace hgl::scene",
                               "delete entry;"),
              "C43B-C8 Clear 必须走三态结算，不得直接 delete 条目");

        // ⑥ c43c：Clear 不得在有借用/份额时提前作废身份，且不得无脑清请求簿。
        Check(SegmentContains(cpp, "void PrimitiveAssetRegistry::Clear()",
                              "}//namespace hgl::scene",
                              "if (entries.IsEmpty() && deferred_entries_.IsEmpty())")
           && SegmentContains(cpp, "void PrimitiveAssetRegistry::Clear()",
                              "}//namespace hgl::scene",
                              "if (HasShares(entry->handle))")
           && SegmentContains(cpp, "void PrimitiveAssetRegistry::Clear()",
                              "}//namespace hgl::scene",
                              "invalidate_on_drain_ = true;"),
              "C43C-C8 Clear 必须先判份额/借用，身份作废推迟到收敛之后");
    }

    // ── C43C：延迟结算的判据陷阱（槽表级真实行为，不依赖设备）──────────────
    //
    // 旧实现用 `BorrowCountOf(deferred.handle)` 判「借用归零没有」：条目进入延迟表
    // 走的正是 `ReleaseSlot` 的 `DeferredUses`，该分支已让身份失效，而
    // `BorrowCountOf` 对失效身份**恒返回 0**。本用例把这条底层事实钉成行为：
    // 谁若再把「失效句柄 + BorrowCountOf」当作判活依据，就会在这里看到自相矛盾。
    void TestBorrowIdentityInvalidationTrap()
    {
        using SlotMap = hgl::scene::PrimitiveAssetRegistry::HandleSlotMap;
        using PrimitiveBorrow = hgl::scene::PrimitiveAssetRegistry::PrimitiveBorrow;

        SlotMap slots;
        if (!Check(BindPrimitiveSlots(slots), "C43C-T1 建域必须成功"))
            return;

        hgl::scene::PrimitiveAsset payload;
        const PrimitiveHandle handle = slots.Acquire(&payload);

        if (!Check(handle.IsValid(), "C43C-T1 入表必须给出有效句柄"))
            return;

        PrimitiveBorrow borrow = PrimitiveBorrow::Borrow(slots, handle);

        if (!Check(borrow.IsValid() && borrow.Get() == &payload, "C43C-T1 借用必须成功"))
            return;

        Check(1u == slots.BorrowCountOf(handle), "C43C-T1 存活身份的借用数必须可查");

        hgl::scene::PrimitiveAsset *handed = nullptr;
        Check(slots.ReleaseSlot(handle, handed) == SlotMap::ReleaseResult::DeferredUses,
              "C43C-T1 有借用时释放必须推迟");
        Check(handed == nullptr, "C43C-T1 推迟释放不得交出载荷");
        Check(0u == slots.BorrowCountOf(handle),
              "C43C-T1 失效身份的 BorrowCountOf 恒为 0（旧判据的根因，必须在此可见）");
        Check(borrow.Get() == &payload, "C43C-T1 推迟期借用载荷必须仍可读");

        borrow.Reset();

        ValueArray<hgl::scene::PrimitiveAsset *> handed_back;
        slots.TakePendingReleased(handed_back);
        Check(handed_back.GetCount() == 1 && handed_back[0] == &payload,
              "C43C-T1 借用归还后载荷必须交回一次（实际凭据，而非计数推断）");
    }

    // ── R31：执行适配器的份额生命周期（无需设备）────────────────────────────
    void TestGeometryBindingAdapterLifecycle()
    {
        using PrimitiveTag = hgl::PrimitiveAssetTag;
        using HolderRegistry = hgl::ResourceHolderRegistry<PrimitiveTag>;
        using AdapterAccess = hgl::ecs::GeometryBindingAdapterTestAccess;

        HolderRegistry holders;
        hgl::scene::PrimitiveAssetRegistry registry;
        registry.SetHolders(&holders);

        const PrimitiveHandle first = PrimitiveAssetRegistryTestAccess::RegisterDefault(registry);
        const PrimitiveHandle second = PrimitiveAssetRegistryTestAccess::RegisterDefault(registry);
        if (!Check(first.IsValid() && second.IsValid() && first != second,
                   "R31 注册两条真实图元句柄必须成功且身份不同"))
            return;

        GeometryBindingAdapter adapter;
        AdapterAccess::SetRegistry(adapter, &registry);

        const EntityID entity_a(1);
        const EntityID entity_b(2);

        Check(adapter.BindRegistry(entity_a, first) == first
           && adapter.HasShare(entity_a, first)
           && adapter.GetBindingCount() == 1
           && holders.LiveShareCount() == 1,
              "R31 绑定注册表句柄必须建立一个份额");

        hgl::scene::PrimitiveAsset inline_asset;
        {
            const auto inline_view = adapter.Borrow(EntityID(3), PrimitiveHandle(), &inline_asset);
            Check(inline_view.Get() == &inline_asset
               && holders.LiveShareCount() == 1,
                  "R31 内联绑定不得获取注册表份额且载荷保持不变");
        }

        Check(adapter.BindRegistry(entity_a, second) == second
           && adapter.HasShare(entity_a, second)
           && !adapter.HasShare(entity_a, first)
           && adapter.GetBindingCount() == 1
           && holders.LiveShareCount() == 1,
              "R31 切换句柄必须归还旧份额一次并只保留新份额");

        {
            const auto stale_view = adapter.Borrow(entity_a, first, nullptr);
            Check(stale_view.Get() == nullptr,
                  "R31 切换后的旧句柄借用必须失败");
        }

        {
            const auto view = adapter.Borrow(entity_a, second, nullptr);
            Check(view.Get() == registry.Resolve(second),
                  "R31 当前份额持有者必须能取得有效借用视图");
        }

        Check(adapter.BindRegistry(entity_b, first) == first
           && holders.LiveShareCount() == 2,
              "R31 多实体绑定须各自持有独立份额");

        Check(adapter.BindRegistry(entity_a, PrimitiveHandle()) == PrimitiveHandle()
           && !adapter.HasBinding(entity_a)
           && holders.LiveShareCount() == 1,
              "R31 解绑必须归还份额并清空绑定");

        adapter.ReleaseBinding(entity_b, false);
        adapter.ReleaseBinding(entity_b, false);
        Check(!adapter.HasBinding(entity_b)
           && adapter.GetBindingCount() == 0
           && holders.LiveShareCount() == 0,
              "R31 实体销毁/组件摘除重复释放必须幂等且只归还一次");

        const EntityID retired_entity(4);
        Check(adapter.BindRegistry(retired_entity, first) == first
           && holders.LiveShareCount() == 1,
              "R31 退休前绑定必须持份额");

        Check(registry.RequestRelease(first) == RetireAcceptStatus::Accepted,
              "R31 持有份额时退休请求必须被受理");
        Check(registry.PumpRetirement() == 0,
              "R31 仍有份额时条目必须推迟回收");

        Check(adapter.BindRegistry(retired_entity, first) == PrimitiveHandle()
           && !adapter.HasBinding(retired_entity)
           && holders.LiveShareCount() == 0,
              "R31 已受理退休的旧句柄不得重新绑定且旧份额须归还");

        Check(registry.PumpRetirement() == 1
           && registry.Resolve(first) == nullptr,
              "R31 份额归零后旧代条目必须被回收");

        const PrimitiveHandle next_generation = PrimitiveAssetRegistryTestAccess::RegisterDefault(registry);
        Check(next_generation.IsValid() && next_generation != first,
              "R31 换代必须产生新的有效句柄");
        Check(next_generation.Index() == first.Index()
           && next_generation.Generation() != first.Generation(),
              "R31 测试须覆盖同槽换代");

        Check(adapter.BindRegistry(retired_entity, first) == PrimitiveHandle()
           && !adapter.HasBinding(retired_entity)
           && adapter.Borrow(retired_entity, first, nullptr).Get() == nullptr,
              "R31 换代后旧句柄绑定与借用必须均被拒绝");

        Check(adapter.BindRegistry(retired_entity, next_generation) == next_generation
           && adapter.Borrow(retired_entity, next_generation, nullptr).Get()
              == registry.Resolve(next_generation),
              "R31 换代后新句柄必须可绑定和借用");

        adapter.Clear();
        Check(adapter.GetBindingCount() == 0 && holders.LiveShareCount() == 0,
              "R31 Clear 必须归还全部适配器份额");
    }

    // ── R33：单向内联/注册表适配（无需设备）────────────────────────────────
    void TestR33InlineAndRegistryBinding()
    {
        using HolderRegistry = hgl::ResourceHolderRegistry<hgl::PrimitiveAssetTag>;
        using AdapterAccess = hgl::ecs::GeometryBindingAdapterTestAccess;

        HolderRegistry holders;
        hgl::scene::PrimitiveAssetRegistry registry;
        registry.SetHolders(&holders);
        const PrimitiveHandle handle = PrimitiveAssetRegistryTestAccess::RegisterDefault(registry);
        const hgl::scene::PrimitiveAsset *registered = registry.Resolve(handle);
        if (!Check(handle.IsValid() && registered != nullptr,
                   "R33 测试注册表必须解析出真实注册资产"))
            return;

        GeometryBindingAdapter adapter;
        AdapterAccess::SetRegistry(adapter, &registry);
        hgl::scene::PrimitiveAsset foreign;
        Check(adapter.ResolveHandle(registered) == handle
           && !adapter.ResolveHandle(&foreign).IsValid()
           && !adapter.ResolveHandle(nullptr).IsValid(),
              "R33 仅注册表资产可升级为句柄，表外/空指针保持内联");

        const EntityID entity_id(31);
        Check(adapter.BindRegistry(entity_id, handle) == handle
           && holders.LiveShareCount() == 1,
              "R33 注册表来源绑定必须取得跨帧份额");
        adapter.BindInline(entity_id, &foreign);
        Check(!adapter.HasBinding(entity_id)
           && holders.LiveShareCount() == 0,
              "R33 切换到内联来源必须归还旧注册表份额且不销毁调用方对象");

        {
            ECSContext world("R33InlineOwner");
            Entity *entity = world.CreateEntity<hgl::ecs::Entity>("inline");
            GeometryData *data = entity ? world.GetOrCreateGeometryData(entity) : nullptr;
            if (!Check(data != nullptr, "R33 世界必须创建 GeometryData"))
                return;

            hgl::scene::PrimitiveAsset first;
            hgl::scene::PrimitiveAsset second;
            data->SetPrimitiveAsset(&first);
            Check(!data->GetPrimitiveHandle().IsValid()
               && data->BorrowPrimitiveAsset().Get() == &first,
                  "R33 表外来源必须保持调用方自持内联借用");

            const uint64_t rev_before =
                world.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(
                    TopologyChange::GeometryBinding);
            data->SetPrimitiveAsset(&first);
            const uint64_t rev_same =
                world.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(
                    TopologyChange::GeometryBinding);
            data->SetPrimitiveAsset(&second);
            const uint64_t rev_changed =
                world.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(
                    TopologyChange::GeometryBinding);
            Check(rev_same == rev_before && rev_changed == rev_before + 1,
                  "R33 内联同指针去重不得造假重建，换指针只记一次拓扑变化");

            data->SetPrimitiveAsset(nullptr);
            Check(data->BorrowPrimitiveAsset().Get() == nullptr
               && !data->GetPrimitiveHandle().IsValid()
               && first.GetPrimitiveType() == second.GetPrimitiveType(),
                  "R33 空值解绑必须清空借用且不销毁调用方自持对象");
        }
    }

    // ── R34：生产收集扫描只输出身份候选，裸指针只在执行循环解析 ────────────
    void TestR34CandidateIdentityContract()
    {
        AnsiString internal_src, system_src, header_src;
        if (!Check(ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollectInternal.cpp"), internal_src)
                && ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"), system_src)
                && ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/collect/RenderCollectSystem.h"), header_src),
                   "R34 RenderCollect source files must be readable from repository root"))
            return;

        Check(ContainsToken(internal_src, "ExtractPassCandidates(inputs, result)")
           && ContainsToken(internal_src, "candidates.Add(result.candidates[i])")
           && ContainsToken(system_src, "CollectPrimitiveCandidates(world, primitives)")
           && ContainsToken(system_src, "world->GetEntity(candidate.entity_id)")
           && !ContainsToken(system_src, "ValueArray<Entity *> primitives")
           && !ContainsToken(header_src, "ValueArray<Entity *> failed_template_preparations")
           && ContainsToken(header_src, "ValueArray<EntityID> failed_template_preparations"),
              "R34 production scan must emit read-only identities and resolve entity pointers only in execution");
    }

    // ── C45B：释放失败责任可跨析构移交（结构契约 + 编译期返回类型）──────────
    void TestReleaseResponsibilityContract()
    {
        using hgl::ecs::StaticMeshModelInstance;
        using hgl::world::LevelInstance;

        static_assert(std::is_same_v<decltype(std::declval<StaticMeshModelInstance &>().Release()), bool>,
                      "C45B 实例 Release 必须报告「是否真的释放完成」");
        static_assert(std::is_same_v<decltype(std::declval<LevelInstance &>().Release()), bool>,
                      "C45B 关卡实例 Release 必须报告「是否真的释放完成」");

        AnsiString instance_src, level_src, level_hdr, manager_src;

        if (!Check(ReadSource(OS_TEXT("src/ecs/support/assembly/StaticMeshModelInstance.cpp"), instance_src)
                && ReadSource(OS_TEXT("src/WorldAssembly/asset/LevelLoader.cpp"), level_src)
                && ReadSource(OS_TEXT("inc/hgl/world/assembly/LevelLoader.h"), level_hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/assets/ModelTemplateManager.cpp"), manager_src),
                   "C45B 相关源文件必须可读（cwd = 仓库根）"))
            return;

        // 析构期无重试机会 ⇒ 必须把模板退休移交管理侧，而不是带着登记一起消失。
        Check(SegmentContains(instance_src, "StaticMeshModelInstance::~StaticMeshModelInstance()",
                              "bool StaticMeshModelInstance::Release(",
                              "Release(false, true)")
           && SegmentContains(instance_src, "bool StaticMeshModelInstance::Release(",
                              "bool StaticMeshModelInstance::InstantiateSkeleton(",
                              "HandoffRetireOnOwnerLoss("),
              "C45B 析构期模板退休失败必须移交管理侧");

        Check(SegmentContains(manager_src, "ModelTemplateManager::HandoffRetireOnOwnerLoss(",
                              "ModelTemplateManager::SetModelTemplateProxies(", "HandoffModelTemplateRetire(")
           && SegmentContains(manager_src, "ModelTemplateManager::HandoffRetireOnOwnerLoss(",
                              "ModelTemplateManager::SetModelTemplateProxies(", "ModelTemplateHasShares("),
              "C45B 移交入口必须登记待续退休，并拒绝替仍持份额的消费者决定退休");

        // 关卡实例：未完成时不得清空 nodes（那等于把责任凭据一起丢掉）。
        Check(SegmentContains(level_src, "bool LevelInstance::Release()",
                              "bool LevelLoader::Instantiate(", "if (!complete)")
           && SegmentContains(level_src, "bool LevelInstance::Release()",
                              "bool LevelLoader::Instantiate(", "return false;")
           && OrderedBefore(level_src, "if (!complete)", "nodes.Clear();"),
              "C45B 关卡实例必须保留未完成节点并可重试");
        Check(level_src.Contains("bool entity_released = false;")
           && level_src.Contains("bool geometry_released = false;"),
              "C45B 关卡节点必须逐项记录释放进度（幂等重试）");
        Check(level_hdr.Contains("bool Release();"),
              "C45B 关卡实例 Release 必须返回是否结清");
        Check(!level_hdr.Contains("RuntimeNode")
           && !level_hdr.Contains("RuntimeMaterial"),
              "C45B 关卡实例内部节点/材质实现不得暴露在公开头");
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
    TestWrongDomainRejected();
    TestGeometryUnloadCensusBlocksDependents();
    TestUnloadAdmissionRejectsEqualCountSwap();
    TestRegistrationWiresDependencyAtomically();
    TestGeometryHandleCarry();
    TestSafeGeometryGate();
    TestDependencyWireSourceContract();
    TestPrimitiveBorrowLease();
    TestPrimitiveAssetViewSemantics();
    TestConsumerBorrowSourceContract();
    TestGeometryObservationRetired();
    TestVariantSelfOwnership();
    TestVariantOwnershipSourceContract();
    TestInlineCallerBindingContract();
    TestDependencyBindFailureIsReported();
    TestRetirementQueueBasics();
    TestRetirementSourceContract();
    TestBorrowIdentityInvalidationTrap();
    TestGeometryBindingAdapterLifecycle();
    TestR33InlineAndRegistryBinding();
    TestR34CandidateIdentityContract();
    TestReleaseResponsibilityContract();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestPrimitiveHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestPrimitiveHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
