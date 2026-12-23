#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/render/WorldDomainQuery.h>
#include <hgl/ecs/components/DynamicMeshComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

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

    DynamicMeshVertex MakeVertex(float x)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        return v;
    }

    curve::CurveData MakeLineCurve()
    {
        math::Vector3f points[2] = {
            math::Vector3f(0.0f, 0.0f, 0.0f),
            math::Vector3f(0.0f, 2.0f, 0.0f)
        };
        return curve::MakePolylineCurve(points, 2u, false);
    }

    void TestDynamicMeshQuery()
    {
        ECSContext world("DomainQueryDynamic");

        DomainCapabilities caps = world.QueryDomainCapabilities(ComponentType::DynamicMesh);
        Check(caps.component_type == ComponentType::DynamicMesh
              && caps.group == SystemGroupID::DynamicMesh
              && caps.supported && caps.type_registered && caps.world_scoped
              && !caps.group_installed && !caps.pipeline_registered
              && !caps.systems_present && !caps.systems_enabled
              && caps.required_system_count == 2u
              && caps.assembly == DomainAssemblyState::NotAssembled
              && caps.mount_record_observable,
              "DynamicMesh capability starts unassembled and mounts are observable");

        RenderGroupStatus group = world.QueryRenderGroup(SystemGroupID::DynamicMesh);
        Check(group.valid && group.group == SystemGroupID::DynamicMesh
              && !group.installed && !group.active
              && group.component_type_count == 1u && group.component_count == 0u
              && group.tracked_system_count == 0u && !group.tracked_systems_enabled,
              "DynamicMesh render group reports no assembly/activity on empty world");

        Entity *entity = world.CreateEntity("DynamicMeshOwner");
        Check(entity != nullptr, "DynamicMesh owner entity created");
        if (!entity)
            return;

        DynamicMeshComponent *component = entity->AddComponent<DynamicMeshComponent>();
        Check(component != nullptr && component->mount_generation != 0u,
              "DynamicMesh component mounts");
        if (!component)
            return;

        caps = world.QueryDomainCapabilities(ComponentType::DynamicMesh);
        Check(caps.assembly == DomainAssemblyState::Assembled
              && caps.group_installed && caps.pipeline_registered
              && caps.systems_present && caps.systems_enabled
              && caps.required_system_count == 2u && caps.enabled_required_system_count == 2u
              && caps.group_tracked_system_count == 2u
              && caps.group_enabled_tracked_system_count == 2u
              && caps.mount_record_observable,
              "DynamicMesh group installs on mount with observable mount records");

        group = world.QueryRenderGroup(SystemGroupID::DynamicMesh);
        Check(group.installed && group.active && group.component_count == 1u
              && group.tracked_system_count == 2u && group.enabled_tracked_system_count == 2u
              && group.tracked_systems_enabled,
              "DynamicMesh render group reflects active mount and tracked systems");

        const ComponentRow::Identity first_identity =
            component->GetIdentity(ComponentType::DynamicMesh);
        const EntityID entity_id = entity->GetEntityID();

        DomainMountStatus status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Pending
              && status.reason == DomainQueryReason::EmptyInput
              && status.assembly == DomainAssemblyState::Assembled
              && status.has_mount && status.identity == first_identity
              && !status.record_exists && !status.drawable && status.dirty
              && status.requested_revision == 1u && status.published_revision == 0u
              && status.vertex_count == 0u && status.index_count == 0u
              && status.source_status == static_cast<uint8_t>(scene::DynamicMeshStatus::Ok),
              "DynamicMesh fresh mount reports Pending before any real record exists");

        DomainMountQuery query{};
        query.entity = entity_id;
        query.component_type = ComponentType::DynamicMesh;
        query.expected_identity = first_identity;
        status = world.QueryDomainMount(query);
        Check(status.state == DomainMountState::Pending
              && status.has_mount && status.identity == first_identity,
              "DynamicMesh expected identity query observes current mount");

        const DynamicMeshVertex triangle[3] = { MakeVertex(0.0f), MakeVertex(1.0f), MakeVertex(0.0f) };
        const uint32_t indices[3] = { 0u, 1u, 2u };
        Check(component->Set(triangle, 3u, indices, 3u) == scene::DynamicMeshStatus::Ok,
              "DynamicMesh valid Set accepted");
        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Pending
              && status.requested_revision == 2u && status.published_revision == 0u
              && status.vertex_count == 3u && status.index_count == 3u
              && status.dirty,
              "DynamicMesh new revision is Pending with updated counts");

        const uint32_t bad_indices[3] = { 0u, 1u, 3u };
        Check(component->Set(triangle, 3u, bad_indices, 3u)
                  == scene::DynamicMeshStatus::IndexOutOfRange,
              "DynamicMesh invalid Set rejected");
        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Failed
              && status.reason == DomainQueryReason::InvalidInput
              && status.source_status
                    == static_cast<uint8_t>(scene::DynamicMeshStatus::IndexOutOfRange)
              && status.requested_revision == 2u
              && status.vertex_count == 3u,
              "DynamicMesh rejected input reports Failed without losing data");

        Check(component->Set(triangle, 3u, indices, 3u) == scene::DynamicMeshStatus::Ok,
              "DynamicMesh valid Set after failure accepted");
        component->published_revision = component->requested_revision;
        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Pending
              && status.dirty && status.reason == DomainQueryReason::None
              && status.published_revision == 0u && !status.record_exists && !status.drawable
              && status.requested_revision == 3u
              && status.source_status == static_cast<uint8_t>(scene::DynamicMeshStatus::Ok),
              "component metadata cannot fake a published mount record");

        component->enabled = false;
        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Disabled
              && status.reason == DomainQueryReason::Disabled,
              "DynamicMesh disabled mount reports Disabled");
        component->enabled = true;

        DomainMountQuery mismatch = query;
        mismatch.expected_identity.type = ComponentType::Geometry;
        status = world.QueryDomainMount(mismatch);
        Check(status.state == DomainMountState::Failed
              && status.reason == DomainQueryReason::IdentityMismatch,
              "DynamicMesh inconsistent expected identity rejected");

        DynamicMeshComponent *replacement = entity->AddComponent<DynamicMeshComponent>();
        Check(replacement != nullptr
              && replacement->mount_generation > first_identity.generation,
              "DynamicMesh replacement creates a new mount generation");
        if (!replacement)
            return;

        const ComponentRow::Identity replacement_identity =
            replacement->GetIdentity(ComponentType::DynamicMesh);

        query.expected_identity = first_identity;
        status = world.QueryDomainMount(query);
        Check(status.state == DomainMountState::Stale
              && status.reason == DomainQueryReason::StaleMount
              && !status.has_mount && !status.identity.IsValid(),
              "DynamicMesh old mount identity is Stale after replacement");

        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Pending
              && status.identity == replacement_identity
              && status.identity.generation > first_identity.generation,
              "DynamicMesh current query tracks replacement mount only");

        entity->RemoveComponent<DynamicMeshComponent>();
        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Missing
              && status.reason == DomainQueryReason::ComponentMissing
              && !status.has_mount,
              "DynamicMesh removal reports Missing for current query");

        query.expected_identity = replacement_identity;
        status = world.QueryDomainMount(query);
        Check(status.state == DomainMountState::Stale
              && status.reason == DomainQueryReason::StaleMount,
              "DynamicMesh removed mount identity is Stale");

        group = world.QueryRenderGroup(SystemGroupID::DynamicMesh);
        Check(group.installed && !group.active && group.component_count == 0u,
              "DynamicMesh render group becomes inactive after removal");

        world.DestroyEntity(entity_id);
        status = world.QueryDomainMount(entity_id, ComponentType::DynamicMesh);
        Check(status.state == DomainMountState::Missing
              && status.reason == DomainQueryReason::InvalidEntity,
              "DynamicMesh destroyed entity reports Missing");
        status = world.QueryDomainMount(query);
        Check(status.state == DomainMountState::Stale
              && status.reason == DomainQueryReason::StaleMount,
              "DynamicMesh destroyed entity still marks expected mount Stale");

        const DomainMountStatus geometry_status =
            world.QueryDomainMount(entity_id, ComponentType::Geometry);
        Check(geometry_status.state == DomainMountState::NotAssembled
              && geometry_status.reason == DomainQueryReason::UnsupportedComponentType
              && !geometry_status.has_mount,
              "unsupported domain fails closed without leaking pipeline state");

        Check(!world.QueryRenderGroup(SystemGroupID::None).valid,
              "None render group is invalid");

        world.Shutdown();
    }

    void TestSplineQuery()
    {
        ECSContext world("DomainQuerySpline");

        DomainCapabilities caps = world.QueryDomainCapabilities(ComponentType::SplineMesh);
        Check(caps.supported && caps.type_registered && caps.world_scoped
              && caps.group == SystemGroupID::SplineMesh
              && !caps.group_installed && !caps.pipeline_registered
              && !caps.systems_present && caps.required_system_count == 3u
              && caps.assembly == DomainAssemblyState::NotAssembled
              && caps.mount_record_observable,
              "Spline capability starts unassembled before any mount");

        Entity *entity = world.CreateEntity("SplineOwner");
        Check(entity != nullptr, "Spline owner entity created");
        if (!entity)
            return;

        SplineMeshComponent *component = entity->AddComponent<SplineMeshComponent>();
        Check(component != nullptr && component->mount_generation != 0u,
              "SplineMesh component mounts");
        if (!component)
            return;

        const EntityID entity_id = entity->GetEntityID();
        const ComponentRow::Identity single_identity =
            component->GetIdentity(ComponentType::SplineMesh);

        caps = world.QueryDomainCapabilities(ComponentType::SplineMesh);
        Check(caps.assembly == DomainAssemblyState::Assembled
              && caps.group_installed && caps.pipeline_registered
              && caps.systems_present && caps.systems_enabled
              && caps.required_system_count == 3u
              && caps.enabled_required_system_count == 3u,
              "Spline group installs on mount and exposes required systems");

        RenderGroupStatus group = world.QueryRenderGroup(SystemGroupID::SplineMesh);
        Check(group.valid && group.installed && group.active
              && group.component_type_count == 2u && group.component_count == 1u,
              "Spline render group reflects active component mounts");

        DomainMountStatus status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.state == DomainMountState::Pending
              && status.reason == DomainQueryReason::None
              && status.assembly == DomainAssemblyState::Assembled
              && status.has_mount && status.identity == single_identity
              && !status.record_exists && !status.drawable && status.dirty
              && status.requested_revision == 1u && status.cpu_revision == 0u
              && status.published_revision == 0u && status.instance_count == 1u
              && status.source_status == static_cast<uint8_t>(SplineMeshStatusReason::None),
              "Spline fresh mount is Pending before bake/publish");

        component->status_reason = SplineMeshStatusReason::InvalidCurve;
        status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.state == DomainMountState::Failed
              && status.reason == DomainQueryReason::InvalidCurve
              && status.source_status
                    == static_cast<uint8_t>(SplineMeshStatusReason::InvalidCurve),
              "Spline invalid curve reports Failed with source reason");

        component->status_reason = SplineMeshStatusReason::WaitingResources;
        status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.state == DomainMountState::Pending
              && status.reason == DomainQueryReason::WaitingResources,
              "Spline missing resource reports Pending/WaitingResources");

        component->status_reason = SplineMeshStatusReason::None;
        component->enabled = false;
        status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.state == DomainMountState::Disabled
              && status.reason == DomainQueryReason::Disabled,
              "Spline disabled mount reports Disabled");
        component->enabled = true;

        component->curve = MakeLineCurve();
        component->use_explicit_source_bounds = true;
        component->source_bounds_min = math::Vector3f(-0.5f, -0.5f, -0.5f);
        component->source_bounds_max = math::Vector3f(0.5f, 0.5f, 0.5f);
        component->section_count = 4u;

        auto bake = world.GetSystem<SplineMeshBakeSystem>();
        Check(bake != nullptr, "Spline bake system available for CPU bake");
        if (bake)
            bake->Update(0.0f);

        status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.requested_revision == component->requested_revision
              && status.cpu_revision == component->requested_revision
              && status.section_count == 4u
              && status.state == DomainMountState::Pending
              && status.dirty,
              "Spline CPU bake advances cpu revision while GPU publication stays Pending");

        component->published_revision = 99u;
        status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.state == DomainMountState::Stale
              && status.reason == DomainQueryReason::StalePublication,
              "Spline publication without pipeline record reports Stale");

        component->published_revision = 0u;

        DomainMountQuery query{};
        query.entity = entity_id;
        query.component_type = ComponentType::SplineMesh;
        query.expected_identity = single_identity;
        query.expected_identity.type = ComponentType::DynamicMesh;
        status = world.QueryDomainMount(query);
        Check(status.state == DomainMountState::Failed
              && status.reason == DomainQueryReason::IdentityMismatch,
              "Spline inconsistent expected identity rejected");

        entity->RemoveComponent<SplineMeshComponent>();
        InstancedSplineMeshComponent *instanced =
            entity->AddComponent<InstancedSplineMeshComponent>();
        Check(instanced != nullptr && instanced->mount_generation != 0u,
              "InstancedSplineMesh replaces mutually exclusive SplineMesh");
        if (!instanced)
            return;

        DomainMountQuery old_single_query{};
        old_single_query.entity = entity_id;
        old_single_query.component_type = ComponentType::SplineMesh;
        old_single_query.expected_identity = single_identity;
        status = world.QueryDomainMount(old_single_query);
        Check(status.state == DomainMountState::Stale
              && status.reason == DomainQueryReason::StaleMount,
              "SplineMesh identity becomes Stale after exclusive replacement");

        status = world.QueryDomainMount(entity_id, ComponentType::SplineMesh);
        Check(status.state == DomainMountState::Missing
              && status.reason == DomainQueryReason::ComponentMissing,
              "SplineMesh current query reports Missing after replacement");

        const DomainCapabilities instanced_caps =
            world.QueryDomainCapabilities(ComponentType::InstancedSplineMesh);
        Check(instanced_caps.supported
              && instanced_caps.assembly == DomainAssemblyState::Assembled
              && instanced_caps.required_system_count == 3u,
              "InstancedSplineMesh shares assembled Spline domain capability");

        status = world.QueryDomainMount(entity_id, ComponentType::InstancedSplineMesh);
        Check(status.state == DomainMountState::Pending
              && status.has_mount
              && status.identity == instanced->GetIdentity(ComponentType::InstancedSplineMesh)
              && status.requested_revision == 1u && status.published_revision == 0u,
              "InstancedSplineMesh current query observes Pending mount");

        group = world.QueryRenderGroup(SystemGroupID::SplineMesh);
        Check(group.installed && group.active && group.component_count == 1u,
              "Spline render group counts the replacement instanced mount once");

        world.Shutdown();
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestWorldDomainQuery"));
    TestDynamicMeshQuery();
    TestSplineQuery();
    GLogInfo(u8"[TestWorldDomainQuery] checks=%d failed=%d", checks, failed);
    return failed == 0 ? 0 : 1;
}
