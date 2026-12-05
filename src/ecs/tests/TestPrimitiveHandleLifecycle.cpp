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

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/graph/asset/GeometryAssetRegistry.h>
#include <hgl/graph/asset/PrimitiveAssetRegistry.h>
#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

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

    static_assert(std::is_same_v<decltype(((const hgl::graph::PrimitiveAsset *)nullptr)->GetGeometryHandle()),
                                 GeometryHandle>,
                  "PC4B PrimitiveAsset 携带的几何身份必须是代际句柄（不是裸指针）");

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
    bool BindPrimitiveSlots(hgl::graph::PrimitiveAssetRegistry::HandleSlotMap &slots)
    {
        return slots.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Primitive)));
    }

    // ── 层 1：有图元依赖者时几何退休必须被拒，且不留下任何半移交状态 ────────
    void TestGeometryUnloadCensusBlocksDependents()
    {
        ResourceDependencyGraph graph;

        hgl::graph::GeometryAssetRegistry registry;
        registry.OpenGeometryUnloadGate();
        registry.SetDependencyGraph(&graph);
        Check(registry.GetDependencyGraph() == &graph, "PC3 几何表必须持有接线后的依赖图");

        hgl::graph::GeometryAsset *asset = new hgl::graph::GeometryAsset(&registry, nullptr, nullptr);

        if (!Check(registry.RegisterOwnedAsset(asset), "PC3 无设备入表必须成功"))
            return;

        const GeometryHandle geo_handle = registry.HandleOf(asset);
        Check(geo_handle.IsValid(), "PC3 入表几何必须拿到有效身份");

        const ResourceRef geo_ref = ResourceRef::Of(geo_handle);

        Check(registry.ProbeUnloadAdmission(asset) == UnloadAdmission::Allowed,
              "PC3 没有依赖者时必须放行（普查不得凭空拒绝）");

        hgl::graph::PrimitiveAsset prim;
        hgl::graph::PrimitiveAssetRegistry::HandleSlotMap slots;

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

        hgl::graph::GeometryAssetRegistry registry;
        registry.OpenGeometryUnloadGate();
        registry.SetDependencyGraph(&graph);

        hgl::graph::GeometryAsset *asset = new hgl::graph::GeometryAsset(&registry, nullptr, nullptr);

        if (!Check(registry.RegisterOwnedAsset(asset), "PC3 等量替换用例入表必须成功"))
            return;

        const ResourceRef geo_ref = ResourceRef::Of(registry.HandleOf(asset));

        hgl::graph::PrimitiveAsset first, second;
        hgl::graph::PrimitiveAssetRegistry::HandleSlotMap slots;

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

        hgl::graph::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        geo.SetDependencyGraph(&graph);

        hgl::graph::GeometryAsset *asset = new hgl::graph::GeometryAsset(&geo, nullptr, nullptr);

        if (!Check(geo.RegisterOwnedAsset(asset), "PC3 原子登记用例入表必须成功"))
            return;

        const GeometryHandle geo_handle = geo.HandleOf(asset);
        const ResourceRef    geo_ref    = ResourceRef::Of(geo_handle);

        hgl::graph::PrimitiveAsset prim;
        hgl::graph::PrimitiveAssetRegistry::HandleSlotMap slots;

        if (!Check(BindPrimitiveSlots(slots), "PC3 原子登记用例建域必须成功"))
            return;

        ResourceDependencySpec spec;
        spec.dependency = geo_ref;
        spec.reason     = "primitive.geometry";

        // 与 PrimitiveAssetRegistry::RegisterEntry 完全同一调用形态
        ResourceRegistryTransaction<PrimitiveAssetTag, hgl::graph::PrimitiveAsset> tx;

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

        hgl::graph::PrimitiveAsset orphan;
        ResourceRegistryTransaction<PrimitiveAssetTag, hgl::graph::PrimitiveAsset> bad;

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

        hgl::graph::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        geo.SetDependencyGraph(&graph);

        hgl::graph::GeometryAsset *asset = new hgl::graph::GeometryAsset(&geo, nullptr, nullptr);

        if (!Check(geo.RegisterOwnedAsset(asset), "PC4B 用例入表必须成功"))
            return;

        const GeometryHandle geo_handle = geo.HandleOf(asset);

        hgl::graph::mtl::MaterialRecipe recipe;
        hgl::graph::PrimitiveVariant variant{};
        variant.material_recipe = &recipe;

        // 1) 5 参构造对**入表**资产经既有 GetRegistry() 观察面回填身份
        hgl::graph::PrimitiveAsset prim(asset->GetGeometry(), asset, &variant, 1);

        Check(prim.GetGeometryHandle().IsValid(), "PC4B 入表资产的构造必须携带有效几何身份");
        Check(prim.GetGeometryHandle() == geo_handle, "PC4B 携带的身份必须与表内权威身份同源");

        // 2) 拷贝 / 移动按值语义传递身份
        hgl::graph::PrimitiveAsset copy(prim);
        Check(copy.GetGeometryHandle() == geo_handle, "PC4B 拷贝必须携带同一几何身份");

        hgl::graph::PrimitiveAsset moved(std::move(prim));
        Check(moved.GetGeometryHandle() == geo_handle, "PC4B 移动必须携带同一几何身份");
        Check(!prim.GetGeometryHandle().IsValid(), "PC4B 移动后源对象身份必须清空");

        // 3) 同步手工来源（default / recipe 构造）没有几何身份 —— 行为不变
        hgl::graph::PrimitiveAsset manual;
        Check(!manual.GetGeometryHandle().IsValid(), "PC4B 默认构造不得凭空产生几何身份");

        hgl::graph::PrimitiveAsset recipe_asset(nullptr, &recipe);
        Check(!recipe_asset.GetGeometryHandle().IsValid(), "PC4B recipe 构造不得产生几何身份");

        // 4) 未入表（栈上）资产 ⇒ registry 为空 ⇒ 句柄无效，行为与改造前一致
        hgl::graph::GeometryAsset stack_asset(nullptr, nullptr, nullptr);
        hgl::graph::PrimitiveAsset stack_prim(nullptr, &stack_asset, &variant, 1);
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

        if (!ReadSource(OS_TEXT("src/SceneGraph/asset/PrimitiveAssetRegistry.cpp"), prim_src)
            || !ReadSource(OS_TEXT("inc/hgl/graph/asset/PrimitiveAsset.h"), asset_hdr))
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

        hgl::graph::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        geo.SetDependencyGraph(&graph);

        hgl::graph::GeometryAsset *asset = new hgl::graph::GeometryAsset(&geo, nullptr, nullptr);
        if (!Check(geo.RegisterOwnedAsset(asset), "PC4C 用例入表必须成功"))
            return;

        // 发布一份无设备几何 ⇒ Resident（析构走 NothingToRelease，不碰 GPU）。
        hgl::graph::Geometry *geo_obj = new hgl::graph::Geometry(AnsiString("PC4C/Ready"), nullptr);
        if (!Check(asset->CommitAsyncGeometry(geo_obj) == hgl::graph::GeometryCommit::Committed,
                   "PC4C 无设备几何提交必须成功"))
            return;
        Check(asset->IsReady(), "PC4C 提交后几何资产必须就绪");

        const GeometryHandle handle = geo.HandleOf(asset);

        hgl::graph::mtl::MaterialRecipe recipe;
        hgl::graph::PrimitiveVariant variant{};
        variant.material_recipe = &recipe;
        hgl::graph::PrimitiveAsset prim(asset->GetGeometry(), asset, &variant, 1);
        Check(prim.GetGeometryHandle() == handle, "PC4C 图元必须携带表内权威几何身份");
        Check(prim.GetGeometry() != nullptr, "PC4C 就绪图元的裸几何观察面非空（对照用）");

        // 1) 借用成功且载荷就绪 ⇒ 放行
        Check(hgl::graph::IsPrimitiveGeometryReady(prim, &geo),
              "PC4C 借用成功且就绪必须放行");

        // 2) 无注册表上下文 ⇒ fail-closed（即便裸观察面非空、载荷本身就绪）
        Check(!hgl::graph::IsPrimitiveGeometryReady(prim, nullptr),
              "PC4C 有效身份但无注册表必须 fail-closed，不得回退裸指针");

        // 3) 借用是作用域内的：上面两次调用归还后，退休必须可立即推进（无残留租约）
        Check(geo.BeginRetire(asset, "test.pc4c.gate"),
              "PC4C 借用归还后退休必须可立即推进");
        Check(!geo.IsGeometryHandleAlive(handle), "PC4C 退休后权威身份必须失效");

        // 4) 退休后借用失败 ⇒ fail-closed。prim 仍携带（已失效的）身份与非空裸观察面，
        //    门禁只经句柄借用判活，绝不回退解引用可能已退休的观察指针。
        Check(!hgl::graph::IsPrimitiveGeometryReady(prim, &geo),
              "PC4C 退休后借用失败必须 fail-closed（不回退裸几何指针）");
        Check(!hgl::graph::IsPrimitiveGeometryReady(prim, nullptr),
              "PC4C 退休后无注册表同样 fail-closed");

        // 5) 同步手工来源（无几何身份）行为不变：沿用 IsGeometryReady。
        hgl::graph::Geometry inline_geo(AnsiString("PC4C/Inline"), nullptr);
        hgl::graph::PrimitiveAsset inline_prim(&inline_geo, &recipe);
        Check(!inline_prim.GetGeometryHandle().IsValid(), "PC4C 内联来源不得产生几何身份");
        Check(hgl::graph::IsPrimitiveGeometryReady(inline_prim, &geo) == inline_prim.IsGeometryReady(),
              "PC4C 内联来源门禁必须与 IsGeometryReady 一致（有几何即就绪）");
        Check(hgl::graph::IsPrimitiveGeometryReady(inline_prim, nullptr),
              "PC4C 内联就绪来源无注册表也放行（合法同步来源，非 fail-closed 对象）");

        hgl::graph::PrimitiveAsset empty_prim;
        Check(!hgl::graph::IsPrimitiveGeometryReady(empty_prim, &geo),
              "PC4C 空占位（无几何无身份）必须不就绪");

        // 6) 未入表栈资产（身份无效）⇒ 过渡观察路径，行为与改造前一致。
        hgl::graph::GeometryAsset stack_asset(nullptr, nullptr, nullptr);
        hgl::graph::PrimitiveAsset stack_prim(nullptr, &stack_asset, &variant, 1);
        Check(!stack_prim.GetGeometryHandle().IsValid(), "PC4C 栈资产不得产生几何身份");
        Check(hgl::graph::IsPrimitiveGeometryReady(stack_prim, &geo) == stack_prim.IsGeometryReady(),
              "PC4C 栈资产门禁必须沿用 IsGeometryReady（过渡观察）");

        // 7) 源码契约：门禁 helper 存在且经借用解析，消费门禁已接入。
        AnsiString asset_hdr, prim_state, smi, mss;
        if (!ReadSource(OS_TEXT("inc/hgl/graph/asset/PrimitiveAsset.h"), asset_hdr)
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
        Check(ContainsToken(prim_state, "graph::IsPrimitiveGeometryReady"),
              "PC4C PrimitiveState 门禁必须接入安全解析");
        Check(ContainsToken(smi, "graph::IsPrimitiveGeometryReady"),
              "PC4C StaticMeshModelInstance 门禁必须接入安全解析");
        Check(ContainsToken(mss, "graph::IsPrimitiveGeometryReady"),
              "PC4C ModelStreamingSystem 门禁必须接入安全解析");
    }

    // ── 层 3：接线与顺序的源码契约（只有接上真宿主才能观察的部分）────────────
    void TestDependencyWireSourceContract()
    {
        AnsiString prim_src, prim_hdr, geo_src, geo_hdr, ctx_src, ctx_hdr;

        if (!ReadSource(OS_TEXT("src/SceneGraph/asset/PrimitiveAssetRegistry.cpp"), prim_src)
            || !ReadSource(OS_TEXT("inc/hgl/graph/asset/PrimitiveAssetRegistry.h"), prim_hdr)
            || !ReadSource(OS_TEXT("src/SceneGraph/asset/GeometryAssetRegistry.cpp"), geo_src)
            || !ReadSource(OS_TEXT("inc/hgl/graph/asset/GeometryAssetRegistry.h"), geo_hdr)
            || !ReadSource(OS_TEXT("src/SceneGraph/render/GraphicsContext.cpp"), ctx_src)
            || !ReadSource(OS_TEXT("inc/hgl/graph/core/GraphicsContext.h"), ctx_hdr))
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
        Check(ContainsToken(geo_hdr, "void SetDependencyGraph(ResourceDependencyGraph *graph)"),
              "PC3 几何表必须暴露依赖图接线入口");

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
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPrimitiveHandleLifecycle"));

    TestInlineAssetPath();
    TestHandleWithoutRegistryFailsClosed();
    TestRegistryHandleMechanics();
    TestRegistryDomainAdmittedClose();
    TestRegistryDomainCloseRefusesOccupancy();
    TestGeometryUnloadCensusBlocksDependents();
    TestUnloadAdmissionRejectsEqualCountSwap();
    TestRegistrationWiresDependencyAtomically();
    TestGeometryHandleCarry();
    TestSafeGeometryGate();
    TestDependencyWireSourceContract();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestPrimitiveHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestPrimitiveHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
