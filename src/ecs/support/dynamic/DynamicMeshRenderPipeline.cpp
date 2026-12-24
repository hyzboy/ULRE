#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/ecs/components/DynamicMeshComponent.h>
#include<hgl/ecs/core/ECSCoreContext.h>
#include<hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/transform/TransformID.h>
#include<hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/buffer/TypedArrayView.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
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
using namespace hgl::render::vulkan;

namespace hgl::ecs
{
    namespace
    {
        bool MountInputIsEmpty(const DynamicMeshData &data)
        {
            return data.GetVertexCount() == 0u && data.GetIndexCount() == 0u;
        }

        uint32_t RoundUpCapacity(const uint32_t needed, const uint32_t granule)
        {
            if(needed == 0u || granule == 0u)
                return 0u;

            const uint64_t rounded = ((static_cast<uint64_t>(needed) + granule - 1u) / granule) * granule;
            if(rounded > static_cast<uint64_t>(std::numeric_limits<int>::max()))
                return 0u;

            return static_cast<uint32_t>(rounded);
        }
    }

    const AnsiString DynamicMeshRenderPipeline::kName{ "DynamicMesh" };

    const char *GetDynamicMeshMountFailureName(const DynamicMeshMountFailure failure) noexcept
    {
        switch(failure)
        {
            case DynamicMeshMountFailure::None: return "None";
            case DynamicMeshMountFailure::InvalidInput: return "InvalidInput";
            case DynamicMeshMountFailure::ResourceUnavailable: return "ResourceUnavailable";
            case DynamicMeshMountFailure::NoInitialVersion: return "NoInitialVersion";
        }
        return "Unknown";
    }

    DynamicMeshRenderPipeline::DynamicMeshRenderPipeline(ECSContext *context)
        : context_(context)
    {
        if(context_)
            context_->AddComponentMountObserver(this);
    }

    DynamicMeshRenderPipeline::~DynamicMeshRenderPipeline()
    {
        if(context_)
            context_->RemoveComponentMountObserver(this);
        Shutdown();

        if(shutdown_deferred_)
            MLogErrorF(ECSRender,"[DynamicMeshRenderPipeline] destructor: GPU completion not proven; resources retained");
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
        EnsureMountRetirePumpActivity();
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

    DynamicMeshRenderPipeline::MountRecord *DynamicMeshRenderPipeline::FindMountRecord(const ComponentRow::Identity &identity) const
    {
        if(!identity.IsValid())
            return nullptr;

        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            MountRecord *record = mount_records_[i];
            if(record && record->identity == identity)
                return record;
        }
        return nullptr;
    }

    int DynamicMeshRenderPipeline::FindMountRecordIndex(const ComponentRow::Identity &identity) const
    {
        if(!identity.IsValid())
            return -1;

        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            const MountRecord *record = mount_records_[i];
            if(record && record->identity == identity)
                return i;
        }
        return -1;
    }

    void DynamicMeshRenderPipeline::EnsureMountRetirePumpActivity()
    {
        if(retire_pump_activity_held_ || !context_)
            return;

        const SystemGroupKey group = ToSystemGroupKey(SystemGroupID::DynamicMesh);
        context_->GetSystemRegistry().AddGroupActivity(group);
        context_->SetSystemGroupEnabled(group, true);
        retire_pump_activity_held_ = true;
    }

    void DynamicMeshRenderPipeline::ReleaseMountRetirePumpActivity()
    {
        if(!retire_pump_activity_held_ || !context_)
            return;
        // Legacy manual records need the group to run Build; deferred retirement needs
        // it to pump completion evidence even when the last component was removed.
        if(!records_.IsEmpty() || !retired_.IsEmpty())
            return;

        const SystemGroupKey group = ToSystemGroupKey(SystemGroupID::DynamicMesh);
        const bool no_activity = context_->GetSystemRegistry().RemoveGroupActivity(group);
        if(no_activity)
            context_->SetSystemGroupEnabled(group, false);
        retire_pump_activity_held_ = false;
    }

    void DynamicMeshRenderPipeline::RevokeMountPresentation(MountRecord &record, const bool clear_published_revision)
    {
        if(record.current)
        {
            ScheduleVersionRetirement(record.current);
            record.current = nullptr;
        }
        record.drawable = false;
        record.culled = false;
        record.draw_vertex_count = 0u;
        record.draw_index_count = 0u;
        record.draw_groups = 0u;
        record.published_bounds.Clear();
        if(clear_published_revision)
            record.published_revision = 0u;
    }

    void DynamicMeshRenderPipeline::MarkMountFailure(MountRecord &record, const DynamicMeshStatus status,
                                                     const DynamicMeshMountFailure failure, const bool retryable)
    {
        record.last_status = status;
        record.last_failure = failure;
        record.last_sync_ok = false;
        record.retry_waiting = retryable;
        if(!retryable)
            record.pending_build = false;
    }

    bool DynamicMeshRenderPipeline::MountRecordNeedsBuild(const MountRecord &record) const
    {
        if(!record.mounted || !record.enabled || !record.pending_build || MountInputIsEmpty(record.input))
            return false;
        if(record.last_failure == DynamicMeshMountFailure::None)
            return true;
        if(record.last_failure == DynamicMeshMountFailure::InvalidInput)
            return false;
        return record.last_attempt_revision != record.requested_revision
            || record.last_attempt_resource_epoch != geometry_resource_epoch_;
    }

    bool DynamicMeshRenderPipeline::ObserveMountedComponent(const ComponentRow::Identity &identity)
    {
        if(!identity.IsValid() || identity.type != ComponentType::DynamicMesh)
            return false;

        if(!context_ || !context_->IsComponentIdentityCurrent<DynamicMeshComponent>(identity))
        {
            HandleComponentMountInvalidated(identity);
            return false;
        }

        const Entity *entity = context_->GetEntity(identity.entity);
        const DynamicMeshComponent *component = entity ? entity->GetComponent<DynamicMeshComponent>() : nullptr;
        if(!component || !context_->IsComponentIdentityCurrent<DynamicMeshComponent>(identity))
        {
            HandleComponentMountInvalidated(identity);
            return false;
        }

        int index = FindMountRecordIndex(identity);
        const bool created = index < 0;
        MountRecord *record = nullptr;
        if(created)
        {
            record = mount_records_.Create();
            if(!record)
                return false;
            record->identity = identity;
            record->name = "DynamicMeshMount";
            record->requested_revision = component->requested_revision;
            record->input = component->data;
        }
        else
        {
            record = mount_records_[index];
        }

        const bool was_enabled = created ? false : record->enabled;
        record->enabled = component->enabled;

        if(component->last_status != DynamicMeshStatus::Ok)
        {
            if(!record->enabled)
                RevokeMountPresentation(*record, false);
            MarkMountFailure(*record, component->last_status, DynamicMeshMountFailure::InvalidInput, false);
            record->retry_waiting = false;
            record->drawable = record->current && record->enabled && record->visible;
            return true;
        }

        if(component->requested_revision == 0u)
        {
            if(!record->enabled)
                RevokeMountPresentation(*record, false);
            MarkMountFailure(*record, DynamicMeshStatus::NotValidated, DynamicMeshMountFailure::InvalidInput, false);
            record->retry_waiting = false;
            record->drawable = record->current && record->enabled && record->visible;
            return true;
        }

        const bool revision_changed = created || component->requested_revision != record->requested_revision;
        if(revision_changed)
        {
            record->requested_revision = component->requested_revision;
            record->input = component->data;
            record->last_failure = DynamicMeshMountFailure::None;
            record->last_status = DynamicMeshStatus::Ok;
            record->last_sync_ok = true;
            record->retry_waiting = false;
            record->last_attempt_revision = 0u;
            record->last_attempt_resource_epoch = 0u;
        }

        if(!record->enabled)
        {
            if(was_enabled || created)
                RevokeMountPresentation(*record, false);
            record->pending_build = false;
            record->retry_waiting = false;
            record->drawable = false;
            record->culled = false;
            if(MountInputIsEmpty(record->input))
            {
                record->published_revision = record->requested_revision;
                record->last_status = DynamicMeshStatus::Ok;
                record->last_sync_ok = true;
                record->last_failure = DynamicMeshMountFailure::None;
            }
            return true;
        }

        if(revision_changed)
        {
            if(MountInputIsEmpty(record->input))
            {
                RevokeMountPresentation(*record, false);
                record->published_revision = record->requested_revision;
                record->pending_build = false;
                record->last_sync_ok = true;
                record->last_status = DynamicMeshStatus::Ok;
                record->last_failure = DynamicMeshMountFailure::None;
                record->retry_waiting = false;
                return true;
            }

            record->pending_build = true;
            record->drawable = record->current && record->visible;
            record->culled = false;
            return true;
        }

        if(!was_enabled)
        {
            if(MountInputIsEmpty(record->input))
            {
                record->published_revision = record->requested_revision;
                record->pending_build = false;
                record->drawable = false;
                return true;
            }
            record->pending_build = true;
            record->last_failure = DynamicMeshMountFailure::None;
            record->last_status = DynamicMeshStatus::Ok;
            record->last_sync_ok = true;
            record->retry_waiting = false;
            record->last_attempt_revision = 0u;
            record->last_attempt_resource_epoch = 0u;
        }

        record->drawable = record->current && record->enabled && record->visible;
        return true;
    }

    bool DynamicMeshRenderPipeline::HandleComponentMountInvalidated(const ComponentRow::Identity &identity)
    {
        const int index = FindMountRecordIndex(identity);
        if(index < 0)
            return false;

        MountRecord *record = mount_records_[index];
        if(record->current)
            ScheduleVersionRetirement(record->current);
        record->current = nullptr;
        record->mounted = false;
        record->drawable = false;
        return mount_records_.DeleteAt(index);
    }

    bool DynamicMeshRenderPipeline::SetMountVisible(const ComponentRow::Identity &identity, const bool visible)
    {
        MountRecord *record = FindMountRecord(identity);
        if(!record)
            return false;
        record->visible = visible;
        record->culled = false;
        record->drawable = record->current && record->enabled && record->visible;
        return true;
    }

    bool DynamicMeshRenderPipeline::OnComponentMountInvalidated(const ComponentRow::Identity &identity)
    {
        return HandleComponentMountInvalidated(identity);
    }

    bool DynamicMeshRenderPipeline::GetMountStats(const ComponentRow::Identity &identity, DynamicMeshMountStats &out) const
    {
        const MountRecord *record = FindMountRecord(identity);
        if(!record)
            return false;

        out = DynamicMeshMountStats{};
        out.exists = true;
        out.mounted = record->mounted;
        out.enabled = record->enabled;
        out.visible = record->visible;
        out.drawable = record->mounted && record->enabled && record->visible
            && record->current && record->drawable && record->transform_bound;
        out.culled = record->culled;
        out.pending_build = record->pending_build;
        out.retry_waiting = record->retry_waiting;
        out.transform_bound = record->transform_bound;
        out.last_sync_ok = record->last_sync_ok;
        out.last_status = record->last_status;
        out.last_failure = record->last_failure;
        out.build_attempts = record->build_attempts;
        out.requested_revision = record->requested_revision;
        out.published_revision = record->published_revision;
        out.last_attempt_revision = record->last_attempt_revision;
        out.last_attempt_resource_epoch = record->last_attempt_resource_epoch;
        out.cpu_vertex_count = record->input.GetVertexCount();
        out.cpu_index_count = record->input.GetIndexCount();

        if(record->current)
        {
            out.gpu_vertex_capacity = record->current->vertex_capacity;
            out.gpu_index_capacity = record->current->index_capacity;
            out.draw_vertex_count = record->draw_vertex_count;
            out.draw_index_count = record->draw_index_count;
            out.draw_groups = record->draw_groups;
            out.bounds = record->current->bounds;
        }
        else
        {
            out.bounds = record->published_bounds;
        }

        for(int i = 0; i < retired_.GetCount(); ++i)
            if(retired_[i] && retired_[i]->owner_record_id == 0u
             && retired_[i]->mount_generation == record->identity.generation)
                ++out.retirement_pending;

        return true;
    }

    void DynamicMeshRenderPipeline::NotifyGeometryResourceStateChanged()
    {
        ++geometry_resource_epoch_;
        if(geometry_resource_epoch_ == 0u)
            geometry_resource_epoch_ = 1u;
        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            MountRecord *record = mount_records_[i];
            if(record && record->pending_build
             && (record->last_failure == DynamicMeshMountFailure::ResourceUnavailable
              || record->last_failure == DynamicMeshMountFailure::NoInitialVersion))
                record->retry_waiting = false;
        }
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
        record->retiring = true;
        record->dirty = false;
        record->drawable = false;
        record->culled = false;

        if(record->current)
        {
            ScheduleVersionRetirement(record->current);
            record->current = nullptr;
        }

        record->draw_vertex_count = 0u;
        record->draw_index_count = 0u;
        record->draw_groups = 0u;
        record->published_bounds.Clear();

        ReapRetiredRecords();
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
        out.drawable = record->active && record->current && record->drawable;
        out.culled = record->culled;
        out.last_sync_ok = record->last_sync_ok;
        out.last_status = record->last_status;
        out.revision = static_cast<uint32_t>(record->revision);
        out.published_revision = static_cast<uint32_t>(record->published_revision);
        out.cpu_vertex_count = record->cpu.GetVertexCount();
        out.cpu_index_count = record->cpu.GetIndexCount();

        if(record->current)
        {
            out.gpu_vertex_capacity = record->current->vertex_capacity;
            out.gpu_index_capacity = record->current->index_capacity;
            out.draw_vertex_count = record->draw_vertex_count;
            out.draw_index_count = record->draw_index_count;
            out.draw_groups = record->draw_groups;
            out.bounds = record->current->bounds;
        }
        else
        {
            out.bounds = record->published_bounds;
        }

        for(int i = 0; i < retired_.GetCount(); ++i)
            if(retired_[i] && retired_[i]->owner_record_id == record->id)
                ++out.retirement_pending;

        return true;
    }

    bool DynamicMeshRenderPipeline::GetPresentationFacts(
        const uint32_t id, presentation::FamilyPresentationFacts &out) const
    {
        const Record *record = FindRecord(id);
        if(!record)
            return false;

        out = presentation::FamilyPresentationFacts{};
        out.family = presentation::PresentationFamily::DynamicMesh;
        out.stable_id = record->id;
        out.pass_slot = RenderPassSlot::Main;
        out.pass_route = RenderPassRoute::Color;
        out.sort_depth = record->id;
        out.revision = record->revision;
        out.item_count = record->active ? record->draw_groups : 0u;
        out.visible = record->active;
        out.drawable = record->active && record->current && record->drawable;
        return true;
    }

    bool DynamicMeshRenderPipeline::GetPresentationFacts(
        const ComponentRow::Identity &identity,
        presentation::FamilyPresentationFacts &out) const
    {
        const MountRecord *record = FindMountRecord(identity);
        if(!record || !record->mounted)
            return false;

        out = presentation::FamilyPresentationFacts{};
        out.family = presentation::PresentationFamily::DynamicMesh;
        out.stable_id = record->identity.generation;
        out.pass_slot = RenderPassSlot::Main;
        out.pass_route = RenderPassRoute::Color;
        out.sort_depth = record->identity.generation;
        out.revision = record->requested_revision;
        out.item_count = (record->enabled && record->visible && record->current)
            ? record->draw_groups : 0u;
        out.visible = record->mounted && record->enabled && record->visible;
        out.drawable = out.visible && record->current && record->drawable && record->transform_bound;
        return true;
    }

    void DynamicMeshRenderPipeline::CollectPresentationFacts(
        ValueArray<presentation::FamilyPresentationFacts> &out) const
    {
        out.Clear();
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            const Record *record = records_[i];
            if(!record)
                continue;

            presentation::FamilyPresentationFacts fact{};
            if(GetPresentationFacts(record->id, fact))
                out.Add(fact);
        }
        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            const MountRecord *record = mount_records_[i];
            if(!record)
                continue;

            presentation::FamilyPresentationFacts fact{};
            if(GetPresentationFacts(record->identity, fact))
                out.Add(fact);
        }
    }

    void DynamicMeshRenderPipeline::GetPipelineStats(DynamicMeshPipelineStats &out) const
    {
        out = DynamicMeshPipelineStats{};
        out.record_count = static_cast<uint32_t>(records_.GetCount());
        out.pending_retirement = static_cast<uint32_t>(retired_.GetCount());
        out.owned_rows = static_cast<uint32_t>(owned_rows_.GetCount());
        out.free_rows = static_cast<uint32_t>(free_rows_.GetCount());
        out.pooled_buffers = CountPooledResources();
        out.version_buffer_creations = version_buffer_creations_;
        out.version_buffer_reuses = version_buffer_reuses_;

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            const Record *record = records_[i];
            if(!record)
                continue;
            if(record->active)
                ++out.active_records;
            if(record->current)
                ++out.live_versions;
        }
        out.record_count += static_cast<uint32_t>(mount_records_.GetCount());
        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            const MountRecord *record = mount_records_[i];
            if(!record)
                continue;
            if(record->mounted)
                ++out.active_records;
            if(record->current)
                ++out.live_versions;
        }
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

        ::hgl::render::vulkan::BufferRangePoolConfig transform_pool_config;
        transform_pool_config.initial_block_bytes = 4096ull;
        transform_pool_config.max_total_bytes = 1024ull * 1024ull;
        transform_pool_config.max_ranges = 1024u;
        transform_pool_config.alignment = 16u;
        if(!transform_index_pool_.Init(device_, transform_pool_config,
                                       "ECS:DynamicMesh:TransformIndexPool"))
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法初始化变换索引范围池");
            Shutdown();
            return false;
        }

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
        request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
        request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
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
        pipeline_config_.cull_mode = ::hgl::mtl::MaterialCullMode::None;

        const math::Matrix4f identity = math::Identity4f;
        uint32_t one_draw = 1u;
        identity_l2w_ = device_->CreateSSBO("ECS:DynamicMesh:IdentityL2W", sizeof(math::Matrix4f));
        // DynamicMesh dispatches exactly one instance per record (task groupCountY = 1), so the
        // single-entry index table is only ever addressed with gl_InstanceIndex 0.
        identity_l2w_index_ = device_->CreateSSBO("ECS:DynamicMesh:IdentityL2WIndex", sizeof(uint32_t));
        draw_count_buffer_ = device_->CreateINBO("ECS:DynamicMesh:DrawCount", sizeof(uint32_t), &one_draw);

        if(!identity_l2w_ || !identity_l2w_index_ || !draw_count_buffer_)
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法创建单位变换或间接计数缓冲");
            Shutdown();
            return false;
        }

        if(::hgl::render::vulkan::GPUBuffer *gpu = identity_l2w_->GetGPUBuffer())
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

        if(::hgl::render::vulkan::GPUBuffer *gpu = identity_l2w_index_->GetGPUBuffer())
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

        if(!DeclareSharedBufferCoverage())
        {
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] 无法声明共享缓冲用途覆盖");
            Shutdown();
            return false;
        }

        initialized_ = true;
        ++geometry_resource_epoch_;
        if(geometry_resource_epoch_ == 0u)
            geometry_resource_epoch_ = 1u;
        return true;
    }

    bool DynamicMeshRenderPipeline::DeclareSharedBufferCoverage()
    {
        if(!device_ || !identity_l2w_ || !identity_l2w_index_ || !draw_count_buffer_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        return index->DeclareFullCoverage(identity_l2w_->GetResourceIdentity())
            && index->DeclareFullCoverage(identity_l2w_index_->GetResourceIdentity())
            && index->DeclareFullCoverage(draw_count_buffer_->GetResourceIdentity());
    }

    bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()
    {
        if(!device_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        // 共享缓冲与版本成员一样必须先闭入；部分成功时重试幂等。
        return (!identity_l2w_ || index->CloseIdentity(identity_l2w_->GetResourceIdentity()))
            && (!identity_l2w_index_ || index->CloseIdentity(identity_l2w_index_->GetResourceIdentity()))
            && (!draw_count_buffer_ || index->CloseIdentity(draw_count_buffer_->GetResourceIdentity()));
    }

    bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()
    {
        if(!device_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        const auto is_empty = [index](const ::hgl::render::vulkan::Buffer *buffer) -> bool
        {
            if(!buffer)
                return true;
            const ::hgl::render::vulkan::ResourceIdentity identity = buffer->GetResourceIdentity();
            if(!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                return false;
            ::hgl::render::vulkan::UseIndexReport report{};
            const ::hgl::render::vulkan::UseIndexVerdict verdict = index->Query(identity, report);
            return (verdict == ::hgl::render::vulkan::UseIndexVerdict::Empty || verdict == ::hgl::render::vulkan::UseIndexVerdict::Complete)
                && report.fully_covered && !report.coverage_lost &&
                report.held == 0u && report.recording == 0u && report.resubmittable == 0u &&
                report.live_submits == 0u && report.unproven == 0u &&
                report.snapshot_ref_failed == 0u;
        };

        return is_empty(identity_l2w_) && is_empty(identity_l2w_index_) && is_empty(draw_count_buffer_);
    }

    bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()
    {
        if(!device_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        bool ok = true;
        const auto forget = [index, &ok](const ::hgl::render::vulkan::Buffer *buffer) -> void
        {
            if(!buffer)
                return;
            const ::hgl::render::vulkan::ResourceIdentity identity = buffer->GetResourceIdentity();
            index->Forget(identity);
            ::hgl::render::vulkan::UseIndexReport report{};
            if(index->Query(identity, report) != ::hgl::render::vulkan::UseIndexVerdict::Unindexed)
                ok = false;
        };
        forget(identity_l2w_);
        forget(identity_l2w_index_);
        forget(draw_count_buffer_);
        return ok;
    }

    bool DynamicMeshRenderPipeline::PrepareFrame()
    {
        if(!context_)
            return false;

        const uint32_t frame = context_->Runner().FrameCache().frame_serial;
        if(prepared_frame_ == frame)
            return true;

        prepared_frame_ = frame;
        if(frame_telemetry_enabled_)
        {
            frame_telemetry_ = DynamicMeshFrameTelemetry{};
            frame_telemetry_.enabled = true;
            frame_telemetry_.frame_serial = frame;
        }
        {
            auto *profile_runtime = profile::RenderProfileRuntime::Current();
            profile::SpanContext profile_context;
            if (profile_runtime)
                profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                    static_cast<uint64_t>(profile::RenderProfileMetric::ElementRetire), 0);
            profile::RenderProfileScope profile_scope(profile_runtime,
                profile::RenderProfileMetric::ElementRetire, profile_context);
            PumpRetiredVersions();
        }
        return true;
    }

    bool DynamicMeshRenderPipeline::AcquireRow(uint32_t &out_row_id)
    {
        out_row_id = 0u;
        if(free_rows_.GetCount() > 0)
        {
            const int last = free_rows_.GetCount() - 1;
            out_row_id = free_rows_[last];
            free_rows_.Delete(last);
            if(out_row_id != 0u)
                return true;
        }

        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if(!pool)
            return false;

        ::hgl::mtl::MeshDrawParams empty{};
        const uint32_t id = pool->Acquire(empty);
        if(id == 0u)
            return false;

        owned_rows_.Add(id);
        out_row_id = id;
        return true;
    }

    void DynamicMeshRenderPipeline::ReturnRowToFreeList(const uint32_t row_id)
    {
        if(row_id == 0u)
            return;

        for(int i = 0; i < free_rows_.GetCount(); ++i)
            if(free_rows_[i] == row_id)
                return;

        free_rows_.Add(row_id);
    }

    bool DynamicMeshRenderPipeline::DeclareVersionUseCoverage(Version &version)
    {
        if(!device_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        if(version_use_mode_ == VersionUseMode::Composite)
        {
            if(!version.position_vab || !version.color_vab || !version.ibo
             || !version.command_buffer || !version.task_buffer)
                return false;

            const ::hgl::render::vulkan::ResourceIdentity members[5] = {
                version.position_vab->GetResourceIdentity(),
                version.color_vab->GetResourceIdentity(),
                version.ibo->GetResourceIdentity(),
                version.command_buffer->GetResourceIdentity(),
                version.task_buffer->GetResourceIdentity()
            };
            ::hgl::render::vulkan::ResourceVersionCredential credential;
            const ::hgl::render::vulkan::FrameDiag build = version_authority_.BeginBuild(members, 5u, *index, credential);
            if(!build.Ok())
                return false;

            const ::hgl::render::vulkan::FrameDiag published = version_authority_.Publish(credential, *index);
            if(!published.Ok())
            {
                version_authority_.AbortBuild(credential);
                return false;
            }

            version.version_credential = credential;
            version.composite = true;
            if (frame_telemetry_enabled_) ++frame_telemetry_.coverage_declarations;
            return true;
        }

        version.composite = false;
        const bool covered = version.position_vab && index->DeclareFullCoverage(version.position_vab->GetResourceIdentity())
            && version.color_vab && index->DeclareFullCoverage(version.color_vab->GetResourceIdentity())
            && version.ibo && index->DeclareFullCoverage(version.ibo->GetResourceIdentity())
            && version.command_buffer && index->DeclareFullCoverage(version.command_buffer->GetResourceIdentity())
            && version.task_buffer && index->DeclareFullCoverage(version.task_buffer->GetResourceIdentity());
        if(covered)
            if (frame_telemetry_enabled_) ++frame_telemetry_.coverage_declarations;
        return covered;
    }

    bool DynamicMeshRenderPipeline::CloseVersionUseAdmission(Version &version)
    {
        if(version.identity_closed)
            return true;
        if(!device_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        if(version.composite)
        {
            const ::hgl::render::vulkan::FrameDiag retired = version_authority_.BeginRetire(version.version_credential, *index);
            version.identity_closed = retired.Ok();
            return version.identity_closed;
        }

        const bool closed = version.position_vab && index->CloseIdentity(version.position_vab->GetResourceIdentity())
            && version.color_vab && index->CloseIdentity(version.color_vab->GetResourceIdentity())
            && version.ibo && index->CloseIdentity(version.ibo->GetResourceIdentity())
            && version.command_buffer && index->CloseIdentity(version.command_buffer->GetResourceIdentity())
            && version.task_buffer && index->CloseIdentity(version.task_buffer->GetResourceIdentity());
        version.identity_closed = closed;
        return closed;
    }

    bool DynamicMeshRenderPipeline::VersionUseIsRetired(Version &version)
    {
        if(!version.identity_closed || !device_)
            return false;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;

        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;

        if(version.composite)
            return version_authority_.TryReclaim(version.version_credential, *index).Ok();

        const auto is_empty = [index](const ::hgl::render::vulkan::BufferOwner *owner)
        {
            if(!owner)
                return false;

            const ::hgl::render::vulkan::ResourceIdentity identity = owner->GetResourceIdentity();
            if(!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                return false;

            ::hgl::render::vulkan::UseIndexReport report{};
            const ::hgl::render::vulkan::UseIndexVerdict verdict = index->Query(identity, report);
            return (verdict == ::hgl::render::vulkan::UseIndexVerdict::Empty || verdict == ::hgl::render::vulkan::UseIndexVerdict::Complete)
                && report.fully_covered && !report.coverage_lost &&
                report.held == 0u && report.recording == 0u && report.resubmittable == 0u &&
                report.live_submits == 0u && report.unproven == 0u &&
                report.snapshot_ref_failed == 0u;
        };

        return is_empty(version.position_vab)
            && is_empty(version.color_vab)
            && is_empty(version.ibo)
            && is_empty(version.command_buffer)
            && is_empty(version.task_buffer);
    }

    void DynamicMeshRenderPipeline::ForgetVersionIdentities(Version &version)
    {
        if(version.composite)
            return;
        if(!device_)
            return;

        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr ? attr->AcquireUseIndexForRetirement() : ::hgl::render::vulkan::ResourceUseIndexAccess();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return;

        if(version.position_vab)
            index->Forget(version.position_vab->GetResourceIdentity());
        if(version.color_vab)
            index->Forget(version.color_vab->GetResourceIdentity());
        if(version.ibo)
            index->Forget(version.ibo->GetResourceIdentity());
        if(version.command_buffer)
            index->Forget(version.command_buffer->GetResourceIdentity());
        if(version.task_buffer)
            index->Forget(version.task_buffer->GetResourceIdentity());
        version.identity_closed = false;
    }

    void DynamicMeshRenderPipeline::DestroyVersionResources(Version &version, const bool forget_identities)
    {
        if(forget_identities)
            ForgetVersionIdentities(version);

        if(version.position_vab)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(version.position_vab);
            version.position_vab = nullptr;
        }
        if(version.color_vab)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(version.color_vab);
            version.color_vab = nullptr;
        }
        if(version.ibo)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(version.ibo);
            version.ibo = nullptr;
        }
        if(version.command_buffer)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(version.command_buffer);
            version.command_buffer = nullptr;
        }
        if(version.task_buffer)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(version.task_buffer);
            version.task_buffer = nullptr;
        }
    }

    ::hgl::render::vulkan::VertexAttribBuffer *DynamicMeshRenderPipeline::TakePooledVertexAttribBuffer(ValueArray<PooledVertexAttribBuffer> &pool, const uint32_t capacity)
    {
        for(int i = 0; i < pool.GetCount(); ++i)
        {
            if(pool[i].buffer && pool[i].capacity == capacity)
            {
                ::hgl::render::vulkan::VertexAttribBuffer *buffer = pool[i].buffer;
                pool.DeleteSwap(i);
                return buffer;
            }
        }
        return nullptr;
    }

    void DynamicMeshRenderPipeline::ReturnPooledVertexAttribBuffer(ValueArray<PooledVertexAttribBuffer> &pool,
                                                    ::hgl::render::vulkan::VertexAttribBuffer *buffer,
                                                    const uint32_t capacity)
    {
        if(!buffer)
            return;

        if(pool.GetCount() >= static_cast<int>(kMaxPooledBuffersPerKind))
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffer);
            return;
        }

        PooledVertexAttribBuffer entry{};
        entry.buffer = buffer;
        entry.capacity = capacity;
        pool.Add(entry);
    }

    ::hgl::render::vulkan::IndexBuffer *DynamicMeshRenderPipeline::TakePooledIBO(const uint32_t capacity)
    {
        for(int i = 0; i < pooled_index_buffers_.GetCount(); ++i)
        {
            if(pooled_index_buffers_[i].buffer && pooled_index_buffers_[i].capacity == capacity)
            {
                ::hgl::render::vulkan::IndexBuffer *buffer = pooled_index_buffers_[i].buffer;
                pooled_index_buffers_.DeleteSwap(i);
                return buffer;
            }
        }
        return nullptr;
    }

    void DynamicMeshRenderPipeline::ReturnPooledIBO(::hgl::render::vulkan::IndexBuffer *buffer, const uint32_t capacity)
    {
        if(!buffer)
            return;

        if(pooled_index_buffers_.GetCount() >= static_cast<int>(kMaxPooledBuffersPerKind))
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffer);
            return;
        }

        PooledIBO entry{};
        entry.buffer = buffer;
        entry.capacity = capacity;
        pooled_index_buffers_.Add(entry);
    }

    ::hgl::render::vulkan::Buffer *DynamicMeshRenderPipeline::TakePooledBuffer(ValueArray<::hgl::render::vulkan::Buffer *> &pool)
    {
        if(pool.IsEmpty())
            return nullptr;

        const int last = pool.GetCount() - 1;
        ::hgl::render::vulkan::Buffer *buffer = pool[last];
        pool.Delete(last);
        return buffer;
    }

    void DynamicMeshRenderPipeline::ReturnPooledBuffer(ValueArray<::hgl::render::vulkan::Buffer *> &pool, ::hgl::render::vulkan::Buffer *buffer)
    {
        if(!buffer)
            return;

        if(pool.GetCount() >= static_cast<int>(kMaxPooledBuffersPerKind))
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffer);
            return;
        }

        pool.Add(buffer);
    }

    void DynamicMeshRenderPipeline::RecycleVersionResources(Version &version)
    {
        ForgetVersionIdentities(version);

        if(version.position_vab)
        {
            ReturnPooledVertexAttribBuffer(pooled_position_vabs_, version.position_vab, version.vertex_capacity);
            version.position_vab = nullptr;
        }
        if(version.color_vab)
        {
            ReturnPooledVertexAttribBuffer(pooled_color_vabs_, version.color_vab, version.vertex_capacity);
            version.color_vab = nullptr;
        }
        if(version.ibo)
        {
            ReturnPooledIBO(version.ibo, version.index_capacity);
            version.ibo = nullptr;
        }
        if(version.command_buffer)
        {
            ReturnPooledBuffer(pooled_command_buffers_, version.command_buffer);
            version.command_buffer = nullptr;
        }
        if(version.task_buffer)
        {
            ReturnPooledBuffer(pooled_task_buffers_, version.task_buffer);
            version.task_buffer = nullptr;
        }
        version.identity_closed = false;
    }

    void DynamicMeshRenderPipeline::DestroyPooledResources()
    {
        for(int i = 0; i < pooled_position_vabs_.GetCount(); ++i)
            if(pooled_position_vabs_[i].buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(pooled_position_vabs_[i].buffer);
        pooled_position_vabs_.Clear();

        for(int i = 0; i < pooled_color_vabs_.GetCount(); ++i)
            if(pooled_color_vabs_[i].buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(pooled_color_vabs_[i].buffer);
        pooled_color_vabs_.Clear();

        for(int i = 0; i < pooled_index_buffers_.GetCount(); ++i)
            if(pooled_index_buffers_[i].buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(pooled_index_buffers_[i].buffer);
        pooled_index_buffers_.Clear();

        for(int i = 0; i < pooled_command_buffers_.GetCount(); ++i)
            if(pooled_command_buffers_[i])
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(pooled_command_buffers_[i]);
        pooled_command_buffers_.Clear();

        for(int i = 0; i < pooled_task_buffers_.GetCount(); ++i)
            if(pooled_task_buffers_[i])
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(pooled_task_buffers_[i]);
        pooled_task_buffers_.Clear();
    }

    uint32_t DynamicMeshRenderPipeline::CountPooledResources() const
    {
        return static_cast<uint32_t>(pooled_position_vabs_.GetCount()
            + pooled_color_vabs_.GetCount()
            + pooled_index_buffers_.GetCount()
            + pooled_command_buffers_.GetCount()
            + pooled_task_buffers_.GetCount());
    }

    bool DynamicMeshRenderPipeline::CreateVersion(const uint32_t record_id,
                                                  const AnsiString &name,
                                                  const DynamicMeshData &data,
                                                  const uint64_t revision,
                                                  Version *&out_version)
    {
        out_version = nullptr;
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementBuild), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementBuild, profile_context);
        if (frame_telemetry_enabled_) ++frame_telemetry_.build_calls;
        if(!device_ || !context_)
            return false;

        const uint32_t vc = data.GetVertexCount();
        const uint32_t ic = data.GetIndexCount();
        if(vc == 0u || ic == 0u)
            return false;

        const uint32_t groups = (ic + kMeshGroupElements - 1u) / kMeshGroupElements;
        if(groups == 0u || groups > kMaxDispatchGroups)
            return false;

        const uint32_t vcap = RoundUpCapacity(vc, kVertexCapacityGranule);
        const uint32_t icap = RoundUpCapacity(ic, kIndexCapacityGranule);
        if(vcap == 0u || icap == 0u || vcap < vc || icap < ic)
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if(!pool)
            return false;

        Version version{};
        version.owner_record_id = record_id;
        version.vertex_capacity = vcap;
        version.index_capacity = icap;
        version.vertex_count = vc;
        version.index_count = ic;
        version.draw_groups = groups;
        version.revision = revision;
        version.bounds = data.GetBounds();

        bool row_acquired = false;
        const auto discard = [&]()
        {
            RecycleVersionResources(version);
            if(row_acquired)
            {
                ReturnRowToFreeList(version.row_id);
                version.row_id = 0u;
            }
        };

        version.position_vab = TakePooledVertexAttribBuffer(pooled_position_vabs_, vcap);
        if(!version.position_vab)
        {
            version.position_vab = device_->CreateVertexAttribBuffer(::hgl::render::vulkan::ObjectNameBuilder(name + ":DynamicPosition"),
                                                      VK_FORMAT_R32G32B32_SFLOAT, vcap, nullptr,
                                                      ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
            ++version_buffer_creations_;
        }
        else
        {
            ++version_buffer_reuses_;
            if (frame_telemetry_enabled_) ++frame_telemetry_.version_buffer_reuses;
        }
        version.color_vab = TakePooledVertexAttribBuffer(pooled_color_vabs_, vcap);
        if(!version.color_vab)
        {
            version.color_vab = device_->CreateVertexAttribBuffer(::hgl::render::vulkan::ObjectNameBuilder(name + ":DynamicColor"),
                                                   VK_FORMAT_R32G32B32A32_SFLOAT, vcap, nullptr,
                                                   ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
            ++version_buffer_creations_;
        }
        else
        {
            ++version_buffer_reuses_;
            if (frame_telemetry_enabled_) ++frame_telemetry_.version_buffer_reuses;
        }
        version.ibo = TakePooledIBO(icap);
        if(!version.ibo)
        {
            version.ibo = device_->CreateIndexBuffer(::hgl::render::vulkan::ObjectNameBuilder(name + ":DynamicIndex"),
                                             ::hgl::render::vulkan::IndexType::U32, icap, nullptr,
                                             ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
            ++version_buffer_creations_;
        }
        else
        {
            ++version_buffer_reuses_;
            if (frame_telemetry_enabled_) ++frame_telemetry_.version_buffer_reuses;
        }
        version.command_buffer = TakePooledBuffer(pooled_command_buffers_);
        if(!version.command_buffer)
        {
            version.command_buffer = device_->CreateSSBO(name + ":DynamicDrawCommand",
                                                         sizeof(::hgl::mtl::MeshDrawCommand), nullptr,
                                                         ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible,
                                                         ::hgl::render::vulkan::SharingMode::Exclusive,
                                                         ::hgl::render::vulkan::BufferUpdateClass::Default);
            ++version_buffer_creations_;
        }
        else
        {
            ++version_buffer_reuses_;
            if (frame_telemetry_enabled_) ++frame_telemetry_.version_buffer_reuses;
        }
        version.task_buffer = TakePooledBuffer(pooled_task_buffers_);
        if(!version.task_buffer)
        {
            version.task_buffer = device_->CreateINBO(name + ":DynamicTaskIndirect",
                                                      sizeof(VkDrawMeshTasksIndirectCommandEXT), nullptr,
                                                      ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible,
                                                      ::hgl::render::vulkan::SharingMode::Exclusive,
                                                      ::hgl::render::vulkan::BufferUpdateClass::Default);
            ++version_buffer_creations_;
        }
        else
        {
            ++version_buffer_reuses_;
            if (frame_telemetry_enabled_) ++frame_telemetry_.version_buffer_reuses;
        }

        if(next_fault_ == FaultInjection::AfterBufferAllocation)
        {
            next_fault_ = FaultInjection::None;
            discard();
            return false;
        }

        if(!version.position_vab || !version.color_vab || !version.ibo
         || !version.command_buffer || !version.task_buffer)
        {
            discard();
            return false;
        }

        ::hgl::render::vulkan::TypedArrayView3f positions(version.position_vab, 0, vc);
        ::hgl::render::vulkan::TypedArrayView4f colors(version.color_vab, 0, vc);
        ::hgl::render::vulkan::TypedArrayView<::hgl::render::vulkan::RawDataAccess<uint32_t>> indices(version.ibo, 0, ic);
        if(!positions.IsValid() || !colors.IsValid() || !indices.IsValid())
        {
            discard();
            return false;
        }

        for(uint32_t i = 0u; i < vc; ++i)
        {
            const DynamicMeshVertex &vertex = data.GetVertices()[i];
            if(!positions->Write(vertex.position[0], vertex.position[1], vertex.position[2])
             || !colors->Write(vertex.color[0], vertex.color[1], vertex.color[2], vertex.color[3]))
            {
                discard();
                return false;
            }
        }

        if(!indices->WriteData(data.GetIndices(), ic))
        {
            discard();
            return false;
        }

        if(!AcquireRow(version.row_id))
        {
            discard();
            return false;
        }
        row_acquired = true;

        if(next_fault_ == FaultInjection::AfterRowAcquisition)
        {
            next_fault_ = FaultInjection::None;
            discard();
            return false;
        }

        ::hgl::mtl::MeshDrawParams params{};
        params.is_indexed = 1u;
        params.index_count = ic;
        params.vertex_count = vc;
        params.data_index_count = ic;
        params.data_vertex_count = vc;
        params.index_base = 0u;
        params.vertex_base = 0u;
        params.first_instance = 0u;
        params.addr_position = device_->GetBufferDeviceAddressAligned16(version.position_vab->GetVkBuffer());
        params.addr_color = device_->GetBufferDeviceAddressAligned16(version.color_vab->GetVkBuffer());
        params.addr_index = device_->GetBufferDeviceAddressAligned16(version.ibo->GetVkBuffer());
        if(params.addr_position == 0u || params.addr_color == 0u || params.addr_index == 0u
         || !pool->Write(version.row_id, params))
        {
            discard();
            return false;
        }

        ::hgl::mtl::GeometryAABB aabb{};
        const auto &src_bounds = version.bounds.aabb;
        if(src_bounds.IsValid())
        {
            const auto center = src_bounds.GetCenter();
            const auto extent = src_bounds.GetExtent();
            aabb.center[0] = center.x;
            aabb.center[1] = center.y;
            aabb.center[2] = center.z;
            aabb.center[3] = src_bounds.GetDiagonal() * 0.5f;
            aabb.extents[0] = extent.x;
            aabb.extents[1] = extent.y;
            aabb.extents[2] = extent.z;
        }
        else
        {
            aabb.center[3] = GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;
        }
        if(!pool->WriteGeometryAABB(version.row_id, aabb))
        {
            discard();
            return false;
        }

        ::hgl::render::vulkan::GPUBuffer *command_gpu = version.command_buffer->GetGPUBuffer();
        auto *command = command_gpu ? static_cast<::hgl::mtl::MeshDrawCommand *>(
            command_gpu->Map(0, sizeof(::hgl::mtl::MeshDrawCommand))) : nullptr;
        if(!command)
        {
            discard();
            return false;
        }
        command->geometry_id = version.row_id;
        command->first_instance = 0u;
        command_gpu->Unmap();

        ::hgl::render::vulkan::GPUBuffer *task_gpu = version.task_buffer->GetGPUBuffer();
        auto *task = task_gpu ? static_cast<VkDrawMeshTasksIndirectCommandEXT *>(
            task_gpu->Map(0, sizeof(VkDrawMeshTasksIndirectCommandEXT))) : nullptr;
        if(!task)
        {
            discard();
            return false;
        }
        task->groupCountX = groups;
        task->groupCountY = 1u;
        task->groupCountZ = 1u;
        task_gpu->Unmap();

        if(next_fault_ == FaultInjection::CoverageDeclaration)
        {
            next_fault_ = FaultInjection::None;
            discard();
            return false;
        }

        Version *slot = versions_.Create();
        if(!slot)
        {
            discard();
            return false;
        }

        if(!DeclareVersionUseCoverage(version))
        {
            versions_.Remove(slot);
            discard();
            return false;
        }
        *slot = static_cast<Version &&>(version);
        out_version = slot;
        if (frame_telemetry_enabled_) ++frame_telemetry_.build_succeeded;
        return true;
    }

    void DynamicMeshRenderPipeline::ScheduleVersionRetirement(Version *version)
    {
        if(!version)
            return;

        retired_.Add(version);
        EnsureMountRetirePumpActivity();
        CloseVersionUseAdmission(*version);
    }

    void DynamicMeshRenderPipeline::PumpRetiredVersions()
    {
        if (frame_telemetry_enabled_) ++frame_telemetry_.retire_pumps;
        if(retired_.IsEmpty() || !device_)
        {
            if (frame_telemetry_enabled_)
                frame_telemetry_.retire_backlog = static_cast<uint32_t>(retired_.GetCount());
            return;
        }

        for(int i = retired_.GetCount() - 1; i >= 0; --i)
        {
            Version *version = retired_[i];
            if(!version)
            {
                retired_.DeleteSwap(i);
                continue;
            }

            if(!CloseVersionUseAdmission(*version))
            {
                if (frame_telemetry_enabled_) ++frame_telemetry_.retire_blocked;
                continue;
            }
            if(!VersionUseIsRetired(*version))
            {
                if (frame_telemetry_enabled_) ++frame_telemetry_.retire_blocked;
                continue;
            }

            const uint32_t row_id = version->row_id;
            retired_.DeleteSwap(i);
            RecycleVersionResources(*version);
            versions_.Remove(version);
            if (frame_telemetry_enabled_) ++frame_telemetry_.retire_reclaimed;

            if(row_id != 0u)
                ReturnRowToFreeList(row_id);

            // A reclaimed version changed the available resource state; retryable
            // mount failures may now make one new attempt on the latest request.
            ++geometry_resource_epoch_;
            if(geometry_resource_epoch_ == 0u)
                geometry_resource_epoch_ = 1u;

            ReapRetiredRecords();
        }
        if(retired_.IsEmpty())
            ReleaseMountRetirePumpActivity();
        if (frame_telemetry_enabled_)
            frame_telemetry_.retire_backlog = static_cast<uint32_t>(retired_.GetCount());
    }

    void DynamicMeshRenderPipeline::ReapRetiredRecords()
    {
        for(int i = records_.GetCount() - 1; i >= 0; --i)
        {
            Record *record = records_[i];
            if(!record || record->active || record->current)
                continue;

            bool referenced = false;
            for(int j = 0; j < retired_.GetCount(); ++j)
            {
                if(retired_[j] && retired_[j]->owner_record_id == record->id)
                {
                    referenced = true;
                    break;
                }
            }

            if(!referenced)
                records_.DeleteAt(i);
        }
        ReleaseMountRetirePumpActivity();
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
            if(record.current)
            {
                ScheduleVersionRetirement(record.current);
                record.current = nullptr;
            }

            record.draw_vertex_count = 0u;
            record.draw_index_count = 0u;
            record.draw_groups = 0u;
            record.drawable = false;
            record.culled = false;
            record.published_bounds.Clear();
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

        Version *candidate = nullptr;
        if(!CreateVersion(record.id, record.name, data, record.revision, candidate))
        {
            record.last_sync_ok = false;
            record.last_status = DynamicMeshStatus::NotValidated;
            record.dirty = true;
            return false;
        }

        if(record.current)
            ScheduleVersionRetirement(record.current);

        record.current = candidate;
        record.draw_vertex_count = candidate->vertex_count;
        record.draw_index_count = candidate->index_count;
        record.draw_groups = candidate->draw_groups;
        record.drawable = true;
        record.culled = false;
        record.published_bounds = candidate->bounds;
        record.published_revision = record.revision;
        record.dirty = false;
        record.last_sync_ok = true;
        record.last_status = DynamicMeshStatus::Ok;
        return true;
    }

    bool DynamicMeshRenderPipeline::PrepareMountCandidate(MountRecord &record, MountGeometryCandidate &candidate)
    {
        candidate = MountGeometryCandidate{};
        if(!record.mounted || !record.enabled || record.requested_revision == 0u || MountInputIsEmpty(record.input))
            return false;

        const DynamicMeshStatus validation = DynamicMeshData::Validate(
            record.input.GetVertices(), record.input.GetVertexCount(),
            record.input.GetIndices(), record.input.GetIndexCount());
        if(validation != DynamicMeshStatus::Ok)
        {
            MarkMountFailure(record, validation, DynamicMeshMountFailure::InvalidInput, false);
            return false;
        }

        const uint32_t index_count = record.input.GetIndexCount();
        const uint32_t groups = (index_count + kMeshGroupElements - 1u) / kMeshGroupElements;
        if(groups == 0u || groups > kMaxDispatchGroups)
        {
            MarkMountFailure(record, DynamicMeshStatus::PartOverflow, DynamicMeshMountFailure::InvalidInput, false);
            return false;
        }

        if(!initialized_)
        {
            MarkMountFailure(record, DynamicMeshStatus::NotValidated,
                record.current ? DynamicMeshMountFailure::ResourceUnavailable
                               : DynamicMeshMountFailure::NoInitialVersion, true);
            return false;
        }

        Version *version = nullptr;
        if(!CreateVersion(0u, record.name, record.input, record.requested_revision, version))
        {
            MarkMountFailure(record, DynamicMeshStatus::NotValidated,
                record.current ? DynamicMeshMountFailure::ResourceUnavailable
                               : DynamicMeshMountFailure::NoInitialVersion, true);
            return false;
        }

        version->mount_generation = record.identity.generation;
        candidate.version = version;
        candidate.identity = record.identity;
        candidate.request_revision = record.requested_revision;
        candidate.prepared = true;
        return true;
    }

    void DynamicMeshRenderPipeline::DiscardMountCandidate(MountGeometryCandidate &candidate)
    {
        if(candidate.version)
            ScheduleVersionRetirement(candidate.version);
        candidate = MountGeometryCandidate{};
    }

    bool DynamicMeshRenderPipeline::PublishMountCandidate(MountRecord &record, MountGeometryCandidate &candidate)
    {
        if(!candidate.prepared || !candidate.version || !candidate.identity.IsValid()
         || candidate.request_revision == 0u || candidate.request_revision != record.requested_revision
         || !(candidate.identity == record.identity) || !record.mounted || !record.enabled
         || MountInputIsEmpty(record.input))
        {
            DiscardMountCandidate(candidate);
            return false;
        }

        if(!context_ || !context_->IsComponentIdentityCurrent<DynamicMeshComponent>(candidate.identity))
        {
            DiscardMountCandidate(candidate);
            return false;
        }

        const Entity *entity = context_->GetEntity(candidate.identity.entity);
        const DynamicMeshComponent *component = entity ? entity->GetComponent<DynamicMeshComponent>() : nullptr;
        if(!component
         || !context_->IsComponentIdentityCurrent<DynamicMeshComponent>(candidate.identity)
         || !component->enabled
         || component->requested_revision != candidate.request_revision
         || component->last_status != DynamicMeshStatus::Ok
         || MountInputIsEmpty(component->data))
        {
            DiscardMountCandidate(candidate);
            return false;
        }

        Version *published_version = candidate.version;
        candidate.version = nullptr;
        candidate.prepared = false;

        if(record.current)
            ScheduleVersionRetirement(record.current);

        record.current = published_version;
        record.draw_vertex_count = published_version->vertex_count;
        record.draw_index_count = published_version->index_count;
        record.draw_groups = published_version->draw_groups;
        record.drawable = record.enabled && record.visible;
        record.culled = false;
        record.published_bounds = published_version->bounds;
        record.published_revision = candidate.request_revision;
        record.pending_build = false;
        record.retry_waiting = false;
        record.last_sync_ok = true;
        record.last_status = DynamicMeshStatus::Ok;
        record.last_failure = DynamicMeshMountFailure::None;
        return true;
    }

    bool DynamicMeshRenderPipeline::ResolveMountTransformBinding(MountRecord &record)
    {
        record.transform_binding = TransformReadBinding{};
        record.transform_bound = false;
        if(!context_ || !transform_index_pool_.IsReady())
            return false;

        const TransformID transform_id = context_->Spatial().GetTransformID(record.identity.entity);
        TransformID handles[1];
        const TransformID *handle_ptr = nullptr;
        uint32_t handle_count = 0u;
        bool allow_identity = false;
        if(IsValidTransformID(transform_id))
        {
            handles[0] = transform_id;
            handle_ptr = handles;
            handle_count = 1u;
        }
        else
        {
            allow_identity = true;
        }

        AnsiString reason;
        if(!ResolveTransformReadBinding(*context_, transform_index_pool_,
                                        handle_ptr, handle_count, 0u, allow_identity,
                                        record.transform_binding, reason))
            return false;
        record.transform_bound = record.transform_binding.IsValid();
        return record.transform_bound;
    }

    void DynamicMeshRenderPipeline::RefreshMountVisibilityAndTransforms()
    {
        if(!context_)
            return;

        context_->ForEachAliveEntity([this](const Entity *entity)
        {
            if(!entity)
                return;
            const DynamicMeshComponent *component = entity->GetComponent<DynamicMeshComponent>();
            if(!component)
                return;
            ObserveMountedComponent(component->GetIdentity(ComponentType::DynamicMesh));
        });

        for(int i = mount_records_.GetCount() - 1; i >= 0; --i)
        {
            MountRecord *record = mount_records_[i];
            if(!record)
                continue;
            const ComponentRow::Identity identity = record->identity;
            if(!context_->IsComponentIdentityCurrent<DynamicMeshComponent>(identity))
                HandleComponentMountInvalidated(identity);
        }

        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            MountRecord *record = mount_records_[i];
            if(!record || !record->mounted)
                continue;
            const EntityID entity_id = record->identity.entity;
            const bool visible = context_->Spatial().IsEntityVisible(entity_id)
                && !context_->Spatial().IsEntityMainPassSuppressed(entity_id);
            SetMountVisible(record->identity, visible);
            if(transform_index_pool_.IsReady())
                ResolveMountTransformBinding(*record);
        }
        if(transform_index_pool_.IsReady())
            transform_index_pool_.Collect();
    }

    bool DynamicMeshRenderPipeline::MountBoundsCulled(const MountRecord &record, const math::Frustum &frustum) const
    {
        if(!record.current)
            return true;

        const BoundingVolumes &bv = record.current->bounds;
        if(!bv.aabb.IsValid())
            return false;

        math::Vector3f center = bv.bsphere.center;
        float radius = bv.bsphere.radius;
        if(context_)
        {
            const TransformAccessor transform =
                context_->Spatial().GetTransformByEntity(record.identity.entity);
            if(transform.IsValid())
            {
                const glm::mat4 world = transform.GetWorldMatrix();
                const glm::vec4 wc = world * glm::vec4(center.x, center.y, center.z, 1.0f);
                center = math::Vector3f(wc.x, wc.y, wc.z);
                const float sx = glm::length(glm::vec3(world[0]));
                const float sy = glm::length(glm::vec3(world[1]));
                const float sz = glm::length(glm::vec3(world[2]));
                const float scale = (sx > sy ? (sx > sz ? sx : sz) : (sy > sz ? sy : sz));
                radius *= scale;
            }
        }
        return frustum.SphereIn(center, radius) == math::Frustum::Scope::OUTSIDE;
    }

    bool DynamicMeshRenderPipeline::SyncMountRecord(MountRecord &record)
    {
        if(!MountRecordNeedsBuild(record))
            return false;

        ++record.build_attempts;
        record.last_attempt_revision = record.requested_revision;
        record.last_attempt_resource_epoch = geometry_resource_epoch_;

        MountGeometryCandidate candidate;
        if(!PrepareMountCandidate(record, candidate))
            return false;

        if(mount_before_publish_hook_)
            mount_before_publish_hook_(mount_before_publish_context_);

        return PublishMountCandidate(record, candidate);
    }

    void DynamicMeshRenderPipeline::RunBuild()
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementBatch), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementBatch, profile_context);
        if(!context_ || !PrepareFrame())
            return;

        if(shutdown_requested_)
            return;

        // Mount scan, invalidation, hierarchy visibility and transform resolution must
        // run before any geometry early-out so movement/hide/show never upload geometry.
        RefreshMountVisibilityAndTransforms();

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
        {
            for(int i = 0; i < mount_records_.GetCount(); ++i)
            {
                const MountRecord *record = mount_records_[i];
                if(record && MountRecordNeedsBuild(*record))
                {
                    need_gpu = true;
                    break;
                }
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
            for(int i = 0; i < mount_records_.GetCount(); ++i)
            {
                MountRecord *record = mount_records_[i];
                if(!record || !MountRecordNeedsBuild(*record))
                    continue;
                ++record->build_attempts;
                record->last_attempt_revision = record->requested_revision;
                record->last_attempt_resource_epoch = geometry_resource_epoch_;
                MarkMountFailure(*record, DynamicMeshStatus::NotValidated,
                    record->current ? DynamicMeshMountFailure::ResourceUnavailable
                                    : DynamicMeshMountFailure::NoInitialVersion, true);
            }
            return;
        }

        // Initialization creates the transform index pool after the earlier scan;
        // resolve mount bindings now so the first published version can draw this frame.
        RefreshMountVisibilityAndTransforms();

        uint64 profile_dirty_records = 0;
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->dirty)
                continue;

            ++profile_dirty_records;
            SyncRecord(*record);
        }
        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            MountRecord *record = mount_records_[i];
            if(!record || !MountRecordNeedsBuild(*record))
                continue;
            ++profile_dirty_records;
            SyncMountRecord(*record);
        }
        if (profile_runtime)
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           profile_dirty_records, reinterpret_cast<uint64_t>(this));
    }

    void DynamicMeshRenderPipeline::Render(RenderCmdBuffer *cmd)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementExecute), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementExecute, profile_context);
        if(!cmd || !context_ || !initialized_ || shutdown_requested_)
            return;

        if(frame_telemetry_enabled_)
        {
            frame_telemetry_.draw_records = 0u;
            frame_telemetry_.draw_groups = 0u;
            frame_telemetry_.shared_use_requests = 0u;
            frame_telemetry_.shared_draw_count_uses = 0u;
            frame_telemetry_.shared_identity_l2w_uses = 0u;
            frame_telemetry_.shared_identity_l2w_index_uses = 0u;
            frame_telemetry_.shared_resources = (draw_count_buffer_ ? 1u : 0u)
                + (identity_l2w_ ? 1u : 0u) + (identity_l2w_index_ ? 1u : 0u);
            frame_telemetry_.use_active_slots = 0u;
            frame_telemetry_.use_requests = 0u;
            frame_telemetry_.use_acquired = 0u;
            frame_telemetry_.use_reused = 0u;
            frame_telemetry_.use_rejected = 0u;
            frame_telemetry_.use_blocked = 0u;
            frame_telemetry_.use_released = 0u;
            frame_telemetry_.use_deps = 0u;
            frame_telemetry_.use_peak_active = 0u;
            frame_telemetry_.use_submits_live = 0u;
            frame_telemetry_.use_submits_bound = 0u;
            frame_telemetry_.use_index_calls = 0u;
            frame_telemetry_.use_index_failed = 0u;
            frame_telemetry_.use_rollbacks = 0u;
            frame_telemetry_.tx_refs_active = 0u;
            frame_telemetry_.tx_refs_acquired = 0u;
            frame_telemetry_.tx_deps_live = 0u;
            frame_telemetry_.tx_submits_bound = 0u;
            frame_telemetry_.tx_present = false;
        }

        ::hgl::render::vulkan::RenderPass *active_pass = nullptr;
        if(::hgl::render::vulkan::IRenderTarget *target = context_->Environment().GetRenderTarget())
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
            if(!record->active || !record->current || !record->drawable)
                continue;

            const BoundingVolumes &bv = record->current->bounds;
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

        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            MountRecord *record = mount_records_[i];
            if(!record)
                continue;

            record->culled = false;
            if(!record->mounted || !record->enabled || !record->visible
             || !record->current || !record->drawable || !record->transform_bound)
                continue;

            if(frustum_valid && MountBoundsCulled(*record, frustum))
            {
                record->culled = true;
                continue;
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
        ::hgl::render::vulkan::GPUBuffer *l2w_gpu = identity_l2w_ ? identity_l2w_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *l2w_index_gpu = identity_l2w_index_ ? identity_l2w_index_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *count_gpu = draw_count_buffer_ ? draw_count_buffer_->GetGPUBuffer() : nullptr;
        if(!l2w_gpu || !l2w_index_gpu || !count_gpu)
            return;

        const auto record_shared_use = [&](const ::hgl::render::vulkan::ResourceIdentity &identity, const char *label,
                                           const uint32_t shared_kind) -> bool
        {
            if(!detail::RecordBufferReadUse(cmd, identity, label))
                return false;
            if (frame_telemetry_enabled_) ++frame_telemetry_.shared_use_requests;
            if(shared_kind == 0u)
                if (frame_telemetry_enabled_) ++frame_telemetry_.shared_draw_count_uses;
            else if(shared_kind == 1u)
                if (frame_telemetry_enabled_) ++frame_telemetry_.shared_identity_l2w_uses;
            else
                if (frame_telemetry_enabled_) ++frame_telemetry_.shared_identity_l2w_index_uses;
            return true;
        };

        uint64 profile_draw_count = 0;
        uint64 profile_draw_groups = 0;
        const auto draw_version = [&](Version *version, const uint64_t sort_id,
                                      const bool raw_transform, const uint64_t raw_l2w,
                                      const uint64_t raw_l2w_index) -> void
        {
            if(!version)
                return;

            ::hgl::render::vulkan::GPUBuffer *command_gpu = version->command_buffer ? version->command_buffer->GetGPUBuffer() : nullptr;
            ::hgl::render::vulkan::GPUBuffer *task_gpu = version->task_buffer ? version->task_buffer->GetGPUBuffer() : nullptr;
            if(!version->position_vab || !version->color_vab || !version->ibo
             || !task_gpu || !command_gpu || version->draw_groups == 0u)
                return;

            bool used = false;
            {
                profile::SpanContext register_context;
                if(profile_runtime)
                    register_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                        static_cast<uint64_t>(profile::RenderProfileMetric::ElementRegisterUse), sort_id);
                profile::RenderProfileScope register_scope(profile_runtime,
                    profile::RenderProfileMetric::ElementRegisterUse, register_context);

                if(version->composite)
                {
                    ResourceLease version_lease;
                    const FrameDiag admitted = version_authority_.AcquireUse(
                        version->version_credential, cmd->GetUseSet(), ResourceUsage::Read, version_lease);
                    if(!admitted.Ok() || !version_lease.IsValid())
                    {
                        cmd->GetUseSet().PoisonUse("DynamicMesh:version", admitted.reason);
                        return;
                    }
                    used =
                        record_shared_use(draw_count_buffer_->GetResourceIdentity(), "DynamicMesh:draw-count", 0u)
                     && (raw_transform
                         || (record_shared_use(identity_l2w_->GetResourceIdentity(), "DynamicMesh:identity-l2w", 1u)
                             && record_shared_use(identity_l2w_index_->GetResourceIdentity(), "DynamicMesh:identity-l2w-index", 2u)));
                }
                else
                {
                    used =
                        detail::RecordBufferReadUse(cmd, version->position_vab->GetResourceIdentity(), "DynamicMesh:position")
                     && detail::RecordBufferReadUse(cmd, version->color_vab->GetResourceIdentity(), "DynamicMesh:color")
                     && detail::RecordBufferReadUse(cmd, version->ibo->GetResourceIdentity(), "DynamicMesh:index")
                     && detail::RecordBufferReadUse(cmd, version->command_buffer->GetResourceIdentity(), "DynamicMesh:draw-command")
                     && detail::RecordBufferReadUse(cmd, version->task_buffer->GetResourceIdentity(), "DynamicMesh:task-indirect")
                     && record_shared_use(draw_count_buffer_->GetResourceIdentity(), "DynamicMesh:draw-count", 0u)
                     && (raw_transform
                         || (record_shared_use(identity_l2w_->GetResourceIdentity(), "DynamicMesh:identity-l2w", 1u)
                             && record_shared_use(identity_l2w_index_->GetResourceIdentity(), "DynamicMesh:identity-l2w-index", 2u)));
                }
            }
            if(!used)
                return;

            {
                profile::SpanContext record_context;
                if(profile_runtime)
                    record_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                        static_cast<uint64_t>(profile::RenderProfileMetric::ElementRecord), sort_id);
                profile::RenderProfileScope record_scope(profile_runtime,
                    profile::RenderProfileMetric::ElementRecord, record_context);

                if(raw_transform)
                {
                    scene::PushRootAddressesWithRawTransform(cmd,
                                                             device_,
                                                             material_->GetPipelineLayout(),
                                                             addr_global,
                                                             addr_world,
                                                             command_gpu,
                                                             raw_l2w,
                                                             raw_l2w_index,
                                                             active_cam_row);
                }
                else
                {
                    scene::PushRootAddresses(cmd,
                                             device_,
                                             material_->GetPipelineLayout(),
                                             addr_global,
                                             addr_world,
                                             command_gpu,
                                             l2w_gpu,
                                             l2w_index_gpu,
                                             nullptr,
                                             0u,
                                             nullptr,
                                             nullptr,
                                             nullptr,
                                             active_cam_row);
                }

                cmd->DrawMeshTasksIndirectCount(task_gpu->GetVkDeviceBuffer(), 0,
                                                count_gpu->GetVkDeviceBuffer(), 0, 1u);
            }
            ++profile_draw_count;
            profile_draw_groups += version->draw_groups;
        };

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->current || !record->drawable || record->culled)
                continue;
            draw_version(record->current, record->id, false, 0u, 0u);
        }
        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            MountRecord *record = mount_records_[i];
            if(!record || !record->mounted || !record->enabled || !record->visible
             || !record->current || !record->drawable || record->culled
             || !record->transform_bound)
                continue;
            if(!context_->IsComponentIdentityCurrent<DynamicMeshComponent>(record->identity))
                continue;
            const Entity *entity = context_->GetEntity(record->identity.entity);
            const DynamicMeshComponent *component =
                entity ? entity->GetComponent<DynamicMeshComponent>() : nullptr;
            if(!component || !component->enabled
             || !context_->Spatial().IsEntityVisible(record->identity.entity)
             || context_->Spatial().IsEntityMainPassSuppressed(record->identity.entity))
                continue;

            uint64_t matrix_addr = 0u;
            uint64_t index_addr = 0u;
            if(!record->transform_binding.BindForRecord(*context_, cmd, matrix_addr, index_addr))
                continue;
            draw_version(record->current, record->identity.generation, true, matrix_addr, index_addr);
        }

        if(frame_telemetry_enabled_)
        {
            frame_telemetry_.draw_records = static_cast<uint32_t>(profile_draw_count);
            frame_telemetry_.draw_groups = static_cast<uint32_t>(profile_draw_groups);

            ResourceUseSetReport use_report{};
            cmd->GetUseSet().GetReport(use_report);
            frame_telemetry_.use_active_slots = use_report.uses_active;
            frame_telemetry_.use_requests = use_report.requests;
            frame_telemetry_.use_acquired = use_report.uses_acquired;
            frame_telemetry_.use_reused = use_report.hold_reused;
            frame_telemetry_.use_rejected = use_report.uses_rejected;
            frame_telemetry_.use_blocked = use_report.uses_blocked;
            frame_telemetry_.use_released = use_report.uses_released;
            frame_telemetry_.use_deps = use_report.deps_recorded;
            frame_telemetry_.use_peak_active = use_report.peak_active;
            frame_telemetry_.use_submits_live = use_report.submits_live;
            frame_telemetry_.use_submits_bound = use_report.submits_bound;
            frame_telemetry_.use_index_calls = use_report.index_register_calls;
            frame_telemetry_.use_index_failed = use_report.index_register_failed;
            frame_telemetry_.use_rollbacks = use_report.rollbacks;

            if(FrameSubmission *tx = cmd->GetUseSet().GetTransaction())
            {
                FrameSubmissionReport tx_report{};
                tx->GetReport(tx_report);
                frame_telemetry_.tx_present = true;
                frame_telemetry_.tx_refs_active = tx_report.refs_active;
                frame_telemetry_.tx_refs_acquired = tx_report.refs_acquired;
                frame_telemetry_.tx_deps_live = tx_report.deps_live;
                frame_telemetry_.tx_submits_bound = tx_report.submits_bound;
            }
        }

        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           profile_draw_count, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           profile_draw_groups, reinterpret_cast<uint64_t>(this));
        }
    }

    void DynamicMeshRenderPipeline::Shutdown()
    {
        bool has_resources = initialized_
            || material_
            || identity_l2w_
            || identity_l2w_index_
            || draw_count_buffer_
            || transform_index_pool_.IsReady()
            || retire_pump_activity_held_
            || !records_.IsEmpty()
            || !mount_records_.IsEmpty()
            || !versions_.IsEmpty()
            || !retired_.IsEmpty()
            || !owned_rows_.IsEmpty()
            || CountPooledResources() != 0u;

        if(!has_resources)
            return;

        // 关闭被推迟后不得继续对已闭入版本发起新绘制；保留 Pump 以推进证据收敛。
        shutdown_requested_ = true;

        // 设备静默已由关闭仲裁证明（或设备已丢失）：终态关闭路径允许在排空已提交工作后
        // 统一销毁，即使帧槽用途集合尚未被所有者 reset。正常运行期直接调用 Shutdown
        // 不享有该豁免，必须继续走下面的逐版本用途索引证据检查。
        const bool terminal_close_proof =
            device_ && (device_->IsQuiesceProven() || device_->IsDeviceLost());

        // 关闭必须先封住所有版本的用途准入；WaitIdle 只覆盖已经提交的 GPU 工作，
        // 不能证明「已录制但未提交」的命令不再引用版本资源。
        for(int i = 0; i < versions_.GetCount(); ++i)
        {
            Version *version = versions_[i];
            if(version && !CloseVersionUseAdmission(*version))
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：版本用途准入关闭未被记录，资源保留");
                return;
            }
        }
        if(!CloseSharedBufferUseAdmission())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：共享缓冲用途准入关闭未被记录，资源保留");
            return;
        }

        if(device_ && !device_->WaitIdle())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：GPU 完成未被证明，资源保留");
            return;
        }

        // 只有全部已关闭身份在用途索引中收敛到 Empty/Complete 才允许销毁并 Forget。
        // 仍处于录制/在途/不可证明状态的版本保持完整，等待命令所有者在后续重试前收敛。
        if(!terminal_close_proof)
        {
            for(int i = 0; i < versions_.GetCount(); ++i)
            {
                Version *version = versions_[i];
                if(version && !VersionUseIsRetired(*version))
                {
                    shutdown_deferred_ = true;
                    MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：版本仍有录制或在途用途，资源保留");
                    return;
                }
            }
        }
        else
        {
            // Device quiesce/device-lost only exempts the device from waiting for GPU
            // completion; it never proves that a logical holder released a PerItem buffer.
            for(int i = 0; i < versions_.GetCount(); ++i)
            {
                Version *version = versions_[i];
                if(version && !version->composite && !VersionUseIsRetired(*version))
                {
                    shutdown_deferred_ = true;
                    MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：终态下逐项版本仍有持有者或未收敛用途，资源保留");
                    return;
                }
            }
            ::hgl::render::vulkan::DeviceRuntimeState *attr = device_ ? device_->GetDevAttr() : nullptr;
            ::hgl::render::vulkan::ResourceUseIndexAccess access = attr ? attr->AcquireUseIndexForRetirement() : ::hgl::render::vulkan::ResourceUseIndexAccess();
            ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
            for(int i = 0; i < versions_.GetCount(); ++i)
            {
                Version *version = versions_[i];
                if(!version || !version->composite)
                    continue;
                if(!index)
                {
                    shutdown_deferred_ = true;
                    MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：终态回收取不到用途索引，资源保留");
                    return;
                }
                const ::hgl::render::vulkan::FrameDiag forced = version_authority_.ForceReclaimForTerminalClose(
                    version->version_credential, *index, true);
                if(!forced.Ok())
                {
                    shutdown_deferred_ = true;
                    MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：终态回收未完成({})，资源保留",
                               forced.reason ? forced.reason : "unknown");
                    return;
                }
            }
        }

        if(!SharedBuffersUseIsRetired())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：共享缓冲仍有录制或在途用途或证据缺失，资源保留");
            return;
        }
        if(!ForgetSharedBufferIdentities())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：共享缓冲身份注销未收敛，资源保留");
            return;
        }

        for(int i = 0; i < mount_records_.GetCount(); ++i)
        {
            if(mount_records_[i])
            {
                mount_records_[i]->transform_binding = TransformReadBinding{};
                mount_records_[i]->transform_bound = false;
            }
        }
        if(transform_index_pool_.IsReady())
        {
            if(!transform_index_pool_.Shutdown(terminal_close_proof))
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSRender, "[DynamicMeshRenderPipeline] Shutdown 推迟：变换索引范围证据未收敛，资源保留");
                return;
            }
            transform_index_pool_.Release();
        }

        prepared_frame_ = UINT32_MAX;

        for(int i = 0; i < versions_.GetCount(); ++i)
        {
            if(versions_[i])
                DestroyVersionResources(*versions_[i], true);
        }
        versions_.ClearAndDeallocate();
        retired_.Clear();
        free_rows_.Clear();
        records_.ClearAndDeallocate();
        mount_records_.ClearAndDeallocate();
        ReleaseMountRetirePumpActivity();
        mount_before_publish_hook_ = nullptr;
        mount_before_publish_context_ = nullptr;
        DestroyPooledResources();

        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if(pool)
        {
            for(int i = 0; i < owned_rows_.GetCount(); ++i)
                pool->ReleaseID(owned_rows_[i], UINT64_MAX);
        }
        owned_rows_.Clear();

        // 共享缓冲身份已在上方验证注销收敛，随后销毁载荷；五成员版本由其自身流程处理。
        if(identity_l2w_)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(identity_l2w_);
            identity_l2w_ = nullptr;
        }
        if(identity_l2w_index_)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(identity_l2w_index_);
            identity_l2w_index_ = nullptr;
        }
        if(draw_count_buffer_)
        {
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(draw_count_buffer_);
            draw_count_buffer_ = nullptr;
        }

        if(material_)
        {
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
        shutdown_requested_ = false;
        frame_telemetry_ = DynamicMeshFrameTelemetry{};
    }
}
