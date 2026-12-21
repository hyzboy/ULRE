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
//   P13 字段级租约的发放、合并与独立归还（全部归还后边自动消失）；
//   P14 同一端点不同字段是两条独立依赖；租约在场时 Remove 只取消手动登记；
//   P15 租约可移动，移动/覆盖不丢失也不重复计数；
//   P16 强制撤销（RemoveAllAs* / Close）后归为空操作，且不误伤同名重建的边；
//   P17 租约比图长寿时不会悬空访问；
//   P18 未知 kind、kind 与端点所在域不符必须拒绝（合法性按真实域判定）；
//   P19 五个真实分配点逐个注入失败，已有边一字不动、查询仍能回落；
//   P20 反向索引与权威数组的差分一致性（含租约抖动）与计数闭合。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceDependencyGraph`，退出码 0 = 全部通过。

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>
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

    // ── P13：字段级租约的发放与独立归还 ──────────────────────────────────
    void TestLeaseAcquireAndReturn()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease first;
        Check(graph.Acquire(tpl, geo, "field_a", first), "P13 发放租约必须成功");
        Check(first.IsValid(), "P13 租约必须处于持有状态");
        Check(first.GetDependent() == tpl && first.GetDependency() == geo,
              "P13 租约必须回报自己的端点");
        Check(graph.GetStats().edge_count == 1, "P13 租约必须产生一条边");
        Check(graph.LiveLeaseCount() == 1, "P13 在世租约数必须为 1");
        Check(graph.DependentCount(geo) == 1, "P13 卸载闸门必须仍然关闭");

        // 同一字段的第二条租约合到同一条边上，但各自独立归还。
        ResourceDependencyLease second;
        Check(graph.Acquire(tpl, geo, "field_a", second), "P13 同字段可再发一条租约");
        Check(graph.GetStats().edge_count == 1, "P13 同字段不得产生第二条边");
        Check(graph.GetStats().total_leased == 2, "P13 两条租约分别计数");
        Check(graph.LiveLeaseCount() == 2, "P13 在世租约数必须为 2");

        Check(first.Release(), "P13 归还必须命中在世边");
        Check(!first.IsValid(), "P13 归还后租约必须空手");
        Check(graph.GetStats().edge_count == 1, "P13 还有一条租约时边不得消失");
        Check(graph.DependentCount(geo) == 1, "P13 闸门仍不得放开");

        Check(!first.Release(), "P13 重复归还必须是空操作");
        Check(graph.GetStats().total_lease_returned == 1, "P13 重复归还不得计数");
        Check(second.IsEdgeAlive(), "P13 还有一条租约时边必须仍在世");

        Check(second.Release(), "P13 最后一条租约必须可归还");
        Check(graph.GetStats().edge_count == 0, "P13 全部归还后边必须自动消失");
        Check(!graph.HasDependents(geo), "P13 全部归还后闸门必须放开");
        Check(graph.GetStats().total_removed == 1, "P13 自动消失要计入移除");
        Check(graph.LiveLeaseCount() == 0, "P13 不得残留在世租约");
    }

    // ── P14：同端点不同字段 = 两条独立依赖 ───────────────────────────────
    void TestLeasePerFieldIndependence()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease a;
        ResourceDependencyLease b;
        Check(graph.Acquire(tpl, geo, "assemble", a), "P14 字段一必须可发放");
        Check(graph.Acquire(tpl, geo, "collide", b), "P14 字段二必须可发放");
        Check(graph.GetStats().edge_count == 2, "P14 不同字段必须是两条依赖");
        Check(graph.DependentCount(geo) == 2, "P14 依赖者数必须为 2");

        // 手动登记与租约可共存；Remove 只取消手动登记，不摘走有人持有的边。
        Check(graph.Add(tpl, geo, "assemble"), "P14 同字段可叠加手动登记");
        Check(graph.GetStats().edge_count == 2, "P14 手动登记不得新增边");
        Check(!graph.Remove(tpl, geo, "assemble"), "P14 有租约的边不得被 Remove 摘掉");
        Check(graph.GetStats().rejected_leased == 1, "P14 必须计 rejected_leased");
        Check(graph.GetStats().edge_count == 2, "P14 拒绝后边数不得变化");

        Check(a.Release(), "P14 归还字段一");
        Check(graph.GetStats().edge_count == 2, "P14 手动登记仍在，带手动标记的边不得消失");
        Check(graph.DependentCount(geo) == 2, "P14 闸门仍不得放开");

        Check(graph.Remove(tpl, geo, "assemble"), "P14 租约走后手动登记才可撤销");
        Check(graph.GetStats().edge_count == 1, "P14 撤销后只剩另一字段的租约边");

        Check(b.Release(), "P14 归还字段二");
        Check(graph.GetStats().edge_count == 0, "P14 两条来源都撤销后边才消失");
        Check(graph.LiveLeaseCount() == 0, "P14 不得残留在世租约");
    }

    // ── P15：租约可移动 ──────────────────────────────────────────────────
    void TestLeaseMoveSemantics()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();
        const ResourceRef rec = f.Recipe();

        ResourceDependencyLease src;
        Check(graph.Acquire(tpl, geo, "move_me", src), "P15 发放必须成功");

        {
            ResourceDependencyLease moved(static_cast<ResourceDependencyLease &&>(src));
            Check(!src.IsValid(), "P15 移走后源必须空手");
            Check(moved.IsValid(), "P15 目标必须持有");
            Check(moved.IsEdgeAlive(), "P15 移动后仍能指向权威边");
            Check(graph.LiveLeaseCount() == 1, "P15 移动不得凭空多出一条租约");

            // 移动到已持有的对象上：先归还自己原来那条，再接管。
            ResourceDependencyLease holder;
            Check(graph.Acquire(tpl, rec, "other", holder), "P15 第二条租约必须可发放");
            Check(graph.GetStats().edge_count == 2, "P15 两条不同依赖");

            holder = static_cast<ResourceDependencyLease &&>(moved);
            Check(!moved.IsValid(), "P15 覆盖后源必须空手");
            Check(holder.IsValid(), "P15 覆盖后必须接管新的一条");
            Check(graph.GetStats().edge_count == 1, "P15 被覆盖的租约必须已归还");
            Check(graph.LiveLeaseCount() == 1, "P15 覆盖不得丢失或凭空增加计数");

            Check(holder.Release(), "P15 接管后可归还");
            Check(graph.GetStats().edge_count == 0, "P15 全部归还后无残余边");
        }

        // 离开作用域即归还（此处 src 已空手，无副作用）。
        Check(graph.GetStats().lease_held == 0, "P15 作用域结束后不得残留在世租约");
    }

    // ── P16：强制撤销后，陈旧归还不得误伤重建的边 ────────────────────────
    void TestStaleLeaseRelease()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease stale;
        Check(graph.Acquire(tpl, geo, "field_a", stale), "P16 发放必须成功");
        Check(stale.IsEdgeAlive(), "P16 撤销前权威边应在世");

        uint32 dropped_leases = 0;
        Check(graph.RemoveAllAsDependent(tpl, &dropped_leases) == 1,
              "P16 强制路径必须摘掉出边");
        Check(dropped_leases == 1, "P16 必须回报随之失效的租约数");
        Check(graph.GetStats().edge_count == 0, "P16 强制撤销后无边");
        Check(graph.LiveLeaseCount() == 1, "P16 租约对象仍活着，计数不得清零");
        Check(!stale.IsEdgeAlive(), "P16 强制撤销后租约必须报告边已失效");

        // 同名边重建后拿到的是新序号，旧租约归还不能误减新边的计数。
        ResourceDependencyLease fresh;
        Check(graph.Acquire(tpl, geo, "field_a", fresh), "P16 同名边必须可重建");
        Check(graph.GetStats().edge_count == 1, "P16 重建后一条边");

        Check(!stale.Release(), "P16 陈旧归还必须是空操作");
        Check(graph.GetStats().stale_lease_releases == 1, "P16 陈旧归还必须计数");
        Check(graph.GetStats().edge_count == 1, "P16 陈旧归还不得摘掉重建的边");
        Check(graph.LiveLeaseCount() == 1, "P16 陈旧归还后只剩新租约");
        Check(graph.DependentCount(geo) == 1, "P16 闸门仍不得放开");

        Check(fresh.Release(), "P16 新租约仍可正常归还");
        Check(graph.GetStats().edge_count == 0, "P16 新租约归还后边消失");

        // Close / Clear 同样是强制路径。
        ResourceDependencyLease doomed;
        Check(graph.Acquire(tpl, geo, "doomed", doomed), "P16 Close 前必须可发放");
        graph.Close();
        Check(graph.GetStats().edge_count == 0, "P16 Close 丢弃全部边");
        Check(graph.LiveLeaseCount() == 1, "P16 Close 不得凭空消灭租约对象");
        Check(!doomed.Release(), "P16 Close 后的归还是空操作");
        Check(graph.GetStats().stale_lease_releases == 2, "P16 两次陈旧归还都要计数");
        Check(graph.LiveLeaseCount() == 0, "P16 陈旧归还后才减回");
    }

    // ── P17：图析构后，租约不会悬空访问 ─────────────────────────────────
    void TestLeaseOutlivingGraph()
    {
        Fixture f;
        ResourceDependencyLease orphan;

        {
            ResourceDependencyGraph graph;
            Check(graph.Acquire(f.Template(), f.Geometry(), "escape", orphan),
                  "P17 发放必须成功");
            Check(orphan.IsValid(), "P17 租约必须持有");
        }   // graph 析构；租约比图活得久

        Check(orphan.IsValid(), "P17 租约仍以为自己持有（本地记录未被通知失效）");
        Check(!orphan.IsEdgeAlive(), "P17 图已析构时必须报告边不在世");
        Check(!orphan.Release(), "P17 图已析构的归还必须是空操作");
        orphan.Release();   // 二次归还同样安全
    }

    // ── P18：kind 合法性（未知 kind、kind 与域不符）─────────────────────
    void TestKindRejections()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        // 未知 kind：low 的低 8 位不在 ResourceKind 值域内。
        ResourceRef unknown_kind = geo;
        unknown_kind.low = (unknown_kind.low & ~0xFFull) | 200ull;
        Check(!graph.Add(tpl, unknown_kind), "P18 未知 kind 必须拒绝");
        Check(!graph.Add(unknown_kind, tpl), "P18 未知 kind 作依赖方也要拒绝");
        Check(graph.GetStats().rejected_kind == 2, "P18 必须计入 rejected_kind");

        // kind 与端点所在域不符：几何槽位伪造成模板 kind。
        ResourceRef mismatched = geo;
        mismatched.low = (mismatched.low & ~0xFFull)
            | static_cast<uint64>(ResourceKind::MaterialRecipe);
        Check(!graph.Add(tpl, mismatched), "P18 kind 与域不符必须拒绝");
        Check(graph.GetStats().rejected_kind == 3, "P18 跨 kind 合法性由真实域判定");
        Check(graph.GetStats().edge_count == 0, "P18 拒绝不得留下边");

        // 合法的跨 kind 边必须仍然允许（模板依赖几何）。
        Check(graph.Add(tpl, geo), "P18 跨 kind 的合法边必须允许");

        ResourceDependencyLease lease;
        Check(!graph.Acquire(tpl, unknown_kind, "bad", lease),
              "P18 租约路径同样拒绝未知 kind");
        Check(!lease.IsValid(), "P18 失败的 Acquire 不得绑上租约");
        Check(graph.GetStats().lease_held == 0, "P18 失败不得增加在世租约");
    }

    // ── P19：每个真实分配点注入失败，已有边一字不动 ──────────────────────
    void TestAllocationFailureInjection()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();
        const ResourceRef rec = f.Recipe();

        ResourceDependencyLease baseline_lease;
        Check(graph.Add(tpl, geo, "keep_me"), "P19 先建立一条基线边");
        Check(graph.Acquire(tpl, rec, "lease", baseline_lease), "P19 建立基线租约");

        const int baseline_edges = static_cast<int>(graph.GetStats().edge_count);
        const uint64 baseline_added = graph.GetStats().total_added;

        // 点一：边表扩容失败。
        graph.SetFaultInjectionForTesting(true, false, false, false);
        Check(!graph.Add(geo, rec, "grow"), "P19 边表注入必须拒绝新登记");
        Check(graph.GetStats().rejected_allocation == 1, "P19 必须计 rejected_allocation");
        Check(graph.GetStats().edge_count == baseline_edges, "P19 失败不得产生半条边");

        // 点二：环检测暂存失败（不能当成「不成环」放过）。
        graph.SetFaultInjectionForTesting(false, true, false, false);
        Check(!graph.Add(rec, geo, "scratch"), "P19 暂存注入必须拒绝登记");
        Check(graph.GetStats().rejected_allocation == 2, "P19 暂存失败也要计拒绝");
        Check(graph.GetStats().edge_count == baseline_edges, "P19 暂存失败不得留下边");

        // 点三：租约信标失败。信标只在首次发放时分配，必须用没发过租约的新图。
        {
            ResourceDependencyGraph fresh;
            fresh.SetFaultInjectionForTesting(false, false, false, true);

            ResourceDependencyLease refused;
            Check(!fresh.Acquire(tpl, geo, "beacon", refused), "P19 信标注入必须拒绝发放");
            Check(!refused.IsValid(), "P19 失败不得绑上租约");
            Check(fresh.GetStats().rejected_allocation == 1, "P19 信标失败也要计拒绝");
            Check(fresh.GetStats().edge_count == 0, "P19 信标失败不得留下边");

            fresh.SetFaultInjectionForTesting(false, false, false, false);
            Check(fresh.Acquire(tpl, geo, "beacon", refused), "P19 解除注入后必须可发放");
            Check(refused.Release(), "P19 解除注入后可正常归还");
        }

        // 点四：反向索引分配失败 —— 查询必须退回线性扫描，永不失败。
        graph.SetFaultInjectionForTesting(false, false, true, false);
        Check(graph.HasDependents(geo), "P19 索引失败后反向查询仍须正确");
        Check(graph.DependentCount(geo) == 1, "P19 索引失败后计数仍须正确");
        Check(graph.GetStats().reverse_rebuild_failed >= 1, "P19 必须记录回落");

        ValueArray<ResourceRef> found;
        Check(graph.ListDependents(geo, found) == 1, "P19 回落路径仍须列出依赖者");
        Check(found.GetCount() == 1 && found[0] == tpl, "P19 回落结果必须正确");

        // 点五：输出预留失败 —— 返回 -1 且不得产生部分结果。
        graph.SetFaultInjectionForTesting(false, false, false, false, true);
        ValueArray<ResourceRef> untouched;
        Check(untouched.Add(tpl) >= 0, "P19 预置一项以便验证未被改动");
        const int pre_count = untouched.GetCount();
        Check(graph.ListDependents(geo, untouched) == -1, "P19 预留失败必须返回 -1");
        Check(untouched.GetCount() == pre_count, "P19 失败不得追加部分结果");
        Check(graph.GetStats().query_failed_allocation == 1, "P19 必须计查询失败");

        // 全部恢复后功能照常，且基线边从未被扰动。
        graph.SetFaultInjectionForTesting(false, false, false, false, false);
        Check(graph.Add(geo, rec, "normal"), "P19 解除注入后必须恢复登记能力");
        Check(graph.GetStats().total_added == baseline_added + 1, "P19 只有成功登记才累加");
        Check(graph.GetStats().edge_count == baseline_edges + 1, "P19 边数必须自洽");
        Check(graph.GetEdges().GetCount() == graph.GetStats().edge_count,
              "P19 权威数组与计数必须一致");

        int baseline_seen = 0;
        for (int i = 0; i < graph.GetEdges().GetCount(); ++i)
        {
            const ResourceDependencyGraph::Edge &edge = graph.GetEdges()[i];
            if (edge.dependent != tpl || edge.dependency != geo)
                continue;

            ++baseline_seen;
            Check(edge.manual && edge.leases == 0, "P19 注入过程不得改动基线边");
        }
        Check(baseline_seen == 1, "P19 注入期间基线边必须原样保留且仅一条");

        Check(baseline_lease.Release(), "P19 基线租约仍可正常归还");
    }

    // ── P20：反向索引与线性扫描的一致性（含租约抖动）────────────────────
    void TestReverseIndexConsistency()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        // 真实句柄池：8 个模板 / 8 个几何，跨 kind 随机成边。
        ValueArray<ResourceRef> tpls;
        ValueArray<ResourceRef> geos;
        for (int i = 0; i < 8; ++i)
            tpls.Add(f.Template(static_cast<uint32>(i + 1)));
        for (int i = 0; i < 8; ++i)
            geos.Add(f.Geometry(static_cast<uint32>(i + 1)));

        // 租约用定长数组持有：租约不可拷贝，数组只做「还活着」的记录。
        ResourceDependencyLease leases[32];
        int lease_count = 0;

        uint32 rng = 0x12345678u;
        auto Next = [&rng]()
        {
            rng = rng * 1664525u + 1013904223u;
            return (rng >> 16) & 7u;
        };

        // 建立阶段：交替使用手动登记与租约，制造索引与扫描都要处理的结构。
        for (int round = 0; round < 24; ++round)
        {
            const ResourceRef &a = tpls[Next()];
            const ResourceRef &b = geos[Next()];

            if (round & 1)
            {
                if (lease_count < 32 && graph.Acquire(a, b, "rnd_lease", leases[lease_count]))
                    ++lease_count;
            }
            else
                graph.Add(a, b, "rnd_manual");
        }

        // 抖动阶段：强制摘掉一半出边，再释放几条租约。
        for (int i = 0; i < 8; i += 3)
            graph.RemoveAllAsDependent(tpls[i]);
        for (int i = lease_count - 1; i >= 0; i -= 4)
            leases[i].Release();

        // 差分：索引路径的结果必须与按权威数组线性扫描逐条一致（含顺序）。
        bool consistent = true;
        for (int i = 0; i < geos.GetCount(); ++i)
        {
            ValueArray<ResourceRef> via_index;
            const int listed = graph.ListDependents(geos[i], via_index);

            ValueArray<ResourceRef> expected;
            for (int e = 0; e < graph.GetEdges().GetCount(); ++e)
                if (graph.GetEdges()[e].dependency == geos[i])
                    expected.Add(graph.GetEdges()[e].dependent);

            if (listed != expected.GetCount() || via_index.GetCount() != expected.GetCount())
            {
                consistent = false;
                break;
            }

            for (int k = 0; k < expected.GetCount(); ++k)
                if (via_index[k] != expected[k])
                    consistent = false;

            if (graph.DependentCount(geos[i]) != static_cast<uint32>(expected.GetCount()))
                consistent = false;
        }
        Check(consistent, "P20 反向索引必须与权威边逐条一致（含登记顺序）");

        // 正向列表同样必须一致。
        bool forward_ok = true;
        for (int i = 0; i < tpls.GetCount(); ++i)
        {
            ValueArray<ResourceRef> out;
            const int listed = graph.ListDependencies(tpls[i], out);

            int expected = 0;
            for (int e = 0; e < graph.GetEdges().GetCount(); ++e)
                if (graph.GetEdges()[e].dependent == tpls[i])
                    ++expected;

            if (listed != expected || out.GetCount() != expected)
                forward_ok = false;
        }
        Check(forward_ok, "P20 正向列表必须与权威边一致");

        // 权威计数自洽；租约全部归还后不留任何在世租约。
        Check(graph.GetStats().edge_count
                  == static_cast<uint32>(graph.GetEdges().GetCount()),
              "P20 抖动后边数仍须自洽");
        Check(graph.GetStats().total_removed
                  == graph.GetStats().total_added - graph.GetStats().edge_count,
              "P20 增删计数必须闭合");

        for (int i = 0; i < lease_count; ++i)
            leases[i].Release();
        Check(graph.GetStats().lease_held == 0, "P20 全部归还后不得残留在世租约");
        Check(graph.GetStats().total_leased
                  == graph.GetStats().total_lease_returned
                     + graph.GetStats().stale_lease_releases,
              "P20 每条发出的租约都必须被记账一次（正常归还或陈旧归还）");

        // 清空后反向查询不得返回陈旧命中（索引必须由 mutation_seq 失效）。
        graph.Clear();
        bool empty = true;
        for (int i = 0; i < geos.GetCount(); ++i)
            if (graph.HasDependents(geos[i]) || graph.DependentCount(geos[i]) != 0)
                empty = false;
        Check(empty, "P20 Clear 后反向查询不得返回陈旧结果");
        Check(graph.GetStats().edge_count == 0, "P20 Clear 后无边");
    }

    // ── P21：按域普查（rh2-domain-close-leases）──────────────────────────────
    void TestDomainCensus()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const uint64 geo_domain = f.geometries.GetDomain();
        const uint64 tpl_domain = f.templates.GetDomain();
        const uint64 rec_domain = f.recipes.GetDomain();

        const ResourceRef geo  = f.Geometry();
        const ResourceRef tpl  = f.Template();
        const ResourceRef rec  = f.Recipe();
        const ResourceRef rec2 = f.Recipe();

        Check(graph.Add(tpl, geo, "assemble"), "P21 前置：指向几何域的手动边必须登记成功");

        ResourceDependencyLease lease_geo;
        Check(graph.Acquire(tpl, geo, "collide", lease_geo),
              "P21 前置：指向几何域的租约必须登记成功");
        ResourceDependencyLease lease_rec;
        Check(graph.Acquire(tpl, rec2, "lod", lease_rec),
              "P21 前置：指向配方域的租约必须登记成功");

        Check(geo_domain != rec_domain && rec_domain != tpl_domain,
              "P21 前置：三类资源必须落在不同的域");
        Check(1 == graph.LiveLeasesOnDomain(geo_domain), "P21 几何域的在世租约必须为 1");
        Check(2 == graph.DependentsOnDomain(geo_domain), "P21 几何域边数必须为 2（手动 + 租约）");
        Check(1 == graph.LiveLeasesOnDomain(rec_domain), "P21 配方域的在世租约必须为 1");
        Check(1 == graph.DependentsOnDomain(rec_domain), "P21 配方域边数必须为 1");
        Check(0 == graph.LiveLeasesOnDomain(tpl_domain), "P21 未被依赖的域租约普查必须为 0");
        Check(0 == graph.DependentsOnDomain(tpl_domain), "P21 未被依赖的域边数普查必须为 0");
        Check(0 == graph.LiveLeasesOnDomain(0) && 0 == graph.DependentsOnDomain(0),
              "P21 域 0（未绑定）普查必须为空");

        // 正常归还：带租约的边随之消失，该域普查同步下降，另一域不受影响
        Check(lease_geo.Release(), "P21 几何域租约必须能正常归还");
        Check(0 == graph.LiveLeasesOnDomain(geo_domain), "P21 归还后几何域在世租约必须为 0");
        Check(1 == graph.DependentsOnDomain(geo_domain), "P21 归还后几何域只剩手动边");
        Check(1 == graph.LiveLeasesOnDomain(rec_domain), "P21 别的域普查不得被牵连");

        // 强制撤销：带着在世租约摘边后，那条租约不得再阻塞所属域的关闭
        Check(1 == graph.RemoveAllAsDependencyOnDomain(rec_domain, nullptr),
              "P21 必须能按域摘掉配方域的入边");
        Check(lease_rec.IsValid(), "P21 边被撤销时租约对象仍然存活");
        Check(0 == graph.LiveLeasesOnDomain(rec_domain),
              "P21 被撤销的边不得再计入配方域的关闭阻塞");
        Check(0 == graph.DependentsOnDomain(rec_domain), "P21 撤销后配方域不应再有边");
        Check(!lease_rec.Release(), "P21 撤销后的归还必须是空操作");
        Check(1 == graph.GetStats().stale_lease_releases, "P21 陈旧归还必须单独计数");

        // 关闭后清残留：无在世租约时陈旧回报为 0，重复清理为空操作
        uint32 stale = 12345;
        Check(1 == graph.RemoveAllAsDependencyOnDomain(geo_domain, &stale),
              "P21 必须能按域清掉几何域的残留手动边");
        Check(0 == stale, "P21 清理干净时陈旧租约必须为 0");
        Check(0 == graph.DependentsOnDomain(geo_domain), "P21 清理后几何域不应再有边");
        Check(0 == graph.RemoveAllAsDependencyOnDomain(geo_domain, &stale),
              "P21 重复清理必须是空操作");
        Check(0 == stale, "P21 无残留边时陈旧数仍须为 0");
        Check(0 == graph.GetStats().edge_count, "P21 全部清理后图内不应再有边");
    }
    // ── P22：准入关闭与并发登记共用同一安全边界 ─────────────────────────────
    class ClaimRaceChurn : public hgl::Thread
    {
        ResourceDependencyGraph *graph;
        ResourceRef dependent;
        ResourceRef dependency;
        atom_uint *stop;
        atom_uint64 *max_committed;
        atom_uint *successful;

    public:

        ClaimRaceChurn(ResourceDependencyGraph &g, const ResourceRef a, const ResourceRef b,
                       atom_uint &stop_flag, atom_uint64 &max_commit_seq,
                       atom_uint &success_count)
            : graph(&g), dependent(a), dependency(b), stop(&stop_flag),
              max_committed(&max_commit_seq), successful(&success_count) {}

        bool Execute() override
        {
            while (stop->load() == 0)
            {
                // 登记结果与变更序号必须在**同一串行化边界**内取得。若像早先那样
                // 先 Add 再 MutationSequence，两次取锁之间可能插入别的线程的边变更，
                // 序号既可以虚高（误报违规）也可以被后续边界掩盖（漏报）。
                uint64 committed = 0;

                if (!graph->AddWithSequence(dependent, dependency, "churn", committed))
                    continue;

                // 只记录「成功登记时的序号上界」，判定留给 Join 之后做：线程侧先读
                // 边界再比较会有一个窗口 —— ClaimClosing 返回后、边界发布前成功的登记
                // 读到 0 就被跳过，恰好把要抓的违规漏掉。事后统一比较没有这个窗口。
                uint64 previous = max_committed->load();

                while (committed > previous &&
                       !max_committed->compare_exchange_weak(previous, committed))
                {
                }

                successful->fetch_add(1);
                graph->Remove(dependent, dependency, "churn");
            }

            return false;
        }
    };

    void TestClosingClaimRace()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef recipe = f.Recipe();
        const ResourceRef geo = f.Geometry();

        atom_uint stop {0};
        atom_uint64 max_committed {0};
        atom_uint successful {0};

        // 一条关闭前就存在、且涉及被关闭身份的稳定边：用于事后证明「幂等重登记
        // 也不能绕过准入门」。它与抖动边的 reason 不同，抖动侧的 Remove 不会摘掉它。
        Check(graph.Add(recipe, geo, "stable"), "P22 前置：关闭前登记稳定边");

        // 两个独立的抖动线程，制造真正的多写者交错：早先的「Add 后再取序号」
        // 在单写者下只是碰巧成立，多写者会同时造成误报和漏报。
        ClaimRaceChurn churn_a(graph, tpl, geo, stop, max_committed, successful);
        ClaimRaceChurn churn_b(graph, recipe, geo, stop, max_committed, successful);

        Check(churn_a.Start(), "P22 抖动线程 A 必须启动");
        Check(churn_b.Start(), "P22 抖动线程 B 必须启动");
        SleepSecond(0.02);

        uint64 serial = 0;
        uint64 claim_boundary = 0;
        const ResourceDependencyGraph::ClosingClaim claim =
            graph.ClaimClosing(geo, serial, &claim_boundary);

        Check(claim == ResourceDependencyGraph::ClosingClaim::Accepted, "P22 准入关闭必须受理");
        Check(serial != 0 && claim_boundary != 0, "P22 必须回报序号与边界");

        SleepSecond(0.05);
        stop.store(1);
        Check(churn_a.Join(30.0), "P22 抖动线程 A 必须在限定时间内结束");
        Check(churn_b.Join(30.0), "P22 抖动线程 B 必须在限定时间内结束");

        // 关闭受理后新边不可能再登记成功，所以任何成功登记的序号都不该越过边界。
        // 这里用「事后比较全部成功登记的最大序号」，不依赖线程当时是否已看到边界。
        Check(max_committed.load() <= claim_boundary,
              "P22 受理关闭后不得再有任何依赖登记成功");
        Check(max_committed.load() != 0, "P22 前置：必须记录到成功登记的序号，否则该判定是空转");
        Check(successful.load() > 0, "P22 前置：抖动必须真的登记过边");
        Check(graph.GetStats().rejected_closing > 0, "P22 后续登记必须被归因为 closing");

        // 幂等重登记也不能绕过准入门：关闭检查排在「已有同一条边就复用」之前，
        // 因此对一条**已经存在**的边再登记一次也必须被拒，而不是返回成功。
        uint64 again = 0;
        Check(!graph.AddWithSequence(recipe, geo, "stable", again),
              "P22 已存在边的幂等重登记同样必须被关闭门拒绝");

        Check(!graph.FinishClosing(geo, serial), "P22 身份失效前不得结束准入关闭");
    }

    // ── P23：租约查询与图析构并发 —— 调用必须落在寿命门内 ────────────────
    //
    // 旧实现的信标是裸指针：查询线程读到非空后调用图方法时，图可能已经销毁，
    // 而析构本身也没有等待在途调用。本用例让查询线程持续 `IsEdgeAlive()`，
    // 主线程同时 `delete` 图；修复后析构必须等在途调用退出，之后查询只看到
    // 空图并返回 false。
    class LeaseProbeChurn : public hgl::Thread
    {
        ResourceDependencyLease *lease;
        atom_uint *stop;
        atom_uint64 *calls;
        atom_uint64 *alive_hits;

    public:

        LeaseProbeChurn(ResourceDependencyLease &probed, atom_uint &stop_flag,
                        atom_uint64 &call_count, atom_uint64 &alive_count)
            : lease(&probed), stop(&stop_flag), calls(&call_count),
              alive_hits(&alive_count) {}

        bool Execute() override
        {
            while (stop->load() == 0)
            {
                const uint64 n = calls->fetch_add(1);

                if (lease->IsEdgeAlive())
                    alive_hits->fetch_add(1);

                // 每若干轮让出一次，保证析构线程能取得寿命门并推进。
                if ((n & 0x3FF) == 0)
                    SleepSecond(0.0002);
            }

            return false;
        }
    };

    void TestLeaseQueryRacesGraphDestruction()
    {
        for (uint32 round = 0; round < 32; ++round)
        {
            Fixture f;

            ResourceDependencyGraph *graph = new ResourceDependencyGraph();

            ResourceDependencyLease lease;
            Check(graph->Acquire(f.Template(), f.Geometry(), "race", lease),
                  "P23 前置：租约必须发放成功");

            atom_uint stop {0};
            atom_uint64 calls {0};
            atom_uint64 alive_hits {0};

            LeaseProbeChurn churn(lease, stop, calls, alive_hits);
            Check(churn.Start(), "P23 查询线程必须启动");

            SleepSecond(0.002);

            // 与查询并发销毁：门保证已进入的查询退出后才继续销毁。
            delete graph;

            stop.store(1);
            Check(churn.Join(30.0), "P23 查询线程必须在限定时间内结束");

            Check(calls.load() != 0, "P23 前置：查询线程必须真的执行过");
            Check(!lease.IsEdgeAlive(), "P23 图析构后查询必须为假");
            Check(!lease.Release(), "P23 图析构后归还必须是空操作");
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
    TestLeaseAcquireAndReturn();
    TestLeasePerFieldIndependence();
    TestLeaseMoveSemantics();
    TestStaleLeaseRelease();
    TestLeaseOutlivingGraph();
    TestKindRejections();
    TestAllocationFailureInjection();
    TestReverseIndexConsistency();
    TestDomainCensus();
    TestClosingClaimRace();
    TestLeaseQueryRacesGraphDestruction();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceDependencyGraph: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceDependencyGraph: %d 项全部通过 ===", g_passed);
    return 0;
}
