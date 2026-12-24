/** SplineMesh 管线/分段变形/物理代理源码契约（纯 CPU，无 GPU 依赖）。 */

#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>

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
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));
        return true;
    }
    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }
    bool ContainsInOrder(const AnsiString &src, const char *first, const char *second)
    {
        const char *first_pos = strstr(src.c_str(), first);
        const char *second_pos = first_pos ? strstr(first_pos, second) : nullptr;
        return first_pos && second_pos;
    }

    class CountingCoreContext final : public ECSCoreContext
    {
    public:
        uint32_t added[COMPONENT_TYPE_COUNT]{};
        uint32_t removed[COMPONENT_TYPE_COUNT]{};

        CountingCoreContext() : ECSCoreContext("SplineExclusiveCoreWorld") {}

        void OnComponentRowAdded(const ComponentType type) override
        {
            ++added[static_cast<uint32_t>(type)];
        }

        void OnComponentRowRemoved(const ComponentType type) override
        {
            ++removed[static_cast<uint32_t>(type)];
        }
    };

    void TestExclusivityRuntime()
    {
        CountingCoreContext world;
        Entity *entity = world.CreateEntity<Entity>("ExclusiveOwner");
        Check(entity != nullptr, "SMC-16 exclusivity owner entity created");
        if (!entity)
            return;

        SplineMeshComponent *single = entity->AddComponent<SplineMeshComponent>();
        const uint32_t single_row = entity->GetComponentRow(ComponentType::SplineMesh);
        const uint64_t single_generation = single ? single->mount_generation : 0u;
        const uint32_t single_added = world.added[static_cast<uint32_t>(ComponentType::SplineMesh)];
        Check(single && single_row != 0u && single_generation != 0u && single_added == 1u,
              "SMC-16 first SplineMesh mount succeeds");

        const uint32_t inst_added_before = world.added[static_cast<uint32_t>(ComponentType::InstancedSplineMesh)];
        const uint32_t inst_removed_before = world.removed[static_cast<uint32_t>(ComponentType::InstancedSplineMesh)];
        const uint32_t single_removed_before = world.removed[static_cast<uint32_t>(ComponentType::SplineMesh)];
        const uint64_t inst_generation_before =
            world.GetComponentMountGeneration(ComponentType::InstancedSplineMesh);

        InstancedSplineMeshComponent *rejected_inst =
            entity->AddComponent<InstancedSplineMeshComponent>();
        Check(rejected_inst == nullptr
              && entity->GetComponentRow(ComponentType::InstancedSplineMesh) == 0u
              && !entity->HasComponent<InstancedSplineMeshComponent>()
              && entity->GetComponentRow(ComponentType::SplineMesh) == single_row
              && entity->GetComponent<SplineMeshComponent>() == single
              && single && single->mount_generation == single_generation
              && world.added[static_cast<uint32_t>(ComponentType::InstancedSplineMesh)] == inst_added_before
              && world.removed[static_cast<uint32_t>(ComponentType::InstancedSplineMesh)] == inst_removed_before
              && world.removed[static_cast<uint32_t>(ComponentType::SplineMesh)] == single_removed_before
              && world.GetComponentMountGeneration(ComponentType::InstancedSplineMesh) == inst_generation_before,
              "SMC-16 opposite SplineMesh type is rejected without row/group side effects");

        SplineMeshComponent *replaced = entity->AddComponent<SplineMeshComponent>();
        Check(replaced != nullptr
              && entity->GetComponent<SplineMeshComponent>() == replaced
              && replaced->mount_generation > single_generation
              && world.added[static_cast<uint32_t>(ComponentType::SplineMesh)] == single_added + 1u
              && world.removed[static_cast<uint32_t>(ComponentType::SplineMesh)] == single_removed_before + 1u
              && entity->GetComponentRow(ComponentType::InstancedSplineMesh) == 0u,
              "SMC-16 same-type SplineMesh replacement keeps normal mount semantics");

        Entity *instanced_owner = world.CreateEntity<Entity>("InstancedExclusiveOwner");
        InstancedSplineMeshComponent *instanced = instanced_owner
            ? instanced_owner->AddComponent<InstancedSplineMeshComponent>() : nullptr;
        const uint32_t inst_owner_row =
            instanced_owner ? instanced_owner->GetComponentRow(ComponentType::InstancedSplineMesh) : 0u;
        const uint64_t inst_owner_generation = instanced ? instanced->mount_generation : 0u;
        const uint32_t single_added_now = world.added[static_cast<uint32_t>(ComponentType::SplineMesh)];
        const uint32_t single_removed_now = world.removed[static_cast<uint32_t>(ComponentType::SplineMesh)];
        const uint64_t single_generation_now =
            world.GetComponentMountGeneration(ComponentType::SplineMesh);

        SplineMeshComponent *rejected_single = instanced_owner
            ? instanced_owner->AddComponent<SplineMeshComponent>() : nullptr;
        Check(instanced && inst_owner_row != 0u && inst_owner_generation != 0u
              && rejected_single == nullptr
              && instanced_owner->GetComponentRow(ComponentType::SplineMesh) == 0u
              && instanced_owner->GetComponentRow(ComponentType::InstancedSplineMesh) == inst_owner_row
              && instanced_owner->GetComponent<InstancedSplineMeshComponent>() == instanced
              && instanced->mount_generation == inst_owner_generation
              && world.added[static_cast<uint32_t>(ComponentType::SplineMesh)] == single_added_now
              && world.removed[static_cast<uint32_t>(ComponentType::SplineMesh)] == single_removed_now
              && world.GetComponentMountGeneration(ComponentType::SplineMesh) == single_generation_now,
              "SMC-16 opposite SplineMesh mount on instanced owner is rejected cleanly");

        InstancedSplineMeshComponent *instanced_replaced =
            instanced_owner ? instanced_owner->AddComponent<InstancedSplineMeshComponent>() : nullptr;
        Check(instanced_replaced != nullptr
              && instanced_owner->GetComponent<InstancedSplineMeshComponent>() == instanced_replaced
              && instanced_replaced->mount_generation > inst_owner_generation
              && instanced_owner->GetComponentRow(ComponentType::SplineMesh) == 0u,
              "SMC-16 same-type InstancedSplineMesh replacement keeps normal mount semantics");
    }

    class TestCollisionSink final : public System, public ICollisionProxySink
    {
    public:
        uint32_t update_count = 0u;
        EntityID last_entity{};

        TestCollisionSink() : System("TestCollisionSink") {}

        CollisionProxyApplyResult OnCollisionProxyUpdated(Entity *entity) override
        {
            ++update_count;
            if (entity)
                last_entity = entity->GetEntityID();
            return CollisionProxyApplyResult::Applied;
        }
    };

    void TestCollisionRuntimeNoGpu()
    {
        bool ok = true;
        ECSGameplayContext world("SplineCollisionNoGpuWorld");
        world.SetActive(true);

        ok = Check(world.RegisterSystem<TransformSystem>() != nullptr,
                   "SMC-17 CPU world registers transform system") && ok;
        auto bake = world.RegisterSystem<SplineMeshBakeSystem>();
        if (bake)
            bake->SetWorld(&world);
        ok = Check(bake != nullptr, "SMC-17 CPU world registers bake/collision consumer") && ok;

        Entity *entity = world.CreateEntity<Entity>("SplineNoGpuOwner");
        ModelCollisionProxyComponent *proxy = entity
            ? entity->AddComponent<ModelCollisionProxyComponent>() : nullptr;
        if (proxy)
            proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(0.25f, 0.25f, 0.25f));

        SplineMeshComponent *component = entity
            ? entity->AddComponent<SplineMeshComponent>() : nullptr;
        ok = Check(entity && proxy && component, "SMC-17 CPU world fixture created") && ok;
        if (!entity || !proxy || !component || !bake)
            return;

        math::Vector3f points[2] = {
            math::Vector3f(0.0f, 0.0f, 0.0f),
            math::Vector3f(0.0f, 2.0f, 0.0f)
        };
        component->curve = curve::MakePolylineCurve(points, 2u, false);
        component->section_count = 4u;
        component->SetSourceBounds(math::Vector3f(-0.5f, -0.5f, -0.5f),
                                   math::Vector3f(0.5f, 0.5f, 0.5f));

        world.Tick(0.016f);
        ok = Check(proxy->GetBodyCount() == 5u
                   && proxy->GetBody(0)
                   && proxy->GetBody(0)->shape == ModelCollisionShape::Box
                   && !SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(0))
                   && proxy->GetBody(1)
                   && SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(1))
                   && proxy->GetBody(1)->shape == ModelCollisionShape::ConvexHull
                   && bake->GetCollisionSegmentCount() == 4u,
                   "SMC-17 world tick syncs spline collision without GPU and preserves foreign bodies") && ok;

        TestCollisionSink *sink = world.RegisterSystem<TestCollisionSink>().get();
        world.Tick(0.016f);
        ok = Check(sink && sink->update_count > 0u && sink->last_entity == entity->GetEntityID(),
                   "SMC-17 late attached sink receives existing proxy state") && ok;

        if (sink)
            sink->update_count = 0u;
        component->collision_width_scale = 2.0f;
        world.Tick(0.016f);
        ok = Check(proxy->GetBodyCount() == 5u && sink && sink->update_count > 0u,
                   "SMC-17 collision config change rebuilds proxy and notifies sink") && ok;

        if (sink)
            sink->update_count = 0u;
        component->enable_collision = false;
        world.Tick(0.016f);
        ok = Check(proxy->GetBodyCount() == 1u
                   && proxy->GetBody(0)
                   && proxy->GetBody(0)->shape == ModelCollisionShape::Box
                   && !SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(0))
                   && bake->GetCollisionSegmentCount() == 0u
                   && sink && sink->update_count > 0u,
                   "SMC-17 disabling collision removes only source bodies and preserves foreign bodies") && ok;

        component->enable_collision = true;
        world.Tick(0.016f);
        ok = Check(proxy->GetBodyCount() == 5u && bake->GetCollisionSegmentCount() == 4u,
                   "SMC-17 re-enabling collision restores spline bodies") && ok;

        proxy->ClearBodies();
        world.Tick(0.016f);
        ok = Check(proxy->GetBodyCount() == 4u
                   && SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(0))
                   && bake->GetCollisionSegmentCount() == 4u,
                   "SMC-17 lost proxy bodies are rebuilt on next world tick") && ok;

        proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(0.5f, 0.5f, 0.5f));
        entity->RemoveComponent<SplineMeshComponent>();
        world.Tick(0.016f);
        ok = Check(proxy->GetBodyCount() == 1u
                   && proxy->GetBody(0)
                   && proxy->GetBody(0)->shape == ModelCollisionShape::Box
                   && !SplineCollisionSystem::IsSplineOwnedBody(*proxy->GetBody(0))
                   && bake->GetCollisionSegmentCount() == 0u,
                   "SMC-17 unloading last spline component cleans only source bodies") && ok;

        Check(ok, "SMC-17 CPU-only collision lifecycle complete");
    }

    void TestSourceContracts()
    {
        AnsiString pipeline_cpp, pipeline_h, collision_cpp, collision_h, systems_cpp,
            defaults, vertex_cfg, resolver, glsl_helper, glsl_mesh, glsl_inst, inline_h,
            instanced_component_h, component_h, curve_h, curve_cpp, collect_h, collect_cpp,
            snapshot_cpp, bake_system_h, bake_system_cpp, group_policy_h, group_installer_cpp;
        if (!ReadSource(OS_TEXT("src/ecs/support/spline/SplineMeshRenderPipeline.cpp"), pipeline_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/spline/SplineMeshRenderPipeline.h"), pipeline_h)
         || !ReadSource(OS_TEXT("src/ecs/support/spline/SplineCollisionSystem.cpp"), collision_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/spline/SplineCollisionSystem.h"), collision_h)
         || !ReadSource(OS_TEXT("src/ecs/support/spline/SplineMeshRenderSystem.cpp"), systems_cpp)
         || !ReadSource(OS_TEXT("src/ecs/support/spline/SplineBakedSnapshot.cpp"), snapshot_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/spline/SplineMeshBakeSystem.h"), bake_system_h)
         || !ReadSource(OS_TEXT("src/ecs/support/spline/SplineMeshBakeSystem.cpp"), bake_system_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"), group_policy_h)
         || !ReadSource(OS_TEXT("src/ecs/render/vulkan/SplineMeshGroupInstaller.cpp"), group_installer_cpp)
         || !ReadSource(OS_TEXT("src/ecs/core/DefaultSystems.cpp"), defaults)
         || !ReadSource(OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"), vertex_cfg)
         || !ReadSource(OS_TEXT("inc/hgl/mtl/VertexNodeConfigResolver.h"), resolver)
         || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/helpers/spline_deform_helpers.glsl"), glsl_helper)
         || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/transform_spline_mesh.glsl"), glsl_mesh)
         || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/transform_spline_instanced.glsl"), glsl_inst)
         || !ReadSource(OS_TEXT("inc/hgl/scene/geo/InlineGeometry.h"), inline_h)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/components/SplineMeshComponent.h"), component_h)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/components/InstancedSplineMeshComponent.h"), instanced_component_h)
         || !ReadSource(OS_TEXT("CMMath/inc/hgl/curve/CurvePath.h"), curve_h)
         || !ReadSource(OS_TEXT("CMMath/src/curve/CurvePath.cpp"), curve_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/collect/RenderCollectSystem.h"), collect_h)
         || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Program.cpp"), collect_cpp))
        {
            Check(false, "SMC-1 source files readable");
            return;
        }

        Check(Contains(pipeline_cpp, "BufferRangePool") && Contains(pipeline_cpp, "range_pool_.Init")
           && Contains(pipeline_cpp, "lease.Commit(range)"), "SMC-2 immutable BufferRangePool-backed spline ranges");
        Check(Contains(pipeline_cpp, "BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read")
           && Contains(pipeline_cpp, "RangeUseIsRetired"), "SMC-2 GPU use evidence gates range retirement");
        Check(Contains(pipeline_h, "SyncComponents")
           && Contains(pipeline_h, "GetComponentRecordStats")
           && Contains(pipeline_cpp, "SyncComponents")
           && Contains(pipeline_cpp, "EnsureSourceSnapshot")
           && Contains(pipeline_cpp, "MaterialRuntimePipelineTable")
           && !Contains(pipeline_cpp, "CreateTube")
           && !Contains(pipeline_cpp, "CreateCube")
           && !Contains(pipeline_cpp, "CreateRectangle"),
              "SMC-3 source geometry and material snapshots come from formal components");
        Check(!Contains(pipeline_h, "CreateSourceMesh")
           && !Contains(pipeline_h, "CreateMesh(")
           && !Contains(pipeline_h, "RemoveMesh")
           && !Contains(pipeline_h, "PublishSections")
           && !Contains(pipeline_h, "PublishRibbon2D")
           && !Contains(pipeline_h, "SetInstanceSections")
           && !Contains(pipeline_h, "CommitInstances")
           && !Contains(pipeline_h, "GetRecordStats")
           && !Contains(pipeline_h, "GetLatestSections")
           && !Contains(pipeline_h, "GetSourceBounds")
           && !Contains(pipeline_h, "SplineSourceShape")
           && !Contains(collision_h, "SplineMeshRenderPipeline")
           && !Contains(collision_h, "SyncAll")
           && !Contains(collision_h, "SyncMesh")
           && !Contains(collision_h, "SplineCollisionBindingDesc")
           && !Contains(collision_cpp, "SplineMeshRenderPipeline"),
              "SMC-3 legacy low-level SplineMesh API is removed");
        Check(Contains(pipeline_cpp, "OrientationMode::SplineMesh")
           && Contains(pipeline_cpp, "OrientationMode::SplineInstanced"), "SMC-3 single/instanced shader orientations");
        Check(Contains(pipeline_cpp, "instance_stride_sections")
           && Contains(pipeline_h, "pooled_command_buffers"), "SMC-3 instanced section table stride and buffer pool stats");
        Check(Contains(collect_h, "GeometryData::PrimitiveAssetView primitive_asset")
           && Contains(collect_cpp, "out_snapshot.primitive_asset = std::move(primitive_asset)")
           && Contains(collect_cpp, "snapshot.primitive_asset = {}"),
              "SMC-4 prepared snapshots retain and release the source primitive asset lease");
        Check(Contains(pipeline_cpp, "source->snapshot.primitive_asset.Get()")
           && Contains(pipeline_cpp, "RecordPipelineReadUse")
           && Contains(pipeline_cpp, "RecordGeometryReadUses")
           && Contains(pipeline_cpp, "SplineMesh:mesh_draw_params")
           && Contains(pipeline_cpp, "SplineMesh:draw-command")
           && Contains(pipeline_cpp, "SplineMesh:task-indirect")
           && Contains(pipeline_cpp, "SplineMesh:draw-count")
           && Contains(pipeline_cpp, "SplineMesh:identity-l2w")
           && Contains(pipeline_cpp, "SplineMesh:identity-l2w-index")
           && Contains(pipeline_cpp, "SplineMesh:material-instance-addresses")
           && Contains(pipeline_cpp, "SplineMesh:material-data")
           && ContainsInOrder(pipeline_cpp,
                              "RecordGeometryReadUses",
                              "scene::PushRootAddresses")
           && ContainsInOrder(pipeline_cpp,
                              "scene::PushRootAddresses",
                              "DrawMeshTasksIndirectCount"),
              "SMC-4 spline draws register every GPU read resource before root addresses and submit");

        Check(Contains(vertex_cfg, "SplineMesh,") && Contains(vertex_cfg, "SplineInstanced,")
           && Contains(resolver, "transform_spline_mesh.glsl")
           && Contains(resolver, "transform_spline_instanced.glsl"), "SMC-5 orientation enum and stage3 resolver");
        Check(Contains(glsl_helper, "SplineGPUHeader") && Contains(glsl_helper, "SplineGPUSection")
           && Contains(glsl_helper, "SPLINE_GPU_HEADER_BYTES = 32u")
           && Contains(glsl_helper, "SPLINE_GPU_SECTION_BYTES = 128u")
           && Contains(glsl_helper, "start_width") && Contains(glsl_helper, "end_width")
           && Contains(pipeline_cpp, "out.start_width = s.start_width")
           && Contains(glsl_helper, "SplineDeformPosition") && Contains(glsl_helper, "SplineDeformNormal"),
              "SMC-5 GPU layout matches CPU header 32B/section 128B with width");
        Check(Contains(glsl_mesh, "SplineDeformPosition(local_pos.xyz, 0u)")
           && Contains(glsl_inst, "gl_InstanceIndex"), "SMC-5 single and instanced transform modules bind correct instance");

        Check(Contains(collision_cpp, "ModelCollisionProxyComponent") && Contains(collision_cpp, "AddConvexHull")
           && Contains(collision_cpp, "OnCollisionProxyUpdated")
           && !Contains(collision_cpp, "JoltPhysicsSystem")
           && !Contains(collision_cpp, "GetVkBuffer") && !Contains(collision_cpp, "GetBufferDeviceAddress"),
              "SMC-6 physics proxies consume CPU sections only and never read GPU BDA");
        Check(Contains(collision_h, "SyncWorld") && Contains(collision_h, "component_states_")
           && Contains(collision_h, "kSourceCollisionFlag")
           && Contains(collision_cpp, "component_states_")
           && Contains(collision_cpp, "RemoveOwnedBodies"),
              "SMC-6 collision sync tracks source flag and per-entity proxy state");

        Check(Contains(systems_cpp, "ExecutionPhase::RenderBatch")
           && Contains(systems_cpp, "ExecutionPhase::RenderDrawSubmit"), "SMC-7 build/render phases");
        Check(!Contains(defaults, "SplineMeshRenderPipeline::kName")
           && Contains(group_installer_cpp, "SplineMeshRenderPipeline::kName")
           && Contains(group_installer_cpp, "SplineMeshBuildSystem")
           && Contains(group_installer_cpp, "SplineMeshRenderSystem")
           && Contains(group_installer_cpp, "EnsureSystemGroupSystems")
           && Contains(group_installer_cpp, "SystemGroupID::Primitive"),
           "SMC-7 Spline pipeline is installed with its resource dependency, not preinstalled by core");
        Check(Contains(inline_h, "length_segments"), "SMC-8 InlineGeometry Tube axial segment parameter");
        Check(Contains(component_h, "enum class SplineBakeMode")
           && Contains(snapshot_cpp, "BuildSplineRibbon2DSections")
           && Contains(component_h, "Ribbon2D")
           && Contains(component_h, "Ribbon2D")
           && Contains(component_h, "ComponentRow")
           && !Contains(component_h, "SplineMeshRenderPipeline")
           && !Contains(component_h, "InlineGeometry"),
              "SMC-9 Ribbon2D bake mode is driven by formal component snapshots");
        Check(Contains(instanced_component_h, "InstancedSplineMeshComponent")
           && Contains(instanced_component_h, "ComponentType::InstancedSplineMesh"),
              "SMC-9 formal instanced spline component registered");
        (void)instanced_component_h;
        Check(Contains(collision_cpp, "GetLocalSideRange")
           && Contains(collision_cpp, "source_bounds_min")
           && Contains(collision_cpp, "source_bounds_max")
           && Contains(collision_cpp, "width_factor")
           && Contains(collision_cpp, "lateral_scale"),
              "SMC-10 collision hulls derive all source extents from baked snapshot bounds and section width");
        Check(Contains(curve_h, "BuildSplineRibbon2DSections")
           && Contains(curve_h, "start_width") && Contains(curve_h, "end_width")
           && Contains(curve_cpp, "ValidateCurve") && Contains(curve_cpp, "Cross(start.tangent, up)")
           && Contains(curve_cpp, "section.start_width = a.width"),
              "SMC-11 CMMath builds 2D ribbon sections with lateral/up frame and width propagation");

        Check(Contains(component_h, "hgl::PrimitiveHandle primitive_handle")
           && Contains(component_h, "requested_revision")
           && Contains(component_h, "cpu_revision")
           && Contains(component_h, "published_revision")
           && Contains(component_h, "collision_revision")
           && Contains(component_h, "enabled")
           && Contains(component_h, "enable_collision")
           && Contains(component_h, "OnDetach")
           && Contains(component_h, "SplineForwardAxis forward_axis")
           && !Contains(component_h, "source_id")
           && !Contains(component_h, "mesh_id")
           && !Contains(component_h, "baked_path"),
              "SMC-12 formal SplineMeshComponent carries authoring data only and no backend state");
        Check(Contains(instanced_component_h, "ManagedArray<SplineInstanceItem>")
           && Contains(instanced_component_h, "AddInstance")
           && Contains(instanced_component_h, "requested_revision")
           && !Contains(instanced_component_h, "source_id")
           && !Contains(instanced_component_h, "mesh_id"),
              "SMC-12 formal InstancedSplineMeshComponent carries per-instance curves only");

        Check(Contains(snapshot_cpp, "BakeSplineSnapshot")
           && Contains(snapshot_cpp, "BuildSplineMeshSections")
           && Contains(snapshot_cpp, "BuildSplineRibbon2DSections")
           && Contains(snapshot_cpp, "ValidateTransform")
           && Contains(snapshot_cpp, "UnsupportedTransform")
           && Contains(snapshot_cpp, "local_sections")
           && Contains(snapshot_cpp, "source_bounds_min")
           && !Contains(snapshot_cpp, "SplineMeshRenderPipeline")
           && !Contains(snapshot_cpp, "Vk")
           && !Contains(snapshot_cpp, "Jolt"),
              "SMC-13 CPU snapshot baker is Vulkan/physics independent and validates rigid transforms");
        Check(Contains(bake_system_h, "SplineMeshBakeSystem")
           && Contains(bake_system_cpp, "ExecutionPhase::TickTransform")
           && Contains(bake_system_cpp, "requested_revision")
           && Contains(bake_system_cpp, "retry_resources")
           && Contains(bake_system_cpp, "GetSnapshot"),
              "SMC-13 bake system drives component revisions and retries pending resources");
        Check(Contains(group_policy_h, "SplineMesh,")
           && Contains(group_policy_h, "{ ComponentType::SplineMesh,           SystemGroupID::SplineMesh },")
           && Contains(group_policy_h, "{ ComponentType::InstancedSplineMesh,  SystemGroupID::SplineMesh },")
           && Contains(group_installer_cpp, "InstallSplineMeshGroup")
           && Contains(group_installer_cpp, "SplineMeshBakeSystem")
           && Contains(defaults, "InstallSplineMeshGroup")
           && Contains(defaults, "SystemGroupID::SplineMesh"),
              "SMC-14 SplineMesh system group is policy-declared and lazily installed");

        Check(Contains(pipeline_cpp, "SyncComponents")
           && Contains(pipeline_cpp, "GetComponentRecordId")
           && Contains(pipeline_cpp, "GetComponentRecordStats")
           && Contains(pipeline_cpp, "component_bounds_min")
           && Contains(pipeline_cpp, "IsEntityVisible")
           && Contains(pipeline_cpp, "SyncRecord")
           && Contains(pipeline_h, "component_entity"),
              "SMC-15 render pipeline consumes component snapshots, deformed bounds and visibility");
        Check(Contains(collision_h, "SyncWorld")
           && Contains(collision_h, "BuildSplineCollisionCandidate")
           && Contains(collision_cpp, "SyncWorld")
           && Contains(collision_cpp, "SplineLocalCacheSnapshot")
           && Contains(collision_cpp, "bindings")
           && Contains(collision_cpp, "ClipSplineDeformSection")
           && Contains(collision_cpp, "SplineMeshBakeSystem")
           && Contains(collision_cpp, "component_states_")
           && Contains(collision_cpp, "RemoveOwnedBodies")
           && Contains(collision_cpp, "ForEachRegisteredSystem")
           && Contains(bake_system_cpp, "collision_.SyncWorld")
           && ContainsInOrder(collision_cpp, "SplineCollisionSystem::SyncWorld", "bindings"),
              "SMC-15 world tick collision consumes local cache snapshots, tracks sinks and preserves foreign bodies");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSplineMeshContract"));
    TestExclusivityRuntime();
    TestCollisionRuntimeNoGpu();
    TestSourceContracts();
    if (failed)
    {
        GLogError(u8"[TestSplineMeshContract] FAIL %d/%d", failed, checks);
        return 1;
    }
    GLogInfo(u8"[TestSplineMeshContract] PASS %d checks", checks);
    return 0;
}
