/** CPU 曲线求值基础单测：Polyline / CubicBezier / CubicHermite / NURBS。 */

#include <hgl/curve/CurveTypes.h>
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

    void TestPolyline()
    {
        const math::Vector3f pts[3] = {{0,0,0},{2,0,0},{2,3,0}};
        CurveData c = MakePolylineCurve(pts, 3, false);
        CurveEvalResult e;
        Check(ValidateCurve(c) == CurveStatus::Ok, "CE-1 Polyline valid");
        Check(EvaluateCurve(c, 0.25f, e) == CurveStatus::Ok, "CE-1 eval");
        Check(NearV(e.position, {1,0,0}), "CE-1 quarter position");
        Check(EvaluateCurve(c, 0.75f, e) == CurveStatus::Ok && NearV(e.position, {2,1.5f,0}), "CE-1 3/4 position");
        Check(EvaluateCurve(c, 0.5f, e) == CurveStatus::Ok && NearV(e.position, {2,0,0}), "CE-1 boundary position");
        Check(EvaluateCurve(c, -0.1f, e) == CurveStatus::InvalidParameter, "CE-1 invalid t");

        CurveData loop = MakePolylineCurve(pts, 3, true);
        Check(EvaluateCurve(loop, 1.0f, e) == CurveStatus::Ok && NearV(e.position, pts[0], 1e-3f), "CE-1 closed end wraps to start");
        ValueArray<float> breaks;
        Check(GetCurveBreakpoints(loop, breaks) && breaks.GetCount() == 4
           && Near(breaks[0], 0.0f) && Near(breaks[1], 1.0f / 3.0f) && Near(breaks[2], 2.0f / 3.0f) && Near(breaks[3], 1.0f),
              "CE-1 closed breakpoints");
        Check(EvaluateCurve(MakePolylineCurve(pts, 1, false), 0.5f, e) == CurveStatus::TooFewNodes, "CE-1 too few nodes rejected");
    }

    void TestBezier()
    {
        const math::Vector3f pts[2] = {{0,0,0},{1,1,0}};
        CurveData c = MakeBezierCurve(pts, 2, false);
        c.nodes[0].handle_out = {0.5f,0,0};
        c.nodes[1].handle_in = {0,-0.5f,0};
        CurveEvalResult e;
        Check(ValidateCurve(c) == CurveStatus::Ok, "CE-2 Bezier valid");
        Check(EvaluateCurve(c, 0.5f, e) == CurveStatus::Ok, "CE-2 mid eval");
        // B(0.5) = 0.125*P0 + 0.375*P1 + 0.375*P2 + 0.125*P3
        Check(NearV(e.position, {0.6875f, 0.3125f, 0}), "CE-2 analytic mid point");
        Check(Near(e.tangent.x, 0.70710678f, 1e-3f), "CE-2 normalized tangent x");
        Check(Near(e.tangent.y, 0.70710678f, 1e-3f), "CE-2 normalized tangent y");
    }

    void TestHermite()
    {
        const math::Vector3f pts[2] = {{0,0,0},{1,0,0}};
        CurveData c = MakeHermiteCurve(pts, 2, false);
        c.nodes[0].interp = CurveNodeInterp::Linear;
        CurveEvalResult e;
        Check(EvaluateCurve(c, 0.5f, e) == CurveStatus::Ok && NearV(e.position, {0.5f,0,0}), "CE-3 linear");
        c.nodes[0].interp = CurveNodeInterp::Constant;
        Check(EvaluateCurve(c, 0.5f, e) == CurveStatus::Ok && NearV(e.position, {0,0,0}), "CE-3 constant hold");
        Check(EvaluateCurve(c, 1.0f, e) == CurveStatus::Ok && NearV(e.position, {1,0,0}), "CE-3 constant end");
        c.nodes[0].interp = CurveNodeInterp::CurveCustom;
        c.nodes[0].leave_tangent = {0,1.0f,0};
        c.nodes[1].arrive_tangent = {1.0f,0,0};
        Check(EvaluateCurve(c, 0.5f, e) == CurveStatus::Ok && NearV(e.position, {0.375f,0.125f,0}), "CE-3 custom Hermite");
    }

    void TestNurbs()
    {
        const math::Vector3f pts[4] = {{0,0,0},{1,1,0},{2,1,0},{3,0,0}};
        CurveData c = MakeNurbsCurve(pts, nullptr, 4, 3, false);
        CurveEvalResult e;
        Check(ValidateCurve(c) == CurveStatus::Ok, "CE-4 NURBS valid");
        Check(EvaluateCurve(c, 0.0f, e) == CurveStatus::Ok && NearV(e.position, pts[0]), "CE-4 start clamped");
        Check(EvaluateCurve(c, 1.0f, e) == CurveStatus::Ok && NearV(e.position, pts[3]), "CE-4 end clamped");
        Check(EvaluateCurve(c, 0.5f, e) == CurveStatus::Ok && NearV(e.position, {1.5f,0.75f,0}), "CE-4 midpoint reference");

        // 有理二次精确圆：四个 1/4 圆弧段，内部节点重数为 2。
        const math::Vector3f circle[9] = {
            {1,0,0},{1,1,0},{0,1,0},{-1,1,0},{-1,0,0},{-1,-1,0},{0,-1,0},{1,-1,0},{1,0,0}
        };
        const float weights[9] = {1,0.70710678f,1,0.70710678f,1,0.70710678f,1,0.70710678f,1};
        CurveData n = MakeNurbsCurve(circle, weights, 9, 2, false);
        const float knots[12] = {0,0,0,1,1,2,2,3,3,4,4,4};
        n.knots.Clear();
        for (float k : knots) n.knots.Add(k);
        Check(ValidateCurve(n) == CurveStatus::Ok, "CE-4 rational circle valid");
        bool radius_ok = true;
        for (int i = 0; i <= 32; ++i)
        {
            if (EvaluateCurve(n, float(i) / 32.0f, e) != CurveStatus::Ok) { radius_ok = false; break; }
            radius_ok = radius_ok && Near(std::sqrt(e.position.x * e.position.x + e.position.y * e.position.y), 1.0f, 1e-3f);
        }
        Check(radius_ok, "CE-4 rational quadratic circle radius");

        // 周期闭合 NURBS：4 个均匀权重控制点，首尾位置闭合。
        const math::Vector3f loop[4] = {{1,0,0},{0,1,0},{-1,0,0},{0,-1,0}};
        CurveData periodic = MakeNurbsCurve(loop, nullptr, 4, 2, true);
        Check(ValidateCurve(periodic) == CurveStatus::Ok, "CE-4 periodic NURBS valid");
        CurveEvalResult p0;
        CurveEvalResult p1;
        Check(EvaluateCurve(periodic, 0.0f, p0) == CurveStatus::Ok && EvaluateCurve(periodic, 1.0f, p1) == CurveStatus::Ok,
              "CE-4 periodic endpoints evaluated");
        Check(NearV(p0.position, p1.position, 1e-3f), "CE-4 periodic seam closed");
        Check(NearV(p0.tangent, p1.tangent, 1e-3f), "CE-4 periodic seam tangent continuous");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCurveEvaluator"));
    TestPolyline();
    TestBezier();
    TestHermite();
    TestNurbs();
    if (failed) { GLogError(u8"[TestCurveEvaluator] FAIL %d/%d", failed, checks); return 1; }
    GLogInfo(u8"[TestCurveEvaluator] PASS %d checks", checks);
    return 0;
}
