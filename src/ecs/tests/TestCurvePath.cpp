/** CPU 曲线路径单测：弧长、距离查询、最近点、稳定框架、轨迹映射、Spline Mesh 分段、世界变换。 */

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
    bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }
    bool NearV(const math::Vector3f &a, const math::Vector3f &b, float eps = 1e-3f)
    {
        return Near(a.x, b.x, eps) && Near(a.y, b.y, eps) && Near(a.z, b.z, eps);
    }
    float DotV(const math::Vector3f &a, const math::Vector3f &b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
    float LenV(const math::Vector3f &a) { return std::sqrt(DotV(a, a)); }

    void TestBakeAndQueries()
    {
        const math::Vector3f line[3] = {{0,0,0},{4,0,0},{4,3,0}};
        CurveData c = MakePolylineCurve(line, 3, false);
        CurveBakeOptions opt;
        opt.tolerance = 0.01f;
        CurvePath path;
        Check(BakeCurvePath(c, opt, path) == CurveStatus::Ok, "CP-1 straight polyline bake");
        Check(Near(path.total_length, 7.0f), "CP-1 total length 7");
        Check(path.samples.GetCount() == 3, "CP-1 straight segments need no extra samples");

        CurvePathQuery q;
        Check(EvaluateCurveAtDistance(c, path, 2.0f, false, q) == CurveStatus::Ok
           && NearV(q.position, {2,0,0}), "CP-1 half first segment position");
        Check(EvaluateCurveAtDistance(c, path, 5.5f, false, q) == CurveStatus::Ok
           && NearV(q.position, {4,1.5f,0}), "CP-1 second segment position");
        Check(EvaluateCurveAtDistance(c, path, -1.0f, false, q) == CurveStatus::Ok && NearV(q.position, {0,0,0}),
              "CP-1 open curve clamps before start");
        Check(EvaluateCurveAtDistance(c, path, 99.0f, false, q) == CurveStatus::Ok && NearV(q.position, {4,3,0}),
              "CP-1 open curve clamps after end");

        CurveNearestResult nr;
        Check(FindNearestOnCurve(c, path, {2,1,0}, nr) == CurveStatus::Ok
           && Near(nr.distance, 1.0f) && Near(nr.parameter, 0.25f), "CP-1 nearest on open polyline");

        CurveBakeOptions bad;
        bad.max_segments = 1;
        const math::Vector3f bez[2] = {{0,0,0},{1,1,0}};
        CurveData bc = MakeBezierCurve(bez, 2, false);
        bc.nodes[0].handle_out = {1,0,0};
        bc.nodes[1].handle_in = {0,-1,0};
        Check(BakeCurvePath(bc, bad, path) == CurveStatus::SegmentLimitExceeded, "CP-1 segment limit rejected");
    }

    void TestCurvedLengthAndClosed()
    {
        const math::Vector3f pts[2] = {{0,0,0},{1,1,0}};
        CurveData bc = MakeBezierCurve(pts, 2, false);
        bc.nodes[0].handle_out = {1,0,0};
        bc.nodes[1].handle_in = {0,-1,0};
        CurveBakeOptions opt;
        opt.tolerance = 0.0005f;
        CurvePath path;
        Check(BakeCurvePath(bc, opt, path) == CurveStatus::Ok, "CP-2 cubic bake");
        Check(path.samples.GetCount() > 5, "CP-2 cubic refined adaptively");
        Check(path.total_length > 1.4f && path.total_length < 2.0f, "CP-2 cubic arc length range");

        // 有理二次整圆。
        const math::Vector3f circle[9] = {
            {1,0,0},{1,1,0},{0,1,0},{-1,1,0},{-1,0,0},{-1,-1,0},{0,-1,0},{1,-1,0},{1,0,0}
        };
        const float weights[9] = {1,0.70710678f,1,0.70710678f,1,0.70710678f,1,0.70710678f,1};
        CurveData n = MakeNurbsCurve(circle, weights, 9, 2, false);
        const float knots[12] = {0,0,0,1,1,2,2,3,3,4,4,4};
        n.knots.Clear();
        for (float k : knots) n.knots.Add(k);
        opt.tolerance = 0.001f;
        CurvePath circle_path;
        Check(BakeCurvePath(n, opt, circle_path) == CurveStatus::Ok, "CP-2 NURBS circle bake");
        Check(Near(circle_path.total_length, 6.2831853f, 0.005f), "CP-2 NURBS circle length 2pi");
        CurvePathQuery q;
        Check(EvaluateCurveAtDistance(n, circle_path, circle_path.total_length * 0.5f, false, q) == CurveStatus::Ok
           && q.position.x < -0.99f && Near(q.position.y, 0.0f, 0.02f), "CP-2 circle half distance at (-1,0)");
        Check(EvaluateCurveAtDistance(n, circle_path, circle_path.total_length * 0.25f, false, q) == CurveStatus::Ok
           && Near(q.position.x, 0.0f, 0.02f) && q.position.y > 0.99f, "CP-2 circle quarter distance at top");

        // 周期闭合曲线 + 闭合回绕。
        const math::Vector3f loop[4] = {{1,0,0},{0,1,0},{-1,0,0},{0,-1,0}};
        CurveData periodic = MakeNurbsCurve(loop, nullptr, 4, 2, true);
        CurvePath pp;
        opt.tolerance = 0.002f;
        Check(BakeCurvePath(periodic, opt, pp) == CurveStatus::Ok && pp.closed, "CP-2 periodic closed bake");
        CurvePathQuery qa, qb;
        Check(EvaluateCurveAtDistance(periodic, pp, pp.total_length * 0.25f, true, qa) == CurveStatus::Ok
           && EvaluateCurveAtDistance(periodic, pp, pp.total_length * 0.25f + pp.total_length, true, qb) == CurveStatus::Ok
           && NearV(qa.position, qb.position, 0.01f), "CP-2 closed distance wraps modulo total");
    }

    void TestConstantAndFrames()
    {
        const math::Vector3f pts[3] = {{0,0,0},{2,0,0},{2,2,0}};
        CurveData c = MakeHermiteCurve(pts, 3, false);
        c.nodes[0].interp = CurveNodeInterp::Constant;
        c.nodes[1].interp = CurveNodeInterp::Linear;
        CurveBakeOptions opt;
        CurvePath path;
        Check(BakeCurvePath(c, opt, path) == CurveStatus::Ok, "CP-3 constant+linear bake");
        Check(path.has_breaks, "CP-3 constant segment marks break");
        bool found_jump = false;
        for (int i = 0; i < path.samples.GetCount(); ++i)
        {
            if (path.samples[i].break_before && NearV(path.samples[i].position, {2,0,0}, 1e-4f))
                found_jump = true;
        }
        Check(found_jump, "CP-3 jump at held-to-next node recorded with break_before");
        CurveNearestResult nr;
        Check(FindNearestOnCurve(c, path, {1,0,0}, nr) == CurveStatus::Ok && Near(nr.distance, 1.0f, 0.02f),
              "CP-3 constant hold has no interpolated geometry between jump points");

        // 直线框架：切线 +X，normal 取 initial_up Y，binormal = cross(normal,tangent)。
        const math::Vector3f line[2] = {{0,0,0},{4,0,0}};
        CurveData lc = MakePolylineCurve(line, 2, false);
        CurvePath lp;
        Check(BakeCurvePath(lc, opt, lp) == CurveStatus::Ok, "CP-3 line bake");
        CurveFrameOptions fo;
        fo.initial_up = {0,1,0};
        ValueArray<CurveFrame> frames;
        Check(SampleCurveFrames(lc, lp, 3, true, fo, frames) == CurveStatus::Ok && frames.GetCount() == 3,
              "CP-3 straight frames");
        Check(NearV(frames[1].position, {2,0,0}) && NearV(frames[1].tangent, {1,0,0})
           && NearV(frames[1].normal, {0,1,0}) && NearV(frames[1].binormal, {0,0,-1}),
              "CP-3 straight frame axes");
        Check(Near(DotV(frames[1].normal, frames[1].tangent), 0.0f, 1e-4f)
           && Near(DotV(frames[1].binormal, frames[1].tangent), 0.0f, 1e-4f),
              "CP-3 frame orthogonality");

        // 闭合圆环框架：接缝法线、切线一致。
        const math::Vector3f loop[4] = {{1,0,0},{0,1,0},{-1,0,0},{0,-1,0}};
        CurveData periodic = MakeNurbsCurve(loop, nullptr, 4, 2, true);
        CurveBakeOptions pbo;
        pbo.tolerance = 0.002f;
        CurvePath pp;
        Check(BakeCurvePath(periodic, pbo, pp) == CurveStatus::Ok, "CP-3 periodic bake");
        CurveFrameOptions pfo;
        pfo.initial_up = {0,0,1};
        ValueArray<CurveFrame> pf;
        Check(SampleCurveFrames(periodic, pp, 33, true, pfo, pf) == CurveStatus::Ok && pf.GetCount() == 33,
              "CP-3 closed frames");
        Check(NearV(pf[0].position, pf[32].position, 0.01f) && NearV(pf[0].tangent, pf[32].tangent, 0.02f)
           && NearV(pf[0].normal, pf[32].normal, 0.02f), "CP-3 closed seam frame corrected");
        bool ortho = Near(DotV(pf[0].normal, pf[0].tangent), 0.0f, 1e-4f);
        for (int i = 0; i < pf.GetCount(); ++i)
            ortho = ortho && Near(DotV(pf[i].normal, pf[i].tangent), 0.0f, 1e-3f)
                          && Near(LenV(pf[i].normal), 1.0f, 1e-3f) && Near(LenV(pf[i].binormal), 1.0f, 1e-3f);
        Check(ortho, "CP-3 all frames normalized orthogonal");

        // initial_up 与切线平行：使用确定性回退，不产生 NaN。
        CurveFrameOptions parallel;
        parallel.initial_up = {1,0,0};
        ValueArray<CurveFrame> fallback;
        Check(SampleCurveFrames(lc, lp, 2, true, parallel, fallback) == CurveStatus::Ok
           && std::isfinite(fallback[0].normal.x) && Near(LenV(fallback[0].normal), 1.0f, 1e-4f),
              "CP-3 parallel initial_up fallback is finite orthogonal");
    }

    void TestMeshSectionsTrajectoryWorld()
    {
        const math::Vector3f line[2] = {{0,0,0},{4,0,0}};
        CurveData c = MakePolylineCurve(line, 2, false);
        CurveBakeOptions opt;
        CurvePath path;
        Check(BakeCurvePath(c, opt, path) == CurveStatus::Ok, "CP-4 line bake");
        CurveFrameOptions fo;
        fo.initial_up = {0,1,0};
        ValueArray<SplineMeshSection> sections;
        Check(BuildSplineMeshSections(c, path, 2, fo, sections) == CurveStatus::Ok && sections.GetCount() == 2,
              "CP-4 spline mesh sections count");
        Check(NearV(sections[0].start_position, {0,0,0}) && NearV(sections[1].end_position, {4,0,0})
           && NearV(sections[1].start_position, {2,0,0}) && NearV(sections[0].end_tangent, {1,0,0}),
              "CP-4 spline mesh sections endpoints/tangents");

        const CurveMotionKey keys[3] = {{0.0f,0.0f},{1.0f,0.5f},{2.0f,1.0f}};
        CurvePathQuery q;
        Check(SampleCurveTrajectory(c, path, keys, 3, 0.5f, false, q) == CurveStatus::Ok
           && Near(q.position.x, 1.0f), "CP-4 trajectory time mapping at 0.5 -> distance 1");
        Check(SampleCurveTrajectory(c, path, keys, 3, 2.0f, false, q) == CurveStatus::Ok
           && Near(q.position.x, 4.0f), "CP-4 trajectory end time -> end position");
        const CurveMotionKey bad_keys[2] = {{1.0f,0.0f},{1.0f,1.0f}};
        Check(SampleCurveTrajectory(c, path, bad_keys, 2, 1.0f, false, q) == CurveStatus::InvalidParameter,
              "CP-4 trajectory rejects duplicate times");

        math::Matrix4f world = math::TranslateMatrix(10.0f, 0.0f, 0.0f) * math::ScaleMatrix(2.0f, 1.0f, 3.0f);
        CurveFrame local;
        local.position = {1,0,0};
        local.tangent = {1,0,0};
        local.normal = {0,1,0};
        local.binormal = {0,0,-1};
        CurveWorldSample ws;
        Check(TransformCurveFrameToWorld(world, local, ws) == CurveStatus::Ok
           && NearV(ws.position, {12,0,0}) && NearV(ws.tangent, {1,0,0})
           && NearV(ws.normal, {0,1,0}) && NearV(ws.binormal, {0,0,-1}),
              "CP-4 world transform recomputes positions and normalized axes");

        ValueArray<CurveFrame> by_spacing;
        Check(SampleCurveFramesBySpacing(c, path, 1.0f, fo, by_spacing) == CurveStatus::Ok
           && by_spacing.GetCount() == 5, "CP-4 spacing sampling includes endpoints");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCurvePath"));
    TestBakeAndQueries();
    TestCurvedLengthAndClosed();
    TestConstantAndFrames();
    TestMeshSectionsTrajectoryWorld();
    if (failed)
    {
        GLogError(u8"[TestCurvePath] FAIL %d/%d", failed, checks);
        return 1;
    }
    GLogInfo(u8"[TestCurvePath] PASS %d checks", checks);
    return 0;
}
