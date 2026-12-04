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
//   P6 重复登记同一 (端点, 字段) 幂等，不重复计数；
//   P7 端点域已关闭 / 具体槽位已失效时拒绝（身份级校验，不只查域 Alive）；
//   P8 RemoveAllAsDependent 只摘出边，不动入边；
//   P9 Close 丢弃全部边并拒绝后续登记；
//   P10 结构无效的句柄拒绝，且不消耗任何边；
//   P11 同端点的不同字段可独立归还；
//   P12 跨设备代际 / 跨 world 的边按 policy 拒绝，跨 kind 合法。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceDependencyGraph`，退出码 0 = 全部通过。

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    /// 真实槽表 + 真实载荷：依赖图现在做身份级校验，伪造句柄必须被拒绝。
    struct Fixture
    {
        GenerationalSlotMap<ModelTemplateTag, Payload>  templates;
        GenerationalSlotMap<GeometryAssetTag, Payload>  geometries;
        GenerationalSlotMap<MaterialRecipeTag, Payload> recipes;

        ValueArray<Payload *> owned;

        Fixture()
        {
            templates.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));
            geometries.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
            recipes.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::MaterialRecipe)));
        }

        ~Fixture()
        {
            for (int i = 0; i < owned.GetCount(); ++i)
                delete owned[i];
        }

        Payload *New(const uint32 tag)
        {
            Payload *payload = new Payload;
            payload->tag = tag;
            owned.Add(payload);
            return payload;
        }

        ResourceRef Template(const uint32 tag = 1)
        {
            return ResourceRef::Of(templates.Acquire(New(tag)));
        }

        ResourceRef Geometry(const uint32 tag = 1)
        {
            return ResourceRef::Of(geometries.Acquire(New(tag)));
        }

        ResourceRef Recipe(const uint32 tag = 1)
        {
            return ResourceRef::Of(recipes.Acquire(New(tag)));
        }
    };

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

    // ── P1：基本登记与移除 ───────────────────────────────────────────────
    void TestAddRemove()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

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
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef geo  = f.Geometry(7);
        const ResourceRef tpl1 = f.Template(1);
        const ResourceRef tpl2 = f.Template(2);
        const ResourceRef tpl3 = f.Template(3);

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
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef geo = f.Geometry();

        Check(!graph.Add(geo, geo), "P3 自环必须拒绝");
        Check(graph.GetStats().rejected_self == 1, "P3 自环必须计数");
        Check(graph.GetStats().edge_count == 0, "P3 自环不得留下边");
    }

    // ── P4：直接成环 ─────────────────────────────────────────────────────
    void TestDirectCycleRejected()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef a = f.Template(1);
        const ResourceRef b = f.Template(2);

        Check(graph.Add(a, b), "P4 前置：A→B 必须成功");
        Check(!graph.Add(b, a), "P4 B→A 必须拒绝（直接成环）");
        Check(graph.GetStats().rejected_cycle == 1, "P4 成环必须计数");
        Check(graph.GetStats().edge_count == 1, "P4 成环不得留下第二条边");
    }

    // ── P5：间接成环 ─────────────────────────────────────────────────────
    void TestIndirectCycleRejected()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef a = f.Template(1);
        const ResourceRef b = f.Template(2);
        const ResourceRef c = f.Template(3);

        Check(graph.Add(a, b), "P5 前置：A→B 必须成功");
        Check(graph.Add(b, c), "P5 前置：B→C 必须成功");
        Check(!graph.Add(c, a), "P5 C→A 必须拒绝（A→B→C→A）");
        Check(graph.GetStats().rejected_cycle == 1, "P5 间接成环必须计数");
        Check(graph.GetStats().edge_count == 2, "P5 不得留下成环的第三条边");

        // 非环的边仍然可以加。
        const ResourceRef d = f.Template(4);
        Check(graph.Add(c, d), "P5 不成环的边必须仍然可以登记");
    }

    // ── P6：重复登记幂等（按端点 + 字段）────────────────────────────────
    void TestDuplicateIsIdempotent()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef a = f.Template();
        const ResourceRef b = f.Geometry();

        Check(graph.Add(a, b, "assemble"), "P6 首次登记必须成功");
        Check(graph.Add(a, b, "assemble"), "P6 重复登记必须幂等成功");
        Check(graph.GetStats().edge_count == 1, "P6 重复登记不得产生第二条边");
        Check(graph.DependentCount(b) == 1, "P6 依赖者数不得翻倍");
    }

    // ── P7a：端点域已关闭 ────────────────────────────────────────────────
    void TestDeadDomainRejected()
    {
        ResourceDependencyGraph graph;

        // 真实 owner 销毁：域随 owner 关闭，旧句柄不得再登记依赖。
        ResourceRef dead_geo;
        {
            GenerationalSlotMap<GeometryAssetTag, Payload> geometry_map;
            geometry_map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

            Payload payload;
            dead_geo = ResourceRef::Of(geometry_map.Acquire(&payload));
            Check(dead_geo.IsValid(), "P7 前置：必须取得有效句柄");
        }

        Fixture f;
        const ResourceRef live_tpl = f.Template();

        Check(!graph.Add(live_tpl, dead_geo),
              "P7 不得把依赖挂到已消亡的 owner 上");
        Check(graph.GetStats().rejected_dead == 1, "P7 必须计入 rejected_dead");
        Check(graph.GetStats().edge_count == 0, "P7 不得留下边");

        Check(!graph.Add(dead_geo, live_tpl), "P7 依赖方已消亡同样必须拒绝");
    }

    // ── P7b：域仍活但具体槽位已失效 ──────────────────────────────────────
    void TestStaleSlotRejected()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef live_tpl = f.Template();

        Payload payload;
        const auto geometry_handle = f.geometries.Acquire(&payload);
        const ResourceRef stale_geo = ResourceRef::Of(geometry_handle);

        Check(f.geometries.Release(geometry_handle) == &payload,
              "P7b 前置：释放必须成功");

        Check(!graph.Add(live_tpl, stale_geo),
              "P7b 域仍活但槽位已释放的句柄必须被拒绝");
        Check(graph.GetStats().rejected_dead >= 1, "P7b 必须计入 rejected_dead");
        Check(graph.GetStats().edge_count == 0, "P7b 不得留下边");
    }

    // ── P8：RemoveAllAsDependent 只摘出边 ────────────────────────────────
    void TestRemoveAllAsDependent()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef a = f.Template(1);
        const ResourceRef b = f.Geometry(1);
        const ResourceRef c = f.Recipe(1);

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
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef a = f.Template();
        const ResourceRef b = f.Geometry();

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
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef a = f.Template();
        const ResourceRef invalid;

        Check(!graph.Add(a, invalid), "P10 无效依赖端必须拒绝");
        Check(!graph.Add(invalid, a), "P10 无效依赖方必须拒绝");
        Check(graph.GetStats().rejected_invalid == 2, "P10 必须各计一次");
        Check(graph.GetStats().edge_count == 0, "P10 不得留下边");
    }

    // ── P11：同端点多字段独立归还 ────────────────────────────────────────
    void TestReasonScopedEdges()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(tpl, geo, "assemble"), "P11 字段一必须可登记");
        Check(graph.Add(tpl, geo, "collide"), "P11 字段二必须可登记");
        Check(graph.GetStats().edge_count == 2, "P11 两个字段必须是两条独立依赖");
        Check(graph.DependentCount(geo) == 2, "P11 依赖者数必须是 2");

        Check(graph.Remove(tpl, geo, "assemble"), "P11 字段一必须可独立归还");
        Check(graph.GetStats().edge_count == 1, "P11 归还一个字段后只剩一条");
        Check(graph.DependentCount(geo) == 1, "P11 另一个字段仍被依赖");

        // 未知字段不得误删。
        Check(!graph.Remove(tpl, geo, "unknown"), "P11 未知字段不得移除任何边");
        Check(graph.GetStats().edge_count == 1, "P11 未知字段不得改变边数");

        Check(graph.Remove(tpl, geo, "collide"), "P11 字段二必须可独立归还");
        Check(graph.GetStats().edge_count == 0, "P11 全部字段归还后无残余边");
    }

    // ── P12：跨设备 / 跨 world 按 policy 拒绝 ────────────────────────────
    void TestCrossDeviceAndWorldPolicy()
    {
        ResourceDependencyGraph graph;

        Payload payloads[8];

        // 同一设备（代际一致）→ 允许；不同代际 → 拒绝。
        {
            GenerationalSlotMap<ModelTemplateTag, Payload> a;
            GenerationalSlotMap<GeometryAssetTag, Payload> b;

            a.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::Device(ResourceKind::ModelTemplate, 1, 7)));
            b.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::Device(ResourceKind::Geometry, 1, 7)));

            a.BindDeviceGeneration(7);
            b.BindDeviceGeneration(7);

            const ResourceRef tpl = ResourceRef::Of(a.Acquire(&payloads[0]));
            const ResourceRef geo = ResourceRef::Of(b.Acquire(&payloads[1]));

            Check(graph.Add(tpl, geo), "P12 同设备同代际的边必须允许");

            // 不同代际：旧设备句柄不得与新设备资源建立依赖。
            GenerationalSlotMap<GeometryAssetTag, Payload> old_device;
            old_device.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::Device(ResourceKind::Geometry, 1, 6)));
            old_device.BindDeviceGeneration(6);

            const ResourceRef old_geo = ResourceRef::Of(old_device.Acquire(&payloads[2]));

            Check(!graph.Add(tpl, old_geo), "P12 跨设备代际的边必须被拒绝");
            Check(graph.GetStats().rejected_policy >= 1, "P12 必须计入 rejected_policy");
        }

        // 不同 world → 拒绝。
        {
            GenerationalSlotMap<ModelTemplateTag, Payload> w1;
            GenerationalSlotMap<ModelTemplateTag, Payload> w2;

            w1.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::World(ResourceKind::ModelTemplate, 2, 100, 9)));
            w2.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::World(ResourceKind::ModelTemplate, 2, 200, 9)));

            w1.BindDeviceGeneration(9);
            w2.BindDeviceGeneration(9);

            const ResourceRef a = ResourceRef::Of(w1.Acquire(&payloads[3]));
            const ResourceRef b = ResourceRef::Of(w2.Acquire(&payloads[4]));

            Check(!graph.Add(a, b), "P12 跨 world 的边必须被拒绝");
        }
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
    TestStaleSlotRejected();
    TestRemoveAllAsDependent();
    TestCloseRejectsFurtherEdges();
    TestInvalidHandlesRejected();
    TestReasonScopedEdges();
    TestCrossDeviceAndWorldPolicy();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceDependencyGraph: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceDependencyGraph: %d 项全部通过 ===", g_passed);
    return 0;
}
