#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include<hgl/ecs/components/SplineMeshComponent.h>
#include<hgl/ecs/components/InstancedSplineMeshComponent.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MeshShaderLimits.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/shader/contract/GpuCullContract.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/math/Vector.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/type/String.h>
#include<glm/glm.hpp>
#include<cmath>
#include<limits>

using namespace hgl::scene;
using namespace hgl::mtl;
using namespace hgl::vulkan;

namespace hgl::ecs
{
    namespace
    {
        void *MapBuffer(Buffer *buffer, const VkDeviceSize size)
        {
            if (!buffer || !buffer->GetGPUBuffer())
                return nullptr;
            return buffer->GetGPUBuffer()->Map(0u, size);
        }

        void UnmapBuffer(Buffer *buffer)
        {
            if (buffer && buffer->GetGPUBuffer())
                buffer->GetGPUBuffer()->Unmap();
        }

        bool DeclareFullCoverage(Device *device, const ResourceIdentity &identity)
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

        SplineBatchDrawPassProgram MakeSplinePassProgram(
            const ShaderProgram *program)
        {
            SplineBatchDrawPassProgram out{};
            uint64_t digest = 0u;
            if (program)
            {
                const hgl::mtl::ShaderProgramKey &key = program->GetProgramKey();
                digest = key.GetDigest();
                out.has_task_shader = key.has_task_stage;
            }
            out.program_key = static_cast<uint32_t>(digest)
                            ^ static_cast<uint32_t>(digest >> 32);
            if (out.program_key == 0u)
                out.program_key = 0xFFFFFFFFu;
            out.mesh_workgroup_size[0] = hgl::mtl::kMeshVertexPassthroughMaxInvocations;
            out.mesh_workgroup_size[1] = 1u;
            out.mesh_workgroup_size[2] = 1u;
            if (out.has_task_shader)
            {
                out.task_workgroup_size[0] = 1u;
                out.task_workgroup_size[1] = 1u;
                out.task_workgroup_size[2] = 1u;
            }
            return out;
        }

        void SetComponentPublished(Entity *entity, const uint64_t revision)
        {
            if (!entity)
                return;
            if (auto *single = entity->GetComponent<SplineMeshComponent>())
                single->published_revision = revision;
            if (auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                instanced->published_revision = revision;
        }

        void FillAABBForLocalBounds(const SplineLocalCacheSnapshot &local,
                                    const bool has_host,
                                    const glm::mat4 &host,
                                    hgl::mtl::GeometryAABB &out_aabb)
        {
            out_aabb = {};
            if (!local.has_bounds)
            {
                out_aabb.center[3] = GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;
                return;
            }
            glm::vec3 bmin(local.bounds_min.x, local.bounds_min.y, local.bounds_min.z);
            glm::vec3 bmax(local.bounds_max.x, local.bounds_max.y, local.bounds_max.z);
            glm::vec3 tmin = bmin;
            glm::vec3 tmax = bmax;
            if (has_host)
            {
                tmin = glm::vec3(std::numeric_limits<float>::infinity());
                tmax = glm::vec3(-std::numeric_limits<float>::infinity());
                for (uint32_t corner = 0u; corner < 8u; ++corner)
                {
                    const glm::vec3 p((corner & 1u) ? bmax.x : bmin.x,
                                      (corner & 2u) ? bmax.y : bmin.y,
                                      (corner & 4u) ? bmax.z : bmin.z);
                    const glm::vec3 q = glm::vec3(host * glm::vec4(p, 1.0f));
                    if (q.x < tmin.x) tmin.x = q.x;
                    if (q.y < tmin.y) tmin.y = q.y;
                    if (q.z < tmin.z) tmin.z = q.z;
                    if (q.x > tmax.x) tmax.x = q.x;
                    if (q.y > tmax.y) tmax.y = q.y;
                    if (q.z > tmax.z) tmax.z = q.z;
                }
            }
            const glm::vec3 center = (tmin + tmax) * 0.5f;
            const glm::vec3 extent = (tmax - tmin) * 0.5f;
            out_aabb.center[0] = center.x;
            out_aabb.center[1] = center.y;
            out_aabb.center[2] = center.z;
            out_aabb.center[3] = std::sqrt(extent.x * extent.x + extent.y * extent.y + extent.z * extent.z);
            out_aabb.extents[0] = extent.x;
            out_aabb.extents[1] = extent.y;
            out_aabb.extents[2] = extent.z;
        }

        struct ProductionDrawSink final : SplineBatchDrawSink
        {
            Device *device = nullptr;
            GraphicsContext *graphics = nullptr;
            GlobalSSBOBufferRegistry *row_pool = nullptr;
            MaterialRuntimePipelineTable *pipeline_table = nullptr;
            RenderPassManager *pass_manager = nullptr;
            RenderPass *active_pass = nullptr;
            EntityID entity_id{};
            PreparedPrimitiveRenderSnapshot *snapshot = nullptr;
            PreparedPrimitiveRenderSnapshot *geometry_snapshot = nullptr;
            SplineMeshRenderPipeline::PublishedInstance *instance = nullptr;
            uint64_t addr_global = 0u;
            uint64_t addr_world = 0u;
            uint32_t active_cam_row = 0u;
            uint64_t texture_reference_base_addr = 0u;

            bool EmitIndirectDraw(const SplineBatchDrawExecutable &executable) override
            {
                if (!device || !graphics || !row_pool || !pipeline_table || !pass_manager
                    || !active_pass || !snapshot || !geometry_snapshot || !instance
                    || instance->row_id == 0u
                    || !executable.cmd || !executable.command_buffer || !executable.task_buffer
                    || !executable.draw_count_buffer)
                    return false;

                scene::PrimitiveAsset const *asset = snapshot->primitive_asset.Get();
                scene::Geometry *geometry = asset ? asset->GetGeometry() : nullptr;
                if (!geometry)
                    return false;

                MaterialRuntimePipelineTable::PipelineBorrow pipeline_borrow =
                    pipeline_table->Borrow(entity_id, active_pass, pass_manager);
                ShaderProgram *material = pipeline_table->GetProgram(entity_id, active_pass);
                Pipeline *pipeline = pipeline_borrow.Get();
                if (!pipeline || !material || !pipeline_borrow.GetHandle().IsValid())
                    return false;
                if (!detail::RecordPipelineReadUse(executable.cmd, pipeline_borrow.GetHandle(),
                                                   "spline-mesh-pipeline"))
                    return false;
                if (!detail::RecordGeometryReadUses(executable.cmd, geometry))
                    return false;

                hgl::mtl::MeshDrawParams row = geometry_snapshot->mesh_draw_params;
                row.addr_instance_transforms = executable.batch_table_address;
                if (instance->written_spline_addr != executable.batch_table_address)
                {
                    if (!row_pool->Write(instance->row_id, row))
                        return false;
                    instance->row_params = row;
                    instance->written_spline_addr = executable.batch_table_address;
                }

                auto *command = static_cast<hgl::mtl::MeshDrawCommand *>(
                    MapBuffer(executable.command_buffer, sizeof(hgl::mtl::MeshDrawCommand)));
                if (!command)
                    return false;
                command->geometry_id = instance->row_id;
                command->first_instance = executable.first_instance;
                UnmapBuffer(executable.command_buffer);

                executable.cmd->BindPipeline(pipeline);
                executable.cmd->ApplyPipelineState(
                    pipeline_table->GetConfig(entity_id, active_pass));
                graphics->BindGlobalDescriptorSets(executable.cmd, material->GetPipelineLayout());

                const uint64_t command_address = device->GetBufferDeviceAddressAligned16(
                    executable.command_buffer->GetGPUBuffer()->GetVkDeviceBuffer());
                if (command_address == 0u)
                    return false;

                hgl::mtl::RootAddresses ra{};
                ra.addr_global_addresses = addr_global;
                ra.addr_world_addresses = addr_world;
                ra.addr_batch_mesh_draw_params = command_address;
                ra.addr_l2w = executable.l2w_address;
                ra.addr_l2w_index = executable.l2w_index_address;
                ra.addr_mtl_data_addrs = executable.material_instance_rows_address
                                       + executable.material_instance_rows_offset;
                ra.addr_texture_references = texture_reference_base_addr;
                ra.camera_row = active_cam_row;
                ra.draw_pass_flags = static_cast<uint32_t>(
                    hgl::shader::contract::DrawPassFlag::EnableMeshletHiz);
                ra.reference_camera_row = active_cam_row;
                executable.cmd->PushConstants(material->GetPipelineLayout(), &ra, sizeof(ra));

                executable.cmd->DrawMeshTasksIndirectCount(
                    executable.task_buffer->GetGPUBuffer()->GetVkDeviceBuffer(), 0u,
                    executable.draw_count_buffer->GetGPUBuffer()->GetVkDeviceBuffer(), 0u,
                    executable.draw_count);
                return true;
            }
        };
    }

    const AnsiString SplineMeshRenderPipeline::kName{ "SplineMesh" };

    SplineMeshRenderPipeline::SplineMeshRenderPipeline(ECSContext *context)
        : context_(context)
    {
    }

    SplineMeshRenderPipeline::~SplineMeshRenderPipeline()
    {
        Shutdown();
        if (shutdown_deferred_)
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] destructor: GPU completion not proven; resources retained");
    }

    SplineMeshRenderPipeline::SourceMesh *SplineMeshRenderPipeline::FindSource(const uint32_t id) const
    {
        if (id == 0u)
            return nullptr;
        for (int i = 0; i < sources_.GetCount(); ++i)
        {
            SourceMesh *source = sources_[i];
            if (source && source->id == id)
                return source;
        }
        return nullptr;
    }

    SplineMeshRenderPipeline::Record *SplineMeshRenderPipeline::FindRecord(const EntityID entity) const
    {
        for (int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if (record && record->active && record->component_entity == entity)
                return record;
        }
        return nullptr;
    }

    bool SplineMeshRenderPipeline::GetComponentRecordStats(const EntityID entity, SplineMeshRecordStats &out) const
    {
        const Record *record = nullptr;
        for (int i = 0; i < records_.GetCount(); ++i)
        {
            const Record *candidate = records_[i];
            if (candidate && candidate->active && candidate->component_entity == entity)
            {
                record = candidate;
                break;
            }
        }
        if (!record)
            return false;
        out = SplineMeshRecordStats{};
        out.exists = true;
        out.active = record->active;
        out.instanced = record->instanced;
        out.drawable = record->current != nullptr && record->current->version && record->drawable;
        out.dirty = record->dirty;
        out.instance_count = record->instance_count;
        out.section_count = record->current ? record->current->section_count : record->section_count;
        out.revision = record->revision;
        out.published_revision = record->published_revision;
        for (int i = 0; i < retired_.GetCount(); ++i)
            if (retired_[i] && retired_[i]->owner_record_id == record->id)
                ++out.retirement_pending;
        return true;
    }

    void SplineMeshRenderPipeline::GetPipelineStats(SplineMeshPipelineStats &out) const
    {
        out = SplineMeshPipelineStats{};
        out.source_meshes = static_cast<uint32_t>(sources_.GetCount());
        out.record_count = static_cast<uint32_t>(records_.GetCount());
        out.pending_retirement = static_cast<uint32_t>(retired_.GetCount());
        out.owned_rows = static_cast<uint32_t>(owned_rows_.GetCount());
        out.free_rows = static_cast<uint32_t>(free_rows_.GetCount());
        out.range_stats = transform_index_pool_.GetStats();
        for (int i = 0; i < records_.GetCount(); ++i)
        {
            const Record *r = records_[i];
            if (!r)
                continue;
            if (r->active)
                ++out.active_records;
            if (r->current && r->current->version)
                ++out.live_versions;
        }
    }

    uint32_t SplineMeshRenderPipeline::GetComponentRecordId(const EntityID entity) const
    {
        const Record *record = FindRecord(entity);
        return record ? record->id : 0u;
    }

    SplineCurveResidency *SplineMeshRenderPipeline::GetCurveResidency()
    {
        if (candidate_world_.IsReady())
            return candidate_world_.GetResidency();
        if (!context_)
            return nullptr;
        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        Device *device = context_->Environment().GetGPUDevice();
        if (!device && gc)
            device = gc->GetDevice();
        if (!gc || !device)
            return nullptr;
        GlobalSSBOBufferRegistry *registry = gc->GetGlobalSSBOBufferRegistry();
        if (!registry)
            return nullptr;
        if (!candidate_world_.Init(device,
                                   gc->GetSharedRangeLeaseManager(),
                                   registry->GetRangePool(GlobalSSBOType::SplineCurvePool),
                                   registry->GetRangePool(GlobalSSBOType::SplineSectionPool)))
            return nullptr;
        return candidate_world_.GetResidency();
    }

    bool SplineMeshRenderPipeline::Initialize()
    {
        if (initialized_)
            return true;
        if (!context_ || !GetCurveResidency())
            return false;
        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        Device *device = context_->Environment().GetGPUDevice();
        if (!device && gc)
            device = gc->GetDevice();
        if (!gc || !device)
            return false;
        device_ = device;

        BufferRangePoolConfig index_cfg;
        index_cfg.initial_block_bytes = 64ull * 1024ull;
        index_cfg.max_total_bytes = 4ull * 1024ull * 1024ull;
        index_cfg.max_ranges = 4096u;
        index_cfg.alignment = 16u;
        if (!transform_index_pool_.Init(device_, index_cfg, "ECS:SplineMesh:TransformIndexPool"))
        {
            Shutdown();
            return false;
        }

        const VkDeviceSize instance_rows_bytes =
            sizeof(hgl::mtl::MaterialInstanceAddresses) * static_cast<VkDeviceSize>(kMaxMaterialInstanceRows);
        material_instance_rows_ = device_->CreateSSBO(
            "ECS:SplineMesh:MaterialInstanceAddresses", instance_rows_bytes, nullptr,
            BufferAllocPolicy::CPUVisible, SharingMode::Exclusive, BufferUpdateClass::Default);
        if (!material_instance_rows_
            || !DeclareFullCoverage(device_, material_instance_rows_->GetResourceIdentity()))
        {
            Shutdown();
            return false;
        }
        auto *rows = static_cast<hgl::mtl::MaterialInstanceAddresses *>(
            MapBuffer(material_instance_rows_, instance_rows_bytes));
        if (!rows)
        {
            Shutdown();
            return false;
        }
        for (uint32_t i = 0u; i < kMaxMaterialInstanceRows; ++i)
        {
            rows[i] = hgl::mtl::MaterialInstanceAddresses{};
            rows[i].payload_index = 0u;
            rows[i].texture_reference_index = 0u;
            rows[i].shadow_bias_multiplier = 1.0f;
        }
        UnmapBuffer(material_instance_rows_);
        initialized_ = true;
        return true;
    }

    bool SplineMeshRenderPipeline::AcquireMaterialInstanceRows(const uint32_t row_count, uint32_t &out_base_row)
    {
        out_base_row = UINT32_MAX;
        if (row_count == 0u || row_count > kMaxMaterialInstanceRows)
            return false;
        const uint32_t last_base = kMaxMaterialInstanceRows - row_count;
        for (uint32_t base = 0u; base <= last_base; ++base)
        {
            bool available = true;
            for (uint32_t i = 0u; i < row_count; ++i)
                if (material_instance_rows_in_use_[base + i])
                {
                    available = false;
                    break;
                }
            if (!available)
                continue;
            for (uint32_t i = 0u; i < row_count; ++i)
                material_instance_rows_in_use_[base + i] = true;
            out_base_row = base;
            return true;
        }
        return false;
    }

    void SplineMeshRenderPipeline::ReturnMaterialInstanceRows(const uint32_t base_row, const uint32_t row_count)
    {
        if (base_row == UINT32_MAX || row_count == 0u
            || base_row > kMaxMaterialInstanceRows
            || row_count > kMaxMaterialInstanceRows - base_row)
            return;
        for (uint32_t i = 0u; i < row_count; ++i)
            material_instance_rows_in_use_[base_row + i] = false;
    }

    bool SplineMeshRenderPipeline::AcquireRow(uint32_t &out_row_id)
    {
        out_row_id = 0u;
        if (!free_rows_.IsEmpty())
        {
            const int last = free_rows_.GetCount() - 1;
            out_row_id = free_rows_[last];
            free_rows_.Delete(last);
            if (out_row_id != 0u)
                return true;
        }
        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!pool)
            return false;
        hgl::mtl::MeshDrawParams empty{};
        const uint32_t id = pool->Acquire(empty);
        if (id == 0u)
            return false;
        owned_rows_.Add(id);
        out_row_id = id;
        return true;
    }

    void SplineMeshRenderPipeline::ReturnRowToFreeList(const uint32_t row_id)
    {
        if (row_id == 0u)
            return;
        for (int i = 0; i < free_rows_.GetCount(); ++i)
            if (free_rows_[i] == row_id)
                return;
        free_rows_.Add(row_id);
    }

    bool SplineMeshRenderPipeline::EnsureSourceSnapshot(
        SourceMesh &source, RenderPass *forward_render_pass)
    {
        if (source.snapshot.valid)
            return true;
        RenderCollectSystem *collect = context_ ? context_->GetSystem<RenderCollectSystem>().get() : nullptr;
        if (!collect || !forward_render_pass)
            return false;
        const OrientationMode orientation = source.instanced
            ? OrientationMode::SplineInstanced : OrientationMode::SplineMesh;
        return collect->PreparePrimitiveSnapshot(source.entity_id, &orientation,
                                                 forward_render_pass, nullptr, source.snapshot)
            && source.snapshot.valid;
    }

    bool SplineMeshRenderPipeline::EnsureSourceSnapshotPass(
        SourceMesh &source, const bool shadow_pass, RenderPass *render_pass)
    {
        if (!source.snapshot.valid || !render_pass)
            return false;
        RenderCollectSystem *collect = context_ ? context_->GetSystem<RenderCollectSystem>().get() : nullptr;
        if (!collect)
            return false;
        const OrientationMode orientation = source.instanced
            ? OrientationMode::SplineInstanced : OrientationMode::SplineMesh;
        return collect->EnsurePrimitiveSnapshotPass(source.snapshot, &orientation, shadow_pass, render_pass);
    }

    void SplineMeshRenderPipeline::ReleaseSourceSnapshot(SourceMesh &source)
    {
        if (context_)
            if (RenderCollectSystem *collect = context_->GetSystem<RenderCollectSystem>().get())
                collect->ReleasePrimitiveSnapshot(source.snapshot);
        source.snapshot = PreparedPrimitiveRenderSnapshot{};
    }

    void SplineMeshRenderPipeline::ScheduleInstanceRetirement(PublishedInstance *instance)
    {
        if (!instance)
            return;
        if (!instance->retire_requested)
        {
            instance->retire_requested = true;
            retired_.Add(instance);
        }
    }

    void SplineMeshRenderPipeline::PumpRetiredInstances()
    {
        if (!device_)
            return;
        const bool proof_all = device_->IsQuiesceProven() || device_->IsDeviceLost();
        for (int i = retired_.GetCount() - 1; i >= 0; --i)
        {
            PublishedInstance *inst = retired_[i];
            if (!inst)
            {
                retired_.DeleteSwap(i);
                continue;
            }
            if (!proof_all && (!inst->version || !inst->version->draw.CanRelease()))
                continue;
            if (inst->version && !inst->version->Shutdown(true))
                continue;
            retired_.DeleteSwap(i);
            ReturnRowToFreeList(inst->row_id);
            ReturnMaterialInstanceRows(inst->material_row_base, inst->material_row_count);
            instances_.DeleteOwnedElementByPointer(inst);
            ReapRetiredRecords();
        }
        if (transform_index_pool_.IsReady())
            transform_index_pool_.Collect();
        if (candidate_world_.GetResidency())
            candidate_world_.GetResidency()->PruneExpired();
    }

    void SplineMeshRenderPipeline::ReapRetiredRecords()
    {
        for (int i = records_.GetCount() - 1; i >= 0; --i)
        {
            Record *record = records_[i];
            if (!record || record->active || record->current)
                continue;
            records_.DeleteOwnedElementAtPosition(i);
        }
        for (int i = sources_.GetCount() - 1; i >= 0; --i)
        {
            SourceMesh *source = sources_[i];
            if (!source)
                continue;
            bool referenced = false;
            for (int ri = 0; ri < records_.GetCount(); ++ri)
            {
                const Record *record = records_[ri];
                if (record && record->source_id == source->id)
                {
                    referenced = true;
                    break;
                }
            }
            if (referenced)
                continue;
            ReleaseSourceSnapshot(*source);
            sources_.DeleteOwnedElementAtPosition(i);
        }
    }

    void SplineMeshRenderPipeline::RevokeRecord(Record &record)
    {
        if (record.current)
        {
            hgl::SharedPtr<SplineCandidateVersion> old_version;
            const char *reason = nullptr;
            if (candidate_world_.Revoke(record.component_entity, record.mount_generation,
                                        old_version, &reason))
            {
                ScheduleInstanceRetirement(record.current);
                record.current = nullptr;
            }
        }
        record.drawable = false;
        record.published_revision = 0u;
        Entity *entity = context_ ? context_->GetEntity(record.component_entity) : nullptr;
        SetComponentPublished(entity, 0u);
    }

    void SplineMeshRenderPipeline::DeactivateComponentRecord(Record &record)
    {
        RevokeRecord(record);
        record.active = false;
        record.dirty = false;
        record.last_sync_ok = true;
    }

    void SplineMeshRenderPipeline::SyncComponents()
    {
        if (!context_)
            return;
        SplineMeshBakeSystem *bake = context_->GetSystem<SplineMeshBakeSystem>().get();
        if (!bake)
            return;

        for (int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if (!record || !record->active)
                continue;
            Entity *entity = context_->GetEntity(record->component_entity);
            const SplineLocalCacheSnapshot *local = nullptr;
            if (entity)
            {
                if (entity->HasComponent<SplineMeshComponent>())
                    local = bake->GetLocalSnapshot(record->component_entity);
                else if (entity->HasComponent<InstancedSplineMeshComponent>())
                    local = bake->GetInstancedLocalSnapshot(record->component_entity);
            }
            if (!entity || !local || !local->valid || !local->drawable || local->bindings.IsEmpty())
                DeactivateComponentRecord(*record);
        }

        const auto attach = [this](Entity *entity, const SplineLocalCacheSnapshot &local, const bool instanced)
        {
            if (!entity || !local.valid || !local.drawable || local.bindings.IsEmpty()
                || local.instance_count == 0u)
                return;
            const EntityID entity_id = entity->GetEntityID();
            SourceMesh *source = nullptr;
            for (int i = 0; i < sources_.GetCount(); ++i)
            {
                SourceMesh *candidate = sources_[i];
                if (candidate && candidate->entity_id == entity_id && candidate->instanced == instanced)
                {
                    source = candidate;
                    break;
                }
            }
            if (!source)
            {
                source = sources_.Create();
                if (!source)
                    return;
                source->id = next_id_++;
                source->entity_id = entity_id;
                source->instanced = instanced;
            }
            hgl::PrimitiveHandle current_handle;
            uint64_t mount_generation = 0u;
            if (const auto *single = entity->GetComponent<SplineMeshComponent>())
            {
                current_handle = single->primitive_handle;
                mount_generation = single->mount_generation;
            }
            else if (const auto *instance = entity->GetComponent<InstancedSplineMeshComponent>())
            {
                current_handle = instance->primitive_handle;
                mount_generation = instance->mount_generation;
            }
            if (!(source->source_handle == current_handle))
            {
                ReleaseSourceSnapshot(*source);
                source->source_handle = current_handle;
            }

            Record *record = nullptr;
            for (int i = 0; i < records_.GetCount(); ++i)
            {
                Record *candidate = records_[i];
                if (candidate && candidate->active
                    && candidate->component_entity == entity_id
                    && candidate->instanced == instanced)
                {
                    record = candidate;
                    break;
                }
            }
            if (!record)
            {
                record = records_.Create();
                if (!record)
                    return;
                record->id = next_id_++;
                record->name = instanced ? AnsiString("InstancedSplineMesh") : AnsiString("SplineMesh");
                record->component_entity = entity_id;
                record->instanced = instanced;
                record->active = true;
            }
            if (record->current && !record->dirty && record->synced_serial == local.serial
                && record->mount_generation == mount_generation)
                return;
            record->source_id = source->id;
            record->instanced = instanced;
            record->mount_generation = mount_generation != 0u ? mount_generation : 1u;
            record->instance_count = local.instance_count;
            record->section_count = local.section_count;
            record->revision = local.cpu_revision != 0u ? local.cpu_revision : 1u;
            record->synced_serial = local.serial;
            record->dirty = true;
        };

        ValueArray<SplineMeshComponent *> singles;
        context_->GetComponents<SplineMeshComponent>(singles);
        for (int i = 0; i < singles.GetCount(); ++i)
        {
            SplineMeshComponent *component = singles[i];
            if (!component || !component->GetOwner())
                continue;
            const SplineLocalCacheSnapshot *local = bake->GetLocalSnapshot(component->GetOwnerID());
            if (local)
                attach(component->GetOwner(), *local, false);
        }
        ValueArray<InstancedSplineMeshComponent *> instanceds;
        context_->GetComponents<InstancedSplineMeshComponent>(instanceds);
        for (int i = 0; i < instanceds.GetCount(); ++i)
        {
            InstancedSplineMeshComponent *component = instanceds[i];
            if (!component || !component->GetOwner())
                continue;
            const SplineLocalCacheSnapshot *local = bake->GetInstancedLocalSnapshot(component->GetOwnerID());
            if (local)
                attach(component->GetOwner(), *local, true);
        }
        ReapRetiredRecords();
    }

    bool SplineMeshRenderPipeline::PublishRecord(Record &record, SourceMesh &source,
                                                  const SplineLocalCacheSnapshot &local)
    {
        if (!initialized_ || !source.snapshot.valid || local.bindings.IsEmpty())
            return false;
        const SplineInstanceBinding &first = local.bindings[0];
        if (!first.mapping.valid || !first.curve)
            return false;
        scene::PrimitiveAsset const *asset = source.snapshot.primitive_asset.Get();
        scene::Geometry *geometry = asset ? asset->GetGeometry() : nullptr;
        if (!geometry)
            return false;
        const VertexAttribBuffer *position_buffer = geometry->GetVertexAttribBuffer(VertexSemantic::Position);
        if (!position_buffer)
            position_buffer = geometry->GetVertexAttribBuffer(0);
        const IndexBuffer *index_buffer = geometry->GetIBO();
        if (!position_buffer || !index_buffer)
            return false;

        const uint32_t instance_count = local.instance_count;
        if (instance_count == 0u || instance_count > kMaxMaterialInstanceRows)
            return false;

        uint32_t row_id = 0u;
        if (!AcquireRow(row_id))
            return false;
        hgl::mtl::MeshDrawParams row = source.snapshot.mesh_draw_params;
        row.addr_instance_transforms = 0u;
        GlobalSSBOBufferRegistry *row_pool = context_->Environment().GetGraphicsContext()->GetGlobalSSBOBufferRegistry();
        if (!row_pool || !row_pool->Write(row_id, row))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }
        bool host_valid = false;
        glm::mat4 host_matrix(1.0f);
        const TransformAccessor ta = context_->Spatial().GetTransformByEntity(record.component_entity);
        if (ta.IsValid())
        {
            host_matrix = ta.GetWorldMatrix();
            host_valid = ValidateSplineInstanceTransform(host_matrix);
        }
        hgl::mtl::GeometryAABB aabb{};
        FillAABBForLocalBounds(local, host_valid, host_matrix, aabb);
        if (!row_pool->WriteGeometryAABB(row_id, aabb))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }

        uint32_t material_base = UINT32_MAX;
        if (!AcquireMaterialInstanceRows(instance_count, material_base))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }
        const VkDeviceSize material_row_bytes = sizeof(hgl::mtl::MaterialInstanceAddresses);
        auto *material_addresses = static_cast<hgl::mtl::MaterialInstanceAddresses *>(
            MapBuffer(material_instance_rows_,
                      static_cast<VkDeviceSize>(material_base) * material_row_bytes
                          + static_cast<VkDeviceSize>(instance_count) * material_row_bytes));
        if (!material_addresses)
        {
            ReturnMaterialInstanceRows(material_base, instance_count);
            ReturnRowToFreeList(row_id);
            return false;
        }
        material_addresses += material_base;
        const MaterialRuntimeRow &runtime_row = source.snapshot.material_runtime_row;
        for (uint32_t i = 0u; i < instance_count; ++i)
        {
            material_addresses[i].payload_index = runtime_row.data_index_row;
            material_addresses[i].texture_reference_index =
                runtime_row.material_texture_configuration.IsValid()
                    ? runtime_row.material_texture_configuration.row_index : 0u;
            material_addresses[i].shadow_bias_multiplier = 1.0f;
        }
        UnmapBuffer(material_instance_rows_);

        SplineBatchDrawSourceContract contract{};
        contract.geometry_id = source.snapshot.geometry_id;
        contract.geometry_generation = geometry->GetPublishedGeometryID() != 0u
            ? geometry->GetPublishedGeometryID() : source.snapshot.geometry_id;
        contract.vertex_buffer = position_buffer;
        contract.index_buffer = index_buffer;
        contract.vertex_count = static_cast<uint32_t>(geometry->GetVertexCount());
        contract.vertex_stride = position_buffer->GetStride();
        contract.index_first = geometry->GetFirstIndex();
        contract.index_count = source.snapshot.mesh_draw_params.index_count != 0u
            ? source.snapshot.mesh_draw_params.index_count : geometry->GetIndexCount();
        // Spline bake output is always an indexed triangle list; layout/material
        // keys are stable identities compared per pass, not reflected values.
        contract.topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        contract.vertex_layout = 1u;
        contract.material_key = runtime_row.data_index_row != 0u ? runtime_row.data_index_row : 1u;
        contract.forward_axis = first.mapping.forward_axis;
        contract.range_start = first.mapping.range_start;
        contract.range_end = first.mapping.range_end;
        contract.bounds_min = first.mapping.source_bounds_min;
        contract.bounds_max = first.mapping.source_bounds_max;
        ShaderProgram *forward_program = nullptr;
        if (GraphicsContext *gc = context_->Environment().GetGraphicsContext())
        {
            if (IRenderTarget *target = context_->Environment().GetRenderTarget())
            {
                forward_program = context_->RenderData().GetMaterialRuntimePipelineTable()
                    .GetProgram(record.component_entity, target->GetRenderPass());
            }
        }
        for (uint32_t p = 0u; p < kSplineBatchDrawPassCount; ++p)
            contract.passes[p] = MakeSplinePassProgram(forward_program);

        hgl::SharedPtr<SplineCandidateVersion> new_version;
        hgl::SharedPtr<SplineCandidateVersion> old_version;
        const char *reason = nullptr;
        if (!candidate_world_.Publish(record.component_entity, record.mount_generation,
                                      record.revision, local, contract,
                                      new_version, &old_version, &reason)
            || !new_version)
        {
            ReturnMaterialInstanceRows(material_base, instance_count);
            ReturnRowToFreeList(row_id);
            record.last_sync_ok = false;
            record.dirty = true;
            return false;
        }

        PublishedInstance *inst = instances_.Create();
        if (!inst)
        {
            hgl::SharedPtr<SplineCandidateVersion> rolled_back;
            candidate_world_.Revoke(record.component_entity, record.mount_generation, rolled_back, nullptr);
            if (rolled_back)
                rolled_back->Shutdown(true);
            ReturnMaterialInstanceRows(material_base, instance_count);
            ReturnRowToFreeList(row_id);
            record.last_sync_ok = false;
            record.dirty = true;
            return false;
        }
        inst->version = new_version;
        inst->row_id = row_id;
        inst->material_row_base = material_base;
        inst->material_row_count = instance_count;
        inst->section_count = local.section_count;
        inst->instance_count = instance_count;
        inst->revision = record.revision;
        inst->owner_record_id = record.id;
        inst->row_params = row;
        inst->source_contract = contract;
        inst->written_spline_addr = 0u;
        inst->retire_requested = false;

        if (record.current)
            ScheduleInstanceRetirement(record.current);
        record.current = inst;
        record.drawable = true;
        record.dirty = false;
        record.last_sync_ok = true;
        record.published_revision = record.revision;
        record.section_count = local.section_count;
        record.instance_count = instance_count;
        Entity *entity = context_->GetEntity(record.component_entity);
        SetComponentPublished(entity, record.revision);
        if (entity)
        {
            if (auto *single = entity->GetComponent<SplineMeshComponent>())
                if (single->status_reason == SplineMeshStatusReason::UnsupportedTransform)
                    single->status_reason = SplineMeshStatusReason::None;
            if (auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                if (instanced->status_reason == SplineMeshStatusReason::UnsupportedTransform)
                    instanced->status_reason = SplineMeshStatusReason::None;
        }
        return true;
    }

    bool SplineMeshRenderPipeline::PrepareFrame()
    {
        if (!context_)
            return false;
        const uint32_t frame = context_->Runner().FrameCache().frame_serial;
        if (prepared_frame_ == frame)
            return true;
        prepared_frame_ = frame;
        PumpRetiredInstances();
        return true;
    }

    void SplineMeshRenderPipeline::RunBuild()
    {
        if (!context_ || !PrepareFrame())
            return;
        SyncComponents();
        bool any_dirty = false;
        for (int i = 0; i < records_.GetCount(); ++i)
        {
            Record *r = records_[i];
            if (r && r->active && r->dirty)
            {
                any_dirty = true;
                break;
            }
        }
        if (!any_dirty)
            return;
        if (!initialized_ && !Initialize())
        {
            for (int i = 0; i < records_.GetCount(); ++i)
                if (records_[i] && records_[i]->active && records_[i]->dirty)
                    records_[i]->last_sync_ok = false;
            return;
        }
        SplineMeshBakeSystem *bake = context_->GetSystem<SplineMeshBakeSystem>().get();
        RenderPass *forward_pass = nullptr;
        if (IRenderTarget *target = context_->Environment().GetRenderTarget())
            forward_pass = target->GetRenderPass();
        for (int i = 0; i < records_.GetCount(); ++i)
        {
            Record *r = records_[i];
            if (!r || !r->active || !r->dirty)
                continue;
            SourceMesh *source = FindSource(r->source_id);
            if (!source || !EnsureSourceSnapshot(*source, forward_pass))
                continue;
            const SplineLocalCacheSnapshot *local = nullptr;
            if (bake)
            {
                local = r->instanced ? bake->GetInstancedLocalSnapshot(r->component_entity)
                                     : bake->GetLocalSnapshot(r->component_entity);
            }
            if (!local || !local->valid || !local->drawable)
                continue;
            PublishRecord(*r, *source, *local);
        }
    }

    void SplineMeshRenderPipeline::Render(RenderCmdBuffer *cmd)
    {
        if (!cmd || !context_ || !initialized_)
            return;
        RenderPass *active_pass = nullptr;
        if (IRenderTarget *target = context_->Environment().GetRenderTarget())
            active_pass = target->GetRenderPass();
        if (!active_pass)
            return;
        if (context_->Runner().PassScope().IsCardShadowLayerPass())
            return;
        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if (!gc)
            return;
        GlobalSSBOBufferRegistry *row_pool = gc->GetGlobalSSBOBufferRegistry();
        RenderPassManager *pass_manager = gc->GetRenderPassManager();
        if (!row_pool || !pass_manager)
            return;
        Buffer *mesh_draw_params_buffer = row_pool->GetMeshDrawParamsBuffer();
        if (!mesh_draw_params_buffer)
            return;
        MaterialRuntimePipelineTable &pipeline_table =
            context_->RenderData().GetMaterialRuntimePipelineTable();
        const uint64_t addr_global = gc->GetGlobalAddressesAddress();
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress();
        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        const bool shadow_pass = context_->Runner().PassScope().IsShadowPass()
            || context_->Runner().PassScope().IsShadowMapPass();
        const uint32_t pass_index = shadow_pass ? kSplineBatchDrawPassShadow : kSplineBatchDrawPassColor;
        const uint32_t frame_slot = context_->Runner().FrameCache().frame_serial & 1u;

        for (int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if (!record || !record->active || !record->current || !record->current->version
                || !record->drawable || !record->current->version->draw.IsPrepared())
                continue;
            if (!context_->Spatial().IsEntityVisible(record->component_entity))
                continue;
            Entity *entity = context_->GetEntity(record->component_entity);
            if (!entity)
                continue;
            bool enabled = false;
            if (auto *single = entity->GetComponent<SplineMeshComponent>())
                enabled = single->enabled;
            else if (auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                enabled = instanced->enabled;
            if (!enabled)
                continue;

            const TransformAccessor ta = context_->Spatial().GetTransformByEntity(record->component_entity);
            if (ta.IsValid() && !ValidateSplineInstanceTransform(ta.GetWorldMatrix()))
            {
                if (auto *single = entity->GetComponent<SplineMeshComponent>())
                    single->status_reason = SplineMeshStatusReason::UnsupportedTransform;
                else if (auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                    instanced->status_reason = SplineMeshStatusReason::UnsupportedTransform;
                continue;
            }

            SourceMesh *source = FindSource(record->source_id);
            if (!source || !EnsureSourceSnapshotPass(*source, shadow_pass, active_pass))
                continue;
            scene::PrimitiveAsset const *primitive_asset = source->snapshot.primitive_asset.Get();
            scene::Geometry *geometry = primitive_asset ? primitive_asset->GetGeometry() : nullptr;
            if (!geometry)
                continue;

            PublishedInstance *instance = record->current;
            SplineBatchDrawSourceContract const &contract = instance->source_contract;
            MaterialRuntimePipelineTable::PipelineBorrow pass_borrow =
                pipeline_table.Borrow(record->component_entity, active_pass, pass_manager);
            ShaderProgram *material_program =
                pipeline_table.GetProgram(record->component_entity, active_pass);
            if (!pass_borrow.Get() || !material_program || !pass_borrow.GetHandle().IsValid())
                continue;

            const MaterialRuntimeRow &runtime_row = source->snapshot.material_runtime_row;
            Buffer *material_data_buffer = nullptr;
            if (runtime_row.material_ssbo_binding.IsValid())
            {
                scene::GlobalRowBufferInfo material_buffer{};
                if (!row_pool->TryGetRowBuffer(runtime_row.material_ssbo_binding.ssbo_id, material_buffer)
                    || !material_buffer.buffer)
                    continue;
                material_data_buffer = material_buffer.buffer;
            }
            if (!material_data_buffer)
                continue;
            uint64_t texture_base = runtime_row.material_texture_zero_row_gpu;
            if (texture_base == 0u && runtime_row.material_texture_configuration.IsValid())
            {
                texture_base = runtime_row.material_texture_row_gpu
                    - uint64_t(runtime_row.material_texture_configuration.row_index)
                    * uint64_t(runtime_row.material_texture_configuration.row_stride);
            }

            const uint32_t instance_count = instance->instance_count;
            TransformReadBinding binding;
            AnsiString bind_reason;
            bool resolved = false;
            if (ta.IsValid())
            {
                ValueArray<TransformID> handles;
                handles.Resize(static_cast<int>(instance_count));
                if (handles.GetCount() == static_cast<int>(instance_count))
                {
                    const TransformID id = ta.GetID();
                    for (uint32_t h = 0u; h < instance_count; ++h)
                        handles[static_cast<int>(h)] = id;
                    resolved = ResolveTransformReadBinding(*context_, transform_index_pool_,
                                                           handles.GetData(), instance_count, 0u,
                                                           false, binding, bind_reason);
                }
            }
            else
            {
                resolved = ResolveIdentityTransformReadBinding(*context_, transform_index_pool_,
                                                               instance_count, binding, bind_reason);
            }
            if (!resolved || !binding.IsValid())
                continue;

            SplineBatchDrawPassBinding pass{};
            pass.pass_index = pass_index;
            pass.frame_slot = frame_slot;
            pass.geometry_id = contract.geometry_id;
            pass.geometry_generation = contract.geometry_generation;
            pass.topology = contract.topology;
            pass.vertex_layout = contract.vertex_layout;
            pass.material_key = contract.material_key;
            pass.program = contract.passes[pass_index];
            pass.first_instance = 0u;
            pass.transform_binding = &binding;
            pass.mesh_draw_params = mesh_draw_params_buffer;
            Buffer *material_texture_rows = nullptr;
            if (runtime_row.material_texture_configuration.IsValid())
            {
                if (SSBOBufferRegistry *ssbo_registry = gc->GetSSBOBufferRegistry())
                {
                    material_texture_rows = ssbo_registry->GetMaterialTextureConfigurationBuffer(
                        runtime_row.material_texture_configuration);
                }
            }
            if (texture_base != 0u && !material_texture_rows)
                continue;
            pass.material_instance_rows = material_instance_rows_;
            pass.material_data = material_data_buffer;
            pass.material_texture_rows = material_texture_rows;
            pass.material_row_base = instance->material_row_base;
            pass.material_row_count = instance->material_row_count;
            pass.texture_reference_base_addr = texture_base;
            pass.program_identity = MakeResourceIdentity(pass_borrow.GetHandle());

            ProductionDrawSink sink;
            sink.device = device_;
            sink.graphics = gc;
            sink.row_pool = row_pool;
            sink.pipeline_table = &pipeline_table;
            sink.pass_manager = pass_manager;
            sink.active_pass = active_pass;
            sink.entity_id = record->component_entity;
            sink.snapshot = &source->snapshot;
            sink.geometry_snapshot = &source->snapshot;
            sink.instance = instance;
            sink.addr_global = addr_global;
            sink.addr_world = addr_world;
            sink.active_cam_row = active_cam_row;
            sink.texture_reference_base_addr = texture_base;

            const char *reason = nullptr;
            instance->version->RecordPass(*context_, cmd, pass, sink, nullptr, &reason);
        }
    }

    void SplineMeshRenderPipeline::DestroyMaterialRows()
    {
        if (material_instance_rows_)
        {
            ForgetCoverage(device_, material_instance_rows_->GetResourceIdentity());
            BufferLifecycleAccess::Destroy(material_instance_rows_);
            material_instance_rows_ = nullptr;
        }
        for (uint32_t i = 0u; i < kMaxMaterialInstanceRows; ++i)
            material_instance_rows_in_use_[i] = false;
    }

    void SplineMeshRenderPipeline::Shutdown()
    {
        bool has_resources = initialized_ || material_instance_rows_ || !sources_.IsEmpty()
            || !records_.IsEmpty() || !instances_.IsEmpty() || !retired_.IsEmpty()
            || !owned_rows_.IsEmpty() || transform_index_pool_.IsReady();
        if (!has_resources)
            return;
        const bool terminal_proof = device_ && (device_->IsQuiesceProven() || device_->IsDeviceLost());
        if (device_ && !terminal_proof && !device_->WaitIdle())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] Shutdown 推迟：GPU 完成未被证明");
            return;
        }
        for (int i = 0; i < instances_.GetCount(); ++i)
        {
            PublishedInstance *inst = instances_[i];
            if (inst && inst->version)
                inst->version->Shutdown(true);
        }
        retired_.Clear();
        for (int i = 0; i < records_.GetCount(); ++i)
            if (records_[i])
                records_[i]->current = nullptr;
        instances_.ClearAndDeallocate();
        records_.ClearAndDeallocate();
        for (int i = 0; i < sources_.GetCount(); ++i)
            if (sources_[i])
                ReleaseSourceSnapshot(*sources_[i]);
        sources_.ClearAndDeallocate();
        candidate_world_.ReleaseAll(true);

        if (transform_index_pool_.IsReady())
        {
            transform_index_pool_.BeginClose();
            if (!transform_index_pool_.Shutdown(true))
            {
                shutdown_deferred_ = true;
                return;
            }
            transform_index_pool_.Release();
        }
        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if (pool)
            for (int i = 0; i < owned_rows_.GetCount(); ++i)
                pool->ReleaseID(owned_rows_[i], UINT64_MAX);
        owned_rows_.Clear();
        free_rows_.Clear();
        DestroyMaterialRows();
        device_ = nullptr;
        initialized_ = false;
        prepared_frame_ = UINT32_MAX;
        shutdown_deferred_ = false;
    }
}
