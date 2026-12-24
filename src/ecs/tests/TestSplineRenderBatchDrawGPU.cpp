#include <hgl/ecs/support/spline/SplineRenderBatchDraw.h>
#include <hgl/ecs/support/spline/SplineCurveResidency.h>
#include <hgl/ecs/support/spline/SplineRenderCandidate.h>
#include <hgl/ecs/support/transform/TransformReadBinding.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/app/AppFramework.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <glm/gtc/matrix_transform.hpp>

#include <cstdint>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::render::vulkan;
using hgl::scene::ssbo::SplineBatchHeader;
using hgl::scene::ssbo::SplineBatchInstanceRow;
using hgl::scene::ssbo::SplineCurveRow;
using hgl::scene::ssbo::SplineSectionRow;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[SplineRenderBatchDrawGPU] FAIL: %s", what);
        }
        return ok;
    }

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;
        for (int i = 0; i < 1000; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.005);
        }
        return false;
    }

    bool HasReadUse(RenderCmdBuffer *cmd, const ResourceIdentity &identity)
    {
        ResourceUsage usage = ResourceUsage::Write;
        uint32_t closure = 0u;
        return cmd && IsUsableResourceIdentity(identity)
            && cmd->GetUseSet().QueryUse(identity, usage, closure)
            && usage == ResourceUsage::Read;
    }

    bool DeclareCoverage(Device *device, const ResourceIdentity &identity)
    {
        if (!device || !IsUsableResourceIdentity(identity))
            return false;
        DeviceRuntimeState *attr = device->GetDevAttr();
        if (!attr)
            return false;
        ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ResourceUseIndex *index = access.Get();
        return index && index->DeclareFullCoverage(identity);
    }

    void DestroyOwnedBuffer(Device *device, Buffer *&buffer)
    {
        if (!buffer)
            return;
        if (device)
        {
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (attr)
            {
                ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
                ResourceUseIndex *index = access.Get();
                if (index)
                    index->Forget(buffer->GetResourceIdentity());
            }
        }
        BufferLifecycleAccess::Destroy(buffer);
        buffer = nullptr;
    }

    Entity *CreateTransformEntity(ECSContext *world, const char *name, const Mobility mobility,
                                  TransformID &out_id, TransformAccessor &out_accessor)
    {
        Entity *entity = world->CreateEntity<Entity>(name);
        if (!entity)
        {
            out_id = INVALID_TRANSFORM_ID;
            out_accessor = TransformAccessor();
            return nullptr;
        }
        out_id = world->Spatial().CreateTransform(entity->GetEntityID(), mobility);
        out_accessor = world->Spatial().GetTransform(out_id);
        return entity;
    }

    void FillCurve(SplineLocalCurveSnapshot &curve, const uint32_t id, const uint32_t sections)
    {
        curve = SplineLocalCurveSnapshot{};
        curve.valid = true;
        curve.drawable = true;
        curve.section_count = sections;
        if (!curve.sections.Resize(static_cast<int>(sections)))
            return;
        for (uint32_t i = 0u; i < sections; ++i)
        {
            curve::SplineMeshSection &s = curve.sections[static_cast<int>(i)];
            s = curve::SplineMeshSection{};
            s.start_position = math::Vector3f(static_cast<float>(id), static_cast<float>(i), 0.25f);
            s.end_position = math::Vector3f(static_cast<float>(id), static_cast<float>(i) + 0.5f, 0.75f);
            s.start_tangent = math::Vector3f(0.0f, 1.0f, 0.0f);
            s.end_tangent = math::Vector3f(0.0f, 1.0f, 0.0f);
            s.start_normal = math::Vector3f(1.0f, 0.0f, 0.0f);
            s.end_normal = math::Vector3f(1.0f, 0.0f, 0.0f);
            s.start_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
            s.end_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
            s.start_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
            s.end_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
            s.start_width = 1.0f;
            s.end_width = 1.0f;
        }
    }

    SplineInstanceBinding MakeBinding(const SplineLocalCurveSnapshot *curve, const float tx)
    {
        SplineInstanceBinding binding{};
        binding.valid = true;
        binding.curve = curve;
        binding.local_transform = glm::translate(glm::mat4(1.0f), glm::vec3(tx, 0.0f, 0.0f));
        binding.mapping.valid = true;
        binding.mapping.forward_axis = curve::SplineForwardAxis::Y;
        binding.mapping.range_start = 0.0f;
        binding.mapping.range_end = 1.0f;
        binding.mapping.source_bounds_min = math::Vector3f(-1.0f, -2.0f, -3.0f);
        binding.mapping.source_bounds_max = math::Vector3f(1.0f, 2.0f, 3.0f);
        binding.mapping.deform_params.forward_axis = curve::SplineForwardAxis::Y;
        binding.mapping.deform_params.local_axis_min = -2.0f;
        binding.mapping.deform_params.local_axis_max = 2.0f;
        return binding;
    }

    struct CaptureSink final : SplineBatchDrawSink
    {
        int calls = 0;
        SplineBatchDrawExecutable last{};

        bool EmitIndirectDraw(const SplineBatchDrawExecutable &executable) override
        {
            ++calls;
            last = executable;
            return true;
        }
    };

    bool ConfirmDiscard(RenderCmdBuffer *cmd, const char *reason)
    {
        return cmd && cmd->RequestUseDiscard(reason).Ok()
            && cmd->ConfirmUseDiscard(reason).Ok();
    }

    bool ResetSubmittedCommand(RenderCmdBuffer *cmd, const char *reason)
    {
        if (!cmd || !cmd->Begin() || !cmd->End())
            return false;
        return ConfirmDiscard(cmd, reason);
    }

    Buffer *CreateTestBuffer(Device *device, const AnsiString &name, const VkDeviceSize size)
    {
        Buffer *buffer = device->CreateSSBO(name, size, nullptr,
            BufferAllocPolicy::CPUVisible, SharingMode::Exclusive, BufferUpdateClass::Default);
        if (!buffer || !DeclareCoverage(device, buffer->GetResourceIdentity()))
        {
            DestroyOwnedBuffer(device, buffer);
            return nullptr;
        }
        return buffer;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSplineRenderBatchDrawGPU"));
    GLogInfo(u8"=== sc-sdraw: Spline batch draw table, commands and per-pass use evidence ===");

    AppFramework app(OS_TEXT("TestSplineRenderBatchDrawGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 Spline batch draw 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    ECSContext *world = app.GetECSContext();
    if (!Check(device != nullptr && world != nullptr, "device and default world available"))
    {
        (void)app.Close();
        return 1;
    }

    auto tf_sys = world->GetSystem<TransformSystem>();
    if (!tf_sys)
        tf_sys = world->RegisterSystem<TransformSystem>();
    if (!Check(tf_sys != nullptr, "TransformSystem available"))
    {
        (void)app.Close();
        return 1;
    }

    TransformID static_id = INVALID_TRANSFORM_ID;
    TransformID movable_id = INVALID_TRANSFORM_ID;
    TransformAccessor static_tf;
    TransformAccessor movable_tf;
    Entity *static_e = CreateTransformEntity(world, "SdrawStatic", Mobility::Static,
                                             static_id, static_tf);
    Entity *movable_e = CreateTransformEntity(world, "SdrawMovable", Mobility::Movable,
                                              movable_id, movable_tf);
    if (Check(static_e && movable_e && static_tf.IsValid() && movable_tf.IsValid(),
              "two transforms created"))
    {
        static_tf.SetLocalPosition(glm::vec3(1.0f, 2.0f, 3.0f));
        movable_tf.SetLocalPosition(glm::vec3(7.0f, 8.0f, 9.0f));
    }
    tf_sys->SubmitTransformUpdates();
    world->SetFrameIndex(0u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();

    Queue *queue = device->CreateQueue(ObjectNameBuilder("SdrawQueue"), 8);
    RenderCmdBuffer *cmd_main = device->CreateRenderCommandBuffer(ObjectNameBuilder("SdrawMain"));
    RenderCmdBuffer *cmd_slot = device->CreateRenderCommandBuffer(ObjectNameBuilder("SdrawSlot"));
    RenderCmdBuffer *cmd_discard = device->CreateRenderCommandBuffer(ObjectNameBuilder("SdrawDiscard"));
    RenderCmdBuffer *cmd_inflight = device->CreateRenderCommandBuffer(ObjectNameBuilder("SdrawInflight"));
    RenderCmdBuffer *cmd_fail = device->CreateRenderCommandBuffer(ObjectNameBuilder("SdrawFail"));
    if (!Check(queue && cmd_main && cmd_slot && cmd_discard && cmd_inflight && cmd_fail,
              "queue and command buffers created"))
        return 1;

    BufferRangePool index_pool;
    BufferRangePoolConfig index_cfg;
    index_cfg.initial_block_bytes = 4096u;
    index_cfg.max_total_bytes = 64u * 1024u;
    index_cfg.max_ranges = 64u;
    if (!Check(index_pool.Init(device, index_cfg, "SdrawTransformIndexPool"),
               "transform index pool initialized"))
        return 1;

    TransformReadBinding transform_binding;
    AnsiString transform_reason;
    TransformID handles[2] = { static_id, movable_id };
    const bool resolved = ResolveTransformReadBinding(*world, index_pool, handles, 2u, 3u,
                                                      false, transform_binding, transform_reason);
    if (!Check(resolved && transform_binding.IsValid()
               && transform_binding.GetFirstInstance() == 3u
               && transform_binding.GetInstanceCount() == 2u
               && transform_binding.GetIndexTableCount() == 5u,
               "xbind resolves nonzero first_instance=3 with two transforms"))
        return 1;

    SharedRangeProofConfig proof_cfg;
    proof_cfg.max_ranges = 64u;
    SharedRangeProofRegistry proof;
    ArenaRangePool curve_pool;
    ArenaRangePool section_pool;
    SharedRangeLeaseManager manager;
    if (!Check(proof.Init(device, proof_cfg, "SdrawProof"), "proof registry initialized")
        || !Check(curve_pool.Create(device, "SdrawCurvePool", sizeof(SplineCurveRow), 32u, 9301u, 1u, true),
                  "curve pool created with sentinel and BDA")
        || !Check(section_pool.Create(device, "SdrawSectionPool", sizeof(SplineSectionRow), 128u, 9302u, 1u, true),
                  "section pool created with sentinel and BDA")
        || !Check(manager.Init(device, &proof), "lease manager initialized")
        || !Check(manager.RegisterPool(&curve_pool, "SdrawCurvePool")
                  && manager.RegisterPool(&section_pool, "SdrawSectionPool"),
                  "both pools registered with lease manager"))
        return 1;

    SplineCurveResidency residency;
    if (!Check(residency.Init(&manager, &curve_pool, &section_pool),
               "world residency table initialized"))
        return 1;

    SplineLocalCurveSnapshot curve_a;
    SplineLocalCurveSnapshot curve_b;
    FillCurve(curve_a, 1u, 4u);
    FillCurve(curve_b, 2u, 8u);
    SplineLocalCacheSnapshot snapshot;
    snapshot.valid = true;
    snapshot.drawable = true;
    snapshot.section_count = 4u;
    snapshot.instance_count = 2u;
    snapshot.bindings.Add(MakeBinding(&curve_a, 0.0f));
    snapshot.bindings.Add(MakeBinding(&curve_b, 1.0f));

    SplineRenderCandidate candidate;
    const char *reason = nullptr;
    if (!Check(BuildSplineRenderCandidate(residency, snapshot, candidate, &reason),
               "candidate built from two unique curves")
        || !Check(candidate.valid && candidate.instance_count == 2u
                  && candidate.unique_curve_count == 2u
                  && candidate.residents.GetCount() == 2,
                  "candidate has two instances and two unique residents"))
        return 1;

    ManagedArray<SplineBatchDrawLeasePair> lease_pairs;
    for (int i = 0; i < candidate.residents.GetCount(); ++i)
    {
        SplineBatchDrawLeasePair *pair = lease_pairs.Create();
        if (!pair)
            break;
        const SplineCurveResident &resident = **candidate.residents[i];
        pair->curve_lease = resident.curve_lease;
        pair->section_lease = resident.section_lease;
    }
    Check(lease_pairs.GetCount() == 2, "explicit lease pair list has two entries");

    Buffer *vertex_buffer = CreateTestBuffer(device, "SdrawSourceVertex", 256u);
    Buffer *index_buffer = CreateTestBuffer(device, "SdrawSourceIndex", 1024u);
    Buffer *program_buffer = CreateTestBuffer(device, "SdrawProgramToken", 16u);
    Buffer *mesh_params = CreateTestBuffer(device, "SdrawMeshDrawParams", 64u);
    Buffer *material_rows = CreateTestBuffer(device, "SdrawMaterialRows",
        sizeof(hgl::mtl::MaterialInstanceAddresses) * 8u);
    Buffer *material_data = CreateTestBuffer(device, "SdrawMaterialData", 64u);
    Buffer *material_texture_rows = CreateTestBuffer(device, "SdrawMaterialTextureRows", 36u);
    if (!Check(vertex_buffer && index_buffer && program_buffer && mesh_params
               && material_rows && material_data && material_texture_rows,
               "source/material/program fixture buffers created"))
        return 1;

    auto *mapped_rows = static_cast<hgl::mtl::MaterialInstanceAddresses *>(
        material_rows->GetGPUBuffer()->Map(0, material_rows->GetBufferSize()));
    if (mapped_rows)
    {
        for (uint32_t i = 0u; i < 8u; ++i)
        {
            mapped_rows[i] = hgl::mtl::MaterialInstanceAddresses{};
            mapped_rows[i].payload_index = 7u;
            mapped_rows[i].texture_reference_index = 3u;
            mapped_rows[i].shadow_bias_multiplier = 1.0f;
        }
        material_rows->GetGPUBuffer()->Unmap();
    }
    else
    {
        Check(false, "material fixture rows map");
    }
    const uint64_t material_rows_address =
        device->GetBufferDeviceAddressAligned16(material_rows->GetGPUBuffer()->GetVkDeviceBuffer());
    const uint64_t material_texture_address =
        device->GetBufferDeviceAddressAligned16(material_texture_rows->GetGPUBuffer()->GetVkDeviceBuffer());

    const PhysicalDevice *physical = device->GetPhyDevice();
    const VkPhysicalDeviceMeshShaderPropertiesEXT &mesh_props =
        physical ? physical->GetMeshShaderProperties() : VkPhysicalDeviceMeshShaderPropertiesEXT{};
    if (!Check(physical && mesh_props.maxMeshWorkGroupInvocations > 0u
               && mesh_props.maxMeshWorkGroupCount[0] > 0u
               && mesh_props.maxMeshWorkGroupSize[0] > 0u,
               "device reports usable mesh shader limits"))
        return 1;

    SplineBatchDrawPassProgram color_program{};
    color_program.program_key = 0x101u;
    color_program.mesh_workgroup_size[0] = 32u <= mesh_props.maxMeshWorkGroupSize[0]
        ? 32u : mesh_props.maxMeshWorkGroupSize[0];
    color_program.mesh_workgroup_size[1] = 1u;
    color_program.mesh_workgroup_size[2] = 1u;
    SplineBatchDrawPassProgram shadow_program{};
    shadow_program.program_key = 0x202u;
    shadow_program.mesh_workgroup_size[0] = color_program.mesh_workgroup_size[0];
    shadow_program.mesh_workgroup_size[1] = 1u;
    shadow_program.mesh_workgroup_size[2] = 1u;

    SplineBatchDrawSourceContract source{};
    source.geometry_id = 0x111u;
    source.geometry_generation = 0x222u;
    source.vertex_buffer = vertex_buffer;
    source.index_buffer = index_buffer;
    source.vertex_count = 6u;
    source.vertex_stride = 32u;
    source.index_first = 1u;
    source.index_count = 4u;
    source.topology = 1u;
    source.vertex_layout = 2u;
    source.material_key = 0x303u;
    source.range_start = 0.0f;
    source.range_end = 1.0f;
    source.forward_axis = curve::SplineForwardAxis::Y;
    source.bounds_min = math::Vector3f(-1.0f, -2.0f, -3.0f);
    source.bounds_max = math::Vector3f(1.0f, 2.0f, 3.0f);
    source.passes[kSplineBatchDrawPassColor] = color_program;
    source.passes[kSplineBatchDrawPassShadow] = shadow_program;

    SplineRenderBatchDraw draw;
    Check(draw.Prepare(device, candidate, lease_pairs, source, &reason),
          "draw Prepare accepts validated source and lease pairs");
    Check(draw.IsPrepared() && draw.GetInstanceCount() == 2u
          && draw.GetUniqueCurveCount() == 2u
          && draw.GetGroupCountX() == 1u
          && draw.GetGroupCountY() == 2u
          && draw.GetGroupCountZ() == 1u
          && draw.GetBatchTableByteSize() == scene::ssbo::kSplineBatchInstanceTableOffset
                 + 2u * scene::ssbo::kSplineBatchInstanceBytes,
          "managed table and groups derive from source index count/instance count");
    Check(proof.QueryState(lease_pairs[0]->curve_lease.generation) == SharedRangeState::Published
          && proof.QueryState(lease_pairs[0]->section_lease.generation) == SharedRangeState::Published,
          "explicit pair leases remain published");

    {
        SplineRenderBatchDraw count_probe;
        SplineBatchDrawSourceContract count_source = source;
        count_source.index_count = 193u;
        const char *probe_reason = nullptr;
        Check(count_probe.Prepare(device, candidate, lease_pairs, count_source, &probe_reason)
              && count_probe.GetGroupCountX() == 2u
              && count_probe.GetGroupCountY() == 2u,
              "task group X derives from source index count rather than section count");
        Check(count_probe.Shutdown(true), "index-count probe releases its empty draw resources");
    }

    // Negative Prepare checks: invalid source index range and actual device limit.
    {
        SplineRenderBatchDraw bad_range;
        SplineBatchDrawSourceContract bad_source = source;
        bad_source.index_first = 254u;
        bad_source.index_count = 4u;
        const char *bad_reason = nullptr;
        Check(!bad_range.Prepare(device, candidate, lease_pairs, bad_source, &bad_reason)
              && bad_reason && std::strcmp(bad_reason, "source-index-range-invalid") == 0
              && !bad_range.IsPrepared(),
              "Prepare rejects source index range beyond index buffer capacity");
    }
    {
        SplineRenderBatchDraw bad_workgroup;
        SplineBatchDrawSourceContract bad_source = source;
        bad_source.passes[kSplineBatchDrawPassColor].mesh_workgroup_size[0] =
            mesh_props.maxMeshWorkGroupSize[0] == UINT32_MAX
                ? UINT32_MAX : mesh_props.maxMeshWorkGroupSize[0] + 1u;
        const char *bad_reason = nullptr;
        Check(!bad_workgroup.Prepare(device, candidate, lease_pairs, bad_source, &bad_reason)
              && bad_reason && std::strcmp(bad_reason, "mesh-workgroup-size-exceeded") == 0
              && !bad_workgroup.IsPrepared(),
              "Prepare rejects actual pipeline mesh workgroup above device limit");
    }
    {
        SplineLocalCacheSnapshot big_snapshot;
        big_snapshot.valid = true;
        big_snapshot.drawable = true;
        big_snapshot.section_count = 4u;
        big_snapshot.instance_count = 256u;
        for (uint32_t i = 0u; i < 256u; ++i)
            big_snapshot.bindings.Add(MakeBinding(&curve_a, static_cast<float>(i)));
        SplineRenderCandidate big_candidate;
        const char *big_reason = nullptr;
        ManagedArray<SplineBatchDrawLeasePair> big_pairs;
        bool big_ready = BuildSplineRenderCandidate(residency, big_snapshot, big_candidate, &big_reason);
        if (big_ready && big_candidate.residents.GetCount() == 1)
        {
            SplineBatchDrawLeasePair *pair = big_pairs.Create();
            if (pair)
            {
                const SplineCurveResident &resident = **big_candidate.residents[0];
                pair->curve_lease = resident.curve_lease;
                pair->section_lease = resident.section_lease;
            }
            else
                big_ready = false;
        }
        SplineRenderBatchDraw bad_groups;
        SplineBatchDrawSourceContract bad_source = source;
        bad_source.index_count = UINT32_MAX;
        const char *bad_reason = nullptr;
        Check(big_ready
              && !bad_groups.Prepare(device, big_candidate, big_pairs, bad_source, &bad_reason)
              && bad_reason && std::strcmp(bad_reason, "dispatch-group-limit-exceeded") == 0,
              "Prepare checks dispatch group totals against actual mesh limits");
    }

    SplineBatchDrawPassBinding main_pass{};
    main_pass.pass_index = kSplineBatchDrawPassColor;
    main_pass.frame_slot = 0u;
    main_pass.geometry_id = source.geometry_id;
    main_pass.geometry_generation = source.geometry_generation;
    main_pass.topology = source.topology;
    main_pass.vertex_layout = source.vertex_layout;
    main_pass.material_key = source.material_key;
    main_pass.program = color_program;
    main_pass.first_instance = transform_binding.GetFirstInstance();
    main_pass.transform_binding = &transform_binding;
    main_pass.mesh_draw_params = mesh_params;
    main_pass.material_instance_rows = material_rows;
    main_pass.material_data = material_data;
    main_pass.material_texture_rows = material_texture_rows;
    main_pass.material_row_base = 1u;
    main_pass.material_row_count = candidate.instance_count;
    main_pass.texture_reference_base_addr = material_texture_address;
    main_pass.program_identity = program_buffer->GetResourceIdentity();

    SplineBatchDrawPassBinding shadow_pass = main_pass;
    shadow_pass.pass_index = kSplineBatchDrawPassShadow;
    shadow_pass.program = shadow_program;

    CaptureSink sink;
    SplineBatchDrawExecutable exec{};

    Check(cmd_main->Begin(), "main command recording begins");
    Check(draw.RecordPass(*world, cmd_main, main_pass, sink, &exec, &reason),
          "main pass records and emits one draw");
    Check(sink.calls == 1 && reason && std::strcmp(reason, "ok") == 0,
          "main pass reaches sink once");
    Check(exec.pass_index == kSplineBatchDrawPassColor && exec.frame_slot == 0u
          && exec.first_instance == 3u && exec.instance_count == 2u
          && exec.group_count_x == 1u && exec.group_count_y == 2u && exec.group_count_z == 1u,
          "executable carries nonzero first instance and source-index group counts");
    Check(exec.l2w_address == transform_binding.GetMatrixAddress() && exec.l2w_address != 0u
          && exec.l2w_index_address != 0u && (exec.l2w_index_address % 16u) == 0u,
          "executable carries real L2W and aligned absolute index addresses");
    Check(exec.batch_table_address != 0u && (exec.batch_table_address % 16u) == 0u
          && exec.batch_instance_table_address
                 == exec.batch_table_address + scene::ssbo::kSplineBatchInstanceTableOffset,
          "immutable batch table address is 16B aligned with ABI instance table offset");
    Check(exec.curve_pool_base_address == curve_pool.RowGPU(0u)
          && exec.section_pool_base_address == section_pool.RowGPU(0u)
          && exec.curve_pool_base_address != curve_pool.RowGPU(lease_pairs[0]->curve_lease.first)
          && exec.section_pool_base_address != section_pool.RowGPU(lease_pairs[0]->section_lease.first),
          "shader-visible double-pool bases are full pool bases, not lease slice starts");
    Check(exec.material_instance_rows_address == material_rows_address
          && exec.material_data_address != 0u
          && exec.material_instance_rows_offset
                 == 1u * sizeof(hgl::mtl::MaterialInstanceAddresses)
          && exec.texture_reference_base_address == material_texture_address
          && exec.mesh_draw_params == mesh_params
          && exec.material_instance_rows == material_rows
          && exec.material_data == material_data
          && exec.draw_count_buffer != nullptr && exec.command_buffer != nullptr
          && exec.task_buffer != nullptr && exec.draw_count == 1u,
          "executable preserves root/draw/material/command/count bindings");

    auto *draw_command = static_cast<hgl::mtl::MeshDrawCommand *>(
        exec.command_buffer->GetGPUBuffer()->Map(0, sizeof(hgl::mtl::MeshDrawCommand)));
    auto *task_command = static_cast<VkDrawMeshTasksIndirectCommandEXT *>(
        exec.task_buffer->GetGPUBuffer()->Map(0, sizeof(VkDrawMeshTasksIndirectCommandEXT)));
    Check(draw_command && task_command
          && draw_command->geometry_id == source.geometry_id
          && draw_command->first_instance == 3u
          && task_command->groupCountX == 1u
          && task_command->groupCountY == 2u
          && task_command->groupCountZ == 1u,
          "managed command/task buffers store geometry, first_instance and groups");
    exec.command_buffer->GetGPUBuffer()->Unmap();
    exec.task_buffer->GetGPUBuffer()->Unmap();

    Check(HasReadUse(cmd_main, transform_binding.GetIndexIdentity())
          && HasReadUse(cmd_main, transform_binding.GetIndexPhysicalIdentity())
          && HasReadUse(cmd_main, transform_binding.GetMatrixIdentity()),
          "main pass registers L2W matrix and absolute index logical/physical reads");
    Check(HasReadUse(cmd_main, vertex_buffer->GetResourceIdentity())
          && HasReadUse(cmd_main, index_buffer->GetResourceIdentity())
          && HasReadUse(cmd_main, mesh_params->GetResourceIdentity())
          && HasReadUse(cmd_main, material_rows->GetResourceIdentity())
          && HasReadUse(cmd_main, material_data->GetResourceIdentity())
          && HasReadUse(cmd_main, material_texture_rows->GetResourceIdentity())
          && HasReadUse(cmd_main, program_buffer->GetResourceIdentity()),
          "main pass registers source geometry, material dependencies and program reads");
    Check(HasReadUse(cmd_main, exec.command_buffer->GetResourceIdentity())
          && HasReadUse(cmd_main, exec.task_buffer->GetResourceIdentity())
          && HasReadUse(cmd_main, exec.draw_count_buffer->GetResourceIdentity()),
          "main pass registers command, task and draw-count reads");
    bool all_lease_reads = true;
    for (int i = 0; i < lease_pairs.GetCount(); ++i)
    {
        if (!HasReadUse(cmd_main, lease_pairs[i]->curve_lease.handle.GetResourceIdentity())
            || !HasReadUse(cmd_main, lease_pairs[i]->curve_lease.handle.GetPhysicalIdentity())
            || !HasReadUse(cmd_main, lease_pairs[i]->section_lease.handle.GetResourceIdentity())
            || !HasReadUse(cmd_main, lease_pairs[i]->section_lease.handle.GetPhysicalIdentity()))
            all_lease_reads = false;
    }
    Check(all_lease_reads, "main pass registers logical and physical reads for every lease pair");
    Check(cmd_main->End(), "main pass command ends");

    SubmitResult submit = queue->SubmitDetailed(cmd_main, nullptr, 0, nullptr, 0);
    Check(submit.IsSubmitted(), "main draw submits with real token");
    if (!Check(WaitProven(*queue, submit.token), "main draw token proven complete"))
        return 1;

    // Resubmission after real token completion resets and records a second generation.
    Check(cmd_main->Begin(), "submitted command reset begin for resubmission");
    CaptureSink resubmit_sink;
    SplineBatchDrawExecutable resubmit_exec{};
    Check(draw.RecordPass(*world, cmd_main, main_pass, resubmit_sink, &resubmit_exec, &reason)
          && resubmit_sink.calls == 1,
          "same draw re-records and resubmits after completion");
    Check(resubmit_exec.first_instance == 3u
          && resubmit_exec.command_buffer == exec.command_buffer
          && resubmit_exec.batch_table_address == exec.batch_table_address,
          "resubmission reuses immutable slot/table with same nonzero first instance");
    Check(cmd_main->End(), "resubmitted command ends");
    SubmitResult resubmit = queue->SubmitDetailed(cmd_main, nullptr, 0, nullptr, 0);
    Check(resubmit.IsSubmitted(), "resubmitted draw submits");
    if (!Check(WaitProven(*queue, resubmit.token), "resubmitted token proven complete"))
        return 1;
    Check(ResetSubmittedCommand(cmd_main, "sdraw-resubmit-reset"),
          "resubmitted command uses converge after completion");

    // Frame slot switch selects a distinct managed command/task slot.
    Check(cmd_slot->Begin(), "frame slot command begins");
    CaptureSink slot_sink;
    SplineBatchDrawExecutable slot_exec{};
    SplineBatchDrawPassBinding slot_pass = main_pass;
    slot_pass.frame_slot = 1u;
    Check(draw.RecordPass(*world, cmd_slot, slot_pass, slot_sink, &slot_exec, &reason)
          && slot_sink.calls == 1 && slot_exec.frame_slot == 1u,
          "frame slot 1 records successfully");
    Check(slot_exec.command_buffer != exec.command_buffer
          && slot_exec.task_buffer != exec.task_buffer
          && slot_exec.batch_table_address == exec.batch_table_address
          && slot_exec.curve_pool_base_address == exec.curve_pool_base_address
          && slot_exec.section_pool_base_address == exec.section_pool_base_address,
          "frame slot switch selects new command/task buffers while table/leases stay shared");
    Check(cmd_slot->End(), "frame slot command ends");
    Check(ConfirmDiscard(cmd_slot, "sdraw-slot-discard"),
          "unsubmitted frame slot uses confirm discard");
    Check(!HasReadUse(cmd_slot, transform_binding.GetMatrixIdentity())
          && !HasReadUse(cmd_slot, lease_pairs[0]->curve_lease.handle.GetResourceIdentity()),
          "discarded frame slot releases recorded uses");

    // Shadow pass uses shadow program metadata but the same validated batch/leases.
    Check(cmd_slot->Begin(), "shadow pass recording begins");
    CaptureSink shadow_sink;
    SplineBatchDrawExecutable shadow_exec{};
    Check(draw.RecordPass(*world, cmd_slot, shadow_pass, shadow_sink, &shadow_exec, &reason)
          && shadow_sink.calls == 1,
          "shadow pass records with compatible shadow program");
    Check(shadow_exec.pass_index == kSplineBatchDrawPassShadow
          && shadow_exec.program_key == shadow_program.program_key
          && shadow_exec.first_instance == 3u
          && shadow_exec.group_count_x == 1u && shadow_exec.group_count_y == 2u
          && SameResourceIdentity(shadow_exec.program_identity, program_buffer->GetResourceIdentity())
          && shadow_exec.material_data_address == exec.material_data_address,
          "shadow executable carries shadow program and same validated batch bindings");
    Check(cmd_slot->End() && ConfirmDiscard(cmd_slot, "sdraw-shadow-discard"),
          "shadow pass command ends and discards for isolated fixture");

    // Invalid pass program/geometry is rejected before sink and registers no uses.
    Check(cmd_slot->Begin(), "invalid pass recording begins");
    CaptureSink invalid_sink;
    SplineBatchDrawPassBinding bad_pass = main_pass;
    bad_pass.program.program_key ^= 0xFFFFu;
    const int calls_before_invalid = sink.calls + resubmit_sink.calls + slot_sink.calls + shadow_sink.calls;
    Check(!draw.RecordPass(*world, cmd_slot, bad_pass, invalid_sink, &exec, &reason)
          && invalid_sink.calls == 0
          && reason && std::strcmp(reason, "pass-program-incompatible") == 0,
          "incompatible pass program is rejected without draw");
    SplineBatchDrawPassBinding bad_geometry = main_pass;
    bad_geometry.geometry_generation += 1u;
    Check(!draw.RecordPass(*world, cmd_slot, bad_geometry, invalid_sink, &exec, &reason)
          && invalid_sink.calls == 0
          && reason && std::strcmp(reason, "pass-source-mismatch") == 0,
          "mismatched source geometry generation is rejected without draw");
    Check(!HasReadUse(cmd_slot, transform_binding.GetMatrixIdentity())
          && !HasReadUse(cmd_slot, lease_pairs[0]->curve_lease.handle.GetResourceIdentity()),
          "rejected pass registers no read uses");
    Check(cmd_slot->End() && ConfirmDiscard(cmd_slot, "sdraw-invalid-discard"),
          "rejected pass command ends and converges");
    Check(sink.calls + resubmit_sink.calls + slot_sink.calls + shadow_sink.calls
              == calls_before_invalid,
          "rejected passes never increment sink");

    // Unsubmitted discard: recorded uses stay until owner confirms discard, then converge.
    Check(cmd_discard->Begin(), "unsubmitted discard command begins");
    CaptureSink discard_sink;
    SplineBatchDrawExecutable discard_exec{};
    Check(draw.RecordPass(*world, cmd_discard, main_pass, discard_sink, &discard_exec, &reason)
          && discard_sink.calls == 1,
          "unsubmitted command records draw");
    Check(cmd_discard->End(), "unsubmitted command ends without submit");
    Check(HasReadUse(cmd_discard, lease_pairs[0]->section_lease.handle.GetResourceIdentity()),
          "unsubmitted command holds lease read evidence");
    Check(cmd_discard->RequestUseDiscard("sdraw-unsubmitted").Ok()
          && cmd_discard->ConfirmUseDiscard("sdraw-unsubmitted").Ok(),
          "unsubmitted command owner confirms discard");
    Check(!HasReadUse(cmd_discard, lease_pairs[0]->section_lease.handle.GetResourceIdentity())
          && !HasReadUse(cmd_discard, transform_binding.GetMatrixIdentity()),
          "discard clears lease and transform uses");

    // In-flight submission + retirement: no range reclamation until completion, reset and handles gone.
    Check(cmd_inflight->Begin(), "in-flight command begins");
    CaptureSink inflight_sink;
    SplineBatchDrawExecutable inflight_exec{};
    Check(draw.RecordPass(*world, cmd_inflight, main_pass, inflight_sink, &inflight_exec, &reason)
          && inflight_sink.calls == 1,
          "in-flight command records draw");
    Check(cmd_inflight->End(), "in-flight command ends");
    SubmitResult inflight_submit = queue->SubmitDetailed(cmd_inflight, nullptr, 0, nullptr, 0);
    Check(inflight_submit.IsSubmitted(), "in-flight draw submits");
    SharedRangeLease retire_curve = (*candidate.residents[0])->curve_lease;
    const uint64_t retire_generation = retire_curve.generation;
    Check(manager.Retire(retire_curve), "lease retirement accepted while draw is in flight");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0u
          && curve_pool.GetActiveCount() > 0u
          && proof.QueryState(retire_generation) == SharedRangeState::Retiring,
          "in-flight retired lease rows are not reclaimed before token completion");
    if (!Check(WaitProven(*queue, inflight_submit.token), "in-flight draw token proven complete"))
        return 1;
    proof.Collect();
    Check(manager.ReclaimConverged() == 0u && curve_pool.GetActiveCount() > 0u,
          "completed in-flight token still retains ranges while command uses are not reset");
    Check(cmd_inflight->Begin() && cmd_inflight->End()
          && ConfirmDiscard(cmd_inflight, "sdraw-inflight-reset"),
          "in-flight command reset after completion");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0u
          && proof.QueryState(retire_generation) == SharedRangeState::Retiring,
          "uses converged but surviving handles still keep retired range from reclaim");

    // Partial failure: after retirement, transform+batch uses register but lease BindBda rejects;
    // sink is never called and reset/discard converges the partial evidence.
    Check(cmd_fail->Begin(), "partial-failure command begins");
    CaptureSink fail_sink;
    Check(!draw.RecordPass(*world, cmd_fail, main_pass, fail_sink, &exec, &reason)
          && fail_sink.calls == 0
          && reason && std::strcmp(reason, "curve-lease-bind-failed") == 0,
          "retired lease rejects pass before draw after earlier evidence");
    Check(HasReadUse(cmd_fail, transform_binding.GetMatrixIdentity())
          && HasReadUse(cmd_fail, transform_binding.GetIndexIdentity()),
          "partial failure leaves earlier L2W/index evidence registered");
    Check(!HasReadUse(cmd_fail, lease_pairs[0]->curve_lease.handle.GetResourceIdentity()),
          "failed lease bind does not register the retired lease use");
    Check(cmd_fail->End(), "partial-failure command ends");
    Check(ConfirmDiscard(cmd_fail, "sdraw-partial-failure-discard"),
          "partial-failure command converges via discard");
    Check(!HasReadUse(cmd_fail, transform_binding.GetMatrixIdentity()),
          "discard clears partial-failure evidence");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0u
          && proof.QueryState(retire_generation) == SharedRangeState::Retiring,
          "partial failure does not reclaim while handle owners remain");

    // Drop candidate and draw lease references; all handles gone, proof reclaims both pools.
    candidate = SplineRenderCandidate{};
    lease_pairs.Clear();
    Check(draw.Shutdown(true), "draw shutdown releases command/count buffers, table and lease refs");
    proof.Collect();
    const uint32_t reclaimed_rows = manager.ReclaimConverged();
    Check(reclaimed_rows > 0u
          && curve_pool.GetActiveCount() == 0u
          && section_pool.GetActiveCount() == 0u,
          "all retired/dropped curve and section lease ranges reclaim after handles release");
    Check(proof.QueryState(retire_generation) == SharedRangeState::NotFound,
          "retired lease generation converges to NotFound");
    Check(!draw.IsPrepared(), "draw cleared after shutdown");

    // Close command unit and transform binding resources before device close.
    transform_binding = TransformReadBinding{};
    index_pool.BeginClose();
    Check(index_pool.Shutdown(true), "transform index pool shutdown");
    index_pool.Release();
    DestroyOwnedBuffer(device, vertex_buffer);
    DestroyOwnedBuffer(device, index_buffer);
    DestroyOwnedBuffer(device, program_buffer);
    DestroyOwnedBuffer(device, mesh_params);
    DestroyOwnedBuffer(device, material_rows);
    DestroyOwnedBuffer(device, material_data);
    DestroyOwnedBuffer(device, material_texture_rows);

    delete cmd_fail;
    delete cmd_inflight;
    delete cmd_discard;
    delete cmd_slot;
    delete cmd_main;
    delete queue;

    manager.BeginClose();
    proof.Collect();
    Check(proof.Shutdown(true), "shared range proof terminal shutdown");
    manager.Finalize(false);
    Check(manager.GetOutstandingCount() == 0u, "lease manager ledger drained");
    curve_pool.Reset();
    section_pool.Reset();

    const DeviceCloseReport close_report = app.Close();
    Check(close_report.IsTerminalSuccess(), "device close terminal success");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSplineRenderBatchDrawGPU: %d checks passed ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSplineRenderBatchDrawGPU: %d checks, %d failed ===", g_checks, g_failed);
    return 1;
}

