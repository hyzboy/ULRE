/** CPU 曲线文档单测：稳定 ID、编辑事务、原子回滚、撤销重做、命中测试。 */

#include <hgl/curve/CurveDocument.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>

using namespace hgl;
using namespace hgl::curve;

namespace
{
    int checks = 0;
    int failed = 0;
    bool Check(bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }
    bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
    bool NearV(const math::Vector3f &a, const math::Vector3f &b, float eps = 1e-4f)
    {
        return Near(a.x, b.x, eps) && Near(a.y, b.y, eps) && Near(a.z, b.z, eps);
    }
    float Len(const math::Vector3f &v) { return std::sqrt(v.x*v.x + v.y*v.y + v.z*v.z); }
    CurveData MakeLineDoc()
    {
        const math::Vector3f pts[3] = {{0,0,0},{2,0,0},{2,2,0}};
        return MakePolylineCurve(pts, 3, false);
    }

    void TestCreateUndoDestroy()
    {
        CurveDocument doc;
        CurveData c = MakeLineDoc();
        c.nodes[1].id = 0; // 由文档补齐
        CurveHandle h = doc.CreateCurve(c);
        Check(h.IsValid() && doc.GetCurveCount() == 1, "CD-1 create curve");
        const CurveData *stored = doc.GetCurve(h);
        Check(stored && stored->nodes[0].id != 0 && stored->nodes[1].id != 0 && stored->nodes[2].id != 0
           && stored->nodes[0].id != stored->nodes[1].id && stored->nodes[1].id != stored->nodes[2].id,
              "CD-1 node IDs normalized unique");

        Check(doc.GetUndoCount() == 1 && doc.CanUndo(), "CD-1 create is undoable");
        Check(doc.Undo() && doc.GetCurveCount() == 0, "CD-1 undo create removes curve");
        Check(!doc.ValidateHandle(h), "CD-1 undone curve handle invalid");
        Check(doc.Redo() && doc.GetCurveCount() == 1 && doc.ValidateHandle(h), "CD-1 redo restores handle");
        Check(doc.DestroyCurve(h) && doc.GetCurveCount() == 0, "CD-1 destroy");
        Check(doc.Undo() && doc.GetCurveCount() == 1 && doc.ValidateHandle(h), "CD-1 undo destroy restores curve");
        Check(doc.Redo() && doc.GetCurveCount() == 0 && !doc.ValidateHandle(h), "CD-1 redo destroy invalidates handle");
        Check(!doc.DestroyCurve(h), "CD-1 invalid handle destroy fails");
    }

    void TestEditUndoAndIDs()
    {
        CurveDocument doc;
        CurveHandle h = doc.CreateCurve(MakeLineDoc());
        const CurveData *c = doc.GetCurve(h);
        const uint32_t id0 = c->nodes[0].id;
        const uint32_t id1 = c->nodes[1].id;
        const uint32_t id2 = c->nodes[2].id;
        const uint64_t rev0 = doc.GetCurveRevision(h);

        CurveSelection sel;
        sel.curve = h;
        sel.node_id = id1;
        sel.part = CurveHitPart::Node;
        doc.SetSelection(sel);
        Check(doc.SetNodePosition(h, id1, {3, 1, 0}), "CD-2 move node");
        c = doc.GetCurve(h);
        Check(NearV(c->nodes[1].position, {3,1,0}), "CD-2 position changed");
        Check(doc.GetCurveRevision(h) > rev0, "CD-2 revision advances");
        Check(doc.Undo() && NearV(doc.GetCurve(h)->nodes[1].position, {2,0,0}), "CD-2 undo restores position");
        Check(doc.GetSelection().node_id == id1 && doc.GetSelection().part == CurveHitPart::Node,
              "CD-2 undo restores selection");
        Check(doc.Redo() && NearV(doc.GetCurve(h)->nodes[1].position, {3,1,0}), "CD-2 redo reapplies position");

        uint32_t new_id = 0;
        Check(doc.InsertNodeAfter(h, id1, {2.5f, 0.5f, 0}, new_id) && new_id != 0, "CD-2 insert node");
        Check(new_id != id0 && new_id != id1 && new_id != id2, "CD-2 inserted node ID fresh");
        c = doc.GetCurve(h);
        Check(c->nodes.GetCount() == 4 && c->nodes[2].id == new_id && c->nodes[3].id == id2,
              "CD-2 inserted at correct index without shifting existing IDs");
        Check(doc.RemoveNode(h, id1), "CD-2 remove node");
        c = doc.GetCurve(h);
        Check(c->nodes.GetCount() == 3 && c->nodes[0].id == id0 && c->nodes[1].id == new_id && c->nodes[2].id == id2,
              "CD-2 IDs stable after remove");
        Check(doc.Undo() && doc.GetCurve(h)->nodes.GetCount() == 4 && doc.GetCurve(h)->nodes[2].id == new_id,
              "CD-2 undo remove restores node ID");
        Check(doc.Undo() && doc.GetCurve(h)->nodes.GetCount() == 3 && doc.GetCurve(h)->nodes[1].id == id1
           && doc.GetCurve(h)->nodes[2].id == id2, "CD-2 undo insert restores original order/IDs");

        // 原子失败不产生历史，不改 revision。
        const uint64_t before_count = doc.GetUndoCount();
        const uint64_t before_rev = doc.GetDocumentRevision();
        Check(!doc.SetNodePosition(h, id1, {NAN, 0, 0}), "CD-2 NaN move rejected");
        Check(doc.GetUndoCount() == before_count && doc.GetDocumentRevision() == before_rev,
              "CD-2 failed edit does not add history or bump revision");
        Check(!doc.SetNodePosition(CurveHandle{}, 1, {1,2,3}), "CD-2 invalid handle rejected");
        Check(!doc.SetNodePosition(h, 9999, {1,2,3}), "CD-2 unknown node rejected");

        doc.SetHistoryLimit(2);
        Check(doc.SetNodePosition(h, id0, {0,1,0}) && doc.SetNodePosition(h, id0, {0,2,0})
           && doc.SetNodePosition(h, id0, {0,3,0}), "CD-2 apply edits for history cap");
        Check(doc.GetUndoCount() == 2, "CD-2 history limit enforced");
        Check(doc.Undo() && doc.Undo() && !doc.CanUndo() && NearV(doc.GetCurve(h)->nodes[0].position, {0,1,0}),
              "CD-2 bounded undo stops at oldest retained edit");
    }

    void TestBezierHermiteNurbsEdits()
    {
        CurveDocument doc;
        const math::Vector3f bp[2] = {{0,0,0},{2,0,0}};
        CurveData bez = MakeBezierCurve(bp, 2, false);
        CurveHandle hb = doc.CreateCurve(bez);
        const uint32_t b0 = doc.GetCurve(hb)->nodes[0].id;
        Check(doc.SetHandleMode(hb, b0, CurveHandleMode::Auto), "CD-3 bezier auto mode");
        Check(Len(doc.GetCurve(hb)->nodes[0].handle_out) > 0.1f, "CD-3 auto mode computes handles");
        Check(doc.SetHandleMode(hb, b0, CurveHandleMode::Vector), "CD-3 bezier vector mode");
        Check(doc.SetBezierHandle(hb, b0, true, {0,1,0}), "CD-3 set outgoing handle");
        CurveNode n0 = doc.GetCurve(hb)->nodes[0];
        Check(NearV(n0.handle_out, {0,1,0}) && NearV(n0.handle_in, {0,-1,0}, 1e-3f), "CD-3 vector mirrors equal length");
        Check(doc.SetHandleMode(hb, b0, CurveHandleMode::Aligned) && doc.SetBezierHandle(hb, b0, true, {0,2,0}),
              "CD-3 aligned mode edit");
        n0 = doc.GetCurve(hb)->nodes[0];
        Check(NearV(n0.handle_in, {0,-1,0}, 1e-3f) && NearV(n0.handle_out, {0,2,0}), "CD-3 aligned preserves opposite length");
        Check(doc.SetHandleMode(hb, b0, CurveHandleMode::Free) && doc.SetBezierHandle(hb, b0, false, {1,0,0}),
              "CD-3 free handle edit");
        n0 = doc.GetCurve(hb)->nodes[0];
        Check(NearV(n0.handle_in, {1,0,0}) && NearV(n0.handle_out, {0,2,0}), "CD-3 free handles independent");

        const math::Vector3f hp[3] = {{0,0,0},{2,0,0},{4,0,0}};
        CurveHandle hh = doc.CreateCurve(MakeHermiteCurve(hp, 3, false));
        const uint32_t h0 = doc.GetCurve(hh)->nodes[0].id;
        Check(doc.SetNodeInterp(hh, h0, CurveNodeInterp::CurveCustom)
           && doc.SetHermiteTangent(hh, h0, true, {0,1,0}), "CD-3 hermite custom tangent edit");
        Check(doc.GetCurve(hh)->nodes[0].interp == CurveNodeInterp::CurveCustom
           && NearV(doc.GetCurve(hh)->nodes[0].leave_tangent, {0,1,0}), "CD-3 hermite stored");
        Check(doc.SetExplicitKeys(hh, true), "CD-3 explicit keys enabled");
        const uint64_t before = doc.GetUndoCount();
        const uint32_t h1 = doc.GetCurve(hh)->nodes[1].id;
        Check(doc.SetNodeKey(hh, h1, 0.75f) && Near(doc.GetCurve(hh)->nodes[1].key, 0.75f), "CD-3 explicit interior key edit");
        Check(!doc.SetNodeKey(hh, h1, 1.5f) && doc.GetUndoCount() == before + 1, "CD-3 non-increasing key rejected atomically");
        Check(!doc.SetNodeKey(hh, h0, 0.25f), "CD-3 canonical first key fixed to zero");
        Check(doc.SetClosed(hh, true) && !doc.GetCurve(hh)->explicit_keys, "CD-3 closing drops explicit keys");

        const math::Vector3f np[4] = {{0,0,0},{1,1,0},{2,1,0},{3,0,0}};
        CurveHandle hn = doc.CreateCurve(MakeNurbsCurve(np, nullptr, 4, 3, false));
        const CurveData *ncurve = doc.GetCurve(hn);
        const uint32_t n1 = ncurve->nodes[1].id;
        Check(doc.SetNurbsWeight(hn, n1, 2.0f) && Near(doc.GetCurve(hn)->weights[1], 2.0f), "CD-3 NURBS weight edit");
        Check(!doc.SetNurbsWeight(hn, n1, 0.0f), "CD-3 NURBS zero weight rejected");
        Check(doc.SetNurbsDegree(hn, 2) && doc.GetCurve(hn)->degree == 2 && ValidateCurve(*doc.GetCurve(hn)) == CurveStatus::Ok,
              "CD-3 NURBS degree changes knots consistently");
        ValueArray<float> bad_knots;
        for (float k : {0.0f,0.0f,0.0f,2.0f,1.0f,3.0f,3.0f,3.0f}) bad_knots.Add(k);
        Check(!doc.SetNurbsKnots(hn, bad_knots), "CD-3 non-monotonic knots rejected");
        Check(doc.SetClosed(hn, true) && ValidateCurve(*doc.GetCurve(hn)) == CurveStatus::Ok
           && doc.GetCurve(hn)->knots.GetCount() == 4 + 2 * 2 + 1, "CD-3 NURBS periodic knots rebuilt");
        uint32_t new_nid = 0;
        Check(doc.InsertNodeAfter(hn, n1, {1.5f, 2.0f, 0}, new_nid), "CD-3 NURBS insert control point");
        Check(doc.RemoveNode(hn, new_nid), "CD-3 NURBS remove inserted point");
    }

    void TestHitTesting()
    {
        CurveDocument doc;
        const math::Vector3f pts[3] = {{0,0,0},{2,0,0},{2,2,0}};
        CurveData c = MakePolylineCurve(pts, 3, false);
        CurveHandle h = doc.CreateCurve(c, math::TranslateMatrix(10.0f, 0.0f, 0.0f));
        const uint32_t node1 = doc.GetCurve(h)->nodes[1].id;

        ValueArray<CurveHit> hits;
        Check(doc.PickPoint({12.0f, 0.05f, 0}, 0.2f, hits) == CurveStatus::Ok && hits.GetCount() > 0,
              "CD-4 pick point hits world-translated curve");
        Check(hits[0].part == CurveHitPart::Node && hits[0].node_id == node1 && hits[0].curve == h,
              "CD-4 node has priority over body");
        Check(doc.PickPoint({11.0f, 0.0f, 0}, 0.2f, hits) == CurveStatus::Ok && hits.GetCount() > 0
           && hits[0].part == CurveHitPart::Body && Near(hits[0].curve_parameter, 0.25f),
              "CD-4 body hit parameter on translated curve");
        Check(doc.PickPoint({50,50,50}, 0.2f, hits) == CurveStatus::Ok && hits.IsEmpty(), "CD-4 miss returns empty");

        Check(doc.PickRay({11.0f, -5.0f, 0}, {0,1,0}, 0.2f, hits) == CurveStatus::Ok && !hits.IsEmpty(), "CD-4 pick ray hits");
        bool has_node_or_body = false;
        for (int i = 0; i < hits.GetCount(); ++i)
            if (hits[i].curve == h) has_node_or_body = true;
        Check(has_node_or_body, "CD-4 ray hits target curve");
        Check(doc.PickRay({0,0,0}, {0,0,0}, 0.2f, hits) == CurveStatus::Degenerate, "CD-4 zero ray direction rejected");

        Check(doc.SetVisible(h, false) && doc.PickPoint({12,0,0}, 0.2f, hits) == CurveStatus::Ok && hits.IsEmpty(),
              "CD-4 hidden curve not picked");
        Check(doc.SetVisible(h, true), "CD-4 restore visibility");

        // Bezier 控制柄命中优先于 Body。
        const math::Vector3f bp[2] = {{0,0,0},{2,0,0}};
        CurveData bez = MakeBezierCurve(bp, 2, false);
        bez.nodes[0].handle_out = {0,1,0};
        CurveHandle hb = doc.CreateCurve(bez);
        const uint32_t bn0 = doc.GetCurve(hb)->nodes[0].id;
        Check(doc.PickPoint({0,1,0}, 0.1f, hits) == CurveStatus::Ok && !hits.IsEmpty()
           && hits[0].part == CurveHitPart::HandleOut && hits[0].node_id == bn0, "CD-4 bezier handle out picked");

        // 世界空间查询：位置与偏移向量分别变换，局部权威数据保持。
        CurveHandle hw = doc.CreateCurve(bez, math::TranslateMatrix(10.0f, 0.0f, 5.0f) * math::ScaleMatrix(2.0f, 2.0f, 1.0f));
        CurveData world_curve;
        Check(doc.GetCurveWorld(hw, world_curve) && NearV(world_curve.nodes[0].position, {10,0,5})
           && NearV(world_curve.nodes[0].handle_out, {0,2,0}) && NearV(world_curve.nodes[1].position, {14,0,5}),
              "CD-4 GetCurveWorld transforms nodes and handle offsets");
        Check(NearV(doc.GetCurve(hw)->nodes[0].position, {0,0,0}) && NearV(doc.GetCurve(hw)->nodes[0].handle_out, {0,1,0}),
              "CD-4 local curve data unchanged by world query");
        ValueArray<CurveHandle> handles;
        doc.GetActiveHandles(handles);
        Check(handles.GetCount() == 3, "CD-4 active handle enumeration");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCurveDocument"));
    TestCreateUndoDestroy();
    TestEditUndoAndIDs();
    TestBezierHermiteNurbsEdits();
    TestHitTesting();
    if (failed)
    {
        GLogError(u8"[TestCurveDocument] FAIL %d/%d", failed, checks);
        return 1;
    }
    GLogInfo(u8"[TestCurveDocument] PASS %d checks", checks);
    return 0;
}
