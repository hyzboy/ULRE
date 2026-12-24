#include <hgl/ecs/support/spline/SplineRenderBatchDraw.h>
#include <hgl/ecs/support/transform/TransformReadBinding.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

#include <cmath>
#include <cstdint>

using namespace hgl::render::vulkan;

namespace hgl::ecs
{
    namespace
    {
        bool IsFiniteValue(const float v)
        {
            return std::isfinite(v);
        }

        bool IsFiniteVector(const math::Vector3f &v)
        {
            return IsFiniteValue(v.x) && IsFiniteValue(v.y) && IsFiniteValue(v.z);
        }

        uint64_t BufferOwnerByteSize(const BufferOwner *owner)
        {
            if (!owner)
                return 0u;
            const VkDescriptorBufferInfo *info = owner->GetBufferInfo();
            if (info && info->range != 0u)
                return static_cast<uint64_t>(info->range);
            const GPUBuffer *gpu = owner->GetGPUBuffer();
            return gpu ? static_cast<uint64_t>(gpu->GetSize()) : 0u;
        }

        bool UseIsConverged(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return false;
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (!attr)
                return false;
            ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
            ResourceUseIndex *index = access.Get();
            if (!index)
                return false;
            UseIndexReport report{};
            const UseIndexVerdict verdict = index->Query(identity, report);
            return (verdict == UseIndexVerdict::Empty || verdict == UseIndexVerdict::Complete)
                && report.fully_covered;
        }

        bool SameLease(const SharedRangeLease &a, const SharedRangeLease &b)
        {
            return a.pool == b.pool
                && a.first == b.first
                && a.count == b.count
                && a.generation == b.generation
                && SameResourceIdentity(a.handle.GetResourceIdentity(), b.handle.GetResourceIdentity())
                && SameResourceIdentity(a.handle.GetPhysicalIdentity(), b.handle.GetPhysicalIdentity());
        }

        bool SameProgram(const SplineBatchDrawPassProgram &a, const SplineBatchDrawPassProgram &b)
        {
            if (a.program_key != b.program_key || a.has_task_shader != b.has_task_shader)
                return false;
            for (int i = 0; i < 3; ++i)
            {
                if (a.mesh_workgroup_size[i] != b.mesh_workgroup_size[i]
                 || a.task_workgroup_size[i] != b.task_workgroup_size[i])
                    return false;
            }
            return true;
        }

        bool SameIdentity(const SharedRangeHandle &a, const SharedRangeHandle &b)
        {
            return SameResourceIdentity(a.GetResourceIdentity(), b.GetResourceIdentity());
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

        void ForgetCoverage(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return;
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (!attr)
                return;
            ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
            ResourceUseIndex *index = access.Get();
            if (index)
                index->Forget(identity);
        }

        void *MapBuffer(Buffer *buffer, const VkDeviceSize size)
        {
            if (!buffer || !buffer->GetGPUBuffer())
                return nullptr;
            return buffer->GetGPUBuffer()->Map(0, size);
        }

        void UnmapBuffer(Buffer *buffer)
        {
            if (buffer && buffer->GetGPUBuffer())
                buffer->GetGPUBuffer()->Unmap();
        }

        uint32_t ComputeGroupX(const uint32_t index_count)
        {
            return index_count / kSplineBatchDrawIndicesPerGroup
                 + (index_count % kSplineBatchDrawIndicesPerGroup ? 1u : 0u);
        }
    }

    SplineRenderBatchDraw::~SplineRenderBatchDraw()
    {
        if (device_)
            Shutdown(false);
    }

    bool SplineRenderBatchDraw::ValidateSource(const SplineRenderCandidate &candidate,
                                               const hgl::ManagedArray<SplineBatchDrawLeasePair> &lease_pairs,
                                               const SplineBatchDrawSourceContract &source,
                                               const char **out_reason) const
    {
        if (!device_)
        {
            if (out_reason) *out_reason = "device-missing";
            return false;
        }
        if (!candidate.valid || candidate.error != scene::ssbo::SplineBatchLayoutError::Ok
            || candidate.instance_count == 0u
            || candidate.instance_count != candidate.header.instance_count
            || candidate.unique_curve_count == 0u
            || candidate.residents.GetCount() != static_cast<int>(candidate.unique_curve_count))
        {
            if (out_reason) *out_reason = "candidate-invalid";
            return false;
        }
        const scene::ssbo::SplineBatchLayoutError header_error =
            scene::ssbo::ValidateSplineBatchHeader(candidate.header);
        if (header_error != scene::ssbo::SplineBatchLayoutError::Ok)
        {
            if (out_reason) *out_reason = "candidate-header-invalid";
            return false;
        }
        uint64_t expected_batch_bytes = 0u;
        if (!scene::ssbo::GetSplineBatchBytes(candidate.instance_count, expected_batch_bytes)
            || expected_batch_bytes > static_cast<uint64_t>(UINT32_MAX)
            || candidate.batch_bytes.GetCount() != static_cast<int>(expected_batch_bytes))
        {
            if (out_reason) *out_reason = "candidate-table-bytes-invalid";
            return false;
        }
        if (candidate.instance_rows.GetCount() != static_cast<int>(candidate.instance_count))
        {
            if (out_reason) *out_reason = "candidate-instance-rows-invalid";
            return false;
        }
        const uint8_t *table_bytes = candidate.batch_bytes.GetData();
        const uint8_t *header_bytes = reinterpret_cast<const uint8_t *>(&candidate.header);
        for (uint32_t i = 0u; i < sizeof(scene::ssbo::SplineBatchHeader); ++i)
        {
            if (!table_bytes || table_bytes[i] != header_bytes[i])
            {
                if (out_reason) *out_reason = "candidate-table-header-mismatch";
                return false;
            }
        }
        const uint8_t *row_bytes = reinterpret_cast<const uint8_t *>(
            candidate.instance_rows.GetData());
        const uint64_t rows_bytes =
            static_cast<uint64_t>(candidate.instance_rows.GetCount())
            * sizeof(scene::ssbo::SplineBatchInstanceRow);
        for (uint64_t i = 0u; i < rows_bytes; ++i)
        {
            if (!row_bytes
                || table_bytes[scene::ssbo::kSplineBatchInstanceTableOffset + i] != row_bytes[i])
            {
                if (out_reason) *out_reason = "candidate-table-rows-mismatch";
                return false;
            }
        }

        if (source.geometry_id == 0u || source.geometry_generation == 0u
            || !source.vertex_buffer || !source.index_buffer
            || source.vertex_count == 0u || source.vertex_stride == 0u
            || source.index_count == 0u || source.topology == 0u
            || source.vertex_layout == 0u || source.material_key == 0u)
        {
            if (out_reason) *out_reason = "source-contract-invalid";
            return false;
        }
        if (!IsFiniteVector(source.bounds_min) || !IsFiniteVector(source.bounds_max))
        {
            if (out_reason) *out_reason = "source-bounds-non-finite";
            return false;
        }
        const uint32_t axis = static_cast<uint32_t>(source.forward_axis);
        if (axis > 2u)
        {
            if (out_reason) *out_reason = "source-forward-axis-invalid";
            return false;
        }
        if (axis == 0u && !(source.bounds_max.x > source.bounds_min.x))
        {
            if (out_reason) *out_reason = "source-axis-range-invalid";
            return false;
        }
        if (axis == 1u && !(source.bounds_max.y > source.bounds_min.y))
        {
            if (out_reason) *out_reason = "source-axis-range-invalid";
            return false;
        }
        if (axis == 2u && !(source.bounds_max.z > source.bounds_min.z))
        {
            if (out_reason) *out_reason = "source-axis-range-invalid";
            return false;
        }
        if (!IsFiniteValue(source.range_start) || !IsFiniteValue(source.range_end)
            || source.range_start < 0.0f || source.range_end > 1.0f
            || !(source.range_end > source.range_start))
        {
            if (out_reason) *out_reason = "source-mapping-range-invalid";
            return false;
        }
        if (candidate.header.forward_axis != axis
            || candidate.header.range_start != source.range_start
            || candidate.header.range_end != source.range_end)
        {
            if (out_reason) *out_reason = "candidate-source-mapping-mismatch";
            return false;
        }
        const float selected_min = axis == 0u ? source.bounds_min.x
                                : axis == 1u ? source.bounds_min.y : source.bounds_min.z;
        const float selected_max = axis == 0u ? source.bounds_max.x
                                : axis == 1u ? source.bounds_max.y : source.bounds_max.z;
        if (candidate.header.local_axis_min != selected_min
            || candidate.header.local_axis_max != selected_max)
        {
            if (out_reason) *out_reason = "candidate-source-axis-bounds-mismatch";
            return false;
        }

        for (uint32_t pass_index = 0u; pass_index < kSplineBatchDrawPassCount; ++pass_index)
        {
            const SplineBatchDrawPassProgram &program = source.passes[pass_index];
            if (program.program_key == 0u
                || program.mesh_workgroup_size[0] == 0u
                || program.mesh_workgroup_size[1] == 0u
                || program.mesh_workgroup_size[2] == 0u)
            {
                if (out_reason) *out_reason = "source-program-invalid";
                return false;
            }
            if (program.has_task_shader)
            {
                if (program.task_workgroup_size[0] == 0u
                 || program.task_workgroup_size[1] == 0u
                 || program.task_workgroup_size[2] == 0u)
                {
                    if (out_reason) *out_reason = "source-task-program-invalid";
                    return false;
                }
            }
            else if (program.task_workgroup_size[0] != 0u
                  || program.task_workgroup_size[1] != 0u
                  || program.task_workgroup_size[2] != 0u)
            {
                if (out_reason) *out_reason = "source-task-program-invalid";
                return false;
            }
        }

        const uint32_t group_x = ComputeGroupX(source.index_count);
        if (group_x == 0u
            || !ValidateDispatchLimits(source, group_x, candidate.instance_count, 1u, out_reason))
            return false;

        const uint64_t vertex_bytes = static_cast<uint64_t>(source.vertex_count)
                                    * static_cast<uint64_t>(source.vertex_stride);
        if (vertex_bytes == 0u || vertex_bytes > BufferOwnerByteSize(source.vertex_buffer))
        {
            if (out_reason) *out_reason = "source-vertex-range-invalid";
            return false;
        }
        const uint64_t index_capacity = BufferOwnerByteSize(source.index_buffer) / sizeof(uint32_t);
        if (static_cast<uint64_t>(source.index_first) + source.index_count > index_capacity)
        {
            if (out_reason) *out_reason = "source-index-range-invalid";
            return false;
        }
        if (!IsUsableResourceIdentity(source.vertex_buffer->GetResourceIdentity())
            || !IsUsableResourceIdentity(source.index_buffer->GetResourceIdentity()))
        {
            if (out_reason) *out_reason = "source-geometry-identity-invalid";
            return false;
        }

        if (lease_pairs.GetCount() != candidate.residents.GetCount()
            || lease_pairs.GetCount() <= 0)
        {
            if (out_reason) *out_reason = "lease-pair-count-mismatch";
            return false;
        }

        ArenaRangePool *curve_pool = nullptr;
        ArenaRangePool *section_pool = nullptr;
        hgl::ValueArray<uint32_t> resident_rows;
        if (!resident_rows.Resize(candidate.residents.GetCount()))
        {
            if (out_reason) *out_reason = "resident-row-allocation-failed";
            return false;
        }

        for (int i = 0; i < candidate.residents.GetCount(); ++i)
        {
            const hgl::SharedPtr<SplineCurveResident> *slot = candidate.residents[i];
            if (!slot || !*slot || !(*slot)->IsValid())
            {
                if (out_reason) *out_reason = "resident-invalid";
                return false;
            }
            const SplineCurveResident &resident = **slot;
            if (!lease_pairs[i])
            {
                if (out_reason) *out_reason = "lease-pair-null";
                return false;
            }
            const SplineBatchDrawLeasePair &pair = *lease_pairs[i];
            if (!pair.curve_lease.IsValid() || !pair.section_lease.IsValid()
                || !SameLease(pair.curve_lease, resident.curve_lease)
                || !SameLease(pair.section_lease, resident.section_lease))
            {
                if (out_reason) *out_reason = "lease-pair-mismatch";
                return false;
            }
            if (pair.curve_lease.handle.IsRetiring() || pair.curve_lease.handle.IsQuarantined()
                || pair.section_lease.handle.IsRetiring() || pair.section_lease.handle.IsQuarantined())
            {
                if (out_reason) *out_reason = "lease-not-admissible";
                return false;
            }
            ArenaRangePool *cp = pair.curve_lease.pool;
            ArenaRangePool *sp = pair.section_lease.pool;
            if (!cp || !sp || !cp->IsReady() || !sp->IsReady()
                || !cp->MatchesRowSize<scene::ssbo::SplineCurveRow>()
                || !sp->MatchesRowSize<scene::ssbo::SplineSectionRow>())
            {
                if (out_reason) *out_reason = "lease-pool-invalid";
                return false;
            }
            if (pair.curve_lease.first == 0u || pair.section_lease.first == 0u
                || pair.curve_lease.count != 1u
                || pair.section_lease.count == 0u
                || pair.curve_lease.first >= cp->GetRowCapacity()
                || pair.section_lease.first >= sp->GetRowCapacity()
                || pair.section_lease.count > sp->GetRowCapacity() - pair.section_lease.first)
            {
                if (out_reason) *out_reason = "lease-range-invalid";
                return false;
            }
            const uint64_t curve_base = cp->RowGPU(0u);
            const uint64_t section_base = sp->RowGPU(0u);
            if (curve_base == 0u || section_base == 0u
                || (curve_base % 16u) != 0u || (section_base % 16u) != 0u)
            {
                if (out_reason) *out_reason = "lease-pool-base-invalid";
                return false;
            }
            if (!curve_pool)
            {
                curve_pool = cp;
                section_pool = sp;
            }
            else if (cp != curve_pool || sp != section_pool)
            {
                if (out_reason) *out_reason = "lease-pool-mixed";
                return false;
            }
            for (int j = 0; j < i; ++j)
            {
                if (!lease_pairs[j])
                {
                    if (out_reason) *out_reason = "lease-pair-null";
                    return false;
                }
                if (SameIdentity(pair.curve_lease.handle, lease_pairs[j]->curve_lease.handle)
                    || SameIdentity(pair.section_lease.handle, lease_pairs[j]->section_lease.handle))
                {
                    if (out_reason) *out_reason = "duplicate-lease-pair";
                    return false;
                }
            }
            resident_rows[i] = resident.CurveRow();
        }

        hgl::ValueArray<uint8_t> seen;
        if (!seen.Resize(candidate.unique_curve_count))
        {
            if (out_reason) *out_reason = "resident-seen-allocation-failed";
            return false;
        }
        for (int i = 0; i < static_cast<int>(candidate.unique_curve_count); ++i)
            seen[i] = 0u;
        for (int i = 0; i < candidate.instance_rows.GetCount(); ++i)
        {
            const scene::ssbo::SplineBatchInstanceRow &row = candidate.instance_rows[i];
            const scene::ssbo::SplineBatchLayoutError row_error =
                scene::ssbo::ValidateSplineBatchInstanceRow(row, candidate.instance_count);
            if (row_error != scene::ssbo::SplineBatchLayoutError::Ok)
            {
                if (out_reason) *out_reason = "candidate-instance-row-invalid";
                return false;
            }
            bool found = false;
            for (int r = 0; r < resident_rows.GetCount(); ++r)
            {
                if (resident_rows[r] == row.curve_row)
                {
                    found = true;
                    seen[r] = 1u;
                    break;
                }
            }
            if (!found)
            {
                if (out_reason) *out_reason = "candidate-instance-curve-missing";
                return false;
            }
        }
        for (int i = 0; i < seen.GetCount(); ++i)
            if (seen[i] == 0u)
            {
                if (out_reason) *out_reason = "candidate-unused-resident-curve";
                return false;
            }

        if (out_reason) *out_reason = "ok";
        return true;
    }

    bool SplineRenderBatchDraw::ValidateDispatchLimits(const SplineBatchDrawSourceContract &source,
                                                       const uint32_t group_x,
                                                       const uint32_t group_y,
                                                       const uint32_t group_z,
                                                       const char **out_reason) const
    {
        if (!device_)
        {
            if (out_reason) *out_reason = "device-missing";
            return false;
        }
        const PhysicalDevice *physical = device_->GetPhyDevice();
        if (!physical)
        {
            if (out_reason) *out_reason = "physical-device-missing";
            return false;
        }
        const VkPhysicalDeviceMeshShaderPropertiesEXT &props = physical->GetMeshShaderProperties();
        if (group_x == 0u || group_y == 0u || group_z == 0u)
        {
            if (out_reason) *out_reason = "dispatch-group-count-invalid";
            return false;
        }
        const uint64_t total_groups = static_cast<uint64_t>(group_x)
                                    * static_cast<uint64_t>(group_y)
                                    * static_cast<uint64_t>(group_z);

        for (uint32_t pass_index = 0u; pass_index < kSplineBatchDrawPassCount; ++pass_index)
        {
            const SplineBatchDrawPassProgram &program = source.passes[pass_index];
            uint64_t mesh_invocations = 1u;
            for (int axis = 0; axis < 3; ++axis)
            {
                if (program.mesh_workgroup_size[axis] == 0u
                    || program.mesh_workgroup_size[axis] > props.maxMeshWorkGroupSize[axis])
                {
                    if (out_reason) *out_reason = "mesh-workgroup-size-exceeded";
                    return false;
                }
                mesh_invocations *= static_cast<uint64_t>(program.mesh_workgroup_size[axis]);
            }
            if (props.maxMeshWorkGroupInvocations == 0u
                || mesh_invocations > props.maxMeshWorkGroupInvocations)
            {
                if (out_reason) *out_reason = "mesh-workgroup-invocations-exceeded";
                return false;
            }

            uint32_t limit_x = props.maxMeshWorkGroupCount[0];
            uint32_t limit_y = props.maxMeshWorkGroupCount[1];
            uint32_t limit_z = props.maxMeshWorkGroupCount[2];
            uint32_t limit_total = props.maxMeshWorkGroupTotalCount;
            if (program.has_task_shader)
            {
                uint64_t task_invocations = 1u;
                for (int axis = 0; axis < 3; ++axis)
                {
                    if (program.task_workgroup_size[axis] == 0u
                        || program.task_workgroup_size[axis] > props.maxTaskWorkGroupSize[axis])
                    {
                        if (out_reason) *out_reason = "task-workgroup-size-exceeded";
                        return false;
                    }
                    task_invocations *= static_cast<uint64_t>(program.task_workgroup_size[axis]);
                }
                if (props.maxTaskWorkGroupInvocations == 0u
                    || task_invocations > props.maxTaskWorkGroupInvocations)
                {
                    if (out_reason) *out_reason = "task-workgroup-invocations-exceeded";
                    return false;
                }
                limit_x = props.maxTaskWorkGroupCount[0];
                limit_y = props.maxTaskWorkGroupCount[1];
                limit_z = props.maxTaskWorkGroupCount[2];
                limit_total = props.maxTaskWorkGroupTotalCount;
            }
            if (limit_x == 0u || limit_y == 0u || limit_z == 0u || limit_total == 0u
                || group_x > limit_x || group_y > limit_y || group_z > limit_z
                || total_groups > static_cast<uint64_t>(limit_total))
            {
                if (out_reason)
                    *out_reason = program.has_task_shader
                        ? "dispatch-task-group-limit-exceeded"
                        : "dispatch-group-limit-exceeded";
                return false;
            }
        }

        if (out_reason) *out_reason = "ok";
        return true;
    }

    bool SplineRenderBatchDraw::AllocateBatchTable(const SplineRenderCandidate &candidate,
                                                   const char **out_reason)
    {
        BufferRangePoolConfig cfg;
        cfg.initial_block_bytes = 64ull * 1024ull;
        cfg.max_total_bytes = 1024ull * 1024ull;
        cfg.max_ranges = 64u;
        cfg.alignment = 16u;
        if (!batch_table_pool_.Init(device_, cfg, "ECS:SplineBatch:TablePool"))
        {
            if (out_reason) *out_reason = "batch-table-pool-init-failed";
            return false;
        }
        if ((batch_table_pool_.GetAlignment() % 16u) != 0u)
        {
            if (out_reason) *out_reason = "batch-table-pool-alignment-invalid";
            return false;
        }
        const uint64_t bytes = static_cast<uint64_t>(candidate.batch_bytes.GetCount());
        if (bytes == 0u || bytes > static_cast<uint64_t>(UINT32_MAX)
            || (bytes % 16u) != 0u)
        {
            if (out_reason) *out_reason = "batch-table-size-invalid";
            return false;
        }
        BufferRangeWriteLease write = batch_table_pool_.Acquire(
            static_cast<VkDeviceSize>(bytes), "SplineBatchTable");
        if (!write.IsValid()
            || !write.Write(0, candidate.batch_bytes.GetData(), static_cast<VkDeviceSize>(bytes)))
        {
            write.Abort();
            if (out_reason) *out_reason = "batch-table-write-failed";
            return false;
        }
        if (!write.Commit(batch_table_) || !batch_table_.IsValid())
        {
            if (out_reason) *out_reason = "batch-table-commit-failed";
            return false;
        }
        batch_table_bytes_ = static_cast<uint32_t>(bytes);
        if (out_reason) *out_reason = "ok";
        return true;
    }

    bool SplineRenderBatchDraw::EnsureSlotBuffers(const uint32_t slot, const char **out_reason)
    {
        if (slot >= kSplineBatchDrawPassCount * kSplineBatchDrawFrameSlotCount)
        {
            if (out_reason) *out_reason = "frame-slot-out-of-range";
            return false;
        }
        SlotBuffers &s = slots_[slot];
        if (s.command_buffer && s.task_buffer)
            return true;
        if (!s.command_buffer)
        {
            const AnsiString command_name =
                AnsiString("ECS:SplineBatch:Slot") + AnsiString::numberOf(slot) + ":Command";
            s.command_buffer = device_->CreateSSBO(command_name,
                sizeof(::hgl::mtl::MeshDrawCommand), nullptr,
                BufferAllocPolicy::CPUVisible, SharingMode::Exclusive, BufferUpdateClass::Default);
            if (!s.command_buffer
                || !DeclareCoverage(device_, s.command_buffer->GetResourceIdentity()))
            {
                if (s.command_buffer)
                {
                    ForgetCoverage(device_, s.command_buffer->GetResourceIdentity());
                    BufferLifecycleAccess::Destroy(s.command_buffer);
                    s.command_buffer = nullptr;
                }
                if (out_reason) *out_reason = "command-buffer-create-failed";
                return false;
            }
        }
        if (!s.task_buffer)
        {
            const AnsiString task_name =
                AnsiString("ECS:SplineBatch:Slot") + AnsiString::numberOf(slot) + ":Task";
            s.task_buffer = device_->CreateINBO(task_name,
                sizeof(VkDrawMeshTasksIndirectCommandEXT), nullptr,
                BufferAllocPolicy::CPUVisible, SharingMode::Exclusive, BufferUpdateClass::Default);
            if (!s.task_buffer
                || !DeclareCoverage(device_, s.task_buffer->GetResourceIdentity()))
            {
                if (s.task_buffer)
                {
                    ForgetCoverage(device_, s.task_buffer->GetResourceIdentity());
                    BufferLifecycleAccess::Destroy(s.task_buffer);
                    s.task_buffer = nullptr;
                }
                if (out_reason) *out_reason = "task-buffer-create-failed";
                return false;
            }
        }
        return true;
    }

    bool SplineRenderBatchDraw::Prepare(Device *device,
                                        const SplineRenderCandidate &candidate,
                                        const hgl::ManagedArray<SplineBatchDrawLeasePair> &lease_pairs,
                                        const SplineBatchDrawSourceContract &source,
                                        const char **out_reason)
    {
        if (out_reason) *out_reason = "ok";
        if (prepared_ || device_)
        {
            if (out_reason) *out_reason = prepared_
                ? "already-prepared" : "previous-resources-not-shutdown";
            return false;
        }
        device_ = device;
        batch_table_bytes_ = 0u;
        curve_pool_base_ = 0u;
        section_pool_base_ = 0u;
        instance_count_ = 0u;
        group_count_x_ = 0u;
        group_count_y_ = 0u;
        group_count_z_ = 1u;

        if (!ValidateSource(candidate, lease_pairs, source, out_reason))
        {
            ReleaseResources(true);
            return false;
        }

        source_ = source;
        leases_.Clear();
        for (int i = 0; i < lease_pairs.GetCount(); ++i)
        {
            if (!lease_pairs[i] || !leases_.Create(*lease_pairs[i]))
            {
                if (out_reason) *out_reason = "lease-pair-copy-failed";
                ReleaseResources(true);
                return false;
            }
        }
        instance_count_ = candidate.header.instance_count;
        group_count_x_ = ComputeGroupX(source.index_count);
        group_count_y_ = candidate.instance_count;
        group_count_z_ = 1u;
        curve_pool_base_ = leases_[0]->curve_lease.pool->RowGPU(0u);
        section_pool_base_ = leases_[0]->section_lease.pool->RowGPU(0u);

        if (!AllocateBatchTable(candidate, out_reason))
        {
            ReleaseResources(true);
            return false;
        }

        uint32_t one_draw = 1u;
        draw_count_buffer_ = device_->CreateINBO("ECS:SplineBatch:DrawCount",
            sizeof(uint32_t), &one_draw,
            BufferAllocPolicy::CPUVisible, SharingMode::Exclusive, BufferUpdateClass::Default);
        if (!draw_count_buffer_
            || !DeclareCoverage(device_, draw_count_buffer_->GetResourceIdentity()))
        {
            if (out_reason) *out_reason = "draw-count-create-failed";
            ReleaseResources(true);
            return false;
        }

        prepared_ = true;
        if (out_reason) *out_reason = "ok";
        return true;
    }

    bool SplineRenderBatchDraw::RecordReadUse(RenderCmdBuffer *cmd,
                                              const ResourceIdentity &identity,
                                              const char *what,
                                              const char **out_reason) const
    {
        if (!cmd || !IsUsableResourceIdentity(identity))
        {
            if (out_reason) *out_reason = "resource-identity-invalid";
            return false;
        }
        ResourceLease lease;
        const FrameDiag diag = cmd->RecordResourceUse(identity, ResourceUsage::Read, lease);
        if (!diag.Ok())
        {
            if (out_reason)
                *out_reason = diag.reason ? diag.reason : (what ? what : "resource-use-rejected");
            return false;
        }
        return true;
    }

    bool SplineRenderBatchDraw::RecordPass(ECSContext &world,
                                           RenderCmdBuffer *cmd,
                                           const SplineBatchDrawPassBinding &pass,
                                           SplineBatchDrawSink &sink,
                                           SplineBatchDrawExecutable *out_executable,
                                           const char **out_reason)
    {
        if (out_reason) *out_reason = "ok";
        if (out_executable) *out_executable = SplineBatchDrawExecutable{};
        if (!prepared_ || !device_)
        {
            if (out_reason) *out_reason = "not-prepared";
            return false;
        }
        if (!cmd || !cmd->IsBegin())
        {
            if (out_reason) *out_reason = "command-not-recording";
            return false;
        }
        if (pass.pass_index >= kSplineBatchDrawPassCount)
        {
            if (out_reason) *out_reason = "pass-index-invalid";
            return false;
        }
        if (pass.frame_slot >= kSplineBatchDrawFrameSlotCount)
        {
            if (out_reason) *out_reason = "frame-slot-out-of-range";
            return false;
        }
        if (pass.geometry_id != source_.geometry_id
            || pass.geometry_generation != source_.geometry_generation
            || pass.topology != source_.topology
            || pass.vertex_layout != source_.vertex_layout
            || pass.material_key != source_.material_key)
        {
            if (out_reason) *out_reason = "pass-source-mismatch";
            return false;
        }
        if (!SameProgram(pass.program, source_.passes[pass.pass_index]))
        {
            if (out_reason) *out_reason = "pass-program-incompatible";
            return false;
        }
        if (!ValidateDispatchLimits(source_, group_count_x_, group_count_y_, group_count_z_, out_reason))
            return false;

        const TransformReadBinding *transform = pass.transform_binding;
        if (!transform || !transform->IsValid()
            || transform->GetFirstInstance() != pass.first_instance
            || transform->GetInstanceCount() != instance_count_
            || transform->GetIndexTableCount() < pass.first_instance
            || static_cast<uint64_t>(pass.first_instance) + instance_count_
                   > static_cast<uint64_t>(transform->GetIndexTableCount()))
        {
            if (out_reason) *out_reason = "transform-binding-invalid";
            return false;
        }
        if (!pass.mesh_draw_params
            || !IsUsableResourceIdentity(pass.mesh_draw_params->GetResourceIdentity())
            || !pass.material_instance_rows
            || !IsUsableResourceIdentity(pass.material_instance_rows->GetResourceIdentity())
            || !pass.material_data
            || !IsUsableResourceIdentity(pass.material_data->GetResourceIdentity()))
        {
            if (out_reason) *out_reason = "pass-buffer-binding-invalid";
            return false;
        }
        if (!IsUsableResourceIdentity(pass.program_identity))
        {
            if (out_reason) *out_reason = "program-identity-invalid";
            return false;
        }
        if (pass.material_row_count != instance_count_
            || static_cast<uint64_t>(pass.material_row_base) + pass.material_row_count
                   > (pass.material_instance_rows->GetBufferSize()
                      / sizeof(::hgl::mtl::MaterialInstanceAddresses)))
        {
            if (out_reason) *out_reason = "material-row-range-invalid";
            return false;
        }
        if (pass.material_texture_rows
            && !IsUsableResourceIdentity(pass.material_texture_rows->GetResourceIdentity()))
        {
            if (out_reason) *out_reason = "material-texture-identity-invalid";
            return false;
        }
        if (pass.texture_reference_base_addr != 0u && !pass.material_texture_rows)
        {
            if (out_reason) *out_reason = "material-texture-buffer-missing";
            return false;
        }

        GPUBuffer *material_rows_gpu = pass.material_instance_rows->GetGPUBuffer();
        GPUBuffer *material_data_gpu = pass.material_data->GetGPUBuffer();
        if (!material_rows_gpu || !material_data_gpu)
        {
            if (out_reason) *out_reason = "material-buffer-gpu-missing";
            return false;
        }
        const uint64_t material_rows_addr = device_->GetBufferDeviceAddressAligned16(
            material_rows_gpu->GetVkDeviceBuffer());
        const uint64_t material_data_addr = device_->GetBufferDeviceAddressAligned16(
            material_data_gpu->GetVkDeviceBuffer());
        if (material_rows_addr == 0u || material_data_addr == 0u)
        {
            if (out_reason) *out_reason = "material-buffer-address-invalid";
            return false;
        }
        uint64_t texture_rows_addr = 0u;
        if (pass.material_texture_rows)
        {
            GPUBuffer *texture_gpu = pass.material_texture_rows->GetGPUBuffer();
            if (!texture_gpu)
            {
                if (out_reason) *out_reason = "material-texture-gpu-missing";
                return false;
            }
            texture_rows_addr = device_->GetBufferDeviceAddressAligned16(
                texture_gpu->GetVkDeviceBuffer());
            if (pass.texture_reference_base_addr != 0u && texture_rows_addr == 0u)
            {
                if (out_reason) *out_reason = "material-texture-address-invalid";
                return false;
            }
        }

        const uint32_t slot_index = pass.pass_index * kSplineBatchDrawFrameSlotCount + pass.frame_slot;
        if (!EnsureSlotBuffers(slot_index, out_reason))
            return false;
        SlotBuffers &slot = slots_[slot_index];

        // Register executable uses in strict order; any failure before the sink
        // means no draw is issued and already registered uses converge by reset/discard or token.
        uint64_t l2w_addr = 0u;
        uint64_t l2w_index_addr = 0u;
        if (!transform->BindForRecord(world, cmd, l2w_addr, l2w_index_addr)
            || l2w_addr == 0u || l2w_index_addr == 0u)
        {
            if (out_reason) *out_reason = "l2w-bind-failed";
            return false;
        }

        uint64_t batch_addr = 0u;
        if (!batch_table_.BindBda(cmd, ResourceUsage::Read, 0u,
                                  static_cast<VkDeviceSize>(batch_table_bytes_), batch_addr)
            || batch_addr == 0u || (batch_addr % 16u) != 0u)
        {
            if (out_reason) *out_reason = "batch-table-bind-failed";
            return false;
        }

        for (int i = 0; i < leases_.GetCount(); ++i)
        {
            if (!leases_[i])
            {
                if (out_reason) *out_reason = "lease-invalid";
                return false;
            }
            const SplineBatchDrawLeasePair &pair = *leases_[i];
            if (!pair.curve_lease.IsValid() || !pair.section_lease.IsValid())
            {
                if (out_reason) *out_reason = "lease-invalid";
                return false;
            }
            const VkDeviceSize curve_bytes =
                static_cast<VkDeviceSize>(pair.curve_lease.count) * sizeof(scene::ssbo::SplineCurveRow);
            const VkDeviceSize section_bytes =
                static_cast<VkDeviceSize>(pair.section_lease.count) * sizeof(scene::ssbo::SplineSectionRow);
            uint64_t curve_addr = 0u;
            uint64_t section_addr = 0u;
            if (!pair.curve_lease.handle.BindBda(cmd, ResourceUsage::Read, 0u,
                                                 curve_bytes, curve_addr)
                || curve_addr == 0u
                || curve_addr != pair.curve_lease.pool->RowGPU(pair.curve_lease.first))
            {
                if (out_reason) *out_reason = "curve-lease-bind-failed";
                return false;
            }
            if (!pair.section_lease.handle.BindBda(cmd, ResourceUsage::Read, 0u,
                                                   section_bytes, section_addr)
                || section_addr == 0u
                || section_addr != pair.section_lease.pool->RowGPU(pair.section_lease.first))
            {
                if (out_reason) *out_reason = "section-lease-bind-failed";
                return false;
            }
        }

        if (!RecordReadUse(cmd, source_.vertex_buffer->GetResourceIdentity(),
                           "SplineBatch:source-vertex", out_reason)
            || !RecordReadUse(cmd, source_.index_buffer->GetResourceIdentity(),
                              "SplineBatch:source-index", out_reason)
            || !RecordReadUse(cmd, pass.mesh_draw_params->GetResourceIdentity(),
                              "SplineBatch:mesh-draw-params", out_reason))
            return false;

        if (!RecordReadUse(cmd, pass.material_instance_rows->GetResourceIdentity(),
                           "SplineBatch:material-instance-rows", out_reason)
            || !RecordReadUse(cmd, pass.material_data->GetResourceIdentity(),
                              "SplineBatch:material-data", out_reason)
            || (pass.material_texture_rows
                && !RecordReadUse(cmd, pass.material_texture_rows->GetResourceIdentity(),
                                  "SplineBatch:material-texture-rows", out_reason)))
            return false;

        if (!RecordReadUse(cmd, pass.program_identity,
                           "SplineBatch:program", out_reason))
            return false;

        auto *command = static_cast<::hgl::mtl::MeshDrawCommand *>(
            MapBuffer(slot.command_buffer, sizeof(::hgl::mtl::MeshDrawCommand)));
        if (!command)
        {
            if (out_reason) *out_reason = "command-buffer-map-failed";
            return false;
        }
        command->geometry_id = source_.geometry_id;
        command->first_instance = pass.first_instance;
        UnmapBuffer(slot.command_buffer);

        auto *task = static_cast<VkDrawMeshTasksIndirectCommandEXT *>(
            MapBuffer(slot.task_buffer, sizeof(VkDrawMeshTasksIndirectCommandEXT)));
        if (!task)
        {
            if (out_reason) *out_reason = "task-buffer-map-failed";
            return false;
        }
        task->groupCountX = group_count_x_;
        task->groupCountY = group_count_y_;
        task->groupCountZ = group_count_z_;
        UnmapBuffer(slot.task_buffer);

        if (!RecordReadUse(cmd, slot.command_buffer->GetResourceIdentity(),
                           "SplineBatch:command-buffer", out_reason)
            || !RecordReadUse(cmd, slot.task_buffer->GetResourceIdentity(),
                              "SplineBatch:task-buffer", out_reason)
            || !RecordReadUse(cmd, draw_count_buffer_->GetResourceIdentity(),
                              "SplineBatch:draw-count", out_reason))
            return false;

        SplineBatchDrawExecutable executable{};
        executable.cmd = cmd;
        executable.pass_index = pass.pass_index;
        executable.frame_slot = pass.frame_slot;
        executable.first_instance = pass.first_instance;
        executable.instance_count = instance_count_;
        executable.group_count_x = group_count_x_;
        executable.group_count_y = group_count_y_;
        executable.group_count_z = group_count_z_;
        executable.geometry_id = source_.geometry_id;
        executable.geometry_generation = source_.geometry_generation;
        executable.topology = source_.topology;
        executable.vertex_layout = source_.vertex_layout;
        executable.material_key = source_.material_key;
        executable.program_key = pass.program.program_key;
        executable.program_identity = pass.program_identity;
        executable.l2w_address = l2w_addr;
        executable.l2w_index_address = l2w_index_addr;
        executable.batch_table_address = batch_addr;
        executable.batch_instance_table_address =
            batch_addr + scene::ssbo::kSplineBatchInstanceTableOffset;
        executable.curve_pool_base_address = curve_pool_base_;
        executable.section_pool_base_address = section_pool_base_;
        executable.material_instance_rows_address = material_rows_addr;
        executable.material_instance_rows_offset =
            static_cast<VkDeviceSize>(pass.material_row_base)
            * sizeof(::hgl::mtl::MaterialInstanceAddresses);
        executable.material_data_address = material_data_addr;
        executable.texture_reference_base_address = pass.texture_reference_base_addr;
        executable.mesh_draw_params = pass.mesh_draw_params;
        executable.material_instance_rows = pass.material_instance_rows;
        executable.material_data = pass.material_data;
        executable.material_texture_rows = pass.material_texture_rows;
        executable.command_buffer = slot.command_buffer;
        executable.task_buffer = slot.task_buffer;
        executable.draw_count_buffer = draw_count_buffer_;
        executable.draw_count = 1u;

        if (!sink.EmitIndirectDraw(executable))
        {
            if (out_reason) *out_reason = "sink-rejected";
            return false;
        }
        if (out_executable)
            *out_executable = executable;
        if (out_reason) *out_reason = "ok";
        return true;
    }

    bool SplineRenderBatchDraw::ReleaseResources(const bool proof_all)
    {
        bool ok = true;
        prepared_ = false;
        leases_.Clear();
        batch_table_ = BufferRangeHandle();
        if (batch_table_pool_.IsReady())
        {
            batch_table_pool_.Collect();
            batch_table_pool_.BeginClose();
            if (!batch_table_pool_.Shutdown(proof_all))
                ok = false;
            else
                batch_table_pool_.Release();
        }
        if (ok && device_)
        {
            if (draw_count_buffer_)
            {
                ForgetCoverage(device_, draw_count_buffer_->GetResourceIdentity());
                BufferLifecycleAccess::Destroy(draw_count_buffer_);
                draw_count_buffer_ = nullptr;
            }
            for (uint32_t i = 0u; i < kSplineBatchDrawPassCount * kSplineBatchDrawFrameSlotCount; ++i)
            {
                SlotBuffers &s = slots_[i];
                if (s.command_buffer)
                {
                    ForgetCoverage(device_, s.command_buffer->GetResourceIdentity());
                    BufferLifecycleAccess::Destroy(s.command_buffer);
                    s.command_buffer = nullptr;
                }
                if (s.task_buffer)
                {
                    ForgetCoverage(device_, s.task_buffer->GetResourceIdentity());
                    BufferLifecycleAccess::Destroy(s.task_buffer);
                    s.task_buffer = nullptr;
                }
            }
        }
        if (ok)
        {
            source_ = SplineBatchDrawSourceContract{};
            instance_count_ = 0u;
            group_count_x_ = 0u;
            group_count_y_ = 0u;
            group_count_z_ = 1u;
            curve_pool_base_ = 0u;
            section_pool_base_ = 0u;
            batch_table_bytes_ = 0u;
            prepared_ = false;
            device_ = nullptr;
        }
        return ok;
    }

    bool SplineRenderBatchDraw::Shutdown(const bool proof_all)
    {
        if (!device_)
            return true;
        prepared_ = false;
        if (!proof_all && !device_->IsQuiesceProven() && !device_->IsDeviceLost())
            return false;
        return ReleaseResources(proof_all);
    }

    bool SplineRenderBatchDraw::CanRelease() const
    {
        if (!device_ || !prepared_)
            return true;
        if (!batch_table_.IsValid()
            || !UseIsConverged(device_, batch_table_.GetResourceIdentity())
            || !UseIsConverged(device_, batch_table_.GetPhysicalIdentity()))
            return false;
        if (!draw_count_buffer_
            || !UseIsConverged(device_, draw_count_buffer_->GetResourceIdentity()))
            return false;
        for (uint32_t i = 0u; i < kSplineBatchDrawPassCount * kSplineBatchDrawFrameSlotCount; ++i)
        {
            const SlotBuffers &s = slots_[i];
            if (s.command_buffer
                && !UseIsConverged(device_, s.command_buffer->GetResourceIdentity()))
                return false;
            if (s.task_buffer
                && !UseIsConverged(device_, s.task_buffer->GetResourceIdentity()))
                return false;
        }
        return true;
    }
}
