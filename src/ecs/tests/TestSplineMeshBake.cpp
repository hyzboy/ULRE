#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;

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

    curve::CurveData MakeLine(const float x, const float y, const float z)
    {
        math::Vector3f points[2] = {
            math::Vector3f(0.0f, 0.0f, 0.0f),
            math::Vector3f(x, y, z)
        };
        return curve::MakePolylineCurve(points, 2u, false);
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSplineMeshBake"));

    const math::Vector3f source_min(-0.5f, -0.5f, -0.5f);
    const math::Vector3f source_max(0.5f, 0.5f, 0.5f);

    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, 2.0f, 0.0f);
        component.bake_mode = SplineBakeMode::Curve3D;
        component.forward_axis = curve::SplineForwardAxis::Y;
        component.section_count = 4u;
        SplineLocalCurveSnapshot curve;
        const SplineMeshStatusReason reason = BakeSplineLocalSnapshot(component, 1u, curve);
        Check(reason == SplineMeshStatusReason::None && curve.valid && curve.drawable,
              "Curve3D local bake succeeds");
        Check(curve.section_count == 4u && curve.sections.GetCount() == 4,
              "Curve3D produces requested sections");
        SplineMappingBinding mapping;
        Check(BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                        component.range_start, component.range_end,
                                        source_min, source_max, mapping) == SplineMeshStatusReason::None
              && mapping.valid && mapping.has_bounds
              && mapping.bounds_min.y <= 0.0f && mapping.bounds_max.y >= 2.0f,
              "mapping binding derives conservative local bounds");
        Check(mapping.deform_params.forward_axis == curve::SplineForwardAxis::Y
              && mapping.deform_params.local_axis_min == source_min.y
              && mapping.deform_params.local_axis_max == source_max.y,
              "deform params use source forward extent");
        SplineInstanceBinding binding;
        Check(BuildSplineInstanceBinding(&curve, mapping, glm::mat4(1.0f), binding)
                  == SplineMeshStatusReason::None && binding.valid,
              "identity instance binding succeeds");
    }

    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, 2.0f, 0.0f);
        component.bake_mode = SplineBakeMode::Ribbon2D;
        component.forward_axis = curve::SplineForwardAxis::Y;
        component.curve.space = curve::CurveSpace::Curve2D;
        component.section_count = 3u;
        SplineLocalCurveSnapshot curve;
        Check(BakeSplineLocalSnapshot(component, 2u, curve) == SplineMeshStatusReason::None
              && curve.sections.GetCount() == 3,
              "Ribbon2D local bake succeeds with Curve2D data");
        SplineMappingBinding mapping;
        component.forward_axis = curve::SplineForwardAxis::X;
        Check(BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                        component.range_start, component.range_end,
                                        source_min, source_max, mapping)
                  == SplineMeshStatusReason::InvalidForwardAxis,
              "Ribbon2D rejects non-Y forward axis");
    }

    {
        glm::mat4 non_uniform(1.0f);
        non_uniform[0][0] = 2.0f;
        Check(!ValidateSplineInstanceTransform(non_uniform), "non-uniform scale rejected");
        const glm::mat4 mirror = glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
        Check(!ValidateSplineInstanceTransform(mirror), "mirrored transform rejected");
        const glm::mat4 translated = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 20.0f, 30.0f));
        Check(ValidateSplineInstanceTransform(translated)
              && std::fabs(translated[3][0] - 10.0f) < 1e-4f
              && std::fabs(translated[3][1] - 20.0f) < 1e-4f,
              "rigid transform accepted by instance transform validation");
    }

    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, 1.0f, 0.0f);
        component.section_count = 3u;
        SplineLocalCurveSnapshot curve;
        SplineMappingBinding mapping;
        SplineInstanceBinding binding;
        const glm::mat4 translated = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 0.0f));
        Check(BakeSplineLocalSnapshot(component, 3u, curve) == SplineMeshStatusReason::None
              && BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                           component.range_start, component.range_end,
                                           source_min, source_max, mapping) == SplineMeshStatusReason::None
              && BuildSplineInstanceBinding(&curve, mapping, translated, binding)
                     == SplineMeshStatusReason::None
              && binding.local_transform == translated,
              "instance local transform binds without modifying immutable local sections");
    }

    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, 2.0f, 0.0f);
        component.section_count = 4u;
        SplineLocalCurveSnapshot curve;
        SplineMappingBinding mapping;
        Check(BakeSplineLocalSnapshot(component, 4u, curve) == SplineMeshStatusReason::None
              && BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                           component.range_start, component.range_end,
                                           source_min, source_max, mapping) == SplineMeshStatusReason::None,
              "mapping rejects invalid range");
        component.range_start = 0.8f;
        component.range_end = 0.2f;
        Check(BakeSplineLocalSnapshot(component, 5u, curve) == SplineMeshStatusReason::None
              && BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                           component.range_start, component.range_end,
                                           source_min, source_max, mapping)
                     == SplineMeshStatusReason::InvalidForwardAxis,
              "inverted source mapping range rejected");
    }

    {
        SplineMeshComponent component;
        component.section_count = 4u;
        SplineLocalCurveSnapshot curve;
        Check(BakeSplineLocalSnapshot(component, 6u, curve) == SplineMeshStatusReason::EmptyCurve,
              "empty curve reports EmptyCurve");
    }

    GLogInfo(u8"=== TestSplineMeshBake: %d checks, %d failed ===", checks, failed);
    return failed == 0 ? 0 : 1;
}
