/** Blender / Unreal 纯 CPU 曲线交换适配单测。 */

#include <hgl/curve/CurveExchange.h>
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
    math::Vector3f ScaleVec(const math::Vector3f &v, float s)
    {
        return math::Vector3f(v.x * s, v.y * s, v.z * s);
    }

    CurveData MakeTestBezier()
    {
        const math::Vector3f pts[2] = {{0,0,0},{1,1,0}};
        CurveData c = MakeBezierCurve(pts, 2, false);
        c.nodes[0].handle_out = {0.5f,0,0};
        c.nodes[1].handle_in = {0,-0.5f,0};
        c.nodes[0].handle_mode = CurveHandleMode::Vector;
        c.nodes[1].handle_mode = CurveHandleMode::Free;
        return c;
    }

    void TestBlenderBasicAndBezier()
    {
        CurveExchangeOptions opt;
        opt.unit_scale = 2.0f;
        CurveExchangeResult res;

        const math::Vector3f linep[3] = {{0,0,0},{1,0,0},{1,1,0}};
        CurveData line = MakePolylineCurve(linep, 3, true);
        BlenderSplineData bs;
        Check(ConvertToBlender(line, opt, bs, res) == CurveExchangeStatus::Exact && res.status == CurveExchangeStatus::Exact,
              "CEX-1 polyline -> Blender exact");
        Check(bs.type == BlenderSplineType::Poly && bs.cyclic && bs.points.GetCount() == 3
           && NearV(bs.points[1].co, {2,0,0}), "CEX-1 poly coords scaled and cyclic");
        CurveData back;
        Check(ConvertFromBlender(bs, opt, back, res) == CurveExchangeStatus::Exact
           && back.kind == CurveKind::Polyline && back.closed && back.nodes.GetCount() == 3
           && NearV(back.nodes[1].position, {1,0,0}), "CEX-1 Blender poly -> ULRE roundtrip");

        CurveData bez = MakeTestBezier();
        bs = BlenderSplineData{};
        Check(ConvertToBlender(bez, opt, bs, res) == CurveExchangeStatus::Exact && bs.type == BlenderSplineType::Bezier,
              "CEX-2 Bezier -> Blender exact");
        Check(NearV(bs.points[0].co, {0,0,0}) && NearV(bs.points[0].handle_right, {1,0,0})
           && NearV(bs.points[1].handle_left, {2,1,0}) && bs.points[0].handle_type == BlenderHandleType::Vector
           && bs.points[1].handle_type == BlenderHandleType::Free,
              "CEX-2 Blender handles are absolute and scaled; modes mapped");
        CurveData back_bez;
        Check(ConvertFromBlender(bs, opt, back_bez, res) == CurveExchangeStatus::Exact
           && back_bez.kind == CurveKind::CubicBezier && NearV(back_bez.nodes[0].handle_out, {0.5f,0,0})
           && NearV(back_bez.nodes[1].handle_in, {0,-0.5f,0})
           && back_bez.nodes[0].handle_mode == CurveHandleMode::Vector, "CEX-2 Bezier roundtrip");

        // Hermite custom -> Bezier，二者求值形状一致。
        const math::Vector3f hp[2] = {{0,0,0},{1,3,0}};
        CurveData herm = MakeHermiteCurve(hp, 2, false);
        herm.nodes[0].interp = CurveNodeInterp::CurveCustom;
        herm.nodes[0].leave_tangent = {1,0,0};
        herm.nodes[1].arrive_tangent = {-1,0,0};
        bs = BlenderSplineData{};
        Check(ConvertToBlender(herm, opt, bs, res) == CurveExchangeStatus::Exact, "CEX-2 Hermite -> Blender Bezier exact");
        CurveData converted_bez;
        Check(ConvertFromBlender(bs, opt, converted_bez, res) == CurveExchangeStatus::Exact, "CEX-2 converted Bezier readable");
        bool same_shape = true;
        for (int i = 0; i <= 10; ++i)
        {
            const float t = float(i) / 10.0f;
            CurveEvalResult a, b;
            same_shape = same_shape && EvaluateCurve(herm, t, a) == CurveStatus::Ok
                       && EvaluateCurve(converted_bez, t, b) == CurveStatus::Ok
                       && NearV(a.position, b.position, 2e-3f);
        }
        Check(same_shape, "CEX-2 Hermite -> Bezier preserves shape samples");

        herm.nodes[0].interp = CurveNodeInterp::Constant;
        bs = BlenderSplineData{};
        Check(ConvertToBlender(herm, opt, bs, res) == CurveExchangeStatus::Unsupported
           && bs.points.IsEmpty() && res.diagnostic.Length() > 0, "CEX-2 Hermite constant reported unsupported");
    }

    void TestBlenderNurbs()
    {
        CurveExchangeOptions opt;
        opt.unit_scale = 1.0f;
        CurveExchangeResult res;

        const math::Vector3f np[4] = {{0,0,0},{1,1,0},{2,1,0},{3,0,0}};
        CurveData nurbs = MakeNurbsCurve(np, nullptr, 4, 3, false);
        BlenderSplineData bs;
        Check(ConvertToBlender(nurbs, opt, bs, res) == CurveExchangeStatus::Exact
           && bs.type == BlenderSplineType::Nurbs && bs.order_u == 4 && bs.use_endpoint_u && !bs.cyclic
           && bs.points.GetCount() == 4, "CEX-3 canonical clamped NURBS -> Blender exact");
        CurveData back;
        Check(ConvertFromBlender(bs, opt, back, res) == CurveExchangeStatus::Exact
           && back.kind == CurveKind::Nurbs && back.degree == 3 && back.knots.GetCount() == 8,
              "CEX-3 Blender NURBS roundtrip");
        bool same = true;
        for (int i = 0; i <= 8; ++i)
        {
            const float t = float(i) / 8.0f;
            CurveEvalResult a, b;
            same = same && EvaluateCurve(nurbs, t, a) == CurveStatus::Ok
                 && EvaluateCurve(back, t, b) == CurveStatus::Ok && NearV(a.position, b.position);
        }
        Check(same, "CEX-3 NURBS roundtrip shape preserved");

        const math::Vector3f loop[4] = {{1,0,0},{0,1,0},{-1,0,0},{0,-1,0}};
        CurveData periodic = MakeNurbsCurve(loop, nullptr, 4, 2, true);
        bs = BlenderSplineData{};
        Check(ConvertToBlender(periodic, opt, bs, res) == CurveExchangeStatus::Exact
           && bs.type == BlenderSplineType::Nurbs && bs.cyclic && bs.order_u == 3 && !bs.use_endpoint_u,
              "CEX-3 periodic NURBS -> Blender cyclic NURBS");
        CurveData periodic_back;
        Check(ConvertFromBlender(bs, opt, periodic_back, res) == CurveExchangeStatus::Exact
           && periodic_back.kind == CurveKind::Nurbs && periodic_back.closed,
              "CEX-3 Blender cyclic NURBS -> ULRE periodic");

        // 自定义节点向量 + 权重：不能直接映射，允许近似为 Poly 并报告误差；禁止近似时报不支持。
        const math::Vector3f circle[9] = {
            {1,0,0},{1,1,0},{0,1,0},{-1,1,0},{-1,0,0},{-1,-1,0},{0,-1,0},{1,-1,0},{1,0,0}
        };
        const float weights[9] = {1,0.70710678f,1,0.70710678f,1,0.70710678f,1,0.70710678f,1};
        CurveData rational = MakeNurbsCurve(circle, weights, 9, 2, false);
        rational.knots.Clear();
        for (float k : {0.0f,0.0f,0.0f,1.0f,1.0f,2.0f,2.0f,3.0f,3.0f,4.0f,4.0f,4.0f}) rational.knots.Add(k);
        opt.approximation_tolerance = 0.02f;
        bs = BlenderSplineData{};
        Check(ConvertToBlender(rational, opt, bs, res) == CurveExchangeStatus::Approximated
           && res.status == CurveExchangeStatus::Approximated && bs.type == BlenderSplineType::Poly
           && bs.points.GetCount() > 20 && res.max_error <= 0.021f, "CEX-3 custom NURBS approximated as Blender Poly");
        opt.allow_approximation = false;
        bs = BlenderSplineData{};
        Check(ConvertToBlender(rational, opt, bs, res) == CurveExchangeStatus::Unsupported && bs.points.IsEmpty(),
              "CEX-3 custom NURBS exact export refused when approximation disabled");
    }

    void TestUnrealExactAndRoundtrip()
    {
        CurveExchangeOptions opt;
        opt.unit_scale = 100.0f;
        opt.unreal_left_handed = true;
        CurveExchangeResult res;

        CurveData bez = MakeTestBezier();
        bez.nodes[0].attributes.rotation_euler_deg = {10,20,30};
        bez.nodes[0].attributes.scale = {1,2,3};
        UnrealSplineData us;
        Check(ConvertToUnreal(bez, opt, us, res) == CurveExchangeStatus::Exact
           && us.points.GetCount() == 2 && us.points[0].type == UnrealSplinePointType::CurveCustomTangent,
              "CEX-4 Bezier -> Unreal exact custom tangent points");
        Check(NearV(us.points[0].position, {0,0,0})
           && NearV(us.points[1].position, {100,-100,0}), "CEX-4 handedness Y flip and cm scale");
        Check(NearV(us.points[0].leave_tangent, {150,0,0}), "CEX-4 Bezier start tangent 3*(P1-P0) scaled");
        Check(NearV(us.points[0].rotation_euler_deg, {-10,20,-30})
           && NearV(us.points[0].scale, {1,2,3}), "CEX-4 rotation reflection and scale attributes");
        CurveData back;
        Check(ConvertFromUnreal(us, opt, back, res) == CurveExchangeStatus::Exact
           && back.kind == CurveKind::CubicHermite && back.nodes.GetCount() == 2
           && back.explicit_keys && Near(back.nodes[1].key, 1.0f), "CEX-4 Unreal -> ULRE Hermite");
        bool same = true;
        for (int i = 0; i <= 10; ++i)
        {
            const float t = float(i) / 10.0f;
            CurveEvalResult a, b;
            same = same && EvaluateCurve(bez, t, a) == CurveStatus::Ok
                 && EvaluateCurve(back, t, b) == CurveStatus::Ok && NearV(a.position, b.position, 0.01f);
        }
        Check(same, "CEX-4 Bezier -> Unreal Hermite preserves shape");

        // Unreal 自定义 key 非 [0,1]：往返后形状应按归一化 key 与切线缩放保持。
        const math::Vector3f hp[2] = {{0,0,0},{2,0,0}};
        CurveData herm = MakeHermiteCurve(hp, 2, false);
        herm.nodes[0].interp = CurveNodeInterp::CurveCustom;
        herm.nodes[0].leave_tangent = {0,2,0};
        herm.nodes[1].arrive_tangent = {0,-2,0};
        opt.unit_scale = 1.0f;
        opt.unreal_left_handed = false;
        us = UnrealSplineData{};
        Check(ConvertToUnreal(herm, opt, us, res) == CurveExchangeStatus::Exact, "CEX-4 custom Hermite -> Unreal exact");
        us.points[0].input_key = 2.0f;
        us.points[0].leave_tangent = ScaleVec(us.points[0].leave_tangent, 1.0f / 3.0f);
        us.points[1].input_key = 5.0f;
        us.points[1].arrive_tangent = ScaleVec(us.points[1].arrive_tangent, 1.0f / 3.0f);
        CurveData back_herm;
        Check(ConvertFromUnreal(us, opt, back_herm, res) == CurveExchangeStatus::Exact
           && Near(back_herm.nodes[0].key, 0.0f) && Near(back_herm.nodes[1].key, 1.0f), "CEX-4 non-unit keys normalized");
        CurveEvalResult ea, eb;
        Check(EvaluateCurve(herm, 0.5f, ea) == CurveStatus::Ok && EvaluateCurve(back_herm, 0.5f, eb) == CurveStatus::Ok
           && NearV(ea.position, eb.position), "CEX-4 key-domain tangent scaling preserves shape");

        // Linear / Constant / Auto 类型映射。
        herm.nodes[0].interp = CurveNodeInterp::Linear;
        herm.nodes[1].interp = CurveNodeInterp::Constant;
        us = UnrealSplineData{};
        Check(ConvertToUnreal(herm, opt, us, res) == CurveExchangeStatus::Exact
           && us.points[0].type == UnrealSplinePointType::Linear && us.points[1].type == UnrealSplinePointType::Constant,
              "CEX-4 linear/constant types mapped");
        herm.nodes[0].interp = CurveNodeInterp::CurveAuto;
        herm.nodes[1].interp = CurveNodeInterp::CurveClamped;
        us = UnrealSplineData{};
        Check(ConvertToUnreal(herm, opt, us, res) == CurveExchangeStatus::Approximated
           && us.points[0].type == UnrealSplinePointType::Curve && us.points[1].type == UnrealSplinePointType::CurveClamped
           && res.diagnostic.Length() > 0, "CEX-4 auto modes mapped and flagged approximated");
    }

    void TestUnrealPolylineNurbsAndErrors()
    {
        CurveExchangeOptions opt;
        opt.unit_scale = 1.0f;
        opt.unreal_left_handed = false;
        CurveExchangeResult res;

        const math::Vector3f linep[3] = {{0,0,0},{1,0,0},{1,1,0}};
        CurveData line = MakePolylineCurve(linep, 3, false);
        UnrealSplineData us;
        Check(ConvertToUnreal(line, opt, us, res) == CurveExchangeStatus::Exact
           && us.points.GetCount() == 3 && us.points[0].type == UnrealSplinePointType::Linear,
              "CEX-5 Polyline -> Unreal linear points");
        CurveData back;
        Check(ConvertFromUnreal(us, opt, back, res) == CurveExchangeStatus::Exact
           && back.kind == CurveKind::CubicHermite, "CEX-5 Unreal linear points -> Hermite linear");
        CurveEvalResult a, b;
        Check(EvaluateCurve(line, 0.25f, a) == CurveStatus::Ok && EvaluateCurve(back, 0.25f, b) == CurveStatus::Ok
           && NearV(a.position, b.position), "CEX-5 linear polyline shape preserved");

        const math::Vector3f np[4] = {{0,0,0},{1,1,0},{2,1,0},{3,0,0}};
        CurveData nurbs = MakeNurbsCurve(np, nullptr, 4, 3, false);
        opt.approximation_tolerance = 0.05f;
        us = UnrealSplineData{};
        Check(ConvertToUnreal(nurbs, opt, us, res) == CurveExchangeStatus::Approximated
           && us.points.GetCount() > 2 && res.max_error <= 0.051f, "CEX-5 NURBS -> Unreal approximated linear points");
        bool keys_monotonic = true;
        for (int i = 1; i < us.points.GetCount(); ++i)
            keys_monotonic = keys_monotonic && us.points[i].input_key > us.points[i - 1].input_key;
        Check(keys_monotonic, "CEX-5 approximated Unreal keys strictly increasing");
        opt.allow_approximation = false;
        us = UnrealSplineData{};
        Check(ConvertToUnreal(nurbs, opt, us, res) == CurveExchangeStatus::Unsupported && us.points.IsEmpty(),
              "CEX-5 NURBS -> Unreal refused without approximation");

        UnrealSplineData bad;
        UnrealSplinePoint p0, p1;
        p0.input_key = 1.0f;
        p1.input_key = 1.0f;
        p1.position = {1,0,0};
        bad.points.Add(p0);
        bad.points.Add(p1);
        CurveData rejected;
        Check(ConvertFromUnreal(bad, opt, rejected, res) == CurveExchangeStatus::Unsupported
           && rejected.nodes.IsEmpty(), "CEX-5 non-increasing Unreal keys rejected");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCurveExchange"));
    TestBlenderBasicAndBezier();
    TestBlenderNurbs();
    TestUnrealExactAndRoundtrip();
    TestUnrealPolylineNurbsAndErrors();
    if (failed)
    {
        GLogError(u8"[TestCurveExchange] FAIL %d/%d", failed, checks);
        return 1;
    }
    GLogInfo(u8"[TestCurveExchange] PASS %d checks", checks);
    return 0;
}

