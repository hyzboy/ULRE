#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/GeometryFactory.h>
#include<hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/vk/CommandBuffer.h>
#include<hgl/vk/Device.h>
#include <hgl/vk/VKRenderPass.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/GPUBuffer.h>
#include<hgl/vk/buffer/TypedArrayView.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/math/Vector.h>
#include<hgl/math/Matrix.h>
#include<hgl/math/geometry/Frustum.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/type/String.h>

#include<cstring>
#include<limits>

using namespace hgl::scene;
using namespace hgl::mtl;
using namespace hgl::vk;

namespace hgl::ecs
{
    namespace
    {
        constexpr uint64_t kDynamicMeshRetireEpochDelay = 3ull;

        uint64_t MakeRetireEpoch(uint64_t submit_serial)
        {
            return submit_serial > 0ull ? submit_serial + kDynamicMeshRetireEpochDelay : UINT64_MAX;
        }
    }

    const AnsiString DynamicMeshRenderPipeline::kName{ "DynamicMesh" };

    DynamicMeshRenderPipeline::DynamicMeshRenderPipeline(ECSContext *context)
        : context_(context)
    {
    }

    DynamicMeshRenderPipeline::~DynamicMeshRenderPipeline()
    {
        Shutdown();

        if(shutdown_deferred_)
            MLogErrorF(ECSRender,"[DynamicMeshRenderPipeline] destructor: GPU completion not proven; resources retained");
    }

    uint32_t DynamicMeshRenderPipeline::RoundCapacity(uint32_t needed, uint32_t granule, uint32_t current)
    {
        if(needed == 0u || granule == 0u)
            return 0u;

        const uint64_t rounded = ((static_cast<uint64_t>(needed) + granule - 1u) / granule) * granule;
        uint64_t target = rounded;

        if(current > 0u)
        {
            const uint64_t doubled = static_cast<uint64_t>(current) * 2u;
            if(target < doubled)
                target = doubled;
        }

        if(target < rounded)
            target = rounded;

        if(target > static_cast<uint64_t>(std::numeric_limits<int>::max()))
            target = rounded;

        if(target > static_cast<uint64_t>(std::numeric_limits<int>::max()))
            return 0u;

        return static_cast<uint32_t>(target);
    }

    uint32_t DynamicMeshRenderPipeline::CreateMesh(const AnsiString &name)
    {
        if(next_id_ == 0u || next_id_ == UINT32_MAX)
            return 0u;

        Record *record = records_.Create();
        if(!record)
            return 0u;

        record->id = next_id_++;
        record->name = name.IsEmpty() ? AnsiString("DynamicMesh") : name;
        return record->id;
    }

    DynamicMeshRenderPipeline::Record *DynamicMeshRenderPipeline::FindRecord(const uint32_t id) const
    {
        if(id == 0u)
            return nullptr;

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(record && record->id == id)
                return record;
        }

        return nullptr;
    }

    bool DynamicMeshRenderPipeline::Publish(const uint32_t id, const DynamicMeshData &data)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active)
            return false;

        const DynamicMeshStatus status = DynamicMeshData::Validate(
            data.GetVertices(), data.GetVertexCount(), data.GetIndices(), data.GetIndexCount());

        if(status != DynamicMeshStatus::Ok)
        {
            record->last_status = status;
            return false;
        }

        record->cpu = data;
        ++record->revision;
        record->dirty = true;
        record->last_status = DynamicMeshStatus::Ok;
        return true;
    }

    bool DynamicMeshRenderPipeline::PublishMerged(const uint32_t id,
                                                  const DynamicMeshPart *parts,
                                                  const uint32_t part_count)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active)
            return false;

        DynamicMeshData data;
        const DynamicMeshStatus status = data.Merge(parts, part_count);
        if(status != DynamicMeshStatus::Ok)
        {
            record->last_status = status;
            return false;
        }

        record->cpu = data;
        ++record->revision;
        record->dirty = true;
        record->last_status = DynamicMeshStatus::Ok;
        return true;
    }

    bool DynamicMeshRenderPipeline::RemoveMesh(const uint32_t id)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active)
            return false;

        record->active = false;
        record->dirty = false;
        record->drawable = false;
        record->culled = false;
        record->draw_vertex_count = 0u;
        record->draw_index_count = 0u;
        record->draw_groups = 0u;

        if(record->geometry)
        {
            retired_.Add({ record->geometry, MakeRetireEpoch() });
            record->geometry = nullptr;
            record->gpu_vertex_capacity = 0u;
            record->gpu_index_capacity = 0u;
        }

        return true;
    }

    bool DynamicMeshRenderPipeline::GetStats(const uint32_t id, DynamicMeshStats &out) const
    {
        const Record *record = FindRecord(id);
        if(!record)
            return false;

        out = DynamicMeshStats{};
        out.exists = true;
        out.active = record->active;
        out.dirty = record->dirty;
        out.drawable = record->drawable;
        out.culled = record->culled;
        out.last_sync_ok = record->last_sync_ok;
        out.last_status = record->last_status;
        out.revision = static_cast<uint32_t>(record->revision);
        out.published_revision = static_cast<uint32_t>(record->published_revision);
        out.cpu_vertex_count = record->cpu.GetVertexCount();
        out.cpu_index_count = record->cpu.GetIndexCount();
        out.gpu_vertex_capacity = record->gpu_vertex_capacity;
        out.gpu_index_capacity = record->gpu_index_capacity;
        out.draw_vertex_count = record->draw_vertex_count;
        out.draw_index_count = record->draw_index_count;
        out.draw_groups = record->draw_groups;
        out.retirement_pending = static_cast<uint64_t>(retired_.GetCount());
        out.bounds = record->cpu.GetBounds();
        return true;
    }

    uint64_t DynamicMeshRenderPipeline::MakeRetireEpoch() const
    {
        return ::hgl::ecs::MakeRetireEpoch(context_ ? context_->Environment().GetGraphicsSubmitSerial() : 0ull);
    }

    bool DynamicMeshRenderPipeline::Initialize()
    {
        if(initialized_)
            return true;

        if(!context_)
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc)
            return false;

        device_ = context_->Environment().GetGPUDevice();
        if(!device_)
            device_ = gc->GetDevice();
        if(!device_)
            return false;

        ShaderProgramManager *mat_mgr = gc->GetMaterialManager();
        if(!mat_mgr)
            return false;

        const GeometryVertexFormat gvf = CreateDynamicMeshVertexFormat();
        if(gvf.GetCount() == 0u)
            return false;

        MaterialRecipe recipe{};
        recipe.domain = MaterialDomain::VertexColor;
        NormalizeRecipe(recipe);

        MaterialBuildRequest request{};
        request.recipe = recipe;
        request.primitive_type = graph::PrimitiveType::Triangles;
        request.geometry_vertex_format = &gvf;
        request.shader_program_purpose = ShaderProgramPurpose::ForwardColor;

        ResolvedMaterial definition{};
        if(!ResolveMaterialFromRecipe(recipe, definition))
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法解析 VertexColor 材质域");
            return false;
        }

        if(!SelectCurrentScenePassProfileRequest(definition, request, request.render_template_request))
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法选择前向材质模板");
            return false;
        }

        material_ = mat_mgr->AcquireShaderProgram(request);
        if(!material_)
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法创建动态网格材质程序");
            return false;
        }

        pipeline_config_ = MakeSolid3DConfig();
        pipeline_config_.cull_mode = vk::CullModeFlagBits::eNone;

        const math::Matrix4f identity = math::Identity4f;
        uint32_t one_draw = 1u;
        identity_l2w_ = device_->CreateSSBO("ECS:DynamicMesh:IdentityL2W", sizeof(math::Matrix4f));
        identity_l2w_index_ = device_->CreateSSBO("ECS:DynamicMesh:IdentityL2WIndex", sizeof(uint32_t));
        draw_count_buffer_ = device_->CreateINBO("ECS:DynamicMesh:DrawCount", sizeof(uint32_t), &one_draw);

        if(!identity_l2w_ || !identity_l2w_index_ || !draw_count_buffer_)
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法创建单位变换或间接计数缓冲");
            Shutdown();
            return false;
        }

        if(vk::GPUBuffer *gpu = identity_l2w_->GetGPUBuffer())
        {
            void *ptr = gpu->Map(0, sizeof(math::Matrix4f));
            if(!ptr)
            {
                Shutdown();
                return false;
            }
            std::memcpy(ptr, &identity, sizeof(math::Matrix4f));
            gpu->Unmap();
        }
        else
        {
            Shutdown();
            return false;
        }

        if(vk::GPUBuffer *gpu = identity_l2w_index_->GetGPUBuffer())
        {
            void *ptr = gpu->Map(0, sizeof(uint32_t));
            if(!ptr)
            {
                Shutdown();
                return false;
            }
            *static_cast<uint32_t *>(ptr) = 0u;
            gpu->Unmap();
        }
        else
        {
            Shutdown();
            return false;
        }

        initialized_ = true;
        return true;
    }

    bool DynamicMeshRenderPipeline::PrepareFrame()
    {
        if(!context_)
            return false;

        const uint32_t frame = context_->Runner().FrameCache().frame_serial;
        if(prepared_frame_ == frame)
            return true;

        prepared_frame_ = frame;

        const bool proof_all = device_ && (device_->IsQuiesceProven() || device_->IsDeviceLost());
        const uint64_t proven = proof_all
            ? UINT64_MAX
            : context_->Environment().GetProvenCompletedSerial();
        FlushRetired(proven, proof_all);
        return true;
    }

    void DynamicMeshRenderPipeline::FlushRetired(const uint64_t proven_completed, const bool proof_all)
    {
        if(retired_.IsEmpty())
            return;

        const uint64_t watermark = proof_all ? UINT64_MAX : proven_completed;
        GlobalSSBOBufferRegistry *reclaim_pool = nullptr;

        for(int i = retired_.GetCount() - 1; i >= 0; --i)
        {
            RetiredGeometry entry = retired_[i];

            if(entry.ready_epoch > watermark)
                continue;

            if(entry.geometry)
                reclaim_pool = entry.geometry->GetMeshDrawParamsRegistry();

            if(entry.geometry)
                entry.geometry->RetireDynamicDrawRow(entry.ready_epoch);

            GeometryFactoryInternal::DestroyRef(entry.geometry);
            retired_.DeleteSwap(i);
        }

        if(reclaim_pool && watermark > 0ull && watermark != UINT64_MAX)
            reclaim_pool->CollectRetiredRowPools(watermark, 64u);
    }

    bool DynamicMeshRenderPipeline::WriteGeometryData(Geometry *geometry,
                                                      const DynamicMeshVertex *vertices,
                                                      const uint32_t vertex_count,
                                                      const uint32_t *indices,
                                                      const uint32_t index_count)
    {
        if(!geometry || !vertices || !indices || vertex_count == 0u || index_count == 0u)
            return false;

        vk::VAB *pos_vab = geometry->GetVAB(graph::VertexSemantic::Position);
        vk::VAB *color_vab = geometry->GetVAB(graph::VertexSemantic::Color);
        vk::IndexBuffer *ibo = geometry->GetIBO();

        if(!pos_vab || !color_vab || !ibo)
            return false;

        if(pos_vab->GetFormat() != VK_FORMAT_R32G32B32_SFLOAT
         || color_vab->GetFormat() != VK_FORMAT_R32G32B32A32_SFLOAT
         || pos_vab->GetCount() < vertex_count
         || color_vab->GetCount() < vertex_count
         || ibo->GetCount() < index_count
         || ibo->GetType() != vk::IndexType::U32)
            return false;

        vk::TypedArrayView3f pos(pos_vab, 0, vertex_count);
        vk::TypedArrayView4f color(color_vab, 0, vertex_count);
        vk::TypedArrayView<vk::RawDataAccess<uint32_t>> index_view(ibo, 0, index_count);

        if(!pos.IsValid() || !color.IsValid() || !index_view.IsValid())
            return false;

        for(uint32_t i = 0u; i < vertex_count; ++i)
        {
            const DynamicMeshVertex &v = vertices[i];
            if(!pos->Write(v.position[0], v.position[1], v.position[2])
             || !color->Write(v.color[0], v.color[1], v.color[2], v.color[3]))
                return false;
        }

        if(!index_view->WriteData(indices, index_count))
            return false;

        pos.MarkDirty();
        color.MarkDirty();
        index_view.MarkDirty();
        return true;
    }

    bool DynamicMeshRenderPipeline::WriteDrawCounts(Geometry *geometry,
                                                     const uint32_t vertex_count,
                                                     const uint32_t index_count)
    {
        if(!geometry || !context_)
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if(!pool)
            return false;

        const uint32_t geometry_id = geometry->GetPublishedGeometryID();
        const ::hgl::mtl::MeshDrawParams *base = pool->GetMeshDrawParamsRow(geometry_id);
        if(!base)
            return false;

        ::hgl::mtl::MeshDrawParams row = *base;
        row.is_indexed = 1u;
        row.index_count = index_count;
        row.vertex_count = vertex_count;
        row.data_index_count = index_count;
        row.data_vertex_count = vertex_count;
        row.index_base = static_cast<uint32_t>(geometry->GetFirstIndex());
        row.vertex_base = static_cast<uint32_t>(geometry->GetVertexOffset());

        return pool->Write(geometry_id, row);
    }

    bool DynamicMeshRenderPipeline::EnsureCommandBuffer(Record &record)
    {
        if(!device_)
            return false;

        if(!record.command_buffer)
            record.command_buffer = device_->CreateSSBO("ECS:DynamicMesh:DrawCommand",
                                                         sizeof(::hgl::mtl::MeshDrawCommand));

        if(!record.task_buffer)
            record.task_buffer = device_->CreateINBO("ECS:DynamicMesh:TaskIndirect",
                                                      sizeof(VkDrawMeshTasksIndirectCommandEXT));

        return record.command_buffer != nullptr && record.task_buffer != nullptr;
    }

    bool DynamicMeshRenderPipeline::WriteDrawGroups(Record &record, const uint32_t groups)
    {
        vk::GPUBuffer *task_gpu = record.task_buffer ? record.task_buffer->GetGPUBuffer() : nullptr;
        auto *task = task_gpu ? static_cast<VkDrawMeshTasksIndirectCommandEXT *>(
            task_gpu->Map(0, sizeof(VkDrawMeshTasksIndirectCommandEXT))) : nullptr;
        if(!task)
            return false;

        task->groupCountX = groups;
        task->groupCountY = 1u;
        task->groupCountZ = 1u;
        task_gpu->Unmap();
        return true;
    }

    bool DynamicMeshRenderPipeline::SyncRecord(Record &record)
    {
        if(!initialized_)
            return false;

        const DynamicMeshData &data = record.cpu;
        const uint32_t vc = data.GetVertexCount();
        const uint32_t ic = data.GetIndexCount();

        if(ic == 0u)
        {
            if(record.geometry)
            {
                if(!WriteDrawCounts(record.geometry, 0u, 0u))
                {
                    record.last_sync_ok = false;
                    record.last_status = DynamicMeshStatus::NotValidated;
                    return false;
                }

                record.geometry->SetBoundingVolumes(data.GetBounds());
            }

            record.draw_vertex_count = 0u;
            record.draw_index_count = 0u;
            record.draw_groups = 0u;
            record.drawable = false;
            record.culled = false;
            record.published_revision = record.revision;
            record.dirty = false;
            record.last_sync_ok = true;
            record.last_status = DynamicMeshStatus::Ok;
            return true;
        }

        const uint32_t groups = (ic + kMeshGroupElements - 1u) / kMeshGroupElements;
        if(groups == 0u || groups > kMaxDispatchGroups)
        {
            record.last_sync_ok = false;
            record.last_status = DynamicMeshStatus::PartOverflow;
            return false;
        }

        const bool need_grow = !record.geometry
            || vc > record.gpu_vertex_capacity
            || ic > record.gpu_index_capacity;

        if(need_grow)
        {
            const uint32_t new_vcap = RoundCapacity(vc, kVertexCapacityGranule, record.gpu_vertex_capacity);
            const uint32_t new_icap = RoundCapacity(ic, kIndexCapacityGranule, record.gpu_index_capacity);
            if(new_vcap == 0u || new_icap == 0u || new_vcap < vc || new_icap < ic)
            {
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::TooManyElements;
                return false;
            }

            if(!EnsureCommandBuffer(record))
            {
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::NotValidated;
                return false;
            }

            GraphicsContext *gc = context_->Environment().GetGraphicsContext();
            BufferManager *bm = gc ? gc->GetBufferManager() : nullptr;
            if(!bm)
            {
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::NotValidated;
                return false;
            }

            const AnsiString resource_name = record.name + ":DynamicMesh";
            Geometry *candidate = CreateGeometry(device_,
                                                 CreateDynamicMeshVertexFormat(),
                                                 resource_name,
                                                 new_vcap,
                                                 new_icap,
                                                 vk::IndexType::U32,
                                                 bm,
                                                 vk::BufferAllocPolicy::StagedUpload);
            if(!candidate || candidate->GetPublishedGeometryID() == 0u)
            {
                if(candidate)
                    candidate->RetireDynamicDrawRow(UINT64_MAX);
                GeometryFactoryInternal::DestroyRef(candidate);
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::NotValidated;
                return false;
            }

            if(!WriteGeometryData(candidate, data.GetVertices(), vc, data.GetIndices(), ic)
             || !WriteDrawCounts(candidate, vc, ic))
            {
                candidate->RetireDynamicDrawRow(UINT64_MAX);
                GeometryFactoryInternal::DestroyRef(candidate);
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::NotValidated;
                return false;
            }

            candidate->SetBoundingVolumes(data.GetBounds());

            vk::GPUBuffer *cmd_gpu = record.command_buffer ? record.command_buffer->GetGPUBuffer() : nullptr;
            vk::GPUBuffer *task_gpu = record.task_buffer ? record.task_buffer->GetGPUBuffer() : nullptr;
            auto *command = cmd_gpu ? static_cast<::hgl::mtl::MeshDrawCommand *>(
                cmd_gpu->Map(0, sizeof(::hgl::mtl::MeshDrawCommand))) : nullptr;
            auto *task = task_gpu ? static_cast<VkDrawMeshTasksIndirectCommandEXT *>(
                task_gpu->Map(0, sizeof(VkDrawMeshTasksIndirectCommandEXT))) : nullptr;
            if(!command || !task)
            {
                if(command)
                    cmd_gpu->Unmap();
                if(task)
                    task_gpu->Unmap();
                candidate->RetireDynamicDrawRow(UINT64_MAX);
                GeometryFactoryInternal::DestroyRef(candidate);
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::NotValidated;
                return false;
            }

            command->geometry_id = candidate->GetPublishedGeometryID();
            command->first_instance = 0u;
            task->groupCountX = groups;
            task->groupCountY = 1u;
            task->groupCountZ = 1u;
            cmd_gpu->Unmap();
            task_gpu->Unmap();

            if(record.geometry)
                retired_.Add({ record.geometry, MakeRetireEpoch() });

            record.geometry = candidate;
            record.gpu_vertex_capacity = new_vcap;
            record.gpu_index_capacity = new_icap;
        }
        else
        {
            if(!WriteGeometryData(record.geometry, data.GetVertices(), vc, data.GetIndices(), ic)
             || !WriteDrawCounts(record.geometry, vc, ic)
             || !WriteDrawGroups(record, groups))
            {
                record.last_sync_ok = false;
                record.last_status = DynamicMeshStatus::NotValidated;
                return false;
            }

            record.geometry->SetBoundingVolumes(data.GetBounds());
        }

        record.draw_vertex_count = vc;
        record.draw_index_count = ic;
        record.draw_groups = groups;
        record.drawable = true;
        record.culled = false;
        record.published_revision = record.revision;
        record.dirty = false;
        record.last_sync_ok = true;
        record.last_status = DynamicMeshStatus::Ok;
        return true;
    }

    void DynamicMeshRenderPipeline::RunBuild()
    {
        if(!context_ || !PrepareFrame())
            return;

        bool need_gpu = false;
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(record && record->active && record->dirty)
            {
                need_gpu = true;
                break;
            }
        }

        if(!need_gpu)
            return;

        if(!initialized_ && !Initialize())
        {
            for(int i = 0; i < records_.GetCount(); ++i)
            {
                Record *record = records_[i];
                if(record && record->active && record->dirty)
                {
                    record->last_sync_ok = false;
                    record->last_status = DynamicMeshStatus::NotValidated;
                }
            }
            return;
        }

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->dirty)
                continue;

            SyncRecord(*record);
        }
    }

    void DynamicMeshRenderPipeline::Render(RenderCmdBuffer *cmd)
    {
        if(!cmd || !context_)
            return;

        if(!initialized_)
            return;

        vk::RenderPass *active_pass = nullptr;
        if(vk::IRenderTarget *target = context_->Environment().GetRenderTarget())
            active_pass = target->GetRenderPass();
        if(!active_pass || active_pass->GetColorCount() == 0u)
            return;
        if(context_->Runner().PassScope().IsCardShadowLayerPass())
            return;

        bool any_candidate = false;
        bool frustum_valid = false;
        math::Frustum frustum;

        if(auto camera_system = context_->GetSystem<CameraSystem>())
        {
            if(const auto *cam = camera_system->GetActiveCameraInfo())
            {
                frustum.SetMatrix(cam->vp);
                frustum_valid = true;
            }
        }

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record)
                continue;

            record->culled = false;
            if(!record->active || !record->drawable || record->draw_index_count == 0u)
                continue;

            const BoundingVolumes &bv = record->cpu.GetBounds();
            if(frustum_valid && bv.aabb.IsValid())
            {
                if(frustum.SphereIn(bv.bsphere.center, bv.bsphere.radius) == math::Frustum::Scope::OUTSIDE)
                {
                    record->culled = true;
                    continue;
                }
            }

            any_candidate = true;
        }

        if(!any_candidate)
            return;

        if(pipeline_render_pass_ != active_pass)
        {
            pipeline_ = active_pass->CreatePipeline(material_, pipeline_config_);
            pipeline_render_pass_ = pipeline_ ? active_pass : nullptr;
            pipeline_handle_ = pipeline_ ? active_pass->HandleOfPipeline(pipeline_) : PipelineHandle();
        }

        if(!pipeline_ || !pipeline_handle_.IsValid())
            return;

        if(!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "dynamic-mesh-pipeline"))
            return;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc)
            return;

        cmd->BindPipeline(pipeline_);
        cmd->ApplyPipelineState(pipeline_config_);
        gc->BindGlobalDescriptorSets(cmd, material_->GetPipelineLayout());

        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        const uint64_t addr_global = gc->GetGlobalAddressesAddress();
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress();
        vk::GPUBuffer *l2w_gpu = identity_l2w_ ? identity_l2w_->GetGPUBuffer() : nullptr;
        vk::GPUBuffer *l2w_index_gpu = identity_l2w_index_ ? identity_l2w_index_->GetGPUBuffer() : nullptr;
        vk::GPUBuffer *count_gpu = draw_count_buffer_ ? draw_count_buffer_->GetGPUBuffer() : nullptr;
        if(!l2w_gpu || !l2w_index_gpu || !count_gpu)
            return;

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->drawable || record->draw_index_count == 0u || record->culled)
                continue;
            if(!record->geometry || !record->command_buffer || !record->task_buffer || record->draw_groups == 0u)
                continue;

            vk::GPUBuffer *task_gpu = record->task_buffer->GetGPUBuffer();
            if(!task_gpu)
                continue;

            if(!detail::RecordGeometryReadUses(cmd, record->geometry))
                continue;

            if(!detail::RecordBufferReadUse(cmd, record->command_buffer->GetResourceIdentity(),
                                             "DynamicMesh:draw-command")
             || !detail::RecordBufferReadUse(cmd, record->task_buffer->GetResourceIdentity(),
                                             "DynamicMesh:task-indirect")
             || !detail::RecordBufferReadUse(cmd, draw_count_buffer_->GetResourceIdentity(),
                                             "DynamicMesh:draw-count"))
                continue;

            scene::PushRootAddresses(cmd,
                                     device_,
                                     material_->GetPipelineLayout(),
                                     addr_global,
                                     addr_world,
                                     record->command_buffer->GetGPUBuffer(),
                                     l2w_gpu,
                                     l2w_index_gpu,
                                     nullptr,
                                     0u,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     active_cam_row);

            cmd->DrawMeshTasksIndirectCount(task_gpu->GetVkDeviceBuffer(), 0,
                                            count_gpu->GetVkDeviceBuffer(), 0, 1u);
        }
    }

    void DynamicMeshRenderPipeline::Shutdown()
    {
        bool has_resources = initialized_
            || material_
            || identity_l2w_
            || identity_l2w_index_
            || draw_count_buffer_
            || !records_.IsEmpty()
            || !retired_.IsEmpty();

        if(!has_resources)
            return;

        if(device_ && !device_->WaitIdle())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：GPU 完成未被证明，资源保留");
            return;
        }

        prepared_frame_ = UINT32_MAX;

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record)
                continue;

            if(record->geometry)
                record->geometry->RetireDynamicDrawRow(UINT64_MAX);
            GeometryFactoryInternal::DestroyRef(record->geometry);
            if(record->command_buffer)
            {
                vk::BufferLifecycleAccess::Destroy(record->command_buffer);
                record->command_buffer = nullptr;
            }
            if(record->task_buffer)
            {
                vk::BufferLifecycleAccess::Destroy(record->task_buffer);
                record->task_buffer = nullptr;
            }
        }

        for(int i = 0; i < retired_.GetCount(); ++i)
        {
            if(retired_[i].geometry)
                retired_[i].geometry->RetireDynamicDrawRow(UINT64_MAX);
            GeometryFactoryInternal::DestroyRef(retired_[i].geometry);
        }
        retired_.Clear();
        records_.ClearAndDeallocate();

        if(identity_l2w_)
        {
            vk::BufferLifecycleAccess::Destroy(identity_l2w_);
            identity_l2w_ = nullptr;
        }

        if(identity_l2w_index_)
        {
            vk::BufferLifecycleAccess::Destroy(identity_l2w_index_);
            identity_l2w_index_ = nullptr;
        }

        if(draw_count_buffer_)
        {
            vk::BufferLifecycleAccess::Destroy(draw_count_buffer_);
            draw_count_buffer_ = nullptr;
        }

        if(material_)
        {
            GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
            ShaderProgramManager *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;
            if(mat_mgr)
                mat_mgr->Release(material_);
            material_ = nullptr;
        }

        pipeline_ = nullptr;
        pipeline_render_pass_ = nullptr;
        pipeline_handle_ = PipelineHandle();
        device_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
    }
}

