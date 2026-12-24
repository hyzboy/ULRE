#include<hgl/ecs/support/spline/SplineCollisionSystem.h>
#include<hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include<hgl/ecs/components/SplineMeshComponent.h>
#include<hgl/ecs/components/InstancedSplineMeshComponent.h>
#include<hgl/ecs/core/ECSCoreContext.h>
#include<hgl/ecs/core/system/System.h>
#include<hgl/curve/CurvePath.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/math/Vector.h>
#include<glm/glm.hpp>
#include<glm/geometric.hpp>
#include<cmath>

namespace hgl::ecs
{
    namespace
    {
        math::Vector3f SafeNormalize(const math::Vector3f &v, const math::Vector3f &fallback)
        {
            const float len = glm::length(v);
            if(!(len > 1e-8f))
                return fallback;
            return v / len;
        }

        void GetSideAxes(const hgl::curve::SplineForwardAxis axis,
                         const math::Vector3f &scale,
                         float &normal_scale,
                         float &binormal_scale)
        {
            switch(axis)
            {
                case hgl::curve::SplineForwardAxis::X:
                    normal_scale = scale.y;
                    binormal_scale = scale.z;
                    break;
                case hgl::curve::SplineForwardAxis::Z:
                    normal_scale = scale.x;
                    binormal_scale = scale.y;
                    break;
                case hgl::curve::SplineForwardAxis::Y:
                default:
                    normal_scale = scale.x;
                    binormal_scale = scale.z;
                    break;
            }
        }

        void GetLocalSideRange(const hgl::curve::SplineForwardAxis axis,
                               const math::Vector3f &bounds_min,
                               const math::Vector3f &bounds_max,
                               float &normal_min,
                               float &normal_max,
                               float &binormal_min,
                               float &binormal_max,
                               float &axis_span)
        {
            switch(axis)
            {
                case hgl::curve::SplineForwardAxis::X:
                    // Binormal coordinate is negated for X/Z forward to keep the mapping proper (no mirror).
                    normal_min = bounds_min.y;
                    normal_max = bounds_max.y;
                    binormal_min = -bounds_max.z;
                    binormal_max = -bounds_min.z;
                    axis_span = bounds_max.x - bounds_min.x;
                    break;
                case hgl::curve::SplineForwardAxis::Z:
                    normal_min = bounds_min.x;
                    normal_max = bounds_max.x;
                    binormal_min = -bounds_max.y;
                    binormal_max = -bounds_min.y;
                    axis_span = bounds_max.z - bounds_min.z;
                    break;
                case hgl::curve::SplineForwardAxis::Y:
                default:
                    normal_min = bounds_min.x;
                    normal_max = bounds_max.x;
                    binormal_min = bounds_min.z;
                    binormal_max = bounds_max.z;
                    axis_span = bounds_max.y - bounds_min.y;
                    break;
            }
        }

        void ScaleRange(float &range_min, float &range_max, const float scale)
        {
            range_min *= scale;
            range_max *= scale;
            if(range_min > range_max)
            {
                const float swap = range_min;
                range_min = range_max;
                range_max = swap;
            }
        }

        bool FiniteVector3(const math::Vector3f &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        bool BuildSectionHull(const hgl::curve::SplineMeshSection &s,
                              const hgl::curve::SplineDeformParams &params,
                              const uint32_t section_count,
                              const float u_start,
                              const float u_end,
                              const float width_scale,
                              const float thickness_scale,
                              const math::Vector3f &source_bounds_min,
                              const math::Vector3f &source_bounds_max,
                              math::Vector3f &out_center,
                              math::Vector3f out_corners[8])
        {
            if(!(u_end > u_start) || section_count == 0u)
                return false;

            hgl::curve::SplineLinearFrame start_frame{};
            hgl::curve::SplineLinearFrame end_frame{};
            const float mid_u = (u_start + u_end) * 0.5f;
            hgl::curve::SplineLinearFrame mid_frame{};
            if(hgl::curve::SampleSplineSectionFrame(s, u_start, start_frame)
                   != hgl::curve::CurveStatus::Ok
             || hgl::curve::SampleSplineSectionFrame(s, u_end, end_frame)
                   != hgl::curve::CurveStatus::Ok
             || hgl::curve::SampleSplineSectionFrame(s, mid_u, mid_frame)
                   != hgl::curve::CurveStatus::Ok)
                return false;

            const math::Vector3f chord = end_frame.position - start_frame.position;
            const float chord_len = glm::length(chord);
            if(!(chord_len > 1e-8f) || !std::isfinite(chord_len))
                return false;

            const math::Vector3f tangent = SafeNormalize(chord, mid_frame.tangent);
            math::Vector3f normal = mid_frame.normal
                - tangent * glm::dot(mid_frame.normal, tangent);
            normal = SafeNormalize(normal, start_frame.normal);
            math::Vector3f binormal = glm::cross(normal, tangent);
            binormal = SafeNormalize(binormal, mid_frame.binormal);

            float normal_min = 0.0f;
            float normal_max = 0.0f;
            float binormal_min = 0.0f;
            float binormal_max = 0.0f;
            float axis_span = 0.0f;
            GetLocalSideRange(params.forward_axis,
                              source_bounds_min, source_bounds_max,
                              normal_min, normal_max,
                              binormal_min, binormal_max,
                              axis_span);

            // Only extend longitudinally by the clipped fraction; never reuse the
            // full-section expansion beyond a clipped range endpoint.
            const float clipped_fraction = u_end - u_start;
            const float half_tangent = chord_len * 0.5f
                + axis_span * clipped_fraction
                    / (2.0f * static_cast<float>(section_count));
            float width_factor = std::fabs(start_frame.width);
            const float end_width_factor = std::fabs(end_frame.width);
            if(end_width_factor > width_factor)
                width_factor = end_width_factor;
            if(!(width_factor > 1e-6f) || !std::isfinite(width_factor))
                width_factor = 1.0f;
            float ns = 1.0f;
            float bs = 1.0f;
            GetSideAxes(params.forward_axis, mid_frame.scale, ns, bs);
            const float lateral_scale = ns * width_factor;
            ScaleRange(normal_min, normal_max, lateral_scale * width_scale);
            ScaleRange(binormal_min, binormal_max, bs * thickness_scale);

            const float min_collision_thickness = 0.1f;
            if(binormal_max - binormal_min < min_collision_thickness)
            {
                const float binormal_center = (binormal_min + binormal_max) * 0.5f;
                binormal_min = binormal_center - min_collision_thickness * 0.5f;
                binormal_max = binormal_center + min_collision_thickness * 0.5f;
            }

            const float normal_center = (normal_min + normal_max) * 0.5f;
            const float binormal_center = (binormal_min + binormal_max) * 0.5f;
            const float normal_extent = (normal_max - normal_min) * 0.5f;
            const float binormal_extent = (binormal_max - binormal_min) * 0.5f;
            out_center = mid_frame.position + normal * normal_center + binormal * binormal_center;
            if(!FiniteVector3(out_center)
             || !std::isfinite(half_tangent)
             || !std::isfinite(normal_extent)
             || !std::isfinite(binormal_extent))
                return false;
            int idx = 0;
            for(int st = -1; st <= 1; st += 2)
            {
                for(int sn = -1; sn <= 1; sn += 2)
                {
                    for(int sb = -1; sb <= 1; sb += 2)
                    {
                        out_corners[idx++] = tangent * (static_cast<float>(st) * half_tangent)
                            + normal * (static_cast<float>(sn) * normal_extent)
                            + binormal * (static_cast<float>(sb) * binormal_extent);
                        if(!FiniteVector3(out_corners[idx - 1]))
                            return false;
                    }
                }
            }
            return true;
        }
    }

    bool BuildSplineCollisionCandidate(const SplineLocalCacheSnapshot &local_snapshot,
                                       const float width_scale,
                                       const float thickness_scale,
                                       SplineCollisionCandidate &out_candidate)
    {
        out_candidate = {};
        if(!local_snapshot.valid || !local_snapshot.drawable
         || local_snapshot.bindings.IsEmpty()
         || !std::isfinite(width_scale) || !std::isfinite(thickness_scale)
         || !(width_scale > 0.0f) || !(thickness_scale > 0.0f))
        {
            out_candidate.status_reason = SplineMeshStatusReason::InvalidCurve;
            return false;
        }

        ModelCollisionProxyComponent staged;
        uint32_t expected_hulls = 0u;
        for(int bi = 0; bi < local_snapshot.bindings.GetCount(); ++bi)
        {
            const SplineInstanceBinding &binding = local_snapshot.bindings[bi];
            if(!binding.valid || !binding.curve || !binding.curve->valid
             || !binding.mapping.valid)
            {
                out_candidate.status_reason = SplineMeshStatusReason::InvalidCurve;
                return false;
            }
            if(!hgl::curve::ValidateSplineDeformParams(binding.mapping.deform_params))
            {
                out_candidate.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
                return false;
            }
            if(!ValidateSplineInstanceTransform(binding.local_transform))
            {
                out_candidate.status_reason = SplineMeshStatusReason::UnsupportedTransform;
                return false;
            }

            const SplineLocalCurveSnapshot &curve = *binding.curve;
            if(curve.section_count == 0u || curve.sections.IsEmpty()
             || curve.sections.GetCount() != static_cast<int>(curve.section_count)
             || curve.sections.GetCount() != local_snapshot.section_count
             || local_snapshot.section_count == 0u)
            {
                out_candidate.status_reason = SplineMeshStatusReason::InvalidSections;
                return false;
            }

            const hgl::curve::SplineDeformParams &params = binding.mapping.deform_params;
            const glm::mat3 linear(binding.local_transform);
            for(uint32_t si = 0u; si < curve.section_count; ++si)
            {
                float u_start = 0.0f;
                float u_end = 0.0f;
                if(!hgl::curve::ClipSplineDeformSection(
                       params, curve.section_count, si, u_start, u_end))
                    continue;
                ++expected_hulls;

                math::Vector3f local_center{};
                math::Vector3f local_corners[8]{};
                if(!BuildSectionHull(curve.sections[static_cast<int>(si)],
                                     params, curve.section_count,
                                     u_start, u_end,
                                     width_scale, thickness_scale,
                                     binding.mapping.source_bounds_min,
                                     binding.mapping.source_bounds_max,
                                     local_center, local_corners))
                {
                    out_candidate.status_reason = SplineMeshStatusReason::InvalidSections;
                    return false;
                }

                const glm::vec4 transformed_center =
                    binding.local_transform * glm::vec4(local_center, 1.0f);
                math::Vector3f center(
                    transformed_center.x, transformed_center.y, transformed_center.z);
                math::Vector3f corners[8]{};
                for(uint32_t c = 0u; c < 8u; ++c)
                {
                    const glm::vec3 v = linear * glm::vec3(
                        local_corners[c].x, local_corners[c].y, local_corners[c].z);
                    corners[c] = math::Vector3f(v.x, v.y, v.z);
                }
                const uint32_t body_index = staged.AddConvexHull(corners, 8u, center);
                if(body_index == ModelCollisionProxyComponent::kInvalidBodyIndex
                 || body_index >= static_cast<uint32_t>(staged.bodies.GetCount()))
                {
                    out_candidate.status_reason = SplineMeshStatusReason::InvalidSections;
                    return false;
                }
                staged.bodies[static_cast<int>(body_index)].collision_flags |=
                    SplineCollisionSystem::kSourceCollisionFlag;
            }
        }

        if(expected_hulls == 0u
         || staged.bodies.GetCount() != static_cast<int>(expected_hulls))
        {
            out_candidate.status_reason = SplineMeshStatusReason::InvalidSections;
            return false;
        }

        out_candidate.bodies = staged.bodies;
        out_candidate.hulls = staged.hulls;
        out_candidate.expected_hulls = expected_hulls;
        out_candidate.valid = true;
        out_candidate.status_reason = SplineMeshStatusReason::None;
        return true;
    }

    uint32_t SplineCollisionSystem::CountOwnedBodies(const ModelCollisionProxyComponent *proxy) const
    {
        if (!proxy)
            return 0u;

        uint32_t count = 0u;
        for (int i = 0; i < proxy->bodies.GetCount(); ++i)
        {
            if (IsSplineOwnedBody(proxy->bodies[i]))
                ++count;
        }
        return count;
    }

    uint32_t SplineCollisionSystem::RemoveOwnedBodies(ModelCollisionProxyComponent *proxy)
    {
        if (!proxy || proxy->bodies.IsEmpty())
            return 0u;

        ValueArray<ModelCollisionBody> kept_bodies;
        ValueArray<math::Vector3f> kept_hulls;
        kept_bodies.Reserve(proxy->bodies.GetCount());
        kept_hulls.Reserve(proxy->hulls.GetCount());

        uint32_t removed = 0u;
        for (int i = 0; i < proxy->bodies.GetCount(); ++i)
        {
            ModelCollisionBody body = proxy->bodies[i];
            if (IsSplineOwnedBody(body))
            {
                ++removed;
                continue;
            }

            if (body.hull_vertex_count > 0u)
            {
                const uint64_t offset = body.hull_vertex_offset;
                const uint64_t end = offset + body.hull_vertex_count;
                if (end <= static_cast<uint64_t>(proxy->hulls.GetCount()))
                {
                    const uint32_t new_offset = static_cast<uint32_t>(kept_hulls.GetCount());
                    for (uint32_t v = 0u; v < body.hull_vertex_count; ++v)
                        kept_hulls.Add(proxy->hulls[static_cast<int>(offset + v)]);
                    body.hull_vertex_offset = new_offset;
                }
                else
                {
                    body.hull_vertex_offset = 0u;
                    body.hull_vertex_count = 0u;
                }
            }
            else
            {
                body.hull_vertex_offset = 0u;
            }

            kept_bodies.Add(body);
        }

        if (removed == 0u)
            return 0u;

        proxy->bodies.Clear();
        proxy->hulls.Clear();
        if (!kept_bodies.IsEmpty())
            proxy->bodies.Add(kept_bodies.GetData(), kept_bodies.GetCount());
        if (!kept_hulls.IsEmpty())
            proxy->hulls.Add(kept_hulls.GetData(), kept_hulls.GetCount());

        return removed;
    }

    bool SplineCollisionSystem::SinksEqual(const ValueArray<SinkRef> &sinks) const
    {
        if (sinks.GetCount() != last_sinks_.GetCount())
            return false;

        for (int i = 0; i < sinks.GetCount(); ++i)
        {
            if (sinks[i].owner != last_sinks_[i].owner
             || sinks[i].sink != last_sinks_[i].sink)
                return false;
        }
        return true;
    }

    void SplineCollisionSystem::Reset()
    {
        component_states_.Clear();
        last_sinks_.Clear();
        component_segments_ = 0u;
        next_collision_revision_ = 1u;
    }

    void SplineCollisionSystem::SyncWorld(ECSCoreContext *world)
    {
        if (!world)
            return;

        SplineMeshBakeSystem *bake = world->GetSystem<SplineMeshBakeSystem>().get();
        if (!bake)
            return;

        ValueArray<SinkRef> sinks;
        world->GetSystemRegistry().ForEachRegisteredSystem([&sinks](System *system)
        {
            if (!system)
                return;
            if (auto *sink = dynamic_cast<ICollisionProxySink *>(system))
                sinks.Add(SinkRef{system, sink});
        });

        const bool sink_set_changed = !SinksEqual(sinks);
        if (sink_set_changed)
            last_sinks_ = sinks;
        const bool force_notify = force_resync_;
        force_resync_ = false;

        const auto notify = [&](Entity *entity, const bool changed) -> bool
        {
            if (!entity || (!changed && !sink_set_changed && !force_notify))
                return true;
            bool all_applied = true;
            for (int i = 0; i < sinks.GetCount(); ++i)
            {
                if (!sinks[i].sink)
                    continue;
                const CollisionProxyApplyResult result = sinks[i].sink->OnCollisionProxyUpdated(entity);
                if (!IsCollisionProxyApplySuccess(result))
                {
                    all_applied = false;
                    MLogWarningF(ECSSupport,
                                 "[SplineCollisionSystem] backend rejected proxy update: result={} entity={}",
                                 GetCollisionProxyApplyResultName(result),
                                 static_cast<uint32_t>(entity->GetEntityID().index));
                }
            }
            if (!all_applied)
                force_resync_ = true;
            return all_applied;
        };

        uint32_t total_segments = 0u;
        ValueArray<EntityID> alive;
        const auto sync_one = [&](Entity *entity, const SplineLocalCacheSnapshot *snapshot,
                                  const bool instanced, auto *component)
        {
            if (!entity || !component)
                return;

            const EntityID entity_id = entity->GetEntityID();
            alive.Add(entity_id);

            const bool enabled = component->enabled;
            const bool enable_collision = component->enable_collision;
            const float width_scale = component->collision_width_scale;
            const float thickness_scale = component->collision_thickness_scale;
            const uint64_t component_generation = component->mount_generation;

            const bool has_collision = enabled && enable_collision && snapshot
                && snapshot->valid && snapshot->drawable
                && !snapshot->bindings.IsEmpty()
                && snapshot->section_count != 0u;

            SourceState *state = component_states_.GetValuePointerByKey(entity_id);
            if (!has_collision)
            {
                bool changed = false;
                if (state)
                {
                    changed = RemoveOwnedBodies(GetModelCollisionProxy(entity)) > 0u;
                    if (!notify(entity, changed))
                    {
                        total_segments += state->expected_bodies;
                        return;
                    }
                    component_states_.DeleteByKey(entity_id);
                }
                component->collision_revision = 0u;
                return;
            }

            const uint64_t serial = snapshot->serial;
            bool rebuild = !state
                || state->snapshot_serial != serial
                || state->component_generation != component_generation
                || state->instanced != instanced
                || state->enable_collision != enable_collision
                || state->width_scale != width_scale
                || state->thickness_scale != thickness_scale;

            ModelCollisionProxyComponent *proxy = GetModelCollisionProxy(entity);
            if (!rebuild && state)
            {
                const uint32_t owned = CountOwnedBodies(proxy);
                if (!proxy || owned != state->expected_bodies || owned == 0u)
                    rebuild = true;
            }

            if (!rebuild)
            {
                if (notify(entity, false))
                    component->collision_revision = state->confirmed_revision;
                total_segments += state->expected_bodies;
                return;
            }

            const float effective_width_scale = width_scale > 0.0f ? width_scale : 1.0f;
            const float effective_thickness_scale = thickness_scale > 0.0f ? thickness_scale : 1.0f;
            SplineCollisionCandidate candidate{};
            if (!BuildSplineCollisionCandidate(*snapshot,
                                               effective_width_scale,
                                               effective_thickness_scale,
                                               candidate))
            {
                // Reject the whole batch without touching the previous proxy or
                // revision; the next tick retries the latest local snapshot.
                if (state && proxy && CountOwnedBodies(proxy) == state->expected_bodies)
                    total_segments += state->expected_bodies;
                return;
            }

            ValueArray<ModelCollisionBody> merged_bodies;
            ValueArray<math::Vector3f> merged_hulls;
            merged_bodies.Reserve((proxy ? proxy->bodies.GetCount() : 0)
                                  + candidate.bodies.GetCount());
            merged_hulls.Reserve((proxy ? proxy->hulls.GetCount() : 0)
                                 + candidate.hulls.GetCount());

            if (proxy)
            {
                for (int i = 0; i < proxy->bodies.GetCount(); ++i)
                {
                    ModelCollisionBody body = proxy->bodies[i];
                    if (IsSplineOwnedBody(body))
                        continue;
                    if (body.hull_vertex_count > 0u)
                    {
                        const uint64_t offset = body.hull_vertex_offset;
                        const uint64_t end = offset + body.hull_vertex_count;
                        if (end <= static_cast<uint64_t>(proxy->hulls.GetCount()))
                        {
                            body.hull_vertex_offset =
                                static_cast<uint32_t>(merged_hulls.GetCount());
                            for (uint32_t v = 0u; v < body.hull_vertex_count; ++v)
                                merged_hulls.Add(proxy->hulls[static_cast<int>(offset + v)]);
                        }
                        else
                        {
                            body.hull_vertex_offset = 0u;
                            body.hull_vertex_count = 0u;
                        }
                    }
                    else
                    {
                        body.hull_vertex_offset = 0u;
                    }
                    merged_bodies.Add(body);
                }
            }

            const uint32_t added = static_cast<uint32_t>(candidate.bodies.GetCount());
            const uint32_t hull_base = static_cast<uint32_t>(merged_hulls.GetCount());
            for (int i = 0; i < candidate.bodies.GetCount(); ++i)
            {
                ModelCollisionBody body = candidate.bodies[i];
                body.hull_vertex_offset += hull_base;
                merged_bodies.Add(body);
            }
            if (!candidate.hulls.IsEmpty())
                merged_hulls.Add(candidate.hulls.GetData(), candidate.hulls.GetCount());

            if (!proxy)
                proxy = entity->AddComponent<ModelCollisionProxyComponent>();
            if (!proxy)
                return;

            // Atomic publication: all hulls were built and merged off-proxy already.
            proxy->bodies = merged_bodies;
            proxy->hulls = merged_hulls;

            if (!notify(entity, true))
            {
                // Keep the old SourceState/revision; the next tick must rebuild and
                // retry the backend with the same candidate rather than report success.
                if (state)
                    total_segments += state->expected_bodies;
                return;
            }

            const uint64_t confirmed_revision = next_collision_revision_++;

            SourceState new_state;
            new_state.snapshot_serial = serial;
            new_state.confirmed_revision = confirmed_revision;
            new_state.component_generation = component_generation;
            new_state.expected_bodies = added;
            new_state.instanced = instanced;
            new_state.enable_collision = enable_collision;
            new_state.width_scale = width_scale;
            new_state.thickness_scale = thickness_scale;
            component_states_[entity_id] = new_state;

            component->collision_revision = confirmed_revision;
            total_segments += added;
        };

        ValueArray<SplineMeshComponent *> single_components;
        world->GetComponents<SplineMeshComponent>(single_components);
        for (int i = 0; i < single_components.GetCount(); ++i)
        {
            SplineMeshComponent *component = single_components[i];
            if (!component || !component->GetOwner())
                continue;
            const EntityID id = component->GetOwnerID();
            sync_one(component->GetOwner(), bake->GetLocalSnapshot(id), false, component);
        }

        ValueArray<InstancedSplineMeshComponent *> instanced_components;
        world->GetComponents<InstancedSplineMeshComponent>(instanced_components);
        for (int i = 0; i < instanced_components.GetCount(); ++i)
        {
            InstancedSplineMeshComponent *component = instanced_components[i];
            if (!component || !component->GetOwner())
                continue;
            const EntityID id = component->GetOwnerID();
            sync_one(component->GetOwner(), bake->GetInstancedLocalSnapshot(id), true, component);
        }

        ValueArray<EntityID> dead;
        for (const auto &pair : component_states_)
        {
            bool found = false;
            for (int i = 0; i < alive.GetCount(); ++i)
            {
                if (alive[i] == pair.first)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
                dead.Add(pair.first);
        }

        for (int i = 0; i < dead.GetCount(); ++i)
        {
            Entity *entity = world->GetEntity(dead[i]);
            const bool changed = entity
                && RemoveOwnedBodies(GetModelCollisionProxy(entity)) > 0u;
            if (changed && !notify(entity, true))
                continue;
            component_states_.DeleteByKey(dead[i]);
        }

        component_segments_ = total_segments;
    }
}
