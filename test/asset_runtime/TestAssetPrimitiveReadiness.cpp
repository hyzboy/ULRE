#include <hgl/asset/AssetPrimitiveReadiness.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::asset;

namespace
{
    int failures = 0;

#define CHECK(expr)                                                                  \
    do                                                                               \
    {                                                                                \
        if (!(expr))                                                                 \
        {                                                                            \
            GLogError(u8"readiness check failed: %s (%s:%d)", #expr, __FILE__, __LINE__); \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

    scene::AssetDepKey Key(const char *ref)
    {
        scene::AssetDepKey key;
        const bool ok = scene::NormalizeAssetRef(AnsiString(ref), key);
        CHECK(ok);
        return key;
    }

    scene::AssetDepEdge Edge(const scene::AssetDepKey &target,
                             scene::AssetDepKind kind = scene::AssetDepKind::Geometry)
    {
        scene::AssetDepEdge edge;
        edge.target = target;
        edge.kind = kind;
        return edge;
    }

    void TestEmpty()
    {
        AssetPrimitiveReadiness readiness;
        ManagedArray<AnsiString> ids;
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Empty);
        CHECK(readiness.CollectReady(ids) == 0 && ids.GetCount() == 0);
    }

    void TestOrderingPartialFailureAndRetry()
    {
        const scene::AssetDepKey geo_a = Key("order/geo_a.geometry");
        const scene::AssetDepKey mat_a = Key("order/mat_a.material");
        const scene::AssetDepKey geo_b = Key("order/geo_b.geometry");
        const scene::AssetDepKey mat_b = Key("order/mat_b.material");
        const scene::AssetDepEdge mat_a_edges[] = { Edge(geo_a) };
        const scene::AssetDepEdge mat_b_edges[] = { Edge(geo_b) };

        AssetPrimitiveReadiness readiness;
        CHECK(readiness.SetDependencies(mat_a, mat_a_edges, 1));
        CHECK(readiness.SetDependencies(mat_b, mat_b_edges, 1));

        const scene::AssetDepKey p1_deps[] = { mat_a };
        const scene::AssetDepKey p2_deps[] = { geo_b };
        const scene::AssetDepKey p3_deps[] = { mat_b };
        CHECK(readiness.AddPrimitive(AnsiString("p1"), p1_deps, 1));
        CHECK(readiness.AddPrimitive(AnsiString("p2"), p2_deps, 1));
        CHECK(readiness.AddPrimitive(AnsiString("p3"), p3_deps, 1));
        CHECK(!readiness.AddPrimitive(AnsiString("p1"), p1_deps, 1));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Pending);

        CHECK(readiness.CompleteDependency(mat_a, true));
        CHECK(readiness.CompleteDependency(mat_b, true));
        AssetDependencyState dep_state = AssetDependencyState::Pending;
        AssetPrimitiveState prim_state = AssetPrimitiveState::Waiting;
        CHECK(readiness.GetDependencyState(mat_a, dep_state) && dep_state == AssetDependencyState::Pending);
        CHECK(readiness.GetPrimitiveState(AnsiString("p1"), prim_state)
              && prim_state == AssetPrimitiveState::Waiting);
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Pending);

        CHECK(readiness.CompleteDependency(geo_a, true));
        CHECK(!readiness.CompleteDependency(geo_a, false));
        CHECK(readiness.GetDependencyState(geo_a, dep_state) && dep_state == AssetDependencyState::Ready);
        CHECK(readiness.GetDependencyState(mat_a, dep_state) && dep_state == AssetDependencyState::Ready);
        CHECK(readiness.GetPrimitiveState(AnsiString("p1"), prim_state)
              && prim_state == AssetPrimitiveState::Ready);
        ManagedArray<AnsiString> ids;
        CHECK(readiness.CollectReady(ids) == 1);
        CHECK(ids.GetCount() == 1 && *ids[0] == AnsiString("p1"));
        CHECK(readiness.IsPrimitiveEmitted(AnsiString("p1")));
        CHECK(readiness.CollectReady(ids) == 0 && ids.GetCount() == 1);

        CHECK(readiness.CompleteDependency(geo_b, false, AnsiString("geometry missing")));
        AnsiString error;
        CHECK(readiness.GetPrimitiveState(AnsiString("p2"), prim_state, &error)
              && prim_state == AssetPrimitiveState::Failed);
        CHECK(error.Contains(AnsiString("geometry missing")));
        CHECK(readiness.GetPrimitiveState(AnsiString("p3"), prim_state, &error)
              && prim_state == AssetPrimitiveState::Blocked);
        CHECK(error.Contains(AnsiString("geometry missing")));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::PartialFailure);

        CHECK(!readiness.RetryDependency(geo_a));
        CHECK(readiness.RetryDependency(geo_b));
        CHECK(!readiness.RetryDependency(geo_b));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Pending);
        CHECK(readiness.GetPrimitiveState(AnsiString("p2"), prim_state)
              && prim_state == AssetPrimitiveState::Waiting);
        CHECK(readiness.GetPrimitiveState(AnsiString("p3"), prim_state)
              && prim_state == AssetPrimitiveState::Waiting);
        CHECK(readiness.GetPrimitiveState(AnsiString("p1"), prim_state)
              && prim_state == AssetPrimitiveState::Ready);
        CHECK(readiness.CollectReady(ids) == 0);

        CHECK(readiness.CompleteDependency(geo_b, true));
        CHECK(readiness.GetPrimitiveState(AnsiString("p2"), prim_state)
              && prim_state == AssetPrimitiveState::Ready);
        CHECK(readiness.GetPrimitiveState(AnsiString("p3"), prim_state)
              && prim_state == AssetPrimitiveState::Ready);
        CHECK(readiness.CollectReady(ids) == 2);
        CHECK(ids.GetCount() == 3);
        CHECK(*ids[1] != AnsiString("p1") && *ids[2] != AnsiString("p1"));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Succeeded);
    }

    void TestAllFailed()
    {
        const scene::AssetDepKey d1 = Key("all/d1.geometry");
        const scene::AssetDepKey d2 = Key("all/d2.geometry");
        const scene::AssetDepKey p1_deps[] = { d1 };
        const scene::AssetDepKey p2_deps[] = { d2 };

        AssetPrimitiveReadiness readiness;
        CHECK(readiness.AddPrimitive(AnsiString("one"), p1_deps, 1));
        CHECK(readiness.AddPrimitive(AnsiString("two"), p2_deps, 1));
        CHECK(readiness.CompleteDependency(d1, false));
        CHECK(readiness.CompleteDependency(d2, false));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Failed);

        CHECK(readiness.RetryDependency(d1));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Pending);
        CHECK(readiness.CompleteDependency(d1, true));
        ManagedArray<AnsiString> ids;
        CHECK(readiness.CollectReady(ids) == 1);
        CHECK(*ids[0] == AnsiString("one"));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::PartialFailure);
    }

    void TestCycleIsolation()
    {
        const scene::AssetDepKey a = Key("cycle/a.geometry");
        const scene::AssetDepKey b = Key("cycle/b.geometry");
        const scene::AssetDepKey c = Key("cycle/c.geometry");
        const scene::AssetDepKey good = Key("cycle/good.geometry");
        const scene::AssetDepKey self = Key("cycle/self.geometry");
        const scene::AssetDepEdge a_edges[] = { Edge(b) };
        const scene::AssetDepEdge b_edges[] = { Edge(a) };
        const scene::AssetDepEdge c_edges[] = { Edge(a) };
        const scene::AssetDepEdge self_edges[] = { Edge(self) };

        AssetPrimitiveReadiness readiness;
        CHECK(readiness.SetDependencies(a, a_edges, 1));
        CHECK(readiness.SetDependencies(b, b_edges, 1));
        CHECK(readiness.SetDependencies(c, c_edges, 1));
        CHECK(readiness.SetDependencies(self, self_edges, 1));
        CHECK(readiness.CompleteDependency(a, true));
        CHECK(readiness.CompleteDependency(c, true));

        const scene::AssetDepKey cyclic_deps[] = { a };
        const scene::AssetDepKey downstream_deps[] = { c };
        const scene::AssetDepKey good_deps[] = { good };
        CHECK(readiness.AddPrimitive(AnsiString("cyclic"), cyclic_deps, 1));
        CHECK(readiness.AddPrimitive(AnsiString("downstream"), downstream_deps, 1));
        CHECK(readiness.AddPrimitive(AnsiString("independent"), good_deps, 1));
        CHECK(readiness.CompleteDependency(good, true));

        AssetDependencyState dep_state = AssetDependencyState::Pending;
        AnsiString error;
        CHECK(readiness.GetDependencyState(a, dep_state, &error)
              && dep_state == AssetDependencyState::Blocked && !error.IsEmpty());
        CHECK(readiness.GetDependencyState(c, dep_state) && dep_state == AssetDependencyState::Blocked);
        CHECK(readiness.GetDependencyState(self, dep_state) && dep_state == AssetDependencyState::Blocked);
        CHECK(!readiness.RetryDependency(a));

        AssetPrimitiveState state = AssetPrimitiveState::Waiting;
        CHECK(readiness.GetPrimitiveState(AnsiString("cyclic"), state)
              && state == AssetPrimitiveState::Blocked);
        CHECK(readiness.GetPrimitiveState(AnsiString("downstream"), state)
              && state == AssetPrimitiveState::Blocked);
        CHECK(readiness.GetPrimitiveState(AnsiString("independent"), state)
              && state == AssetPrimitiveState::Ready);
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::PartialFailure);

        ManagedArray<AnsiString> ids;
        CHECK(readiness.CollectReady(ids) == 1);
        CHECK(*ids[0] == AnsiString("independent"));
    }

    void TestCancel()
    {
        const scene::AssetDepKey dep = Key("cancel/dep.geometry");
        const scene::AssetDepKey deps[] = { dep };
        AssetPrimitiveReadiness readiness;
        CHECK(readiness.AddPrimitive(AnsiString("pending"), deps, 1));
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Pending);

        readiness.Cancel();
        CHECK(readiness.IsCancelled());
        CHECK(!readiness.CompleteDependency(dep, true));
        CHECK(!readiness.RetryDependency(dep));
        ManagedArray<AnsiString> ids;
        CHECK(readiness.CollectReady(ids) == 0);
        CHECK(readiness.GetOutcome() == AssetPrimitiveOutcome::Cancelled);
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestAssetPrimitiveReadiness"));

    TestEmpty();
    TestOrderingPartialFailureAndRetry();
    TestAllFailed();
    TestCycleIsolation();
    TestCancel();

    if (failures != 0)
        return 1;

    GLogInfo(u8"Asset primitive readiness: PASS");
    return 0;
}

