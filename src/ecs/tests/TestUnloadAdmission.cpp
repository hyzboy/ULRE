// TestUnloadAdmission.cpp —— rh2-dependency-admission
//
// 契约：
//   A1 无依赖时准入允许，且不改变任何状态；
//   A2 有依赖时 Blocked，资源身份与拥有关系不变；
//   A3 解除最后一条依赖后可重试并允许；
//   A4 准备与提交之间插入依赖 ⇒ Revalidated（拒绝），不得放行；
//   A5 仍有依赖边时关闭被拒（禁止清图绕过逐个准入）；
//   A6 卸载顺序是「依赖者先、被依赖者后」。
//
// 纯 CPU：不依赖设备。
// 运行：`TestUnloadAdmission`，退出码 0 = 全部通过。

#include <hgl/core/ResourceUnloadAdmission.h>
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

    struct Fixture
    {
        GenerationalSlotMap<ModelTemplateTag, Payload> templates;
        GenerationalSlotMap<GeometryAssetTag, Payload> geometries;

        ValueArray<Payload *> owned;

        Fixture()
        {
            templates.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));
            geometries.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        }

        ~Fixture()
        {
            for (int i = 0; i < owned.GetCount(); ++i)
                delete owned[i];
        }

        ResourceRef Template()
        {
            Payload *payload = new Payload();
            owned.Add(payload);
            return ResourceRef::Of(templates.Acquire(payload));
        }

        ResourceRef Geometry()
        {
            Payload *payload = new Payload();
            owned.Add(payload);
            return ResourceRef::Of(geometries.Acquire(payload));
        }
    };

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestUnloadAdmission 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── A1：无依赖允许 ───────────────────────────────────────────────────
    void TestAllowedWithoutDependents()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef geo = f.Geometry();

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);

        Check(result == UnloadAdmission::Allowed, "A1 无依赖时必须允许");
        Check(prepared == 0, "A1 依赖者计数必须为 0");
        Check(admission.Commit(geo, prepared) == UnloadAdmission::Allowed,
              "A1 重新校验后必须仍然允许");
        Check(graph.GetStats().edge_count == 0, "A1 不得产生边");
    }

    // ── A2/A3：有依赖阻塞，解除后可重试 ─────────────────────────────────
    void TestBlockedThenRetry()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(tpl, geo, "assemble"), "A2 前置：登记依赖必须成功");

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);

        Check(result == UnloadAdmission::BlockedByDependents, "A2 有依赖时必须阻塞");
        Check(prepared == 1, "A2 依赖者计数必须为 1");
        Check(admission.Commit(geo, prepared) == UnloadAdmission::BlockedByDependents,
              "A2 重新校验后仍必须阻塞");
        Check(graph.GetStats().edge_count == 1, "A2 阻塞不得改变依赖集合");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A2 阻塞后资源必须仍然有效（身份/拥有关系不变）");

        // 解除最后一条依赖后可重试。
        Check(graph.Remove(tpl, geo, "assemble"), "A3 前置：解除依赖必须成功");
        Check(admission.CanRetryAfterRelease(geo), "A3 解除后必须报告可重试");
        Check(admission.Commit(geo, 0) == UnloadAdmission::Allowed,
              "A3 解除后重试必须允许");
    }

    // ── A4：准备与提交之间插入依赖 ───────────────────────────────────────
    void TestInsertionBetweenPrepareAndCommit()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);
        Check(result == UnloadAdmission::Allowed, "A4 准备时必须允许");

        // 准备之后又插入了一个依赖者。
        Check(graph.Add(tpl, geo), "A4 前置：必须能在准备后插入依赖");

        Check(admission.Commit(geo, prepared) == UnloadAdmission::Revalidated,
              "A4 依赖集合变化必须导致重新校验失败");
        Check(graph.DependentCount(geo) == 1, "A4 拒绝不得改动依赖集合");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A4 拒绝后资源必须仍然有效");
    }

    // ── A5：禁止清图绕过关闭 ─────────────────────────────────────────────
    void TestCloseBlockedByEdges()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(tpl, geo), "A5 前置：登记依赖必须成功");
        Check(!admission.TryClose(), "A5 仍有依赖边时必须拒绝关闭");
        Check(!graph.IsClosed(), "A5 拒绝后图不得被关闭");
        Check(graph.GetStats().edge_count == 1, "A5 拒绝不得清空依赖");

        // 按准入顺序逐个卸载后，图空了才允许关闭。
        Check(graph.Remove(tpl, geo), "A5 前置：解除依赖必须成功");
        Check(admission.TryClose(), "A5 无依赖时必须允许关闭");
        Check(graph.IsClosed(), "A5 允许后必须已关闭");
    }

    // ── A6：卸载顺序 ─────────────────────────────────────────────────────
    void TestUnloadOrder()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();     // 依赖者
        const ResourceRef geo = f.Geometry();     // 被依赖者
        const ResourceRef sub = f.Template();     // 链上更上层

        Check(graph.Add(tpl, geo), "A6 前置：模板→几何");
        Check(graph.Add(sub, tpl), "A6 前置：上层→模板");

        ValueArray<ResourceRef> order;
        const int count = admission.BuildUnloadOrder(order);

        Check(count == 3, "A6 顺序必须包含 3 个资源");
        Check(order.GetCount() == 3, "A6 输出数组必须收到 3 项");

        // 依赖者必须先于被依赖者出现。
        int idx_sub = -1, idx_tpl = -1, idx_geo = -1;
        for (int i = 0; i < order.GetCount(); ++i)
        {
            if (order[i] == sub) idx_sub = i;
            if (order[i] == tpl) idx_tpl = i;
            if (order[i] == geo) idx_geo = i;
        }

        Check(idx_sub >= 0 && idx_tpl >= 0 && idx_geo >= 0, "A6 三个资源都必须出现");
        Check(idx_sub < idx_tpl, "A6 上层必须早于模板卸载");
        Check(idx_tpl < idx_geo, "A6 模板必须早于几何卸载");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestUnloadAdmission"));

    TestAllowedWithoutDependents();
    TestBlockedThenRetry();
    TestInsertionBetweenPrepareAndCommit();
    TestCloseBlockedByEdges();
    TestUnloadOrder();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestUnloadAdmission: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestUnloadAdmission: %d 项全部通过 ===", g_passed);
    return 0;
}
