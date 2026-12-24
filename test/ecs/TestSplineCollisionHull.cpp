#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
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

    bool Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"SplineCollisionHull FAIL: %s", what);
        }
        return ok;
    }

    curve::CurveData MakeLine(const float start_y, const float end_y)
    {
        math::Vector3f points[2] = {
            math::Vector3f(0.0f, start_y, 0.0f),
            math::Vector3f(0.0f, end_y, 0.0f)
        };
        return curve::MakePolylineCurve(points, 2u, false);
    }

    SplineMeshComponent MakeComponent(const float length, const uint32_t sections)
    {
        SplineMeshComponent component;
        component.curve = MakeLine(0.0f, length);
        component.bake_mode = SplineBakeMode::Curve3D;
        component.forward_axis = curve::SplineForwardAxis::Y;
        component.section_count = sections;
        component.use_explicit_source_bounds = true;
        component.source_bounds_min = math::Vector3f(-0.5f, -0.5f, -0.5f);
        component.source_bounds_max = math::Vector3f(0.5f, 0.5f, 0.5f);
        return component;
    }

    bool MakeLocalView(const SplineMeshComponent &component,
                       const glm::mat4 &transform,
                       SplineLocalCacheSnapshot &view,
                       SplineLocalCurveSnapshot &curve,
                       SplineMappingBinding &mapping,
                       SplineInstanceBinding &binding)
    {
        view = {};
        if (BakeSplineLocalSnapshot(component, 1u, curve) != SplineMeshStatusReason::None)
            return false;
        if (BuildSplineMappingBinding(curve, component.bake_mode, component.forward_axis,
                                      component.range_start, component.range_end,
                                      component.source_bounds_min, component.source_bounds_max,
                                      mapping) != SplineMeshStatusReason::None)
            return false;
        if (BuildSplineInstanceBinding(&curve, mapping, transform, binding)
            != SplineMeshStatusReason::None)
            return false;
        view.valid = true;
        view.drawable = true;
        view.section_count = curve.section_count;
        view.instance_count = 1u;
        view.bindings.Add(binding);
        return true;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineCollisionHull"));
    GLogInfo(u8"=== sc-shull: clipped local collision hull candidates ===");

    // Range clipping: 4 sections, [0.25,0.75] intersects only the two inner full sections.
    {
        SplineMeshComponent component = MakeComponent(2.0f, 4u);
        component.range_start = 0.25f;
        component.range_end = 0.75f;
        SplineLocalCacheSnapshot view{};
        SplineLocalCurveSnapshot curve{};
        SplineMappingBinding mapping{};
        SplineInstanceBinding binding{};
        Check(MakeLocalView(component, glm::mat4(1.0f), view, curve, mapping, binding),
              "clipped local view fixture built");
        SplineCollisionCandidate candidate{};
        Check(BuildSplineCollisionCandidate(view, 1.0f, 1.0f, candidate)
              && candidate.valid && candidate.expected_hulls == 2u
              && candidate.bodies.GetCount() == 2
              && candidate.hulls.GetCount() == 16,
              "range clipping yields only positive-length section hulls");
        if (candidate.bodies.GetCount() == 2)
        {
            const ModelCollisionBody *first = &candidate.bodies[0];
            const ModelCollisionBody *second = &candidate.bodies[1];
            Check(std::fabs(first->local_center.y - 0.75f) < 1e-4f
                  && std::fabs(second->local_center.y - 1.25f) < 1e-4f
                  && SplineCollisionSystem::IsSplineOwnedBody(*first)
                  && SplineCollisionSystem::IsSplineOwnedBody(*second),
                  "clipped hull centers cover only the mapped inner span");
            const math::Vector3f *hull = candidate.hulls.GetData() + first->hull_vertex_offset;
            float max_abs_y = 0.0f;
            for (uint32_t v = 0u; v < first->hull_vertex_count; ++v)
            {
                const float ay = std::fabs(hull[v].y);
                if (ay > max_abs_y)
                    max_abs_y = ay;
            }
            Check(max_abs_y <= 0.25f + 0.125f + 1e-4f,
                  "fully included section keeps its clipped-fraction extent");
        }
    }

    // Partial endpoint clipping uses interpolated endpoint frames.
    {
        SplineMeshComponent component = MakeComponent(2.0f, 4u);
        component.range_start = 0.125f;
        component.range_end = 0.375f;
        SplineLocalCacheSnapshot view{};
        SplineLocalCurveSnapshot curve{};
        SplineMappingBinding mapping{};
        SplineInstanceBinding binding{};
        Check(MakeLocalView(component, glm::mat4(1.0f), view, curve, mapping, binding),
              "partial clip fixture built");
        SplineCollisionCandidate candidate{};
        Check(BuildSplineCollisionCandidate(view, 1.0f, 1.0f, candidate)
              && candidate.valid && candidate.bodies.GetCount() == 2,
              "partial clipped sections still produce exactly two hulls");
        if (candidate.bodies.GetCount() == 2)
        {
            Check(std::fabs(candidate.bodies[0].local_center.y - 0.375f) < 1e-4f
                  && std::fabs(candidate.bodies[1].local_center.y - 0.625f) < 1e-4f,
                  "clipped endpoint frames interpolate section positions");
            const ModelCollisionBody *partial = &candidate.bodies[0];
            const math::Vector3f *hull = candidate.hulls.GetData() + partial->hull_vertex_offset;
            float max_abs_y = 0.0f;
            for (uint32_t v = 0u; v < partial->hull_vertex_count; ++v)
            {
                const float ay = std::fabs(hull[v].y);
                if (ay > max_abs_y)
                    max_abs_y = ay;
            }
            Check(max_abs_y <= 0.125f + 0.0625f + 1e-4f && max_abs_y < 0.3f,
                  "partially clipped hull shrinks longitudinal expansion below full section");
        }
    }

    // Non-zero center: center transforms as a point, relative corners as vectors.
    {
        SplineMeshComponent component = MakeComponent(1.0f, 1u);
        component.source_bounds_min = math::Vector3f(0.2f, -0.5f, -0.2f);
        component.source_bounds_max = math::Vector3f(1.2f, 0.5f, 0.4f);
        const glm::mat4 transform =
            glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 20.0f, 30.0f))
            * glm::rotate(glm::mat4(1.0f), 1.0471976f, glm::vec3(0.0f, 0.0f, 1.0f))
            * glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
        SplineLocalCacheSnapshot view{};
        SplineLocalCurveSnapshot curve{};
        SplineMappingBinding mapping{};
        SplineInstanceBinding binding{};
        Check(MakeLocalView(component, transform, view, curve, mapping, binding),
              "non-zero-center instance transform fixture built");
        SplineCollisionCandidate untransformed{};
        Check(MakeLocalView(component, glm::mat4(1.0f), view, curve, mapping, binding)
              && BuildSplineCollisionCandidate(view, 1.0f, 1.0f, untransformed)
              && untransformed.bodies.GetCount() == 1,
              "identity reference hull built");
        const math::Vector3f local_center = untransformed.bodies[0].local_center;
        Check(glm::length(glm::vec2(local_center.x, local_center.z)) > 0.2f,
              "fixture has a non-zero local hull center");

        Check(MakeLocalView(component, transform, view, curve, mapping, binding),
              "transformed view rebuilt");
        SplineCollisionCandidate transformed{};
        Check(BuildSplineCollisionCandidate(view, 1.0f, 1.0f, transformed)
              && transformed.valid && transformed.bodies.GetCount() == 1,
              "transformed candidate built");
        if (transformed.bodies.GetCount() == 1)
        {
            const glm::vec4 expected_center =
                transform * glm::vec4(local_center, 1.0f);
            const ModelCollisionBody *body = &transformed.bodies[0];
            Check(std::fabs(body->local_center.x - expected_center.x) < 1e-4f
                  && std::fabs(body->local_center.y - expected_center.y) < 1e-4f
                  && std::fabs(body->local_center.z - expected_center.z) < 1e-4f,
                  "instance matrix applies as a point transform to hull center");
            const math::Vector3f *hull = transformed.hulls.GetData() + body->hull_vertex_offset;
            float max_corner_len = 0.0f;
            for (uint32_t v = 0u; v < body->hull_vertex_count; ++v)
            {
                const float len = glm::length(hull[v]);
                if (len > max_corner_len)
                    max_corner_len = len;
                Check(len < 8.0f, "relative corner carries no translation");
            }
            Check(body->hull_vertex_count == 8u && max_corner_len > 0.5f
                  && std::fabs(body->radius - max_corner_len) < 1e-4f,
                  "radius covers relative corners around the non-zero center");
        }
    }

    // Whole-batch atomicity: a failure in the second hull leaves no staged partial batch.
    {
        SplineMeshComponent component = MakeComponent(1.0f, 1u);
        SplineLocalCacheSnapshot view{};
        SplineLocalCurveSnapshot curve{};
        SplineMappingBinding mapping{};
        SplineInstanceBinding binding{};
        Check(MakeLocalView(component, glm::mat4(1.0f), view, curve, mapping, binding),
              "atomic failure base binding built");

        SplineLocalCurveSnapshot bad_curve{};
        bad_curve.valid = true;
        bad_curve.drawable = true;
        bad_curve.section_count = 1u;
        curve::SplineMeshSection zero_section{};
        zero_section.start_width = 1.0f;
        zero_section.end_width = 1.0f;
        zero_section.start_scale = math::Vector3f(1.0f);
        zero_section.end_scale = math::Vector3f(1.0f);
        bad_curve.sections.Add(zero_section);
        SplineMappingBinding bad_mapping{};
        Check(BuildSplineMappingBinding(bad_curve, component.bake_mode, component.forward_axis,
                                        component.range_start, component.range_end,
                                        component.source_bounds_min, component.source_bounds_max,
                                        bad_mapping) == SplineMeshStatusReason::None,
              "degenerate curve fixture mapping built");
        SplineInstanceBinding bad_binding{};
        Check(BuildSplineInstanceBinding(&bad_curve, bad_mapping, glm::mat4(1.0f), bad_binding)
              == SplineMeshStatusReason::None,
              "degenerate curve fixture binding validated");
        view.bindings.Add(bad_binding);

        SplineCollisionCandidate candidate{};
        Check(!BuildSplineCollisionCandidate(view, 1.0f, 1.0f, candidate)
              && !candidate.valid && candidate.bodies.IsEmpty()
              && candidate.hulls.IsEmpty() && candidate.expected_hulls == 0u,
              "mid-batch degenerate hull rejects the whole candidate");
    }

    // World tick: local proxy uses clipped range, host stays out, and foreign bodies survive.
    {
        ECSGameplayContext world("SplineCollisionHullWorld");
        world.SetActive(true);
        world.RegisterSystem<TransformSystem>();
        auto bake = world.RegisterSystem<SplineMeshBakeSystem>();
        Check(bake != nullptr, "CPU collision world registers bake system");
        if (bake)
            bake->SetWorld(&world);

        Entity *entity = world.CreateEntity<Entity>("SplineHullOwner");
        ModelCollisionProxyComponent *proxy = entity
            ? entity->AddComponent<ModelCollisionProxyComponent>() : nullptr;
        if (proxy)
            proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(0.5f));
        SplineMeshComponent *component = entity
            ? entity->AddComponent<SplineMeshComponent>() : nullptr;
        Check(proxy != nullptr && component != nullptr, "world fixture built");
        if (proxy && component)
        {
            component->curve = MakeLine(0.0f, 2.0f);
            component->section_count = 4u;
            component->range_start = 0.25f;
            component->range_end = 0.75f;
            component->SetSourceBounds(math::Vector3f(-0.5f), math::Vector3f(0.5f));
            const TransformID tf = world.Spatial().CreateTransform(
                entity->GetEntityID(), Mobility::Static);
            TransformAccessor accessor = world.Spatial().GetTransform(tf);
            accessor.SetLocalPosition(glm::vec3(5.0f, 6.0f, 7.0f));

            world.Tick(0.016f);
            Check(proxy->GetBodyCount() == 3u
                  && proxy->GetBody(0) && !SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(0))
                  && proxy->GetBody(1) && SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(1))
                  && proxy->GetBody(2) && SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(2))
                  && bake && bake->GetCollisionSegmentCount() == 2u,
                  "world tick clips hulls, preserves foreign body, reports expected count");
            if (proxy->GetBodyCount() >= 2)
            {
                const math::Vector3f center = proxy->GetBody(1)->local_center;
                Check(std::fabs(center.x) < 1e-4f && std::fabs(center.y - 0.75f) < 1e-4f
                      && std::fabs(center.z) < 1e-4f,
                      "host world transform is not baked into the local proxy center");
            }
            proxy->ClearBodies();
            world.Tick(0.016f);
            Check(proxy->GetBodyCount() == 2u
                  && SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(0))
                  && SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(1)),
                  "lost proxy bodies are rebuilt from the complete local candidate");
        }
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplineCollisionHull: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplineCollisionHull: %d checks, %d failed ===", checks, failed);
    return 1;
}
