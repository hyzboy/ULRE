#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/render/WorldDomainQuery.h>
#include <hgl/ecs/components/DynamicMeshComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderSystem.h>
#include <hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include <hgl/ecs/support/spline/SplineMeshRenderSystem.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/support/instance/InstanceRenderSystem.h>
#include <hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include <hgl/ecs/support/particle/ParticleRenderSystem.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/ecs/support/text/TextCollectSystem.h>
#include <hgl/ecs/support/text/TextBuildSystem.h>
#include <hgl/ecs/support/text/TextSyncSystem.h>
#include <hgl/ecs/support/text/TextRenderSystem.h>
#include <hgl/ecs/support/text/TextOverlayRenderSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/ecs/support/line/LineBuildSystem.h>
#include <hgl/ecs/support/line/LineRenderSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/support/line/SimpleLineCollectSystem.h>
#include <hgl/ecs/support/line/SimpleLineBuildSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderSystem.h>
#include <hgl/ecs/support/pipeline/RenderPipelineBase.h>

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    const RenderPipelineBase *FindRegisteredPipeline(const ECSContext &world, const AnsiString &name)
    {
        // WorldRenderPipelineRegistry currently exposes only a non-const read accessor;
        // this query never mutates the registry or returns its pointer.
        return const_cast<WorldRenderPipelineRegistry &>(world.PipelineRegistry()).Get(name);
    }

    template<typename T>
    void ProbeRequiredSystem(const ECSContext &world,
                             uint32_t &required,
                             uint32_t &present,
                             uint32_t &enabled)
    {
        ++required;
        auto system = world.GetSystem<T>();
        if (!system)
            return;
        ++present;
        if (system->IsEnabled())
            ++enabled;
    }

    DomainQueryReason MapDynamicMeshStatus(const scene::DynamicMeshStatus status)
    {
        switch (status)
        {
            case scene::DynamicMeshStatus::Ok:
                return DomainQueryReason::None;
            case scene::DynamicMeshStatus::PartOverflow:
            case scene::DynamicMeshStatus::NotValidated:
                return DomainQueryReason::PublishFailed;
            default:
                return DomainQueryReason::InvalidInput;
        }
    }

    DomainQueryReason MapSplineStatus(const SplineMeshStatusReason reason)
    {
        switch (reason)
        {
            case SplineMeshStatusReason::None:
                return DomainQueryReason::None;
            case SplineMeshStatusReason::WaitingResources:
                return DomainQueryReason::WaitingResources;
            case SplineMeshStatusReason::InvalidCurve:
                return DomainQueryReason::InvalidCurve;
            case SplineMeshStatusReason::InvalidForwardAxis:
                return DomainQueryReason::InvalidForwardAxis;
            case SplineMeshStatusReason::UnsupportedTransform:
                return DomainQueryReason::UnsupportedTransform;
            case SplineMeshStatusReason::InvalidSections:
                return DomainQueryReason::InvalidSections;
            case SplineMeshStatusReason::EmptyCurve:
                return DomainQueryReason::EmptyInput;
            case SplineMeshStatusReason::Disabled:
                return DomainQueryReason::Disabled;
            default:
                return DomainQueryReason::PublishFailed;
        }
    }

    DomainQueryReason AssemblyFailureReason(const DomainCapabilities &caps)
    {
        if (!caps.group_installed)
            return DomainQueryReason::GroupNotInstalled;
        if (!caps.pipeline_registered)
            return DomainQueryReason::PipelineMissing;
        return DomainQueryReason::AssemblyIncomplete;
    }

    void QueryDynamicMeshMount(const ECSContext &world,
                               const Entity &entity,
                               const ComponentRow::Identity &expected_identity,
                               const DomainCapabilities &caps,
                               DomainMountStatus &out)
    {
        const DynamicMeshComponent *component = entity.GetComponent<DynamicMeshComponent>();
        if (!component)
        {
            out.state = DomainMountState::Missing;
            out.reason = DomainQueryReason::ComponentMissing;
            return;
        }

        const ComponentRow::Identity identity = component->GetIdentity(ComponentType::DynamicMesh);
        if (expected_identity.IsValid() && !(identity == expected_identity))
        {
            out.state = DomainMountState::Stale;
            out.reason = DomainQueryReason::StaleMount;
            return;
        }

        out.identity = identity;
        out.has_mount = true;

        const DynamicMeshRenderPipeline *pipeline = nullptr;
        if (const RenderPipelineBase *base = FindRegisteredPipeline(world, DynamicMeshRenderPipeline::kName))
            pipeline = dynamic_cast<const DynamicMeshRenderPipeline *>(base);

        DynamicMeshMountStats record{};
        const bool have_record = pipeline && pipeline->GetMountStats(identity, record);

        out.requested_revision = component->requested_revision;
        out.vertex_count = component->data.GetVertexCount();
        out.index_count = component->data.GetIndexCount();
        out.source_status = static_cast<uint8_t>(component->last_status);
        out.record_exists = have_record;
        if (have_record)
        {
            out.requested_revision = record.requested_revision;
            out.published_revision = record.published_revision;
            out.pipeline_revision = record.published_revision;
            out.retirement_pending = record.retirement_pending;
            out.drawable = record.drawable && record.transform_bound;
            out.dirty = record.pending_build
                || record.requested_revision != record.published_revision;
            out.vertex_count = record.cpu_vertex_count;
            out.index_count = record.cpu_index_count;
            if (record.last_failure == DynamicMeshMountFailure::InvalidInput
                && record.last_status != scene::DynamicMeshStatus::Ok)
                out.source_status = static_cast<uint8_t>(record.last_status);
        }
        else
        {
            out.published_revision = 0u;
            out.dirty = true;
            out.drawable = false;
        }

        if (caps.assembly != DomainAssemblyState::Assembled)
        {
            out.state = DomainMountState::NotAssembled;
            out.reason = AssemblyFailureReason(caps);
            return;
        }

        if (!component->enabled || (have_record && !record.enabled))
        {
            out.state = DomainMountState::Disabled;
            out.reason = DomainQueryReason::Disabled;
            out.drawable = false;
            return;
        }

        if (component->last_status != scene::DynamicMeshStatus::Ok
            || (have_record && record.last_failure == DynamicMeshMountFailure::InvalidInput))
        {
            out.state = DomainMountState::Failed;
            const scene::DynamicMeshStatus status =
                component->last_status != scene::DynamicMeshStatus::Ok
                    ? component->last_status : record.last_status;
            out.reason = MapDynamicMeshStatus(status);
            return;
        }

        const bool empty_input = out.vertex_count == 0u && out.index_count == 0u;
        if (empty_input)
        {
            out.drawable = false;
            if (have_record && record.last_sync_ok
                && record.last_failure == DynamicMeshMountFailure::None
                && !record.pending_build
                && record.published_revision == record.requested_revision)
            {
                out.state = DomainMountState::Published;
                out.reason = DomainQueryReason::EmptyInput;
                out.dirty = false;
            }
            else
            {
                out.state = DomainMountState::Pending;
                out.reason = DomainQueryReason::EmptyInput;
                out.dirty = true;
            }
            return;
        }

        if (!have_record)
        {
            out.state = DomainMountState::Pending;
            out.drawable = false;
            out.dirty = true;
            return;
        }

        if (record.last_failure == DynamicMeshMountFailure::ResourceUnavailable
            || record.last_failure == DynamicMeshMountFailure::NoInitialVersion)
        {
            out.state = DomainMountState::Pending;
            out.reason = DomainQueryReason::WaitingResources;
            out.dirty = true;
            return;
        }

        if (record.last_sync_ok
            && record.last_failure == DynamicMeshMountFailure::None
            && !record.pending_build
            && record.published_revision == record.requested_revision)
        {
            out.state = DomainMountState::Published;
            out.reason = DomainQueryReason::None;
            out.dirty = false;
        }
        else
        {
            out.state = DomainMountState::Pending;
            out.reason = DomainQueryReason::None;
            out.dirty = true;
        }
    }

    void QuerySplineMeshMount(const ECSContext &world,
                              const Entity &entity,
                              const ComponentType type,
                              const ComponentRow::Identity &expected_identity,
                              const DomainCapabilities &caps,
                              DomainMountStatus &out)
    {
        const bool instanced = type == ComponentType::InstancedSplineMesh;
        const SplineMeshComponent *single_component =
            instanced ? nullptr : entity.GetComponent<SplineMeshComponent>();
        const InstancedSplineMeshComponent *instanced_component =
            instanced ? entity.GetComponent<InstancedSplineMeshComponent>() : nullptr;
        if (!single_component && !instanced_component)
        {
            out.state = DomainMountState::Missing;
            out.reason = DomainQueryReason::ComponentMissing;
            return;
        }

        const ComponentRow::Identity identity = single_component
            ? single_component->GetIdentity(type)
            : instanced_component->GetIdentity(type);
        if (expected_identity.IsValid() && !(identity == expected_identity))
        {
            out.state = DomainMountState::Stale;
            out.reason = DomainQueryReason::StaleMount;
            return;
        }

        out.identity = identity;
        out.has_mount = true;

        const bool enabled = single_component ? single_component->enabled : instanced_component->enabled;
        const uint64_t requested_revision = single_component
            ? single_component->requested_revision
            : instanced_component->requested_revision;
        const uint64_t cpu_revision = single_component
            ? single_component->cpu_revision
            : instanced_component->cpu_revision;
        const uint64_t component_published_revision = single_component
            ? single_component->published_revision
            : instanced_component->published_revision;
        const uint64_t collision_revision = single_component
            ? single_component->collision_revision
            : instanced_component->collision_revision;
        const SplineMeshStatusReason status = single_component
            ? single_component->status_reason
            : instanced_component->status_reason;

        out.requested_revision = requested_revision;
        out.cpu_revision = cpu_revision;
        out.published_revision = component_published_revision;
        out.collision_revision = collision_revision;
        out.source_status = static_cast<uint8_t>(status);
        out.instance_count = instanced
            ? instanced_component->GetInstanceCount()
            : 1u;

        const SplineLocalCacheSnapshot *snapshot = nullptr;
        if (auto bake = world.GetSystem<SplineMeshBakeSystem>())
        {
            snapshot = instanced
                ? bake->GetInstancedLocalSnapshot(entity.GetEntityID())
                : bake->GetLocalSnapshot(entity.GetEntityID());
            if (snapshot)
            {
                out.section_count = snapshot->section_count;
                out.instance_count = snapshot->instance_count;
            }
        }

        const SplineMeshRenderPipeline *pipeline = nullptr;
        if (const RenderPipelineBase *base = FindRegisteredPipeline(world, SplineMeshRenderPipeline::kName))
            pipeline = dynamic_cast<const SplineMeshRenderPipeline *>(base);

        SplineMeshRecordStats record{};
        bool have_record = false;
        if (pipeline)
            have_record = pipeline->GetComponentRecordStats(entity.GetEntityID(), record);

        out.dirty = requested_revision != cpu_revision;
        if (have_record)
        {
            out.record_exists = record.exists;
            out.drawable = record.drawable;
            out.dirty = out.dirty || record.dirty;
            out.retirement_pending = record.retirement_pending;
            out.pipeline_revision = record.revision;
            out.published_revision = record.published_revision;
            out.section_count = record.section_count;
            out.instance_count = record.instance_count;
            if (record.instanced != instanced)
            {
                out.state = DomainMountState::Stale;
                out.reason = DomainQueryReason::StalePublication;
                return;
            }
        }

        if (!enabled || status == SplineMeshStatusReason::Disabled)
        {
            out.state = DomainMountState::Disabled;
            out.reason = DomainQueryReason::Disabled;
            return;
        }

        if (caps.assembly != DomainAssemblyState::Assembled)
        {
            out.state = DomainMountState::NotAssembled;
            out.reason = AssemblyFailureReason(caps);
            return;
        }

        if (status == SplineMeshStatusReason::WaitingResources)
        {
            out.state = DomainMountState::Pending;
            out.reason = DomainQueryReason::WaitingResources;
            out.dirty = true;
            return;
        }

        const DomainQueryReason failure = MapSplineStatus(status);
        if (failure != DomainQueryReason::None)
        {
            out.state = DomainMountState::Failed;
            out.reason = failure;
            return;
        }

        if (requested_revision != cpu_revision)
        {
            out.state = DomainMountState::Pending;
            out.dirty = true;
            return;
        }

        const bool snapshot_drawable = snapshot
            && snapshot->valid
            && snapshot->drawable
            && !snapshot->bindings.IsEmpty();

        if (!snapshot_drawable)
        {
            if (!have_record && component_published_revision != 0u)
            {
                out.state = DomainMountState::Stale;
                out.reason = DomainQueryReason::StalePublication;
                return;
            }
            out.state = DomainMountState::Pending;
            out.dirty = true;
            return;
        }

        if (!have_record && component_published_revision != 0u)
        {
            if (snapshot->cpu_revision > component_published_revision)
            {
                out.state = DomainMountState::Pending;
                out.dirty = true;
                return;
            }
            out.state = DomainMountState::Stale;
            out.reason = DomainQueryReason::StalePublication;
            return;
        }

        if (have_record
            && record.drawable
            && record.published_revision != 0u
            && record.published_revision == snapshot->cpu_revision
            && component_published_revision == record.published_revision)
        {
            out.state = DomainMountState::Published;
            out.dirty = false;
            return;
        }

        out.state = DomainMountState::Pending;
        out.dirty = true;
    }
}

namespace hgl::ecs
{
    DomainCapabilities ECSContext::QueryDomainCapabilities(const ComponentType component_type) const
    {
        DomainCapabilities out{};
        out.component_type = component_type;

        const ComponentTypeInfo *info = GetComponentTypeInfo(component_type);
        out.type_registered = info != nullptr && IsValidComponentType(component_type);
        if (!out.type_registered)
            return out;

        out.world_scoped = info->scope == ComponentScope::World;
        out.group = GetComponentGroup(component_type);
        if (out.group != SystemGroupID::None)
        {
            const RenderGroupStatus group_status = QueryRenderGroup(out.group);
            out.group_installed = group_status.installed;
            out.group_tracked_system_count = group_status.tracked_system_count;
            out.group_enabled_tracked_system_count = group_status.enabled_tracked_system_count;
        }

        uint32_t required = 0u;
        uint32_t present = 0u;
        uint32_t enabled_required = 0u;

        switch (component_type)
        {
            case ComponentType::DynamicMesh:
                out.supported = true;
                out.mount_record_observable = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, DynamicMeshRenderPipeline::kName) != nullptr;
                ProbeRequiredSystem<DynamicMeshBuildSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<DynamicMeshRenderSystem>(*this, required, present, enabled_required);
                break;

            case ComponentType::SplineMesh:
            case ComponentType::InstancedSplineMesh:
                out.supported = true;
                out.mount_record_observable = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, SplineMeshRenderPipeline::kName) != nullptr;
                ProbeRequiredSystem<SplineMeshBakeSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<SplineMeshBuildSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<SplineMeshRenderSystem>(*this, required, present, enabled_required);
                break;

            case ComponentType::InstanceBatch:
                out.supported = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, InstanceRenderPipeline::kName) != nullptr;
                ProbeRequiredSystem<InstanceBuildSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<InstanceRenderSystem>(*this, required, present, enabled_required);
                break;

            case ComponentType::ParticleEmitter:
                out.supported = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, ParticleRenderPipeline::kName) != nullptr;
                ProbeRequiredSystem<ParticleSimulationSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<ParticleRenderSystem>(*this, required, present, enabled_required);
                break;

            case ComponentType::Text:
                out.supported = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, AnsiString("Text")) != nullptr;
                ProbeRequiredSystem<TextCollectSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<TextBuildSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<TextSyncSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<TextRenderSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<TextOverlayRenderSystem>(*this, required, present, enabled_required);
                break;

            case ComponentType::Lines:
                out.supported = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, LineRenderPipeline::kName) != nullptr;
                ProbeRequiredSystem<LineCollectSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<LineBuildSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<LineRenderSystem>(*this, required, present, enabled_required);
                break;

            case ComponentType::SimpleLines:
                out.supported = true;
                out.pipeline_registered = FindRegisteredPipeline(*this, SimpleLineRenderPipeline::kName) != nullptr;
                ProbeRequiredSystem<SimpleLineCollectSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<SimpleLineBuildSystem>(*this, required, present, enabled_required);
                ProbeRequiredSystem<SimpleLineRenderSystem>(*this, required, present, enabled_required);
                break;

            default:
                break;
        }

        if (!out.supported)
            return out;

        out.required_system_count = required;
        out.enabled_required_system_count = enabled_required;
        out.systems_present = required > 0u && present == required;
        out.systems_enabled = required > 0u && enabled_required == required;

        const bool group_ok = out.group == SystemGroupID::None || out.group_installed;
        if (out.type_registered
            && out.world_scoped
            && group_ok
            && out.pipeline_registered
            && out.systems_present)
        {
            out.assembly = DomainAssemblyState::Assembled;
        }
        else if (group_ok && (out.group_installed
                 || out.pipeline_registered
                 || present > 0u
                 || out.group_tracked_system_count > 0u))
        {
            out.assembly = DomainAssemblyState::Partial;
        }

        return out;
    }

    DomainMountStatus ECSContext::QueryDomainMount(const DomainMountQuery &query) const
    {
        DomainMountStatus out{};
        out.entity = query.entity;
        out.component_type = query.component_type;

        const DomainCapabilities caps = QueryDomainCapabilities(query.component_type);
        out.assembly = caps.assembly;
        out.group_installed = caps.group_installed;
        out.pipeline_registered = caps.pipeline_registered;

        if (!caps.supported)
        {
            out.state = DomainMountState::NotAssembled;
            out.reason = DomainQueryReason::UnsupportedComponentType;
            return out;
        }

        if (query.expected_identity.IsValid()
            && (query.expected_identity.entity != query.entity
                || query.expected_identity.type != query.component_type))
        {
            out.state = DomainMountState::Failed;
            out.reason = DomainQueryReason::IdentityMismatch;
            return out;
        }

        const Entity *entity = GetEntity(query.entity);
        if (!entity)
        {
            if (query.expected_identity.IsValid())
            {
                out.state = DomainMountState::Stale;
                out.reason = DomainQueryReason::StaleMount;
            }
            else
            {
                out.state = DomainMountState::Missing;
                out.reason = DomainQueryReason::InvalidEntity;
            }
            return out;
        }

        if (entity->GetComponentRow(query.component_type) == 0u)
        {
            if (query.expected_identity.IsValid())
            {
                out.state = DomainMountState::Stale;
                out.reason = DomainQueryReason::StaleMount;
            }
            else
            {
                out.state = DomainMountState::Missing;
                out.reason = DomainQueryReason::ComponentMissing;
            }
            return out;
        }

        if (query.component_type == ComponentType::DynamicMesh)
            QueryDynamicMeshMount(*this, *entity, query.expected_identity, caps, out);
        else if (query.component_type == ComponentType::SplineMesh
              || query.component_type == ComponentType::InstancedSplineMesh)
            QuerySplineMeshMount(*this, *entity, query.component_type, query.expected_identity, caps, out);
        else
        {
            out.state = DomainMountState::NotAssembled;
            out.reason = DomainQueryReason::UnsupportedComponentType;
        }

        return out;
    }

    DomainMountStatus ECSContext::QueryDomainMount(const EntityID entity, const ComponentType component_type) const
    {
        DomainMountQuery query{};
        query.entity = entity;
        query.component_type = component_type;
        return QueryDomainMount(query);
    }

    RenderGroupStatus ECSContext::QueryRenderGroup(const SystemGroupID group) const
    {
        RenderGroupStatus out{};
        out.group = group;

        if (group == SystemGroupID::None
            || static_cast<uint32_t>(group) >= kSystemGroupCount)
        {
            return out;
        }

        out.valid = true;
        out.installed = GetSystemRegistry().IsSystemGroupInstalled(ToSystemGroupKey(group));

        for (uint32_t index = 1u; index < COMPONENT_TYPE_COUNT; ++index)
        {
            const ComponentType type = static_cast<ComponentType>(index);
            if (GetComponentGroup(type) != group)
                continue;

            ++out.component_type_count;
            ForEachAliveEntity([&out, type](const Entity *entity)
            {
                if (entity && entity->GetComponentRow(type) != 0u)
                    ++out.component_count;
            });
        }

        const char *group_name = SystemGroupName(group);
        // SystemRegistry exposes a non-const iteration view only; this query reads it without mutation.
        const_cast<SystemRegistry &>(GetSystemRegistry()).ForEachRegisteredSystem(
            [&out, group_name](System *system)
            {
                if (!system)
                    return;
                if (!SystemGroupNameEquals(system->GetRenderElementType().c_str(), group_name))
                    return;
                ++out.tracked_system_count;
                if (system->IsEnabled())
                    ++out.enabled_tracked_system_count;
            });

        out.tracked_systems_enabled = out.tracked_system_count > 0u
            && out.enabled_tracked_system_count == out.tracked_system_count;
        out.active = out.installed && out.component_count > 0u;
        return out;
    }

    bool ECSContext::QueryParticleRenderStats(ParticleRenderStats &out) const
    {
        out = ParticleRenderStats{};
        const RenderPipelineBase *pipeline = FindRegisteredPipeline(*this, ParticleRenderPipeline::kName);
        if (!pipeline)
            return false;
        const auto *particle = dynamic_cast<const ParticleRenderPipeline *>(pipeline);
        return particle && particle->GetStats(out);
    }

    bool ECSContext::QueryTextResourceStats(const hgl::FontAggregateHandle font_handle,
                                            const ::hgl::mtl::RenderLayer layer,
                                            TextRenderStats &out) const
    {
        out = TextRenderStats{};
        const RenderPipelineBase *pipeline = FindRegisteredPipeline(*this, AnsiString("Text"));
        if (!pipeline)
            return false;
        const auto *text = dynamic_cast<const TextRenderPipeline *>(pipeline);
        return text && text->GetResourceStats(font_handle, layer, out);
    }
}
