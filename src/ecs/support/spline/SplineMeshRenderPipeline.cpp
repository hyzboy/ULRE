#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/VKGeometry.h>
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
#include<hgl/vk/DeviceRuntimeState.h>
#include<hgl/vk/VKRenderPass.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/vk/ResourceUseIndex.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/GPUBuffer.h>
#include<hgl/vk/buffer/TypedArrayView.h>
#include<hgl/vk/buffer/IndexBuffer.h>
#include<hgl/vk/buffer/VertexAttribBuffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/math/Vector.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/type/String.h>

#include<cmath>
#include<cstring>
#include<limits>

using namespace hgl::scene;
using namespace hgl::mtl;
using namespace hgl::vk;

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

        void *MapBuffer(vk::Buffer *buffer, size_t offset, size_t size)
        {
            if(!buffer)
                return nullptr;
            vk::GPUBuffer *gpu = buffer->GetGPUBuffer();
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

    uint32_t SplineMeshRenderPipeline::CreateSourceMesh(const SplineMeshSourceDesc &desc)
    {
        if(desc.length <= 0.0f || desc.width <= 0.0f || desc.thickness <= 0.0f
         || desc.length_segments == 0u || desc.width_segments == 0u)
            return 0u;
        if(desc.shape != SplineSourceShape::Ribbon2D
         && (desc.radius <= 0.0f || desc.radial_segments == 0u))
            return 0u;

        SourceMesh *source = sources_.Create();
        if(!source)
            return 0u;

        source->id = next_id_++;
        source->desc = desc;
        return source->id;
    }

    uint32_t SplineMeshRenderPipeline::CreateMesh(const AnsiString &name,
                                                  const uint32_t source_id,
                                                  const bool instanced,
                                                  const uint32_t instance_count)
    {
        if(!FindSource(source_id))
            return 0u;
        if(instanced && instance_count == 0u)
            return 0u;

        Record *record = records_.Create();
        if(!record)
            return 0u;

        record->id = next_id_++;
        record->name = name.IsEmpty() ? AnsiString("SplineMesh") : name;
        record->source_id = source_id;
        record->instanced = instanced;
        record->instance_count = instanced ? instance_count : 1u;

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
        params.local_axis_min = -source->desc.length * 0.5f;
        params.local_axis_max = source->desc.length * 0.5f;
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
        if(!source || !source->position_vab)
            return false;
        out_min = source->bounds_min;
        out_max = source->bounds_max;
        return true;
    }

    bool SplineMeshRenderPipeline::BuildSourceCPUData(const SplineMeshSourceDesc &desc,
                                                      hgl::ValueArray<float> &out_positions,
                                                      hgl::ValueArray<uint32_t> &out_indices,
                                                      math::Vector3f &out_min,
                                                      math::Vector3f &out_max)
    {
        out_positions.Clear();
        out_indices.Clear();
        out_min = math::Vector3f(std::numeric_limits<float>::max());
        out_max = math::Vector3f(-std::numeric_limits<float>::max());

        if(!device_)
            return false;

        if(desc.shape == SplineSourceShape::Ribbon2D)
        {
            const uint32_t wseg = desc.width_segments;
            const uint32_t lseg = desc.length_segments;
            if(wseg == 0u || lseg == 0u || desc.width <= 0.0f || desc.length <= 0.0f)
                return false;

            const uint32_t cols = wseg * 2u;
            const uint32_t rows = lseg + 1u;
            const uint32_t vc = cols * rows;
            out_positions.Resize(static_cast<int>(vc * 3u));
            float *pos = out_positions.GetData();
            for(uint32_t iy = 0u; iy < rows; ++iy)
            {
                const float v = static_cast<float>(iy) / static_cast<float>(lseg);
                const float y = -desc.length * 0.5f + desc.length * v;
                for(uint32_t ix = 0u; ix < wseg; ++ix)
                {
                    const float x0 = -desc.width * 0.5f + desc.width * static_cast<float>(ix) / static_cast<float>(wseg);
                    const float x1 = -desc.width * 0.5f + desc.width * static_cast<float>(ix + 1u) / static_cast<float>(wseg);
                    const uint32_t vi = (iy * cols + ix * 2u) * 3u;
                    pos[vi + 0u] = x0;
                    pos[vi + 1u] = y;
                    pos[vi + 2u] = 0.0f;
                    pos[vi + 3u] = x1;
                    pos[vi + 4u] = y;
                    pos[vi + 5u] = 0.0f;
                }
            }

            const uint32_t quad_count = wseg * lseg;
            out_indices.Resize(static_cast<int>(quad_count * 6u));
            uint32_t *idx = out_indices.GetData();
            uint32_t k = 0u;
            for(uint32_t iy = 0u; iy < lseg; ++iy)
            {
                for(uint32_t ix = 0u; ix < wseg; ++ix)
                {
                    const uint32_t i00 = iy * cols + ix * 2u;
                    const uint32_t i10 = i00 + 1u;
                    const uint32_t i01 = (iy + 1u) * cols + ix * 2u;
                    const uint32_t i11 = i01 + 1u;
                    idx[k++] = i00;
                    idx[k++] = i10;
                    idx[k++] = i01;
                    idx[k++] = i10;
                    idx[k++] = i11;
                    idx[k++] = i01;
                }
            }

            out_min = math::Vector3f(-desc.width * 0.5f, -desc.length * 0.5f, 0.0f);
            out_max = math::Vector3f(desc.width * 0.5f, desc.length * 0.5f, 0.0f);
            return true;
        }

        GeometryVertexFormat gvf;
        gvf.Add(graph::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3u, sizeof(float) * 3u);

        GeometryCreater creater(device_, gvf, nullptr);
        creater.SetBufferPolicy(vk::BufferAllocPolicy::CPUVisible);
        creater.SetMeshletBuildEnabled(false);

        Geometry *geometry = nullptr;
        using namespace inline_geometry;
        switch(desc.shape)
        {
            case SplineSourceShape::Tube:
            {
                TubeCreateInfo tci;
                tci.length = desc.length;
                tci.outer_radius = desc.radius;
                float inner = desc.radius - desc.thickness;
                if(inner <= desc.radius * 0.15f)
                    inner = desc.radius * 0.5f;
                tci.inner_radius = inner;
                tci.segments = desc.radial_segments;
                tci.generate_caps = true;
                tci.length_segments = desc.length_segments;
                geometry = CreateTube(&creater, &tci);
                break;
            }
            case SplineSourceShape::Plane:
            {
                RectangleCreateInfo rci;
                rci.scope.Set(-desc.width * 0.5f, -desc.length * 0.5f, desc.width, desc.length);
                rci.segments_x = desc.width_segments;
                rci.segments_y = desc.length_segments;
                rci.ntb = NTBType::None;
                rci.tex_coord = false;
                geometry = CreateRectangle(&creater, &rci);
                break;
            }
            case SplineSourceShape::Cube:
            default:
            {
                CubeCreateInfo cci(desc.width_segments, desc.length_segments, 1u);
                cci.ntb = NTBType::None;
                cci.tex_coord = false;
                geometry = CreateCube(&creater, &cci);
                break;
            }
        }

        if(!geometry)
            return false;

        const uint32_t vc = static_cast<uint32_t>(geometry->GetVertexCount());
        const uint32_t ic = geometry->GetIndexCount();
        vk::VertexAttribBuffer *pos_vab = geometry->GetVertexAttribBuffer(graph::VertexSemantic::Position);
        vk::IndexBuffer *ibo = geometry->GetIBO();
        bool ok = pos_vab && ibo && vc > 0u && ic > 0u;

        if(ok)
        {
            vk::TypedArrayView3f pos_view(pos_vab, 0, vc);
            float *raw_pos = pos_view->Get();
            vk::TypedArrayView<vk::RawDataAccess<uint32_t>> idx_view(ibo, 0, ic);
            uint32_t *raw_idx = idx_view->Get();
            ok = raw_pos != nullptr && raw_idx != nullptr;

            if(ok)
            {
                out_positions.Resize(static_cast<int>(vc * 3u));
                float *dst = out_positions.GetData();
                for(uint32_t i = 0u; i < vc; ++i)
                {
                    math::Vector3f p(raw_pos[i * 3u + 0u], raw_pos[i * 3u + 1u], raw_pos[i * 3u + 2u]);
                    if(desc.shape == SplineSourceShape::Cube)
                    {
                        p.x *= desc.width;
                        p.y *= desc.length;
                        p.z *= desc.thickness;
                    }
                    dst[i * 3u + 0u] = p.x;
                    dst[i * 3u + 1u] = p.y;
                    dst[i * 3u + 2u] = p.z;

                    if(p.x < out_min.x) out_min.x = p.x;
                    if(p.y < out_min.y) out_min.y = p.y;
                    if(p.z < out_min.z) out_min.z = p.z;
                    if(p.x > out_max.x) out_max.x = p.x;
                    if(p.y > out_max.y) out_max.y = p.y;
                    if(p.z > out_max.z) out_max.z = p.z;
                }

                out_indices.Resize(static_cast<int>(ic));
                std::memcpy(out_indices.GetData(), raw_idx, sizeof(uint32_t) * ic);
            }
        }

        GeometryFactoryInternal::Destroy(geometry);
        return ok;
    }

    bool SplineMeshRenderPipeline::EnsureSourceGPU(SourceMesh &source)
    {
        if(!device_)
            return false;
        if(source.position_vab && source.color_vab && source.ibo)
            return true;

        ValueArray<float> positions;
        ValueArray<uint32_t> indices;
        math::Vector3f bounds_min, bounds_max;
        if(!BuildSourceCPUData(source.desc, positions, indices, bounds_min, bounds_max))
            return false;

        const uint32_t vc = static_cast<uint32_t>(positions.GetCount() / 3u);
        const uint32_t ic = static_cast<uint32_t>(indices.GetCount());
        if(vc == 0u || ic == 0u)
            return false;

        ValueArray<float> colors;
        colors.Resize(static_cast<int>(vc * 4u));
        float *cp = colors.GetData();
        if(source.desc.shape == SplineSourceShape::Ribbon2D)
        {
            const uint32_t wseg = source.desc.width_segments;
            const uint32_t lseg = source.desc.length_segments;
            const uint32_t cols = wseg * 2u;
            for(uint32_t i = 0u; i < vc; ++i)
            {
                const uint32_t cell = (cols > 0u) ? ((i % cols) / 2u) : 0u;
                const uint32_t row = (cols > 0u) ? (i / cols) : 0u;
                const float t = (lseg > 0u) ? static_cast<float>(row) / static_cast<float>(lseg) : 0.5f;

                float r = 0.0f, g = 0.0f, b = 0.0f;
                const bool shoulder = (cell == 0u || cell + 1u == wseg);
                const bool center_line = (wseg >= 6u) && (cell == wseg / 2u - 1u || cell == wseg / 2u);
                const bool lane_line = (wseg >= 8u) && !center_line && !shoulder
                    && (cell == wseg / 4u || cell == (3u * wseg) / 4u);
                if(shoulder)
                {
                    r = 0.56f; g = 0.58f; b = 0.60f;
                }
                else if(center_line)
                {
                    r = 0.90f; g = 0.72f; b = 0.12f;
                }
                else if(lane_line)
                {
                    r = 0.78f; g = 0.80f; b = 0.84f;
                }
                else
                {
                    const float shade = 0.14f + 0.05f * t;
                    r = shade; g = shade + 0.01f; b = shade + 0.03f;
                }
                cp[i * 4u + 0u] = r;
                cp[i * 4u + 1u] = g;
                cp[i * 4u + 2u] = b;
                cp[i * 4u + 3u] = 1.0f;
            }
        }
        else
        {
            for(uint32_t i = 0u; i < vc; ++i)
            {
                const float x = positions[i * 3u + 0u];
                const float y = positions[i * 3u + 1u];
                const float z = positions[i * 3u + 2u];
                const float t = (bounds_max.y > bounds_min.y)
                    ? (y - bounds_min.y) / (bounds_max.y - bounds_min.y) : 0.5f;
                const float lateral = (bounds_max.x > bounds_min.x)
                    ? (x - bounds_min.x) / (bounds_max.x - bounds_min.x) : 0.5f;
                cp[i * 4u + 0u] = 0.20f + 0.70f * t;
                cp[i * 4u + 1u] = 0.35f + 0.45f * lateral;
                cp[i * 4u + 2u] = 0.45f + 0.45f * (1.0f - t);
                cp[i * 4u + 3u] = 1.0f;
            }
        }

        const AnsiString base = AnsiString("SplineSource:") + AnsiString::numberOf(static_cast<uint32>(source.id));
        source.position_vab = device_->CreateVertexAttribBuffer(
            vk::ObjectNameBuilder(base + ":Position"),
            VK_FORMAT_R32G32B32_SFLOAT, vc, positions.GetData(),
            vk::BufferAllocPolicy::CPUVisible);
        source.color_vab = device_->CreateVertexAttribBuffer(
            vk::ObjectNameBuilder(base + ":Color"),
            VK_FORMAT_R32G32B32A32_SFLOAT, vc, colors.GetData(),
            vk::BufferAllocPolicy::CPUVisible);
        source.ibo = device_->CreateIndexBuffer(
            vk::ObjectNameBuilder(base + ":Index"),
            vk::IndexType::U32, ic, indices.GetData(),
            vk::BufferAllocPolicy::CPUVisible);

        if(!source.position_vab || !source.color_vab || !source.ibo)
        {
            DestroySourceMesh(source);
            return false;
        }

        DeclareIdentityCoverage(source.position_vab->GetResourceIdentity());
        DeclareIdentityCoverage(source.color_vab->GetResourceIdentity());
        DeclareIdentityCoverage(source.ibo->GetResourceIdentity());

        source.vertex_count = vc;
        source.index_count = ic;
        source.draw_groups = (ic + 191u) / 192u;
        source.bounds_min = bounds_min;
        source.bounds_max = bounds_max;
        return source.draw_groups != 0u;
    }

    bool SplineMeshRenderPipeline::DeclareIdentityCoverage(const vk::ResourceIdentity &identity)
    {
        if(!device_ || !vk::IsUsableResourceIdentity(identity))
            return false;
        vk::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;
        vk::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        vk::ResourceUseIndex *index = access.Get();
        return index && index->DeclareFullCoverage(identity);
    }

    void SplineMeshRenderPipeline::ForgetIdentity(const vk::ResourceIdentity &identity)
    {
        if(!device_ || !vk::IsUsableResourceIdentity(identity))
            return;
        vk::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return;
        vk::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        vk::ResourceUseIndex *index = access.Get();
        if(index)
            index->Forget(identity);
    }

    bool SplineMeshRenderPipeline::UseIsRetired(const vk::ResourceIdentity &identity) const
    {
        if(!device_ || !vk::IsUsableResourceIdentity(identity))
            return false;
        vk::DeviceRuntimeState *attr = device_->GetDevAttr();
        if(!attr)
            return false;
        vk::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        vk::ResourceUseIndex *index = access.Get();
        if(!index)
            return false;
        vk::UseIndexReport report{};
        const vk::UseIndexVerdict verdict = index->Query(identity, report);
        return (verdict == vk::UseIndexVerdict::Empty || verdict == vk::UseIndexVerdict::Complete)
            && report.fully_covered;
    }

    bool SplineMeshRenderPipeline::RangeUseIsRetired(const vk::BufferRangeHandle &range) const
    {
        return UseIsRetired(range.GetResourceIdentity());
    }

    vk::ShaderProgram *SplineMeshRenderPipeline::CreateMaterialProgram(const OrientationMode orientation)
    {
        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        ShaderProgramManager *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;
        if(!mat_mgr)
            return nullptr;

        const GeometryVertexFormat gvf = CreateDynamicMeshVertexFormat();
        if(gvf.GetCount() == 0u)
            return nullptr;

        MaterialRecipe recipe{};
        recipe.domain = MaterialDomain::VertexColor;
        recipe.vertex_node_config = MakeDefault3DNodeConfig();
        recipe.vertex_node_config.orientation = orientation;
        NormalizeRecipe(recipe);

        MaterialBuildRequest request{};
        request.recipe = recipe;
        request.primitive_type = graph::PrimitiveType::Triangles;
        request.geometry_vertex_format = &gvf;
        request.shader_program_purpose = ShaderProgramPurpose::ForwardColor;

        ResolvedMaterial definition{};
        if(!ResolveMaterialFromRecipe(recipe, definition))
        {
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] 无法解析 SplineMesh VertexColor 配方");
            return nullptr;
        }
        if(!SelectCurrentScenePassProfileRequest(definition, request, request.render_template_request))
        {
            MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] 无法选择前向材质模板");
            return nullptr;
        }
        return mat_mgr->AcquireShaderProgram(request);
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

        material_single_ = CreateMaterialProgram(OrientationMode::SplineMesh);
        material_instanced_ = CreateMaterialProgram(OrientationMode::SplineInstanced);
        if(!material_single_ || !material_instanced_)
        {
            Shutdown();
            return false;
        }

        pipeline_config_ = MakeSolid3DConfig();
        pipeline_config_.cull_mode = vk::CullModeFlagBits::eNone;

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
        std::memcpy(p, &identity, sizeof(math::Matrix4f));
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

        vk::BufferRangePoolConfig pool_cfg;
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

    vk::Buffer *SplineMeshRenderPipeline::TakeCommandBuffer()
    {
        if(!free_command_buffers_.IsEmpty())
        {
            const int last = free_command_buffers_.GetCount() - 1;
            vk::Buffer *b = free_command_buffers_[last];
            free_command_buffers_.Delete(last);
            return b;
        }
        if(!device_)
            return nullptr;
        vk::Buffer *b = device_->CreateSSBO("SplineMesh:DrawCommand",
                                            sizeof(::hgl::mtl::MeshDrawCommand), nullptr,
                                            vk::BufferAllocPolicy::CPUVisible,
                                            vk::SharingMode::Exclusive,
                                            vk::BufferUpdateClass::Default);
        if(b)
            DeclareIdentityCoverage(b->GetResourceIdentity());
        return b;
    }

    vk::Buffer *SplineMeshRenderPipeline::TakeTaskBuffer()
    {
        if(!free_task_buffers_.IsEmpty())
        {
            const int last = free_task_buffers_.GetCount() - 1;
            vk::Buffer *b = free_task_buffers_[last];
            free_task_buffers_.Delete(last);
            return b;
        }
        if(!device_)
            return nullptr;
        vk::Buffer *b = device_->CreateINBO("SplineMesh:TaskIndirect",
                                            sizeof(VkDrawMeshTasksIndirectCommandEXT), nullptr,
                                            vk::BufferAllocPolicy::CPUVisible,
                                            vk::SharingMode::Exclusive,
                                            vk::BufferUpdateClass::Default);
        if(b)
            DeclareIdentityCoverage(b->GetResourceIdentity());
        return b;
    }

    void SplineMeshRenderPipeline::ReturnCommandBuffer(vk::Buffer *b)
    {
        if(b)
            free_command_buffers_.Add(b);
    }

    void SplineMeshRenderPipeline::ReturnTaskBuffer(vk::Buffer *b)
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
            v->range = vk::BufferRangeHandle();
            ReturnRowToFreeList(v->row_id);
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
        if(!source || !source->position_vab || !source->color_vab || !source->ibo)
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

        vk::BufferRangeWriteLease lease = range_pool_.Acquire(bytes, record.name + ":SplineSections");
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
        vk::BufferRangeHandle range;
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

        ::hgl::mtl::MeshDrawParams row{};
        row.is_indexed = 1u;
        row.index_count = source->index_count;
        row.vertex_count = source->vertex_count;
        row.data_index_count = source->index_count;
        row.data_vertex_count = source->vertex_count;
        row.index_base = 0u;
        row.vertex_base = 0u;
        row.first_instance = 0u;
        row.addr_position = device_->GetBufferDeviceAddressAligned16(source->position_vab->GetVkBuffer());
        row.addr_color = device_->GetBufferDeviceAddressAligned16(source->color_vab->GetVkBuffer());
        row.addr_index = device_->GetBufferDeviceAddressAligned16(source->ibo->GetVkBuffer());
        row.addr_instance_transforms = 0u;
        if(row.addr_position == 0u || row.addr_color == 0u || row.addr_index == 0u
         || !row_pool->Write(row_id, row))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }

        ::hgl::mtl::GeometryAABB aabb{};
        aabb.center[3] = GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;
        if(!row_pool->WriteGeometryAABB(row_id, aabb))
        {
            ReturnRowToFreeList(row_id);
            return false;
        }

        vk::Buffer *command_buffer = TakeCommandBuffer();
        vk::Buffer *task_buffer = TakeTaskBuffer();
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

        Version *slot = versions_.Create();
        if(!slot)
        {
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
        if(!source || !source->position_vab)
            return false;

        ValueArray<hgl::curve::SplineMeshSection> flat;
        if(!record.instanced)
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
            return true;
        }

        uint32_t section_count = 0u;
        uint32_t instance_count = 0u;
        Version *candidate = nullptr;
        if(!CreateVersion(record, flat, record.pending_params, candidate, section_count, instance_count))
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
        record.latest_params = record.pending_params;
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

        bool need_gpu = false;
        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *r = records_[i];
            if(r && r->active && r->dirty)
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
                Record *r = records_[i];
                if(r && r->active && r->dirty)
                {
                    r->last_sync_ok = false;
                }
            }
            return;
        }

        for(int i = 0; i < sources_.GetCount(); ++i)
        {
            if(sources_[i])
                EnsureSourceGPU(*sources_[i]);
        }

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *r = records_[i];
            if(r && r->active && r->dirty)
                SyncRecord(*r);
        }

        if(range_pool_.IsReady())
            range_pool_.Collect();
    }

    void SplineMeshRenderPipeline::Render(RenderCmdBuffer *cmd)
    {
        if(!cmd || !context_ || !initialized_)
            return;

        vk::RenderPass *active_pass = nullptr;
        if(vk::IRenderTarget *target = context_->Environment().GetRenderTarget())
            active_pass = target->GetRenderPass();
        if(!active_pass || active_pass->GetColorCount() == 0u)
            return;
        if(context_->Runner().PassScope().IsCardShadowLayerPass())
            return;

        if(pipeline_render_pass_ != active_pass)
        {
            pipeline_single_ = active_pass->CreatePipeline(material_single_, pipeline_config_);
            pipeline_instanced_ = active_pass->CreatePipeline(material_instanced_, pipeline_config_);
            pipeline_single_handle_ = pipeline_single_ ? active_pass->HandleOfPipeline(pipeline_single_) : PipelineHandle();
            pipeline_instanced_handle_ = pipeline_instanced_ ? active_pass->HandleOfPipeline(pipeline_instanced_) : PipelineHandle();
            pipeline_render_pass_ = active_pass;
        }
        if(!pipeline_single_ || !pipeline_instanced_)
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
        vk::GPUBuffer *l2w_gpu = identity_l2w_ ? identity_l2w_->GetGPUBuffer() : nullptr;
        vk::GPUBuffer *l2w_index_gpu = identity_l2w_index_ ? identity_l2w_index_->GetGPUBuffer() : nullptr;
        vk::GPUBuffer *count_gpu = draw_count_buffer_ ? draw_count_buffer_->GetGPUBuffer() : nullptr;
        if(!l2w_gpu || !l2w_index_gpu || !count_gpu)
            return;

        vk::Pipeline *bound_pipeline = nullptr;
        vk::ShaderProgram *bound_material = nullptr;

        for(int i = 0; i < records_.GetCount(); ++i)
        {
            Record *record = records_[i];
            if(!record || !record->active || !record->current || !record->drawable)
                continue;

            Version *version = record->current;
            SourceMesh *source = FindSource(record->source_id);
            if(!source || !source->position_vab || !source->color_vab || !source->ibo)
                continue;

            const bool instanced = record->instanced;
            vk::Pipeline *pipeline = instanced ? pipeline_instanced_ : pipeline_single_;
            PipelineHandle handle = instanced ? pipeline_instanced_handle_ : pipeline_single_handle_;
            vk::ShaderProgram *material = instanced ? material_instanced_ : material_single_;
            if(!pipeline || !handle.IsValid() || !material)
                continue;

            if(bound_pipeline != pipeline)
            {
                if(!detail::RecordPipelineReadUse(cmd, handle, "spline-mesh-pipeline"))
                    continue;
                cmd->BindPipeline(pipeline);
                cmd->ApplyPipelineState(pipeline_config_);
                gc->BindGlobalDescriptorSets(cmd, material->GetPipelineLayout());
                bound_pipeline = pipeline;
                bound_material = material;
            }
            (void)bound_material;

            uint64_t spline_addr = 0u;
            if(!version->range.BindBda(cmd, vk::ResourceUsage::Read, 0u, version->range_bytes, spline_addr)
             || spline_addr == 0u)
                continue;

            if(version->written_spline_addr != spline_addr)
            {
                version->row_params.addr_instance_transforms = spline_addr;
                if(!row_pool->Write(version->row_id, version->row_params))
                    continue;
                version->written_spline_addr = spline_addr;
            }

            vk::GPUBuffer *command_gpu = version->command_buffer ? version->command_buffer->GetGPUBuffer() : nullptr;
            vk::GPUBuffer *task_gpu = version->task_buffer ? version->task_buffer->GetGPUBuffer() : nullptr;
            if(!command_gpu || !task_gpu)
                continue;

            // Range 用途已由 BindBda 同时登记逻辑 Range 与物理 Block；
            // 源几何与命令/任务缓冲的生命周期由管线持有，随版本 Range 收敛后统一回收，
            // 不再逐缓冲占用命令单元的有限用途槽（48）。
            scene::PushRootAddresses(cmd,
                                     device_,
                                     material->GetPipelineLayout(),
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

            cmd->DrawMeshTasksIndirectCount(task_gpu->GetVkDeviceBuffer(), 0,
                                            count_gpu->GetVkDeviceBuffer(), 0, 1u);
        }
    }

    void SplineMeshRenderPipeline::DestroySourceMesh(SourceMesh &source)
    {
        if(source.position_vab)
        {
            ForgetIdentity(source.position_vab->GetResourceIdentity());
            vk::BufferLifecycleAccess::Destroy(source.position_vab);
            source.position_vab = nullptr;
        }
        if(source.color_vab)
        {
            ForgetIdentity(source.color_vab->GetResourceIdentity());
            vk::BufferLifecycleAccess::Destroy(source.color_vab);
            source.color_vab = nullptr;
        }
        if(source.ibo)
        {
            ForgetIdentity(source.ibo->GetResourceIdentity());
            vk::BufferLifecycleAccess::Destroy(source.ibo);
            source.ibo = nullptr;
        }
    }

    void SplineMeshRenderPipeline::DestroyPooledBuffers()
    {
        for(int i = 0; i < free_command_buffers_.GetCount(); ++i)
        {
            vk::Buffer *b = free_command_buffers_[i];
            if(b)
            {
                ForgetIdentity(b->GetResourceIdentity());
                vk::BufferLifecycleAccess::Destroy(b);
            }
        }
        free_command_buffers_.Clear();

        for(int i = 0; i < free_task_buffers_.GetCount(); ++i)
        {
            vk::Buffer *b = free_task_buffers_[i];
            if(b)
            {
                ForgetIdentity(b->GetResourceIdentity());
                vk::BufferLifecycleAccess::Destroy(b);
            }
        }
        free_task_buffers_.Clear();
    }

    void SplineMeshRenderPipeline::Shutdown()
    {
        bool has_resources = initialized_
            || material_single_ || material_instanced_
            || identity_l2w_ || identity_l2w_index_ || draw_count_buffer_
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

        if(!terminal_close_proof)
        {
            bool converged = true;
            for(int i = 0; i < sources_.GetCount(); ++i)
            {
                SourceMesh *s = sources_[i];
                if(!s)
                    continue;
                if(s->position_vab && !UseIsRetired(s->position_vab->GetResourceIdentity()))
                    converged = false;
                if(s->color_vab && !UseIsRetired(s->color_vab->GetResourceIdentity()))
                    converged = false;
                if(s->ibo && !UseIsRetired(s->ibo->GetResourceIdentity()))
                    converged = false;
            }
            if(!converged)
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSRender, "[SplineMeshRenderPipeline] Shutdown 推迟：源几何仍有录制/在途用途，资源保留");
                return;
            }
        }

        for(int i = 0; i < versions_.GetCount(); ++i)
            if(versions_[i])
                versions_[i]->range = vk::BufferRangeHandle();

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
                vk::BufferLifecycleAccess::Destroy(v->command_buffer);
                v->command_buffer = nullptr;
            }
            if(v->task_buffer)
            {
                ForgetIdentity(v->task_buffer->GetResourceIdentity());
                vk::BufferLifecycleAccess::Destroy(v->task_buffer);
                v->task_buffer = nullptr;
            }
        }
        versions_.ClearAndDeallocate();
        retired_.Clear();

        for(int i = 0; i < sources_.GetCount(); ++i)
            if(sources_[i])
                DestroySourceMesh(*sources_[i]);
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
            vk::BufferLifecycleAccess::Destroy(identity_l2w_);
            identity_l2w_ = nullptr;
        }
        if(identity_l2w_index_)
        {
            ForgetIdentity(identity_l2w_index_->GetResourceIdentity());
            vk::BufferLifecycleAccess::Destroy(identity_l2w_index_);
            identity_l2w_index_ = nullptr;
        }
        if(draw_count_buffer_)
        {
            ForgetIdentity(draw_count_buffer_->GetResourceIdentity());
            vk::BufferLifecycleAccess::Destroy(draw_count_buffer_);
            draw_count_buffer_ = nullptr;
        }

        ShaderProgramManager *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;
        if(material_single_ && mat_mgr)
            mat_mgr->Release(material_single_);
        if(material_instanced_ && mat_mgr)
            mat_mgr->Release(material_instanced_);
        material_single_ = nullptr;
        material_instanced_ = nullptr;

        pipeline_single_ = nullptr;
        pipeline_instanced_ = nullptr;
        pipeline_render_pass_ = nullptr;
        pipeline_single_handle_ = PipelineHandle();
        pipeline_instanced_handle_ = PipelineHandle();
        device_ = nullptr;
        initialized_ = false;
        prepared_frame_ = UINT32_MAX;
        shutdown_deferred_ = false;
    }
}
