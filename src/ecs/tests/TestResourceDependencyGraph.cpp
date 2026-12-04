// TestResourceDependencyGraph.cpp —— R2-2：持久依赖边、反向索引与成环拒绝
//
// 背景：卸载闸门需要回答「这个资源还有谁在用」。只有正向边（A 依赖 B）不够，
// 还必须能反查（B 被谁依赖），否则卸载被拒时调用方拿不到任何可推进的信息。
//
// 契约：
//   P1 登记/移除边并维护计数；
//   P2 多个依赖者分别计数，反向索引按登记顺序给出；
//   P3 自环拒绝；
//   P4 直接成环（A→B 后 B→A）拒绝；
//   P5 间接成环（A→B→C 后 C→A）拒绝；
//   P6 重复登记同一对端点幂等，不重复计数；
//   P7 端点域已关闭时拒绝（不得把依赖挂到已消亡的 owner 上）；
//   P8 RemoveAllAsDependent 只摘出边，不动入边；
//   P9 Close 丢弃全部边并拒绝后续登记；
//   P10 结构无效的句柄拒绝，且不消耗任何边。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceDependencyGraph`，退出码 0 = 全部通过。

#include <hgl/core/ResourceDependencyGraph.h>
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
            GLogError(u8"TestResourceDependencyGraph 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 造一个属于存活域的句柄（依赖图只校验域是否 Alive，不关心载荷）。
    template<typename Tag>
    ResourceHandle<Tag> MakeLiveHandle(const uint32 index)
    {
        const uint64 domain = GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKindOf<Tag>::value));
        return ResourceHandle<Tag>::Make(domain,
            typename ResourceHandle<Tag>::SlotRef{index, 1u});
    }

    // ── P1：基本登记与移除 ───────────────────────────────────────────────
    void TestAddRemove()
    {
        ResourceDependencyGraph graph;

        const auto template_h = MakeLiveHandle<ModelTemplateTag>(1);
        const auto geometry_h = MakeLiveHandle<GeometryAssetTag>(1);

        const ResourceRef tpl = ResourceRef::Of(template_h);
        const ResourceRef geo = ResourceRef::Of(geometry_h);

        Check(graph.Add(tpl, geo, "template->geometry"), "P1 登记依赖必须成功");
        Check(graph.GetStats().edge_count == 1, "P1 边数必须为 1");
        Check(graph.HasDependents(geo), "P1 几何必须报告仍有依赖者");
        Check(!graph.HasDependents(tpl), "P1 模板没有入边，不得报告有依赖者");
        Check(graph.DependencyCount(tpl) == 1, "P1 模板的出边数必须为 1");
        Check(graph.DependentCount(geo) == 1, "P1 几何的依赖者数必须为 1");

        Check(graph.Remove(tpl, geo), "P1 移除必须成功");
        Check(graph.GetStats().edge_count == 0, "P1 移除后边数必须为 0");
        Check(!graph.HasDependents(geo), "P1 移除后不得再报告依赖者");

        Check(!graph.Remove(tpl, geo), "P1 重复移除必须返回 false");
        Check(graph.GetStats().total_removed == 1, "P1 移除计数不得重复累加");
    }

    // ── P2：多依赖者与反向索引 ───────────────────────────────────────────
    void TestMultipleDependents()
    {
        ResourceDependencyGraph graph;

        const auto geometry_h = MakeLiveHandle<GeometryAssetTag>(7);
        const ResourceRef geo = ResourceRef::Of(geometry_h);

        const auto tpl1 = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const auto tpl2 = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(2));
        const auto tpl3 = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(3));

        Check(graph.Add(tpl1, geo), "P2 第一条边必须成功");
        Check(graph.Add(tpl2, geo), "P2 第二条边必须成功");
        Check(graph.Add(tpl3, geo), "P2 第三条边必须成功");

        Check(graph.DependentCount(geo) == 3, "P2 依赖者数必须为 3");

        ValueArray<ResourceRef> dependents;
        const int listed = graph.ListDependents(geo, dependents);

        Check(listed == 3, "P2 反向索引必须列出 3 个依赖者");
        Check(dependents.GetCount() == 3, "P2 输出数组必须收到 3 项");
        Check(dependents[0] == tpl1, "P2 必须按登记顺序给出（第 1 个）");
        Check(dependents[1] == tpl2, "P2 必须按登记顺序给出（第 2 个）");
        Check(dependents[2] == tpl3, "P2 必须按登记顺序给出（第 3 个）");
    }

    // ── P3：自环 ─────────────────────────────────────────────────────────
    void TestSelfEdgeRejected()
    {
        ResourceDependencyGraph graph;

        const auto geometry_h = MakeLiveHandle<GeometryAssetTag>(1);
        const ResourceRef geo = ResourceRef::Of(geometry_h);

        Check(!graph.Add(geo, geo), "P3 自环必须拒绝");
        Check(graph.GetStats().rejected_self == 1, "P3 自环必须计数");
        Check(graph.GetStats().edge_count == 0, "P3 自环不得留下边");
    }

    // ── P4：直接成环 ─────────────────────────────────────────────────────
    void TestDirectCycleRejected()
    {
        ResourceDependencyGraph graph;

        const auto a = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const auto b = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(2));

        Check(graph.Add(a, b), "P4 前置：A→B 必须成功");
        Check(!graph.Add(b, a), "P4 B→A 必须拒绝（直接成环）");
        Check(graph.GetStats().rejected_cycle == 1, "P4 成环必须计数");
        Check(graph.GetStats().edge_count == 1, "P4 成环不得留下第二条边");
    }

    // ── P5：间接成环 ─────────────────────────────────────────────────────
    void TestIndirectCycleRejected()
    {
        ResourceDependencyGraph graph;

        const auto a = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const auto b = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(2));
        const auto c = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(3));

        Check(graph.Add(a, b), "P5 前置：A→B 必须成功");
        Check(graph.Add(b, c), "P5 前置：B→C 必须成功");
        Check(!graph.Add(c, a), "P5 C→A 必须拒绝（A→B→C→A）");
        Check(graph.GetStats().rejected_cycle == 1, "P5 间接成环必须计数");
        Check(graph.GetStats().edge_count == 2, "P5 不得留下成环的第三条边");

        // 非环的边仍然可以加。
        const auto d = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(4));
        Check(graph.Add(c, d), "P5 不成环的边必须仍然可以登记");
    }

    // ── P6：重复登记幂等 ─────────────────────────────────────────────────
    void TestDuplicateIsIdempotent()
    {
        ResourceDependencyGraph graph;

        const auto a = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const auto b = ResourceRef::Of(MakeLiveHandle<GeometryAssetTag>(1));

        Check(graph.Add(a, b), "P6 首次登记必须成功");
        Check(graph.Add(a, b), "P6 重复登记必须幂等成功");
        Check(graph.GetStats().edge_count == 1, "P6 重复登记不得产生第二条边");
        Check(graph.DependentCount(b) == 1, "P6 依赖者数不得翻倍");
    }

    // ── P7：端点域已关闭 ─────────────────────────────────────────────────
    void TestDeadDomainRejected()
    {
        ResourceDependencyGraph graph;

        // 手工分配一个域再关闭它：模拟 owner 已销毁但句柄仍在别处。
        const uint64 dead_domain =
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));

        const auto dead_geo = GeometryHandle::Make(dead_domain, GeometryHandle::SlotRef{1, 1});
        const auto live_tpl = MakeLiveHandle<ModelTemplateTag>(1);

        Check(GetResourceDomainRegistry().BeginClose(dead_domain),
              "P7 前置：必须可关闭域");
        Check(GetResourceDomainRegistry().MarkClosed(dead_domain),
              "P7 前置：必须可标记 Closed");

        Check(!graph.Add(ResourceRef::Of(live_tpl), ResourceRef::Of(dead_geo)),
              "P7 不得把依赖挂到已消亡的 owner 上");
        Check(graph.GetStats().rejected_dead == 1, "P7 必须计入 rejected_dead");
        Check(graph.GetStats().edge_count == 0, "P7 不得留下边");

        // 依赖方已死同样拒绝。
        Check(!graph.Add(ResourceRef::Of(dead_geo), ResourceRef::Of(live_tpl)),
              "P7 依赖方已消亡同样必须拒绝");
    }

    // ── P8：RemoveAllAsDependent 只摘出边 ────────────────────────────────
    void TestRemoveAllAsDependent()
    {
        ResourceDependencyGraph graph;

        const auto a = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const auto b = ResourceRef::Of(MakeLiveHandle<GeometryAssetTag>(1));
        const auto c = ResourceRef::Of(MakeLiveHandle<MaterialRecipeTag>(1));

        Check(graph.Add(a, b), "P8 前置：A→B");
        Check(graph.Add(a, c), "P8 前置：A→C");
        Check(graph.Add(b, c), "P8 前置：B→C");

        Check(graph.RemoveAllAsDependent(a) == 2, "P8 必须摘掉 A 的 2 条出边");
        Check(graph.GetStats().edge_count == 1, "P8 只能剩 B→C");
        Check(graph.HasDependents(c), "P8 C 仍被 B 依赖（入边不得被一起摘掉）");
        Check(!graph.HasDependents(b), "P8 B 不再被 A 依赖");
    }

    // ── P9：Close 丢弃全部边并拒绝登记 ───────────────────────────────────
    void TestCloseRejectsFurtherEdges()
    {
        ResourceDependencyGraph graph;

        const auto a = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const auto b = ResourceRef::Of(MakeLiveHandle<GeometryAssetTag>(1));

        Check(graph.Add(a, b), "P9 前置：登记必须成功");

        graph.Close();

        Check(graph.IsClosed(), "P9 必须报告已关闭");
        Check(graph.GetStats().edge_count == 0, "P9 关闭必须丢弃全部边");
        Check(!graph.Add(a, b), "P9 关闭后不得再登记");
        Check(graph.GetStats().rejected_closed == 1, "P9 拒绝必须计数");

        // 关闭后仍可读。
        Check(!graph.HasDependents(b), "P9 关闭后不得再报告依赖者");
    }

    // ── P10：结构无效的句柄 ──────────────────────────────────────────────
    void TestInvalidHandlesRejected()
    {
        ResourceDependencyGraph graph;

        const auto a = ResourceRef::Of(MakeLiveHandle<ModelTemplateTag>(1));
        const ResourceRef invalid;

        Check(!graph.Add(a, invalid), "P10 无效依赖端必须拒绝");
        Check(!graph.Add(invalid, a), "P10 无效依赖方必须拒绝");
        Check(graph.GetStats().rejected_invalid == 2, "P10 必须各计一次");
        Check(graph.GetStats().edge_count == 0, "P10 不得留下边");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceDependencyGraph"));

    TestAddRemove();
    TestMultipleDependents();
    TestSelfEdgeRejected();
    TestDirectCycleRejected();
    TestIndirectCycleRejected();
    TestDuplicateIsIdempotent();
    TestDeadDomainRejected();
    TestRemoveAllAsDependent();
    TestCloseRejectsFurtherEdges();
    TestInvalidHandlesRejected();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceDependencyGraph: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceDependencyGraph: %d 项全部通过 ===", g_passed);
    return 0;
}
