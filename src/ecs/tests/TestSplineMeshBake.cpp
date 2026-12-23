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
        SplineBakedSnapshot snapshot;
        const SplineMeshStatusReason reason = BakeSplineSnapshot(component, glm::mat4(1.0f),
                                                                 source_min, source_max, 1u, snapshot);
        Check(reason == SplineMeshStatusReason::None && snapshot.valid && snapshot.drawable,
              "Curve3D bake succeeds");
        Check(snapshot.section_count == 4u && snapshot.instance_count == 1u
              && snapshot.sections.GetCount() == 4, "Curve3D produces requested sections");
        Check(snapshot.has_bounds && snapshot.bounds_min.y <= 0.0f && snapshot.bounds_max.y >= 2.0f,
              "deformed conservative bounds cover curve");
        Check(snapshot.deform_params.forward_axis == curve::SplineForwardAxis::Y
              && snapshot.deform_params.local_axis_min == source_min.y
              && snapshot.deform_params.local_axis_max == source_max.y,
              "deform params use source forward extent");
    }

    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, 2.0f, 0.0f);
        component.bake_mode = SplineBakeMode::Ribbon2D;
        component.forward_axis = curve::SplineForwardAxis::Y;
        component.curve.space = curve::CurveSpace::Curve2D;
        component.section_count = 3u;
        SplineBakedSnapshot snapshot;
        Check(BakeSplineSnapshot(component, glm::mat4(1.0f), source_min, source_max, 2u, snapshot)
                  == SplineMeshStatusReason::None && snapshot.sections.GetCount() == 3,
              "Ribbon2D bake succeeds with Curve2D data");

        component.forward_axis = curve::SplineForwardAxis::X;
        Check(BakeSplineSnapshot(component, glm::mat4(1.0f), source_min, source_max, 3u, snapshot)
                  == SplineMeshStatusReason::InvalidForwardAxis,
              "Ribbon2D rejects non-Y forward axis");
    }

    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, 2.0f, 0.0f);
        component.section_count = 4u;
        SplineBakedSnapshot snapshot;

        glm::mat4 non_uniform(1.0f);
        non_uniform[0][0] = 2.0f;
        Check(BakeSplineSnapshot(component, non_uniform, source_min, source_max, 4u, snapshot)
                  == SplineMeshStatusReason::UnsupportedTransform,
              "non-uniform scale rejected");

        glm::mat4 mirror = glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
        Check(BakeSplineSnapshot(component, mirror, source_min, source_max, 5u, snapshot)
                  == SplineMeshStatusReason::UnsupportedTransform,
              "mirrored transform rejected");

        const glm::mat4 translated = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 20.0f, 30.0f));
        Check(BakeSplineSnapshot(component, translated, source_min, source_max, 6u, snapshot)
                  == SplineMeshStatusReason::None
              && std::fabs(snapshot.sections[0].start_position.x - 10.0f) < 1e-4f
              && std::fabs(snapshot.sections[0].start_position.y - 20.0f) < 1e-4f,
              "rigid world transform is applied to sections");
    }

    {
        InstancedSplineMeshComponent component;
        component.bake_mode = SplineBakeMode::Curve3D;
        component.forward_axis = curve::SplineForwardAxis::Y;
        component.section_count = 3u;
        component.AddInstance(MakeLine(0.0f, 1.0f, 0.0f));
        component.AddInstance(MakeLine(1.0f, 2.0f, 0.0f));
        SplineBakedSnapshot snapshot;
        Check(BakeSplineSnapshot(component, glm::mat4(1.0f), source_min, source_max, 7u, snapshot)
                  == SplineMeshStatusReason::None,
              "instanced bake succeeds");
        Check(snapshot.instance_count == 2u && snapshot.section_count == 3u
              && snapshot.sections.GetCount() == 6,
              "instanced snapshot stores flat per-instance sections");
        Check(snapshot.has_bounds && snapshot.bounds_max.x >= 1.0f && snapshot.bounds_max.y >= 2.0f,
              "instanced bounds cover every instance");
    }

    {
        SplineMeshComponent component;
        component.section_count = 4u;
        SplineBakedSnapshot snapshot;
        Check(BakeSplineSnapshot(component, glm::mat4(1.0f), source_min, source_max, 8u, snapshot)
                  == SplineMeshStatusReason::EmptyCurve,
              "empty curve reports EmptyCurve");
    }

    GLogInfo(u8"=== TestSplineMeshBake: %d checks, %d failed ===", checks, failed);
    return failed == 0 ? 0 : 1;
}
