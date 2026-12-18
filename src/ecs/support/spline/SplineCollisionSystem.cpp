#include<hgl/ecs/support/spline/SplineCollisionSystem.h>
#include<hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include<hgl/curve/CurvePath.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/math/Vector.h>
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

        bool BuildSectionHull(const hgl::curve::SplineMeshSection &s,
                              const hgl::curve::SplineDeformParams &params,
                              const SplineCollisionBindingDesc &binding,
                              const math::Vector3f &source_bounds_min,
                              const math::Vector3f &source_bounds_max,
                              const uint32_t section_count,
                              math::Vector3f &out_center,
                              math::Vector3f out_corners[8])
        {
            const math::Vector3f mid = (s.start_position + s.end_position) * 0.5f;
            const math::Vector3f chord = s.end_position - s.start_position;
            const float chord_len = glm::length(chord);
            const math::Vector3f tangent = SafeNormalize(chord, s.start_tangent);
            const math::Vector3f normal = SafeNormalize(s.start_normal, math::Vector3f(1.0f, 0.0f, 0.0f));
            const math::Vector3f binormal = SafeNormalize(s.start_binormal, math::Vector3f(0.0f, 1.0f, 0.0f));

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

            const float half_tangent = chord_len * 0.5f
                + axis_span / (2.0f * static_cast<float>(section_count));
            float width_factor = s.start_width;
            if(s.end_width > width_factor)
                width_factor = s.end_width;
            if(width_factor < 0.0f)
                width_factor = -width_factor;
            if(!(width_factor > 1e-6f) || !std::isfinite(width_factor))
                width_factor = 1.0f;
            float ns = 1.0f;
            float bs = 1.0f;
            GetSideAxes(params.forward_axis, s.start_scale, ns, bs);
            const float lateral_scale = ns * width_factor;
            ScaleRange(normal_min, normal_max, lateral_scale * binding.width_scale);
            ScaleRange(binormal_min, binormal_max, bs * binding.thickness_scale);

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
            out_center = mid + normal * normal_center + binormal * binormal_center;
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
                    }
                }
            }
            return chord_len > 0.0f;
        }
    }

    bool SplineCollisionSystem::Bind(const uint32_t mesh_id, Entity *entity, const SplineCollisionBindingDesc &desc)
    {
        if(mesh_id == 0u || !entity)
            return false;

        for(int i = 0; i < bindings_.GetCount(); ++i)
        {
            if(bindings_[i].mesh_id == mesh_id)
            {
                bindings_[i].entity = entity;
                bindings_[i].desc = desc;
                bindings_[i].last_synced_revision = 0u;
                return true;
            }
        }

        Binding binding;
        binding.mesh_id = mesh_id;
        binding.entity = entity;
        binding.desc = desc;
        bindings_.Add(binding);
        return true;
    }

    bool SplineCollisionSystem::Unbind(const uint32_t mesh_id)
    {
        for(int i = 0; i < bindings_.GetCount(); ++i)
        {
            if(bindings_[i].mesh_id == mesh_id)
            {
                bindings_.Delete(i);
                return true;
            }
        }
        return false;
    }

    void SplineCollisionSystem::Clear()
    {
        bindings_.Clear();
    }

    bool SplineCollisionSystem::GetBinding(const uint32_t mesh_id, Binding &out) const
    {
        for(int i = 0; i < bindings_.GetCount(); ++i)
        {
            if(bindings_[i].mesh_id == mesh_id)
            {
                out = bindings_[i];
                return true;
            }
        }
        return false;
    }

    uint32_t SplineCollisionSystem::GetTotalSyncedSegments() const
    {
        uint32_t total = 0u;
        for(int i = 0; i < bindings_.GetCount(); ++i)
            total += bindings_[i].segment_count;
        return total;
    }

    uint32_t SplineCollisionSystem::SyncMesh(SplineMeshRenderPipeline *pipeline,
                                             const uint32_t mesh_id,
                                             JoltPhysicsSystem *jolt)
    {
        if(!pipeline || mesh_id == 0u)
            return 0u;

        Binding *binding = nullptr;
        for(int i = 0; i < bindings_.GetCount(); ++i)
        {
            if(bindings_[i].mesh_id == mesh_id)
            {
                binding = &bindings_[i];
                break;
            }
        }
        if(!binding || !binding->entity)
            return 0u;

        SplineMeshRecordStats stats{};
        if(!pipeline->GetRecordStats(mesh_id, stats) || !stats.exists || !stats.drawable)
        {
            binding->segment_count = 0u;
            return 0u;
        }
        if(binding->last_synced_revision == stats.published_revision && binding->segment_count > 0u)
            return binding->segment_count;

        ValueArray<hgl::curve::SplineMeshSection> sections;
        hgl::curve::SplineDeformParams params{};
        uint32_t section_count = 0u;
        uint32_t instance_count = 0u;
        if(!pipeline->GetLatestSections(mesh_id, sections, params, section_count, instance_count)
         || section_count == 0u || instance_count == 0u)
        {
            binding->segment_count = 0u;
            return 0u;
        }

        math::Vector3f source_bounds_min;
        math::Vector3f source_bounds_max;
        if(!pipeline->GetSourceBounds(stats.source_id, source_bounds_min, source_bounds_max))
            return 0u;

        ModelCollisionProxyComponent *proxy = GetModelCollisionProxy(binding->entity);
        if(!proxy)
            proxy = binding->entity->AddComponent<ModelCollisionProxyComponent>();
        if(!proxy)
            return 0u;

        proxy->ClearBodies();

        uint32_t added = 0u;
        const int total = sections.GetCount();
        for(int i = 0; i < total; ++i)
        {
            math::Vector3f center;
            math::Vector3f corners[8];
            if(!BuildSectionHull(sections[i], params, binding->desc,
                                 source_bounds_min, source_bounds_max,
                                 section_count, center, corners))
                continue;
            if(proxy->AddConvexHull(corners, 8u, center) != ModelCollisionProxyComponent::kInvalidBodyIndex)
                ++added;
        }

        binding->segment_count = added;
        binding->last_synced_revision = stats.published_revision;

        if(jolt && added > 0u)
            jolt->CreateOrUpdateBody(binding->entity);
        return added;
    }

    uint32_t SplineCollisionSystem::SyncAll(SplineMeshRenderPipeline *pipeline, JoltPhysicsSystem *jolt)
    {
        uint32_t total = 0u;
        for(int i = 0; i < bindings_.GetCount(); ++i)
            total += SyncMesh(pipeline, bindings_[i].mesh_id, jolt);
        return total;
    }
}
