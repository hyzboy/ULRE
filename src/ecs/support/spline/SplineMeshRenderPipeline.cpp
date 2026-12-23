#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include<hgl/ecs/components/SplineMeshComponent.h>
#include<hgl/ecs/components/InstancedSplineMeshComponent.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/mtl/MaterialRecipe.h>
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
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/math/Vector.h>
#include<hgl/type/MemoryUtil.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/type/String.h>

#include<cmath>

using namespace hgl::scene;
using namespace hgl::mtl;
using namespace hgl::render::vulkan;

namespace hgl::ecs
{
    namespace
    {
        constexpr uint32_t kSplineGPUHeaderBytes = 32u;
        constexpr uint32_t kSplineGPUSectionBytes = 128u;

        struct SplineGPUHeaderCPU
        {
            uint32_t forward_axis = 1u;
            uint32_t section_count = 0u;
            uint32_t instance_stride_sections = 0u;
            uint32_t flags = 0u;
            float local_axis_min = -0.5f;
            float local_axis_max = 0.5f;
            float range_start = 0.0f;
            float range_end = 1.0f;
        };
        static_assert(sizeof(SplineGPUHeaderCPU) == kSplineGPUHeaderBytes, "spline header GPU layout");

        struct SplineGPUSectionCPU
        {
            float start_position[3];
            float end_position[3];
            float start_tangent[3];
            float end_tangent[3];
            float start_normal[3];
            float end_normal[3];
            float start_binormal[3];
            float end_binormal[3];
            float start_scale[3];
            float end_scale[3];
            float start_width;
            float end_width;
        };
        static_assert(sizeof(SplineGPUSectionCPU) == kSplineGPUSectionBytes, "spline section GPU layout");

        void CopyVec3(float out[3], const math::Vector3f &v)
        {
            out[0] = v.x;
            out[1] = v.y;
            out[2] = v.z;
        }

        SplineGPUSectionCPU PackSection(const hgl::curve::SplineMeshSection &s)
        {
            SplineGPUSectionCPU out{};
            CopyVec3(out.start_position, s.start_position);
            CopyVec3(out.end_position, s.end_position);
            CopyVec3(out.start_tangent, s.start_tangent);
            CopyVec3(out.end_tangent, s.end_tangent);
            CopyVec3(out.start_normal, s.start_normal);
            CopyVec3(out.end_normal, s.end_normal);
            CopyVec3(out.start_binormal, s.start_binormal);
            CopyVec3(out.end_binormal, s.end_binormal);
            CopyVec3(out.start_scale, s.start_scale);
            CopyVec3(out.end_scale, s.end_scale);
            out.start_width = s.start_width;
            out.end_width = s.end_width;
            return out;
        }

        VkDeviceSize AlignUp(const VkDeviceSize a, const VkDeviceSize align)
        {
            if(align <= 1u)
                return a;
            return ((a + align - 1u) / align) * align;
        }

        void *MapBuffer(::hgl::render::vulkan::Buffer *buffer, size_t offset, size_t size)
        {
            if(!buffer)
                return nullptr;
            ::hgl::render::vulkan::GPUBuffer *gpu = buffer->GetGPUBuffer();
            return gpu ? gpu->Map(offset, size) : nullptr;
        }
    }

    const AnsiString SplineMeshRenderPipeline::kName{ "SplineMesh" };

    SplineMeshRenderPipeline::SplineMeshRenderPipeline(ECSContext *context)
        : context_(context)
    {
    }

    SplineMeshRenderPipeline::~SplineMeshRenderPipeline()
    {
        Shutdown();

        if(shutdown_deferred_)
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] destructor: GPU completion not proven; resources retained");
    }

    SplineMeshRenderPipeline::Record *SplineMeshRenderPipeline::FindRecord(const uint32_t id) const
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

    SplineMeshRenderPipeline::SourceMesh *SplineMeshRenderPipeline::FindSource(const uint32_t id) const
    {
        if(id == 0u)
            return nullptr;
        for(int i = 0; i < sources_.GetCount(); ++i)
        {
            SourceMesh *source = sources_[i];
            if(source && source->id == id)
                return source;
        }
        return nullptr;
    }

    uint32_t SplineMeshRenderPipeline::CreateSourceMesh(const EntityID source_entity_id,
                                                        const SplineMeshSourceDesc &desc)
    {
        if(!context_ || !context_->GetEntity(source_entity_id))
            return 0u;

        SourceMesh *source = sources_.Create();
        if(!source)
            return 0u;

        source->id = next_id_++;
        source->desc = desc;
        source->entity_id = source_entity_id;
        return source->id;
    }

    uint32_t SplineMeshRenderPipeline::CreateMesh(const AnsiString &name,
                                                  const uint32_t source_id,
                                                  const bool instanced,
                                                  const uint32_t instance_count)
    {
        if(!FindSource(source_id))
            return 0u;
        if(instanced && (instance_count == 0u || instance_count > kMaxMaterialInstanceRows))
            return 0u;

        Record *record = records_.Create();
        if(!record)
            return 0u;

        record->id = next_id_++;
        record->name = name.IsEmpty() ? AnsiString("SplineMesh") : name;
        record->source_id = source_id;
        record->instanced = instanced;
        record->instance_count = instanced ? instance_count : 1u;

        SourceMesh *source = FindSource(source_id);
        if(!source)
        {
            records_.Remove(record);
            return 0u;
        }
        if(source->orientation_bound && source->instanced != instanced)
        {
            records_.Remove(record);
            return 0u;
        }
        source->orientation_bound = true;
        source->instanced = instanced;

        if(instanced)
        {
            for(uint32_t i = 0u; i < instance_count; ++i)
            {
                InstanceSlice *slice = record->instance_slices.Create();
                if(!slice)
                {
                    records_.Remove(record);
                    return 0u;
                }
            }
        }
        return record->id;
    }

    bool SplineMeshRenderPipeline::RemoveMesh(const uint32_t id)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active)
            return false;

        record->active = false;
        record->dirty = false;
        record->drawable = false;
        record->pending_sections.Clear();
        if(record->instanced)
        {
            for(int i = 0; i < record->instance_slices.GetCount(); ++i)
                if(record->instance_slices[i])
                    record->instance_slices[i]->sections.Clear();
        }
        if(record->current)
        {
            ScheduleVersionRetirement(record->current);
            record->current = nullptr;
        }
        ReapRetiredRecords();
        return true;
    }

    bool SplineMeshRenderPipeline::PublishSections(const uint32_t id,
                                                   const hgl::curve::CurveArray<hgl::curve::SplineMeshSection> &sections,
                                                   const hgl::curve::SplineDeformParams &params)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active || record->instanced)
            return false;

        record->pending_sections = sections;
        record->pending_params = params;
        ++record->revision;
        record->dirty = true;
        record->last_sync_ok = true;
        return true;
    }

    bool SplineMeshRenderPipeline::PublishRibbon2D(const uint32_t id,
                                                   const hgl::curve::CurveData &curve_2d,
                                                   const uint32_t section_count,
                                                   const math::Vector3f &up,
                                                   const hgl::curve::CurveBakeOptions *bake_options)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active || record->instanced)
            return false;

        SourceMesh *source = FindSource(record->source_id);
        if(!source || source->desc.shape != SplineSourceShape::Ribbon2D)
            return false;

        if(curve_2d.space != hgl::curve::CurveSpace::Curve2D || section_count == 0u || section_count > 100000u)
            return false;

        hgl::curve::CurveBakeOptions bake{};
        if(bake_options)
            bake = *bake_options;

        hgl::curve::CurvePath path;
        if(hgl::curve::BakeCurvePath(curve_2d, bake, path) != hgl::curve::CurveStatus::Ok)
            return false;

        hgl::curve::CurveArray<hgl::curve::SplineMeshSection> sections;
        if(hgl::curve::BuildSplineRibbon2DSections(curve_2d, path, section_count, up, sections)
            != hgl::curve::CurveStatus::Ok)
            return false;

        hgl::curve::SplineDeformParams params{};
        params.forward_axis = hgl::curve::SplineForwardAxis::Y;
        params.range_start = 0.0f;
        params.range_end = 1.0f;
        return PublishSections(id, sections, params);
    }

    bool SplineMeshRenderPipeline::SetInstanceSections(const uint32_t id,
                                                       const uint32_t instance_index,
                                                       const hgl::curve::CurveArray<hgl::curve::SplineMeshSection> &sections)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active || !record->instanced
         || instance_index >= static_cast<uint32_t>(record->instance_slices.GetCount()))
            return false;

        InstanceSlice *slice = record->instance_slices[static_cast<int>(instance_index)];
        if(!slice)
            return false;
        slice->sections = sections;
        return true;
    }

    bool SplineMeshRenderPipeline::CommitInstances(const uint32_t id,
                                                   const hgl::curve::SplineDeformParams &params)
    {
        Record *record = FindRecord(id);
        if(!record || !record->active || !record->instanced)
            return false;

        record->pending_params = params;
        ++record->revision;
        record->dirty = true;
        record->last_sync_ok = true;
        return true;
    }

    bool SplineMeshRenderPipeline::GetRecordStats(const uint32_t id, SplineMeshRecordStats &out) const
    {
        const Record *record = FindRecord(id);
        if(!record)
            return false;

        out = SplineMeshRecordStats{};
        out.exists = true;
        out.active = record->active;
        out.instanced = record->instanced;
        out.drawable = record->active && record->current != nullptr && record->drawable;
        out.dirty = record->dirty;
        out.source_id = record->source_id;
        out.instance_count = record->instance_count;
        out.section_count = record->current ? record->current->section_count : record->latest_section_count;
        out.revision = record->revision;
        out.published_revision = record->published_revision;
        for(int i = 0; i < retired_.GetCount(); ++i)
            if(retired_[i] && retired_[i]->owner_record_id == record->id)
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
        out.pooled_command_buffers = static_cast<uint32_t>(free_command_buffers_.GetCount());
        out.pooled_task_buffers = static_cast<uint32_t>(free_task_buffers_.GetCount());
        out.range_stats = range_pool_.GetStats();
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            const Record *r = records_[i];
            if(!r)
                continue;
            if(r->active)
                ++out.active_records;
            if(r->current)
                ++out.live_versions;
        }
    }

    bool SplineMeshRenderPipeline::GetLatestSections(const uint32_t id,
                                                     hgl::ValueArray<hgl::curve::SplineMeshSection> &out_sections,
                                                     hgl::curve::SplineDeformParams &out_params,
                                                     uint32_t &out_section_count,
                                                     uint32_t &out_instance_count) const
    {
        const Record *record = FindRecord(id);
        if(!record || !record->active || record->latest_sections.IsEmpty())
            return false;

        out_sections = record->latest_sections;
        out_params = record->latest_params;
        out_section_count = record->latest_section_count;
        out_instance_count = record->latest_instance_count;
        return true;
    }

    bool SplineMeshRenderPipeline::GetSourceDesc(const uint32_t source_id, SplineMeshSourceDesc &out) const
    {
        const SourceMesh *source = FindSource(source_id);
        if(!source)
            return false;
        out = source->desc;
        return true;
    }

    bool SplineMeshRenderPipeline::GetSourceBounds(const uint32_t source_id,
                                                   math::Vector3f &out_min,
                                                   math::Vector3f &out_max) const
    {
        const SourceMesh *source = FindSource(source_id);
        if(!source || !source->snapshot.valid || !source->snapshot.has_local_bounds)
            return false;
        out_min = source->snapshot.local_bounds.GetMin();
        out_max = source->snapshot.local_bounds.GetMax();
        return true;
    }

    bool SplineMeshRenderPipeline::AcquireMaterialInstanceRows(
        const uint32_t row_count,
        uint32_t &out_base_row)
    {
        out_base_row = UINT32_MAX;
        if(row_count == 0u || row_count > kMaxMaterialInstanceRows)
            return false;

        const uint32_t last_base = kMaxMaterialInstanceRows - row_count;
        for(uint32_t base = 0u; base <= last_base; ++base)
        {
            bool available = true;
            for(uint32_t i = 0u; i < row_count; ++i)
            {
                if(material_instance_rows_in_use_[base + i])
                {
                    available = false;
                    break;
                }
            }
            if(!available)
                continue;

            for(uint32_t i = 0u; i < row_count; ++i)
                material_instance_rows_in_use_[base + i] = true;
            out_base_row = base;
            return true;
        }
        return false;
    }

    void SplineMeshRenderPipeline::ReturnMaterialInstanceRows(
        const uint32_t base_row,
        const uint32_t row_count)
    {
        if(base_row == UINT32_MAX || row_count == 0u
         || base_row > kMaxMaterialInstanceRows
         || row_count > kMaxMaterialInstanceRows - base_row)
            return;
        for(uint32_t i = 0u; i < row_count; ++i)
            material_instance_rows_in_use_[base_row + i] = false;
    }

    bool SplineMeshRenderPipeline::EnsureSourceSnapshot(
        SourceMesh &source,
        ::hgl::render::vulkan::RenderPass *forward_render_pass)
    {
        if(source.snapshot.valid)
            return true;
        RenderCollectSystem *collect = context_
            ? context_->GetSystem<RenderCollectSystem>().get() : nullptr;
        if(!collect || !forward_render_pass || !source.orientation_bound)
            return false;
        const OrientationMode orientation = source.instanced
            ? OrientationMode::SplineInstanced
            : OrientationMode::SplineMesh;
        if(!collect->PreparePrimitiveSnapshot(source.entity_id, &orientation,
                                              forward_render_pass, nullptr,
                                              source.snapshot))
            return false;

        source.draw_groups =
            (source.snapshot.mesh_draw_params.data_index_count + 191u) / 192u;
        return source.draw_groups != 0u;
    }

    bool SplineMeshRenderPipeline::EnsureSourceSnapshotPass(
        SourceMesh &source,
        const bool shadow_pass,
        ::hgl::render::vulkan::RenderPass *render_pass)
    {
        if(!source.snapshot.valid || !render_pass)
            return false;
        RenderCollectSystem *collect = context_
            ? context_->GetSystem<RenderCollectSystem>().get() : nullptr;
        if(!collect)
            return false;
        const OrientationMode orientation = source.instanced
            ? OrientationMode::SplineInstanced
            : OrientationMode::SplineMesh;
        return collect->EnsurePrimitiveSnapshotPass(
            source.snapshot, &orientation, shadow_pass, render_pass);
    }

    void SplineMeshRenderPipeline::ReleaseSourceSnapshot(SourceMesh &source)
    {
        if(context_)
            if(RenderCollectSystem *collect = context_->GetSystem<RenderCollectSystem>().get())
                collect->ReleasePrimitiveSnapshot(source.snapshot);
        source.draw_groups = 0u;
    }

    bool SplineMeshRenderPipeline::DeclareIdentityCoverage(const ::hgl::render::vulkan::ResourceIdentity &identity)
    {
        if(!device_ || !::hgl::render::vulkan::IsUsableResourceIdentity(identity))
            return false;
        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;
        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        return index && index->DeclareFullCoverage(identity);
    }

    void SplineMeshRenderPipeline::ForgetIdentity(const ::hgl::render::vulkan::ResourceIdentity &identity)
    {
        if(!device_ || !::hgl::render::vulkan::IsUsableResourceIdentity(identity))
            return;
        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return;
        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(index)
            index->Forget(identity);
    }

    bool SplineMeshRenderPipeline::UseIsRetired(const ::hgl::render::vulkan::ResourceIdentity &identity) const
    {
        if(!device_ || !::hgl::render::vulkan::IsUsableResourceIdentity(identity))
            return false;
        ::hgl::render::vulkan::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;
        ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;
        ::hgl::render::vulkan::UseIndexReport report{};
        const ::hgl::render::vulkan::UseIndexVerdict verdict = index->Query(identity, report);
        return (verdict == ::hgl::render::vulkan::UseIndexVerdict::Empty || verdict == ::hgl::render::vulkan::UseIndexVerdict::Complete)
            && report.fully_covered;
    }

    bool SplineMeshRenderPipeline::RangeUseIsRetired(const ::hgl::render::vulkan::BufferRangeHandle &range) const
    {
        return UseIsRetired(range.GetResourceIdentity());
    }

    bool SplineMeshRenderPipeline::Initialize()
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

        const math::Matrix4f identity = math::Identity4f;
        uint32_t one_draw = 1u;
        identity_l2w_ = device_->CreateSSBO("ECS:SplineMesh:IdentityL2W", sizeof(math::Matrix4f));
        identity_l2w_index_ = device_->CreateSSBO("ECS:SplineMesh:IdentityL2WIndex", sizeof(uint32_t));
        draw_count_buffer_ = device_->CreateINBO("ECS:SplineMesh:DrawCount", sizeof(uint32_t), &one_draw);
        if(!identity_l2w_ || !identity_l2w_index_ || !draw_count_buffer_)
        {
            Shutdown();
            return false;
        }

        void *p = MapBuffer(identity_l2w_, 0, sizeof(math::Matrix4f));
        if(!p)
        {
            Shutdown();
            return false;
        }
        hgl::mem_copy(static_cast<math::Matrix4f *>(p), &identity, 1u);
        identity_l2w_->GetGPUBuffer()->Unmap();

        p = MapBuffer(identity_l2w_index_, 0, sizeof(uint32_t));
        if(!p)
        {
            Shutdown();
            return false;
        }
        *static_cast<uint32_t *>(p) = 0u;
        identity_l2w_index_->GetGPUBuffer()->Unmap();


        DeclareIdentityCoverage(identity_l2w_->GetResourceIdentity());
        DeclareIdentityCoverage(identity_l2w_index_->GetResourceIdentity());
        DeclareIdentityCoverage(draw_count_buffer_->GetResourceIdentity());

        const VkDeviceSize instance_rows_bytes =
            sizeof(::hgl::mtl::MaterialInstanceAddresses) * static_cast<VkDeviceSize>(kMaxMaterialInstanceRows);
        material_instance_rows_ = device_->CreateSSBO(
            "ECS:SplineMesh:MaterialInstanceAddresses", instance_rows_bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible, ::hgl::render::vulkan::SharingMode::Exclusive, ::hgl::render::vulkan::BufferUpdateClass::Default);
        if(!material_instance_rows_)
        {
            Shutdown();
            return false;
        }

        p = MapBuffer(material_instance_rows_, 0, instance_rows_bytes);
        if(!p)
        {
            Shutdown();
            return false;
        }
        auto *instance_rows = static_cast<::hgl::mtl::MaterialInstanceAddresses *>(p);
        for(uint32_t i = 0u; i < kMaxMaterialInstanceRows; ++i)
        {
            instance_rows[i] = ::hgl::mtl::MaterialInstanceAddresses{};
            instance_rows[i].payload_index = 0u;
            instance_rows[i].texture_reference_index = 0u;
            instance_rows[i].shadow_bias_multiplier = 1.0f;
        }
        material_instance_rows_->GetGPUBuffer()->Unmap();

        DeclareIdentityCoverage(material_instance_rows_->GetResourceIdentity());

        ::hgl::render::vulkan::BufferRangePoolConfig pool_cfg;
        pool_cfg.initial_block_bytes = 1024ull * 1024ull;
        pool_cfg.max_total_bytes = 16ull * 1024ull * 1024ull;
        pool_cfg.max_ranges = 4096;
        pool_cfg.alignment = 16;
        if(!range_pool_.Init(device_, pool_cfg, "ECS:SplineMesh"))
        {
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] BufferRangePool 初始化失败");
            Shutdown();
            return false;
        }

        initialized_ = true;
        return true;
    }

    bool SplineMeshRenderPipeline::AcquireRow(uint32_t &out_row_id)
    {
        out_row_id = 0u;
        if(!free_rows_.IsEmpty())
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

    void SplineMeshRenderPipeline::ReturnRowToFreeList(const uint32_t row_id)
    {
        if(row_id == 0u)
            return;
        for(int i = 0; i < free_rows_.GetCount(); ++i)
            if(free_rows_[i] == row_id)
                return;
        free_rows_.Add(row_id);
    }

    ::hgl::render::vulkan::Buffer *SplineMeshRenderPipeline::TakeCommandBuffer()
    {
        if(!free_command_buffers_.IsEmpty())
        {
            const int last = free_command_buffers_.GetCount() - 1;
            ::hgl::render::vulkan::Buffer *b = free_command_buffers_[last];
            free_command_buffers_.Delete(last);
            return b;
        }
        if(!device_)
            return nullptr;
        ::hgl::render::vulkan::Buffer *b = device_->CreateSSBO("SplineMesh:DrawCommand",
                                            sizeof(::hgl::mtl::MeshDrawCommand), nullptr,
                                            ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible,
                                            ::hgl::render::vulkan::SharingMode::Exclusive,
                                            ::hgl::render::vulkan::BufferUpdateClass::Default);
        if(b)
            DeclareIdentityCoverage(b->GetResourceIdentity());
        return b;
    }

    ::hgl::render::vulkan::Buffer *SplineMeshRenderPipeline::TakeTaskBuffer()
    {
        if(!free_task_buffers_.IsEmpty())
        {
            const int last = free_task_buffers_.GetCount() - 1;
            ::hgl::render::vulkan::Buffer *b = free_task_buffers_[last];
            free_task_buffers_.Delete(last);
            return b;
        }
        if(!device_)
            return nullptr;
        ::hgl::render::vulkan::Buffer *b = device_->CreateINBO("SplineMesh:TaskIndirect",
                                            sizeof(VkDrawMeshTasksIndirectCommandEXT), nullptr,
                                            ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible,
                                            ::hgl::render::vulkan::SharingMode::Exclusive,
                                            ::hgl::render::vulkan::BufferUpdateClass::Default);
        if(b)
            DeclareIdentityCoverage(b->GetResourceIdentity());
        return b;
    }

    void SplineMeshRenderPipeline::ReturnCommandBuffer(::hgl::render::vulkan::Buffer *b)
    {
        if(b)
            free_command_buffers_.Add(b);
    }

    void SplineMeshRenderPipeline::ReturnTaskBuffer(::hgl::render::vulkan::Buffer *b)
    {
        if(b)
            free_task_buffers_.Add(b);
    }

    void SplineMeshRenderPipeline::ScheduleVersionRetirement(Version *version)
    {
        if(!version)
            return;
        version->retire_requested = version->range.Retire();
        retired_.Add(version);
    }

    void SplineMeshRenderPipeline::PumpRetiredVersions()
    {
        if(!device_)
            return;

        for(int i = retired_.GetCount() - 1; i >= 0; --i)
        {
            Version *v = retired_[i];
            if(!v)
            {
                retired_.DeleteSwap(i);
                continue;
            }

            if(!v->retire_requested)
                v->retire_requested = v->range.Retire();
            if(!v->retire_requested)
                continue;
            if(!RangeUseIsRetired(v->range))
                continue;

            retired_.DeleteSwap(i);
            v->range = ::hgl::render::vulkan::BufferRangeHandle();
            ReturnRowToFreeList(v->row_id);
            ReturnMaterialInstanceRows(v->material_row_base, v->material_row_count);
            ReturnCommandBuffer(v->command_buffer);
            ReturnTaskBuffer(v->task_buffer);
            versions_.Remove(v);
            ReapRetiredRecords();
        }

        if(range_pool_.IsReady())
            range_pool_.Collect();
    }

    void SplineMeshRenderPipeline::ReapRetiredRecords()
    {
        for(int i = records_.GetCount() - 1; i >= 0; --i)
        {
            Record *record = records_[i];
            if(!record || record->active || record->current)
                continue;

            // Retired versions are detached from record.current; record can be released safely.
            records_.DeleteAt(i);
        }

        for(int i = sources_.GetCount() - 1; i >= 0; --i)
        {
            SourceMesh *source = sources_[i];
            if(!source || !source->component_driven)
                continue;
            bool referenced = false;
            for(int ri = 0; ri < records_.GetCount(); ++ri)
            {
                const Record *record = records_[ri];
                if(record && record->source_id == source->id)
                {
                    referenced = true;
                    break;
                }
            }
            if(referenced)
                continue;
            ReleaseSourceSnapshot(*source);
            sources_.DeleteAt(i);
        }
    }

    void SplineMeshRenderPipeline::DeactivateComponentRecord(Record &record)
    {
        record.active = false;
        record.dirty = false;
        record.drawable = false;
        record.pending_sections.Clear();
        if(record.current)
        {
            ScheduleVersionRetirement(record.current);
            record.current = nullptr;
        }
    }

    void SplineMeshRenderPipeline::SyncComponents()
    {
        if(!context_)
            return;
        SplineMeshBakeSystem *bake = context_->GetSystem<SplineMeshBakeSystem>().get();
        if(!bake)
            return;

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->component_driven)
                continue;
            Entity *entity = context_->GetEntity(record->component_entity);
            const SplineBakedSnapshot *snapshot = nullptr;
            if(entity)
            {
                if(entity->HasComponent<SplineMeshComponent>())
                    snapshot = bake->GetSnapshot(record->component_entity);
                else if(entity->HasComponent<InstancedSplineMeshComponent>())
                    snapshot = bake->GetInstancedSnapshot(record->component_entity);
            }
            if(snapshot && snapshot->valid && snapshot->drawable && !snapshot->sections.IsEmpty())
                continue;

            if(entity)
            {
                if(auto *single = entity->GetComponent<SplineMeshComponent>())
                    single->published_revision = 0u;
                if(auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                    instanced->published_revision = 0u;
            }
            DeactivateComponentRecord(*record);
        }

        const auto attach = [this, bake](Entity *entity, const SplineBakedSnapshot &snapshot, const bool instanced)
        {
            if(!entity || !snapshot.valid || !snapshot.drawable || snapshot.sections.IsEmpty()
             || snapshot.instance_count == 0u)
                return;
            const EntityID entity_id = entity->GetEntityID();

            SourceMesh *source = nullptr;
            for(int i = 0; i < sources_.GetCount(); ++i)
            {
                SourceMesh *candidate = sources_[i];
                if(candidate && candidate->component_driven
                 && candidate->entity_id == entity_id
                 && candidate->instanced == instanced)
                {
                    source = candidate;
                    break;
                }
            }
            if(!source)
            {
                source = sources_.Create();
                if(!source)
                    return;
                source->id = next_id_++;
                source->entity_id = entity_id;
                source->instanced = instanced;
                source->orientation_bound = true;
                source->component_driven = true;
            }

            hgl::PrimitiveHandle current_handle;
            if(const auto *single = entity->GetComponent<SplineMeshComponent>())
                current_handle = single->primitive_handle;
            else if(const auto *instance = entity->GetComponent<InstancedSplineMeshComponent>())
                current_handle = instance->primitive_handle;
            if(!(source->source_handle == current_handle))
            {
                ReleaseSourceSnapshot(*source);
                source->snapshot = PreparedPrimitiveRenderSnapshot{};
                source->draw_groups = 0u;
                source->source_handle = current_handle;
            }

            Record *record = nullptr;
            for(int i = 0; i < records_.GetCount(); ++i)
            {
                Record *candidate = records_[i];
                if(candidate && candidate->active && candidate->component_driven
                 && candidate->component_entity == entity_id
                 && candidate->instanced == instanced)
                {
                    record = candidate;
                    break;
                }
            }
            if(!record)
            {
                record = records_.Create();
                if(!record)
                    return;
                record->id = next_id_++;
                record->name = instanced ? AnsiString("InstancedSplineMesh") : AnsiString("SplineMesh");
                record->component_entity = entity_id;
                record->component_driven = true;
                record->active = true;
            }

            if(record->current && !record->dirty && record->synced_serial == snapshot.serial)
                return;

            record->source_id = source->id;
            record->instanced = instanced;
            record->instance_count = snapshot.instance_count;
            record->revision = snapshot.serial;
            record->synced_serial = snapshot.serial;
            record->pending_sections = snapshot.sections;
            record->pending_params = snapshot.deform_params;
            record->has_component_bounds = snapshot.has_bounds;
            record->component_bounds_min = snapshot.bounds_min;
            record->component_bounds_max = snapshot.bounds_max;
            record->dirty = true;
        };

        ValueArray<SplineMeshComponent *> single_components;
        context_->GetComponents<SplineMeshComponent>(single_components);
        for(int i = 0; i < single_components.GetCount(); ++i)
        {
            SplineMeshComponent *component = single_components[i];
            if(!component || !component->GetOwner())
                continue;
            const EntityID entity_id = component->GetOwnerID();
            const SplineBakedSnapshot *snapshot = bake->GetSnapshot(entity_id);
            if(snapshot)
                attach(component->GetOwner(), *snapshot, false);
        }

        ValueArray<InstancedSplineMeshComponent *> instanced_components;
        context_->GetComponents<InstancedSplineMeshComponent>(instanced_components);
        for(int i = 0; i < instanced_components.GetCount(); ++i)
        {
            InstancedSplineMeshComponent *component = instanced_components[i];
            if(!component || !component->GetOwner())
                continue;
            const EntityID entity_id = component->GetOwnerID();
            const SplineBakedSnapshot *snapshot = bake->GetInstancedSnapshot(entity_id);
            if(snapshot)
                attach(component->GetOwner(), *snapshot, true);
        }

        ReapRetiredRecords();
    }

    uint32_t SplineMeshRenderPipeline::GetComponentRecordId(const EntityID entity) const
    {
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            const Record *record = records_[i];
            if(record && record->active && record->component_driven
             && record->component_entity == entity)
                return record->id;
        }
        return 0u;
    }

    bool SplineMeshRenderPipeline::CreateVersion(Record &record,
                                                 ValueArray<hgl::curve::SplineMeshSection> &flat_sections,
                                                 const hgl::curve::SplineDeformParams &params,
                                                 Version *&out_version,
                                                 uint32_t &out_section_count,
                                                 uint32_t &out_instance_count)
    {
        out_version = nullptr;
        if(!device_ || !initialized_ || flat_sections.IsEmpty())
            return false;

        SourceMesh *source = FindSource(record.source_id);
        if(!source || !source->snapshot.valid)
            return false;

        const uint32_t instance_count = record.instanced ? record.instance_count : 1u;
        if(instance_count == 0u)
            return false;
        const int total_sections = flat_sections.GetCount();
        if(total_sections % static_cast<int>(instance_count) != 0)
            return false;
        const uint32_t section_count = static_cast<uint32_t>(total_sections) / instance_count;
        if(section_count == 0u)
            return false;

        SplineGPUHeaderCPU header{};
        header.forward_axis = static_cast<uint32_t>(params.forward_axis);
        header.section_count = section_count;
        header.instance_stride_sections = record.instanced ? section_count : 0u;
        header.local_axis_min = params.local_axis_min;
        header.local_axis_max = params.local_axis_max;
        header.range_start = params.range_start;
        header.range_end = params.range_end;

        const VkDeviceSize raw_bytes = kSplineGPUHeaderBytes
            + static_cast<VkDeviceSize>(section_count)
            * static_cast<VkDeviceSize>(instance_count)
            * kSplineGPUSectionBytes;
        const VkDeviceSize align = range_pool_.GetAlignment() > 1u ? range_pool_.GetAlignment() : 16u;
        const VkDeviceSize bytes = AlignUp(raw_bytes, align);

        ::hgl::render::vulkan::BufferRangeWriteLease lease = range_pool_.Acquire(bytes, record.name + ":SplineSections");
        if(!lease.IsValid())
            return false;

        ValueArray<SplineGPUSectionCPU> gpu_sections;
        gpu_sections.Resize(total_sections);
        SplineGPUSectionCPU *dst = gpu_sections.GetData();
        for(int i = 0; i < total_sections; ++i)
            dst[i] = PackSection(flat_sections[i]);
        bool written = lease.Write(0, &header, sizeof(header))
            && lease.Write(kSplineGPUHeaderBytes, dst,
                           static_cast<VkDeviceSize>(total_sections) * kSplineGPUSectionBytes);
        if(written && (raw_bytes < bytes))
        {
            uint8_t zero[16] = {};
            written = lease.Zero(raw_bytes, bytes - raw_bytes);
            (void)zero;
        }
        ::hgl::render::vulkan::BufferRangeHandle range;
        if(!written || !lease.Commit(range) || !range.IsValid())
            return false;

        uint32_t row_id = 0u;
        if(!AcquireRow(row_id))
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        GlobalSSBOBufferRegistry *row_pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if(!row_pool)
        {
            ReturnRowToFreeList(row_id);
            return false;
        }

        ::hgl::mtl::MeshDrawParams row = source->snapshot.mesh_draw_params;
        row.addr_instance_transforms = 0u;
        if(!row_pool->Write(row_id, row))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }

        ::hgl::mtl::GeometryAABB aabb{};
        if(record.component_driven && record.has_component_bounds)
        {
            const math::Vector3f center = (record.component_bounds_min + record.component_bounds_max) * 0.5f;
            const math::Vector3f extent = (record.component_bounds_max - record.component_bounds_min) * 0.5f;
            aabb.center[0] = center.x;
            aabb.center[1] = center.y;
            aabb.center[2] = center.z;
            aabb.center[3] = std::sqrt(extent.x * extent.x + extent.y * extent.y + extent.z * extent.z);
            aabb.extents[0] = extent.x;
            aabb.extents[1] = extent.y;
            aabb.extents[2] = extent.z;
        }
        else if(source->snapshot.has_local_bounds)
        {
            const math::Vector3f center = source->snapshot.local_bounds.GetCenter();
            const math::Vector3f extent = source->snapshot.local_bounds.GetExtent();
            aabb.center[0] = center.x;
            aabb.center[1] = center.y;
            aabb.center[2] = center.z;
            aabb.center[3] = source->snapshot.local_bounds.GetDiagonal() * 0.5f;
            aabb.extents[0] = extent.x;
            aabb.extents[1] = extent.y;
            aabb.extents[2] = extent.z;
        }
        else
            aabb.center[3] = GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;
        if(!row_pool->WriteGeometryAABB(row_id, aabb))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }

        ::hgl::render::vulkan::Buffer *command_buffer = TakeCommandBuffer();
        ::hgl::render::vulkan::Buffer *task_buffer = TakeTaskBuffer();
        if(!command_buffer || !task_buffer)
        {
            ReturnCommandBuffer(command_buffer);
            ReturnTaskBuffer(task_buffer);
            ReturnRowToFreeList(row_id);
            return false;
        }

        auto *command = static_cast<::hgl::mtl::MeshDrawCommand *>(
            MapBuffer(command_buffer, 0, sizeof(::hgl::mtl::MeshDrawCommand)));
        if(!command)
        {
            ReturnCommandBuffer(command_buffer);
            ReturnTaskBuffer(task_buffer);
            ReturnRowToFreeList(row_id);
            return false;
        }
        command->geometry_id = row_id;
        command->first_instance = 0u;
        command_buffer->GetGPUBuffer()->Unmap();

        auto *task = static_cast<VkDrawMeshTasksIndirectCommandEXT *>(
            MapBuffer(task_buffer, 0, sizeof(VkDrawMeshTasksIndirectCommandEXT)));
        if(!task)
        {
            ReturnCommandBuffer(command_buffer);
            ReturnTaskBuffer(task_buffer);
            ReturnRowToFreeList(row_id);
            return false;
        }
        task->groupCountX = source->draw_groups;
        task->groupCountY = record.instanced ? instance_count : 1u;
        task->groupCountZ = 1u;
        task_buffer->GetGPUBuffer()->Unmap();

        uint32_t material_row_base = UINT32_MAX;
        if(!AcquireMaterialInstanceRows(instance_count, material_row_base))
        {
            ReturnCommandBuffer(command_buffer);
            ReturnTaskBuffer(task_buffer);
            ReturnRowToFreeList(row_id);
            return false;
        }

        const VkDeviceSize material_row_bytes =
            sizeof(::hgl::mtl::MaterialInstanceAddresses);
        const VkDeviceSize material_rows_bytes =
            static_cast<VkDeviceSize>(instance_count) * material_row_bytes;
        const uint64_t material_rows_offset =
            static_cast<uint64_t>(material_row_base) * material_row_bytes;
        auto *material_addresses = static_cast<::hgl::mtl::MaterialInstanceAddresses *>(
            MapBuffer(material_instance_rows_, material_rows_offset, material_rows_bytes));
        if(!material_addresses)
        {
            ReturnMaterialInstanceRows(material_row_base, instance_count);
            ReturnCommandBuffer(command_buffer);
            ReturnTaskBuffer(task_buffer);
            ReturnRowToFreeList(row_id);
            return false;
        }
        for(uint32_t i = 0u; i < instance_count; ++i)
        {
            material_addresses[i].payload_index =
                source->snapshot.material_runtime_row.data_index_row;
            material_addresses[i].texture_reference_index =
                source->snapshot.material_runtime_row.material_texture_configuration.IsValid()
                    ? source->snapshot.material_runtime_row.material_texture_configuration.row_index
                    : 0u;
            material_addresses[i].shadow_bias_multiplier = 1.0f;
        }
        material_instance_rows_->GetGPUBuffer()->Unmap();

        Version *slot = versions_.Create();
        if(!slot)
        {
            ReturnMaterialInstanceRows(material_row_base, instance_count);
            ReturnCommandBuffer(command_buffer);
            ReturnTaskBuffer(task_buffer);
            ReturnRowToFreeList(row_id);
            return false;
        }

        slot->owner_record_id = record.id;
        slot->range = range;
        slot->range_bytes = bytes;
        slot->row_id = row_id;
        slot->command_buffer = command_buffer;
        slot->task_buffer = task_buffer;
        slot->section_count = section_count;
        slot->instance_count = instance_count;
        slot->draw_groups = source->draw_groups;
        slot->material_row_base = material_row_base;
        slot->material_row_count = instance_count;
        slot->written_spline_addr = 0u;
        slot->row_params = row;
        slot->retire_requested = false;

        out_version = slot;
        out_section_count = section_count;
        out_instance_count = instance_count;
        return true;
    }

    bool SplineMeshRenderPipeline::SyncRecord(Record &record)
    {
        if(!initialized_)
            return false;

        SourceMesh *source = FindSource(record.source_id);
        if(!source || !source->snapshot.valid)
            return false;

        ValueArray<hgl::curve::SplineMeshSection> flat;
        if(!record.instanced || record.component_driven)
        {
            flat.Resize(record.pending_sections.GetCount());
            for(int i = 0; i < record.pending_sections.GetCount(); ++i)
                flat[i] = record.pending_sections[i];
        }
        else
        {
            const int count = record.instance_slices.GetCount();
            for(int i = 0; i < count; ++i)
            {
                InstanceSlice *slice = record.instance_slices[i];
                if(!slice || slice->sections.IsEmpty())
                    return false;
                for(int j = 0; j < slice->sections.GetCount(); ++j)
                    flat.Add(slice->sections[j]);
            }
        }

        if(flat.IsEmpty())
        {
            if(record.current)
            {
                ScheduleVersionRetirement(record.current);
                record.current = nullptr;
            }
            record.drawable = false;
            record.dirty = false;
            record.last_sync_ok = true;
            record.published_revision = record.revision;
            record.latest_sections.Clear();
            record.latest_section_count = 0u;
            record.latest_instance_count = 0u;
            if(record.component_driven && context_)
            {
                Entity *entity = context_->GetEntity(record.component_entity);
                if(entity)
                {
                    if(auto *single = entity->GetComponent<SplineMeshComponent>())
                        single->published_revision = 0u;
                    if(auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                        instanced->published_revision = 0u;
                }
            }
            return true;
        }

        hgl::curve::SplineDeformParams effective_params = record.pending_params;
        if(!source->snapshot.has_local_bounds)
            return false;

        const math::Vector3f source_min = source->snapshot.local_bounds.GetMin();
        const math::Vector3f source_max = source->snapshot.local_bounds.GetMax();
        switch(effective_params.forward_axis)
        {
            case hgl::curve::SplineForwardAxis::X:
                effective_params.local_axis_min = source_min.x;
                effective_params.local_axis_max = source_max.x;
                break;
            case hgl::curve::SplineForwardAxis::Z:
                effective_params.local_axis_min = source_min.z;
                effective_params.local_axis_max = source_max.z;
                break;
            case hgl::curve::SplineForwardAxis::Y:
            default:
                effective_params.local_axis_min = source_min.y;
                effective_params.local_axis_max = source_max.y;
                break;
        }
        if(!(effective_params.local_axis_max > effective_params.local_axis_min))
            return false;

        uint32_t section_count = 0u;
        uint32_t instance_count = 0u;
        Version *candidate = nullptr;
        if(!CreateVersion(record, flat, effective_params, candidate, section_count, instance_count))
        {
            record.last_sync_ok = false;
            record.dirty = true;
            return false;
        }

        if(record.current)
            ScheduleVersionRetirement(record.current);
        record.current = candidate;
        record.drawable = true;
        record.dirty = false;
        record.last_sync_ok = true;
        record.published_revision = record.revision;
        record.latest_sections = flat;
        record.latest_params = effective_params;
        record.latest_section_count = section_count;
        record.latest_instance_count = instance_count;
        return true;
    }

    bool SplineMeshRenderPipeline::PrepareFrame()
    {
        if(!context_)
            return false;
        const uint32_t frame = context_->Runner().FrameCache().frame_serial;
        if(prepared_frame_ == frame)
            return true;
        prepared_frame_ = frame;
        PumpRetiredVersions();
        return true;
    }

    void SplineMeshRenderPipeline::RunBuild()
    {
        if(!context_ || !PrepareFrame())
            return;

        SyncComponents();

        bool any_dirty = false;
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *r = records_[i];
            if(r && r->active && r->dirty)
            {
                any_dirty = true;
                break;
            }
        }
        if(!any_dirty)
            return;

        if(!initialized_ && !Initialize())
        {
            for(int i = 0; i < records_.GetCount(); ++i)
            {
                Record *r = records_[i];
                if(r && r->active && r->dirty)
                {
                    r->last_sync_ok = false;
                }
            }
            return;
        }

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *r = records_[i];
            SourceMesh *source = r ? FindSource(r->source_id) : nullptr;
            ::hgl::render::vulkan::RenderPass *forward_pass = nullptr;
            if(::hgl::render::vulkan::IRenderTarget *target = context_->Environment().GetRenderTarget())
                forward_pass = target->GetRenderPass();
            if(r && r->active && r->dirty && source
               && EnsureSourceSnapshot(*source, forward_pass))
            {
                if(SyncRecord(*r) && r->component_driven && context_)
                {
                    Entity *entity = context_->GetEntity(r->component_entity);
                    if(entity)
                    {
                        if(auto *single = entity->GetComponent<SplineMeshComponent>())
                            single->published_revision = r->published_revision;
                        if(auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                            instanced->published_revision = r->published_revision;
                    }
                }
            }
        }

        if(range_pool_.IsReady())
            range_pool_.Collect();
    }

    void SplineMeshRenderPipeline::Render(RenderCmdBuffer *cmd)
    {
        if(!cmd || !context_ || !initialized_)
            return;

        ::hgl::render::vulkan::RenderPass *active_pass = nullptr;
        if(::hgl::render::vulkan::IRenderTarget *target = context_->Environment().GetRenderTarget())
            active_pass = target->GetRenderPass();
        if(!active_pass)
            return;
        if(context_->Runner().PassScope().IsCardShadowLayerPass())
            return;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc)
            return;
        GlobalSSBOBufferRegistry *row_pool = gc->GetGlobalSSBOBufferRegistry();
        if(!row_pool)
            return;

        const uint64_t addr_global = gc->GetGlobalAddressesAddress();
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress();
        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        scene::RenderPassManager *pass_manager = gc->GetRenderPassManager();
        MaterialRuntimePipelineTable &pipeline_table =
            context_->RenderData().GetMaterialRuntimePipelineTable();
        if(!pass_manager)
            return;
        ::hgl::render::vulkan::GPUBuffer *l2w_gpu = identity_l2w_ ? identity_l2w_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *l2w_index_gpu = identity_l2w_index_ ? identity_l2w_index_->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *count_gpu = draw_count_buffer_ ? draw_count_buffer_->GetGPUBuffer() : nullptr;
        if(!l2w_gpu || !l2w_index_gpu || !count_gpu)
            return;

        ::hgl::render::vulkan::Pipeline *bound_pipeline = nullptr;
        const bool shadow_pass =
            context_->Runner().PassScope().IsShadowPass()
            || context_->Runner().PassScope().IsShadowMapPass();

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->current || !record->drawable)
                continue;
            if(record->component_driven
             && !context_->Spatial().IsEntityVisible(record->component_entity))
                continue;

            Version *version = record->current;
            SourceMesh *source = FindSource(record->source_id);
            if(!source || !source->snapshot.valid
             || version->material_row_base == UINT32_MAX
             || version->material_row_count != version->instance_count)
                continue;

            if(!EnsureSourceSnapshotPass(*source, shadow_pass, active_pass))
                continue;

            scene::PrimitiveAsset const *primitive_asset =
                source->snapshot.primitive_asset.Get();
            scene::Geometry *geometry =
                primitive_asset ? primitive_asset->GetGeometry() : nullptr;
            ::hgl::render::vulkan::Buffer *mesh_draw_params_buffer =
                row_pool->GetMeshDrawParamsBuffer();
            if(!geometry || !mesh_draw_params_buffer)
                continue;

            MaterialRuntimePipelineTable::PipelineBorrow pipeline_borrow =
                pipeline_table.Borrow(source->entity_id, active_pass, pass_manager);
            ::hgl::render::vulkan::ShaderProgram *material =
                pipeline_table.GetProgram(source->entity_id, active_pass);
            ::hgl::render::vulkan::Pipeline *pipeline = pipeline_borrow.Get();
            if(!pipeline || !material)
                continue;

            if(bound_pipeline != pipeline)
            {
                if(!detail::RecordPipelineReadUse(
                       cmd, pipeline_borrow.GetHandle(), "spline-mesh-pipeline"))
                    continue;
                cmd->BindPipeline(pipeline);
                cmd->ApplyPipelineState(
                    pipeline_table.GetConfig(source->entity_id, active_pass));
                gc->BindGlobalDescriptorSets(cmd, material->GetPipelineLayout());
                bound_pipeline = pipeline;
            }

            uint64_t spline_addr = 0u;
            if(!version->range.BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read, 0u, version->range_bytes, spline_addr)
             || spline_addr == 0u)
                continue;

            if(version->written_spline_addr != spline_addr)
            {
                version->row_params.addr_instance_transforms = spline_addr;
                if(!row_pool->Write(version->row_id, version->row_params))
                    continue;
                version->written_spline_addr = spline_addr;
            }

            ::hgl::render::vulkan::GPUBuffer *command_gpu = version->command_buffer ? version->command_buffer->GetGPUBuffer() : nullptr;
            ::hgl::render::vulkan::GPUBuffer *task_gpu = version->task_buffer ? version->task_buffer->GetGPUBuffer() : nullptr;
            if(!command_gpu || !task_gpu || !material_instance_rows_)
                continue;

            const MaterialRuntimeRow &runtime_row =
                source->snapshot.material_runtime_row;
            ::hgl::render::vulkan::Buffer *material_data_buffer = nullptr;
            const auto &material_binding =
                runtime_row.material_ssbo_binding;
            if(material_binding.IsValid())
            {
                scene::GlobalRowBufferInfo material_buffer{};
                if(!row_pool->TryGetRowBuffer(
                       material_binding.ssbo_id, material_buffer)
                   || !material_buffer.buffer)
                    continue;
                material_data_buffer = material_buffer.buffer;
            }

            const bool used =
                detail::RecordGeometryReadUses(cmd, geometry)
             && detail::RecordBufferReadUse(
                    cmd, mesh_draw_params_buffer->GetResourceIdentity(),
                    "SplineMesh:mesh_draw_params")
             && detail::RecordBufferReadUse(
                    cmd, version->command_buffer->GetResourceIdentity(),
                    "SplineMesh:draw-command")
             && detail::RecordBufferReadUse(
                    cmd, version->task_buffer->GetResourceIdentity(),
                    "SplineMesh:task-indirect")
             && detail::RecordBufferReadUse(
                    cmd, draw_count_buffer_->GetResourceIdentity(),
                    "SplineMesh:draw-count")
             && detail::RecordBufferReadUse(
                    cmd, identity_l2w_->GetResourceIdentity(),
                    "SplineMesh:identity-l2w")
             && detail::RecordBufferReadUse(
                    cmd, identity_l2w_index_->GetResourceIdentity(),
                    "SplineMesh:identity-l2w-index")
             && detail::RecordBufferReadUse(
                    cmd, material_instance_rows_->GetResourceIdentity(),
                    "SplineMesh:material-instance-addresses")
             && (!material_data_buffer
              || detail::RecordBufferReadUse(
                     cmd, material_data_buffer->GetResourceIdentity(),
                     "SplineMesh:material-data"));
            if(!used)
                continue;

            uint64_t texture_reference_base_addr =
                runtime_row.material_texture_zero_row_gpu;
            if(texture_reference_base_addr == 0u
               && runtime_row.material_texture_configuration.IsValid())
            {
                texture_reference_base_addr =
                    runtime_row.material_texture_row_gpu
                    - uint64_t(runtime_row.material_texture_configuration.row_index)
                    * uint64_t(runtime_row.material_texture_configuration.row_stride);
            }

            scene::PushRootAddresses(cmd,
                                     device_,
                                     material->GetPipelineLayout(),
                                     addr_global,
                                     addr_world,
                                     command_gpu,
                                     l2w_gpu,
                                     l2w_index_gpu,
                                     material_instance_rows_->GetGPUBuffer(),
                                     texture_reference_base_addr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     active_cam_row,
                                     0u,
                                     0u,
                                     static_cast<VkDeviceSize>(version->material_row_base)
                                         * sizeof(::hgl::mtl::MaterialInstanceAddresses));

            cmd->DrawMeshTasksIndirectCount(task_gpu->GetVkDeviceBuffer(), 0,
                                            count_gpu->GetVkDeviceBuffer(), 0, 1u);
        }
    }

    void SplineMeshRenderPipeline::DestroyPooledBuffers()
    {
        for(int i = 0; i < free_command_buffers_.GetCount(); ++i)
        {
            ::hgl::render::vulkan::Buffer *b = free_command_buffers_[i];
            if(b)
            {
                ForgetIdentity(b->GetResourceIdentity());
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(b);
            }
        }
        free_command_buffers_.Clear();

        for(int i = 0; i < free_task_buffers_.GetCount(); ++i)
        {
            ::hgl::render::vulkan::Buffer *b = free_task_buffers_[i];
            if(b)
            {
                ForgetIdentity(b->GetResourceIdentity());
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(b);
            }
        }
        free_task_buffers_.Clear();
    }

    void SplineMeshRenderPipeline::Shutdown()
    {
        bool has_resources = initialized_
            || identity_l2w_ || identity_l2w_index_ || draw_count_buffer_
            || material_instance_rows_
            || !sources_.IsEmpty()
            || !records_.IsEmpty()
            || !versions_.IsEmpty()
            || !retired_.IsEmpty()
            || !owned_rows_.IsEmpty()
            || !free_command_buffers_.IsEmpty()
            || !free_task_buffers_.IsEmpty()
            || range_pool_.IsReady();
        if(!has_resources)
            return;

        const bool terminal_close_proof = device_ && (device_->IsQuiesceProven() || device_->IsDeviceLost());

        for(int i = 0; i < versions_.GetCount(); ++i)
        {
            Version *v = versions_[i];
            if(v && !v->range.IsRetiring())
                v->range.Retire();
        }
        if(range_pool_.IsReady())
            range_pool_.BeginClose();

        if(device_ && !terminal_close_proof && !device_->WaitIdle())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] Shutdown 推迟：GPU 完成未被证明");
            return;
        }

        for(int i = 0; i < versions_.GetCount(); ++i)
            if(versions_[i])
                versions_[i]->range = ::hgl::render::vulkan::BufferRangeHandle();

        if(range_pool_.IsReady())
        {
            if(!range_pool_.Shutdown(terminal_close_proof))
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] Shutdown 推迟：分段帧 Range 尚未收敛");
                return;
            }
        }

        for(int i = 0; i < versions_.GetCount(); ++i)
        {
            Version *v = versions_[i];
            if(!v)
                continue;
            if(v->command_buffer)
            {
                ForgetIdentity(v->command_buffer->GetResourceIdentity());
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(v->command_buffer);
                v->command_buffer = nullptr;
            }
            if(v->task_buffer)
            {
                ForgetIdentity(v->task_buffer->GetResourceIdentity());
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(v->task_buffer);
                v->task_buffer = nullptr;
            }
        }
        versions_.ClearAndDeallocate();
        retired_.Clear();

        for(int i = 0; i < sources_.GetCount(); ++i)
            if(sources_[i])
                ReleaseSourceSnapshot(*sources_[i]);
        sources_.ClearAndDeallocate();
        DestroyPooledBuffers();

        if(!terminal_close_proof)
        {
            for(int i = 0; i < records_.GetCount(); ++i)
                if(records_[i])
                    records_[i]->current = nullptr;
        }
        records_.ClearAndDeallocate();
        free_rows_.Clear();

        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        GlobalSSBOBufferRegistry *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if(pool)
        {
            for(int i = 0; i < owned_rows_.GetCount(); ++i)
                pool->ReleaseID(owned_rows_[i], UINT64_MAX);
        }
        owned_rows_.Clear();

        if(identity_l2w_)
        {
            ForgetIdentity(identity_l2w_->GetResourceIdentity());
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(identity_l2w_);
            identity_l2w_ = nullptr;
        }
        if(identity_l2w_index_)
        {
            ForgetIdentity(identity_l2w_index_->GetResourceIdentity());
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(identity_l2w_index_);
            identity_l2w_index_ = nullptr;
        }
        if(draw_count_buffer_)
        {
            ForgetIdentity(draw_count_buffer_->GetResourceIdentity());
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(draw_count_buffer_);
            draw_count_buffer_ = nullptr;
        }
        if(material_instance_rows_)
        {
            ForgetIdentity(material_instance_rows_->GetResourceIdentity());
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(material_instance_rows_);
            material_instance_rows_ = nullptr;
        }
        for(uint32_t i = 0u; i < kMaxMaterialInstanceRows; ++i)
            material_instance_rows_in_use_[i] = false;
        device_ = nullptr;
        initialized_ = false;
        prepared_frame_ = UINT32_MAX;
        shutdown_deferred_ = false;
    }
}
