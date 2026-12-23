#include <hgl/ecs/support/spline/SplineCurveCacheKey.h>
#include <hgl/log/Log.h>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::curve;
using namespace hgl::ecs::spline;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"[FAIL] %s", what);
        }
    }

    CurveData Line(float x, float y)
    {
        math::Vector3f p[2] = { math::Vector3f(0.0f), math::Vector3f(x, y, 0.0f) };
        return MakePolylineCurve(p, 2u, false);
    }
}

int main()
{
    SplinePathKey a;
    SplinePathKey b;
    CurveBakeOptions options;
    CurveData base = Line(1.0f, 2.0f);
    Check(MakeSplinePathKey(base, options, a) == CurveStatus::Ok, "build base key");
    CurveData edited = base;
    edited.nodes[0].id = 999u;
    edited.nodes[0].handle_mode = CurveHandleMode::Aligned;
    edited.nodes[0].attributes.rotation_euler_deg = math::Vector3f(7.0f, 3.0f, 2.0f);
    edited.nodes[0].position.x = -0.0f;
    edited.nodes[1].attributes.roll_rad = -0.0f;
    Check(MakeSplinePathKey(edited, options, b) == CurveStatus::Ok && a == b && a.hash == b.hash,
          "editing metadata and signed zero share key");

    CurveData moved = base;
    moved.nodes[1].position.x = 1.0001f;
    Check(MakeSplinePathKey(moved, options, b) == CurveStatus::Ok && a != b && a.hash != b.hash,
          "evaluated position changes key");
    CurveData width = base;
    width.nodes[1].attributes.width = 0.5f;
    Check(MakeSplinePathKey(width, options, b) == CurveStatus::Ok && a != b, "attributes are part of key");
    CurveBakeOptions coarse = options;
    coarse.tolerance = 0.02f;
    Check(MakeSplinePathKey(base, coarse, b) == CurveStatus::Ok && a != b, "path options are part of key");
    Check(MakeSplinePathKey(base, CurveBakeOptions{0.0f, 10u, 4u}, b) == CurveStatus::ToleranceInvalid,
          "invalid tolerance rejected");

    math::Vector3f hp[2] = { math::Vector3f(0.0f), math::Vector3f(1.0f, 2.0f, 0.0f) };
    CurveData hermite = MakeHermiteCurve(hp, 2u, false);
    CurveData tangent = hermite;
    tangent.nodes[0].leave_tangent.x += 1.0f;
    SplinePathKey h0, h1;
    Check(MakeSplinePathKey(hermite, options, h0) == CurveStatus::Ok
       && MakeSplinePathKey(tangent, options, h1) == CurveStatus::Ok && h0 != h1,
          "Hermite tangents are part of key");
    CurveData broken = base;
    broken.nodes[1].position.x = INFINITY;
    Check(MakeSplinePathKey(broken, options, b) == CurveStatus::NonFinite, "nonfinite rejected before hashing");

    SplineSectionKey s0, s1;
    Check(MakeSplineSectionKey(a, SplineBakeMode::Curve3D, 16u, CurveFrameOptions{}, math::Vector3f(0.0f, 0.0f, 1.0f), s0) == CurveStatus::Ok
       && MakeSplineSectionKey(a, SplineBakeMode::Curve3D, 16u, CurveFrameOptions{}, math::Vector3f(0.0f, 0.0f, 1.0f), s1) == CurveStatus::Ok
       && s0 == s1, "equal section key");
    Check(MakeSplineSectionKey(a, SplineBakeMode::Ribbon2D, 16u, CurveFrameOptions{}, math::Vector3f(0.0f, 0.0f, 1.0f), s1) == CurveStatus::Ok
       && s0 != s1, "segment mode affects section key");
    Check(MakeSplineSectionKey(a, SplineBakeMode::Curve3D, 32u, CurveFrameOptions{}, math::Vector3f(0.0f, 0.0f, 1.0f), s1) == CurveStatus::Ok
       && s0 != s1, "segment count affects section key");
    CurveFrameOptions upward;
    upward.initial_up = math::Vector3f(0.0f, -1.0f, 0.0f);
    Check(MakeSplineSectionKey(a, SplineBakeMode::Curve3D, 16u, upward, math::Vector3f(0.0f, 0.0f, 1.0f), s1) == CurveStatus::Ok
       && s0 != s1, "frame options affect section key");
    Check(MakeSplineSectionKey(a, SplineBakeMode::Curve3D, 0u, CurveFrameOptions{}, math::Vector3f(0.0f, 0.0f, 1.0f), s1) == CurveStatus::InvalidParameter,
          "zero sections rejected");

    GLogInfo(u8"[TestSplineCurveCacheKey] checks=%d failed=%d", checks, failed);
    return failed == 0 ? 0 : 1;
}
