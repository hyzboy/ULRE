#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <limits>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int checks = 0;
    int failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"SplineInstanceBinding FAIL: %s", what);
        }
        return ok;
    }

    curve::CurveData MakeLine(const float length)
    {
        math::Vector3f points[2] = {
            math::Vector3f(0.0f, 0.0f, 0.0f),
            math::Vector3f(0.0f, length, 0.0f)
        };
        return curve::MakePolylineCurve(points, 2u, false);
    }

    SplineMeshComponent MakeComponent(const float length)
    {
        SplineMeshComponent component;
        component.curve = MakeLine(length);
        component.bake_mode = SplineBakeMode::Curve3D;
        component.forward_axis = curve::SplineForwardAxis::Y;
        component.section_count = 4u;
        component.use_explicit_source_bounds = true;
        component.source_bounds_min = math::Vector3f(-1.0f);
        component.source_bounds_max = math::Vector3f(1.0f);
        return component;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineInstanceBinding"));
    GLogInfo(u8"=== sc-inst: instance curve binding, local transform and mapping delta ===");

    SplineMeshComponent component = MakeComponent(2.0f);
    SplineLocalCurveSnapshot curve{};
    Check(BakeSplineLocalSnapshot(component, 1u, curve) == SplineMeshStatusReason::None
          && curve.valid && curve.serial == 1u,
          "local curve snapshot baked as immutable source");

    SplineMappingBinding mapping{};
    Check(BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                    component.range_start, component.range_end,
                                    component.source_bounds_min, component.source_bounds_max,
                                    mapping) == SplineMeshStatusReason::None
          && mapping.valid,
          "source mapping binding built independently from curve");

    SplineInstanceBinding default_binding{};
    Check(default_binding.local_transform == glm::mat4(1.0f)
          && !default_binding.valid && default_binding.curve == nullptr,
          "new instance binding defaults to identity transform and no curve");

    SplineInstanceBinding identity{};
    Check(BuildSplineInstanceBinding(&curve, mapping, glm::mat4(1.0f), identity)
          == SplineMeshStatusReason::None
          && identity.valid && identity.status_reason == SplineMeshStatusReason::None
          && identity.curve == &curve
          && identity.local_transform == glm::mat4(1.0f),
          "identity instance transform binds shared curve and mapping");

    const glm::mat4 valid_transform =
        glm::translate(glm::mat4(1.0f), glm::vec3(3.0f, -4.0f, 5.0f))
        * glm::rotate(glm::mat4(1.0f), 0.5f, glm::vec3(0.0f, 0.0f, 1.0f))
        * glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
    glm::mat3 rotation{};
    float scale = 0.0f;
    Check(ValidateSplineInstanceTransform(valid_transform, &rotation, &scale)
          && std::fabs(scale - 2.0f) < 1e-4f
          && std::fabs(glm::determinant(rotation) - 1.0f) < 1e-4f,
          "rigid rotation plus uniform scale and translation is accepted");

    SplineInstanceBinding independent{};
    Check(BuildSplineInstanceBinding(&curve, mapping, valid_transform, independent)
          == SplineMeshStatusReason::None
          && independent.valid && independent.curve == &curve
          && independent.local_transform == valid_transform
          && independent.local_transform != identity.local_transform,
          "independent local transform binds without copying curve data");

    SplineInstanceBinding duplicate_ref{};
    Check(BuildSplineInstanceBinding(&curve, mapping, glm::mat4(1.0f), duplicate_ref)
          == SplineMeshStatusReason::None
          && duplicate_ref.valid && duplicate_ref.curve == identity.curve,
          "multiple bindings reference the same immutable curve pointer");

    const glm::mat4 non_uniform = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f));
    SplineInstanceBinding rejected{};
    Check(!ValidateSplineInstanceTransform(non_uniform)
          && BuildSplineInstanceBinding(&curve, mapping, non_uniform, rejected)
             == SplineMeshStatusReason::UnsupportedTransform
          && !rejected.valid
          && rejected.status_reason == SplineMeshStatusReason::UnsupportedTransform,
          "non-uniform scale matrix is rejected");

    const glm::mat4 mirrored = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, -1.0f, 1.0f));
    Check(!ValidateSplineInstanceTransform(mirrored)
          && BuildSplineInstanceBinding(&curve, mapping, mirrored, rejected)
             == SplineMeshStatusReason::UnsupportedTransform,
          "mirror matrix is rejected");

    glm::mat4 sheared(1.0f);
    sheared[1][0] = 0.5f;
    Check(!ValidateSplineInstanceTransform(sheared)
          && BuildSplineInstanceBinding(&curve, mapping, sheared, rejected)
             == SplineMeshStatusReason::UnsupportedTransform,
          "sheared matrix is rejected");

    const glm::mat4 singular = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 1.0f));
    Check(!ValidateSplineInstanceTransform(singular)
          && BuildSplineInstanceBinding(&curve, mapping, singular, rejected)
             == SplineMeshStatusReason::UnsupportedTransform,
          "singular matrix is rejected");

    glm::mat4 non_affine(1.0f);
    non_affine[0][3] = 0.25f;
    Check(!ValidateSplineInstanceTransform(non_affine)
          && BuildSplineInstanceBinding(&curve, mapping, non_affine, rejected)
             == SplineMeshStatusReason::UnsupportedTransform,
          "non-affine homogeneous row is rejected");

    glm::mat4 not_finite(1.0f);
    not_finite[3][1] = std::numeric_limits<float>::quiet_NaN();
    glm::mat4 infinite(1.0f);
    infinite[3][2] = std::numeric_limits<float>::infinity();
    Check(!ValidateSplineInstanceTransform(not_finite)
          && !ValidateSplineInstanceTransform(infinite),
          "NaN and infinite matrices are rejected");

    Check(BuildSplineInstanceBinding(nullptr, mapping, glm::mat4(1.0f), rejected)
          == SplineMeshStatusReason::InvalidCurve
          && !rejected.valid,
          "null curve reference is rejected");

    SplineLocalCurveSnapshot invalid_curve{};
    invalid_curve.valid = false;
    Check(BuildSplineInstanceBinding(&invalid_curve, mapping, glm::mat4(1.0f), rejected)
          == SplineMeshStatusReason::InvalidCurve,
          "invalid curve snapshot is rejected");

    SplineMappingBinding invalid_mapping{};
    invalid_mapping.valid = false;
    invalid_mapping.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
    Check(BuildSplineInstanceBinding(&curve, invalid_mapping, glm::mat4(1.0f), rejected)
          == SplineMeshStatusReason::InvalidForwardAxis
          && !rejected.valid,
          "invalid source mapping is rejected");

    // Mapping delta changes binding data only; the shared curve entry stays untouched.
    component.SetSourceBounds(math::Vector3f(-0.5f), math::Vector3f(0.5f));
    SplineMappingBinding tightened{};
    Check(BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                    component.range_start, component.range_end,
                                    component.source_bounds_min, component.source_bounds_max,
                                    tightened) == SplineMeshStatusReason::None
          && tightened.valid && tightened.has_bounds,
          "mapping delta rebuilt from changed source bounds");
    SplineInstanceBinding rebound{};
    Check(BuildSplineInstanceBinding(&curve, tightened, valid_transform, rebound)
          == SplineMeshStatusReason::None
          && rebound.valid && rebound.curve == &curve && curve.serial == 1u
          && rebound.mapping.bounds_min.x > identity.mapping.bounds_min.x,
          "delta binding reuses curve reference and updates mapping bounds");

    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplineInstanceBinding: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplineInstanceBinding: %d checks, %d failed ===", checks, failed);
    return 1;
}
