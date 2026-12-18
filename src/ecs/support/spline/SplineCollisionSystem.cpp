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

        bool BuildSectionHull(const hgl::curve::SplineMeshSection &s,
                              const hgl::curve::SplineDeformParams &params,
                              const SplineMeshSourceDesc &source,
                              const SplineCollisionBindingDesc &binding,
                              math::Vector3f &out_center,
                              math::Vector3f out_corners[8])
        {
            const math::Vector3f mid = (s.start_position + s.end_position) * 0.5f;
            const math::Vector3f chord = s.end_position - s.start_position;
            const float chord_len = glm::length(chord);
            const math::Vector3f tangent = SafeNormalize(chord, s.start_tangent);
            const math::Vector3f normal = SafeNormalize(s.start_normal, math::Vector3f(1.0f, 0.0f, 0.0f));
            const math::Vector3f binormal = SafeNormalize(s.start_binormal, math::Vector3f(0.0f, 1.0f, 0.0f));

            const float half_tangent = chord_len * 0.5f + source.length / (2.0f * 16.0f);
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
            float normal_extent = 0.5f;
            float binormal_extent = 0.5f;
            switch(source.shape)
            {
                case SplineSourceShape::Tube:
                    normal_extent = source.radius * lateral_scale * binding.width_scale;
                    binormal_extent = source.radius * bs * binding.thickness_scale;
                    break;
                case SplineSourceShape::Ribbon2D:
                    normal_extent = source.width * 0.5f * lateral_scale * binding.width_scale;
                    binormal_extent = glm::max(source.thickness * 0.5f, 0.05f) * bs * binding.thickness_scale;
                    break;
                case SplineSourceShape::Plane:
                    normal_extent = source.width * 0.5f * lateral_scale * binding.width_scale;
                    binormal_extent = glm::max(source.thickness * 0.5f, 0.05f) * bs * binding.thickness_scale;
                    break;
                case SplineSourceShape::Cube:
                default:
                    normal_extent = source.width * 0.5f * lateral_scale * binding.width_scale;
                    binormal_extent = source.thickness * 0.5f * bs * binding.thickness_scale;
                    break;
            }

            out_center = mid;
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

        SplineMeshSourceDesc source{};
        if(!pipeline->GetSourceDesc(stats.source_id, source))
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
            if(!BuildSectionHull(sections[i], params, source, binding->desc, center, corners))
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
