#include <hgl/ecs/support/line/DebugLineShapeManager.h>
#include <hgl/ecs/support/line/LineShapeGenerator.h>
#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKShaderProgram.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/scene/mesh/GeometryDrawRange.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/SSBOBufferRegistry.h>
#include <hgl/scene/render/RenderContext.h>
#include <hgl/scene/ubo/GlobalAddresses.h>
#include <hgl/scene/RootAddressPush.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/common/RenderOptions.h>
#include <glm/glm.hpp>
#include <cstring>

namespace hgl::ecs
{
    const AnsiString DebugLineShapeManager::kName{ "DebugLineShape" };

    namespace
    {
        // 标准原生线顶点 ABI：Position(V3F) + Color(R8_UINT 调色板索引) + TransformID(R32_UINT)。
        scene::GeometryVertexFormat CreateDebugLineGeometryVertexFormat()
        {
            scene::GeometryVertexFormat gvf;
            gvf.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3, sizeof(float) * 3);
            gvf.Add(::hgl::render::VertexSemantic::Color, VK_FORMAT_R8_UINT, 1, sizeof(uint8_t));
            gvf.Add(::hgl::render::VertexSemantic::TransformID, VK_FORMAT_R32_UINT, 1, sizeof(uint32_t));
            return gvf;
        }

        math::Vector3f TransformShapePoint(const math::Matrix4f &m, const math::Vector3f &v)
        {
            const glm::vec4 p = m * glm::vec4(v.x, v.y, v.z, 1.0f);
            return math::Vector3f(p.x, p.y, p.z);
        }
    }

    // -------------------------------------------------------------------------
    // LineBuffer helpers
    // -------------------------------------------------------------------------

    void DebugLineShapeManager::LineBuffer::Reset()
    {
        line_count = 0;
        draw_ready = false;

        if (va_pos.IsValid())
            va_pos.Seek(0);
        if (va_color.IsValid())
            va_color.Seek(0);
        if (va_transform.IsValid())
            va_transform.Seek(0);
        if (draw_range)
            draw_range->vertex_count = 0;
    }

    void DebugLineShapeManager::LineBuffer::Clear()
    {
        draw_ready = false;

        va_pos.Bind(nullptr);
        va_color.Bind(nullptr);
        va_transform.Bind(nullptr);

        detail::FlushRetiredLineBuffers(retired_buffers, 0ull, true);
        retired_buffers.Clear();

        SAFE_CLEAR(data_buffer);
        SAFE_CLEAR(draw_range);
        hgl::scene::GeometryFactoryInternal::DestroyRef(geometry);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(mesh_draw_params);
        mesh_draw_params = nullptr;
        line_count = 0;
        gpu_capacity = 0;
        material = nullptr;
        backoff.Reset();
    }

    int DebugLineShapeManager::LineBuffer::FlushRetired(const uint64_t proven_completed, const bool proof_all)
    {
        return detail::FlushRetiredLineBuffers(retired_buffers, proven_completed, proof_all);
    }

    bool DebugLineShapeManager::LineBuffer::EnsureCapacity(
        uint32_t needed,
        ::hgl::render::vulkan::Device *dev,
        scene::BufferManager *bm,
        uint32_t frame_serial,
        uint32_t frame_slot,
        uint64_t retire_epoch)
    {
        if ((gpu_capacity == 0) != (geometry == nullptr)
         || (geometry && (!data_buffer || !draw_range))
         || (!geometry && (data_buffer || draw_range)))
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] LineBuffer state invariant failed (capacity={} geometry={:p} data={:p} range={:p})",
                       gpu_capacity,
                       static_cast<void *>(geometry),
                       static_cast<void *>(data_buffer),
                       static_cast<void *>(draw_range));
            return false;
        }

        if (needed <= gpu_capacity)
        {
            if (geometry
             && (!va_pos.IsValid() || !va_color.IsValid() || !va_transform.IsValid()))
            {
                MLogErrorF(ECSLine, "[DebugLineShapeManager] LineBuffer accessors invalid at existing capacity={}", gpu_capacity);
                return false;
            }
            return true;
        }

        if (!dev)
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] Cannot grow LineBuffer without a Vulkan device");
            return false;
        }

        if (!bm)
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] Cannot grow LineBuffer without BufferManager");
            return false;
        }

        uint32_t new_cap = 0;
        if (!detail::ComputeLineBufferTargetCapacity(needed, LINES_GRANULE, gpu_capacity, new_cap))
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] LineBuffer capacity overflow: need={} max={}",
                       needed, static_cast<unsigned long long>(detail::kLineBufferMaxCapacity));
            return false;
        }

        if (dev->IsDrawPhaseActive())
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] Refusing to grow LineBuffer while draw commands are being recorded");
            return false;
        }

        if (backoff.ShouldSkip(new_cap, frame_serial))
            return false;

        auto record_failure = [&]()
        {
            backoff.RecordFailure(new_cap, frame_serial);
            return false;
        };

        detail::LineBufferCandidate candidate;
        if (!candidate.Create(dev,
                              bm,
                              CreateDebugLineGeometryVertexFormat(),
                              AnsiString("DebugLineShapeBuffer:Slot") + AnsiString::numberOf(frame_slot),
                              new_cap,
                              "[DebugLineShapeManager]"))
            return record_failure();

        scene::Geometry *candidate_geometry = candidate.geometry;
        const int pos_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::Position);
        const int color_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::Color);
        const int transform_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::TransformID);

        if (pos_idx < 0 || color_idx < 0 || transform_idx < 0)
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] Replacement LineBuffer is missing a required vertex semantic");
            candidate.Discard();
            return record_failure();
        }

        bool replacement_installed = false;
        {
            hgl::render::vulkan::TypedArrayView3f candidate_va_pos(candidate_geometry->GetVertexAttribBuffer(pos_idx));
            hgl::render::vulkan::TypedArrayView1u8 candidate_va_color(candidate_geometry->GetVertexAttribBuffer(color_idx));
            TransformIDAccessor candidate_va_transform(candidate_geometry->GetVertexAttribBuffer(transform_idx));
            const bool pos_valid = candidate_va_pos.IsValid();
            const bool color_valid = candidate_va_color.IsValid();
            const bool transform_valid = candidate_va_transform.IsValid();

            if (!pos_valid || !color_valid || !transform_valid)
            {
                MLogErrorF(ECSLine, "[DebugLineShapeManager] Replacement LineBuffer accessor map failed (pos={} color={} transform={})",
                          pos_valid ? 1 : 0, color_valid ? 1 : 0, transform_valid ? 1 : 0);
            }
            else
            {
                va_pos = static_cast<hgl::render::vulkan::TypedArrayView3f &&>(candidate_va_pos);
                va_color = static_cast<hgl::render::vulkan::TypedArrayView1u8 &&>(candidate_va_color);
                va_transform = static_cast<TransformIDAccessor &&>(candidate_va_transform);

                if (geometry || data_buffer || draw_range)
                {
                    if (dev->IsDeviceLost())
                    {
                        SAFE_CLEAR(draw_range);
                        SAFE_CLEAR(data_buffer);
                        hgl::scene::GeometryFactoryInternal::DestroyRef(geometry);
                    }
                    else
                    {
                        retired_buffers.Add({ geometry, data_buffer, draw_range, retire_epoch });
                        geometry = nullptr;
                        data_buffer = nullptr;
                        draw_range = nullptr;
                    }
                }

                candidate.Install(geometry, data_buffer, draw_range);
                replacement_installed = true;
            }
        }

        if (!replacement_installed)
        {
            candidate.Discard();
            return record_failure();
        }

        va_pos.Seek(0);
        va_color.Seek(0);
        va_transform.Seek(0);
        line_count = 0;
        gpu_capacity = new_cap;
        backoff.Reset();
        return true;
    }

    void DebugLineShapeManager::LineBuffer::Draw(::hgl::render::vulkan::RenderCmdBuffer *cmd, const uint32_t max_group_count_x)
    {
        if (!cmd)
        {
            MLogWarningF(ECSLine, "[DebugLineShapeManager] Draw skipped: cmd is null");
            return;
        }

        if (line_count == 0)
            return;

        if (!draw_ready)
        {
            MLogWarningF(ECSLine, "[DebugLineShapeManager] Draw skipped: draw_ready=false line_count={}", line_count);
            return;
        }

        if (!data_buffer || !draw_range || !geometry || !material || !mesh_draw_params)
        {
            MLogWarningF(ECSLine, "[DebugLineShapeManager] Draw skipped: missing buffer/geometry/material line_count={}", line_count);
            return;
        }

        detail::SimpleLineDispatchPlan plan{};
        if (!detail::ComputeSimpleLineDispatchPlan(line_count,
                                                   DebugLineShapeManager::MESH_GROUP_SIZE,
                                                   max_group_count_x,
                                                   plan))
        {
            MLogWarningF(ECSLine, "[DebugLineShapeManager] Draw skipped: dispatch plan rejected (line_count={} max_group_count_x={})",
                        line_count, max_group_count_x);
            return;
        }

        if (!detail::RecordGeometryReadUses(cmd, geometry))
        {
            MLogWarningF(ECSLine, "[DebugLineShapeManager] geometry usage registration failed; skip draw (line_count={})", line_count);
            return;
        }

        if (!detail::RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity(), "DebugLineShape:mesh_draw_params"))
        {
            MLogWarningF(ECSLine, "[DebugLineShapeManager] mesh_draw_params usage registration failed; skip draw (line_count={})", line_count);
            return;
        }

        cmd->DrawMeshTasks(plan.group_count);
    }

    // -------------------------------------------------------------------------
    // DebugLineShapeManager
    // -------------------------------------------------------------------------

    DebugLineShapeManager::DebugLineShapeManager(ECSContext *context)
        : context_(context)
    {
    }

    DebugLineShapeManager::~DebugLineShapeManager()
    {
        Shutdown();

        if (shutdown_deferred_)
            MLogErrorF(ECSLine, "[DebugLineShapeManager] destructor: LineBuffer still holds GPU resources (shutdown deferred; leak reported)");
    }

    const AnsiString &DebugLineShapeManager::GetName() const
    {
        return kName;
    }

    ECSContext *DebugLineShapeManager::GetWorld() const
    {
        return context_;
    }

    bool DebugLineShapeManager::Initialize()
    {
        if (initialized_)
            return true;

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!gc)
        {
            if (auto *rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
                gc = rc->GetGraphicsContext();
        }
        if (!gc)
            return false;

        auto *rt = context_->Environment().GetRenderTarget();
        if (!rt || !rt->GetRenderPass())
            return false;

        device_ = gc->GetDevice();
        if (!device_)
            return false;

        const scene::GeometryVertexFormat line_gvf = CreateDebugLineGeometryVertexFormat();

        ::hgl::mtl::MaterialRecipe recipe{};
        recipe.domain = ::hgl::mtl::MaterialDomain::VertexPaletteLines;

        auto *mat_mgr = gc->GetMaterialManager();
        if (!mat_mgr)
            return false;

        {
            ::hgl::mtl::MaterialBuildRequest mtl_request{};
            mtl_request.recipe = recipe;
            mtl_request.primitive_type = ::hgl::render::PrimitiveType::Lines;
            mtl_request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&line_gvf);
            ::hgl::mtl::PassProfileValidationDiagnostic template_diagnostic{};
            if (!::hgl::mtl::ResolveScenePassProfileRequest(
                    ::hgl::mtl::PassProfileID::ForwardUnlit,
                    ::hgl::render::ShaderStage::Fragment,
                    ::hgl::mtl::MakeForwardUnlitProfile(),
                    mtl_request.render_template_request, template_diagnostic))
                return false;
            material_ = mat_mgr->AcquireShaderProgram(mtl_request);
        }
        if (!material_)
            return false;

        pipeline_config_ = ::hgl::mtl::MakeLineMeshConfig();
        SyncTransformBinding();
        initialized_ = true;
        return true;
    }

    void DebugLineShapeManager::SyncTransformBinding()
    {
        if (!context_ || !material_)
            return;

        auto transform_system_sp = context_->GetSystem<TransformSystem>();
        auto *transform_system = transform_system_sp.get();
        if (!transform_system)
            return;

        transform_system->EnsureTransformBuffer();
        auto *transform_buffer = transform_system->GetTransformBuffer();
        if (!transform_buffer)
            return;

        auto *transform_data_buffer = transform_buffer->GetTransformDataBuffer();
        if (!transform_data_buffer)
            return;

        const uint32_t static_count = transform_system->GetStaticCount();
        const uint32_t dynamic_count = transform_system->GetDynamicCount();
        transform_buffer->EnsureBudget(static_count, dynamic_count);

        if (transform_buffer != bound_transform_buffer_
         || transform_data_buffer != bound_transform_data_buffer_)
        {
            bound_transform_buffer_ = transform_buffer;
            bound_transform_data_buffer_ = transform_data_buffer;
        }
    }

    bool DebugLineShapeManager::ValidateHandle(const LineShapeHandle handle, ShapeEntry *&out_entry) const
    {
        out_entry = nullptr;
        if (handle.index >= static_cast<uint32_t>(entries_.GetCount()))
            return false;

        ShapeEntry *entry = entries_[static_cast<int>(handle.index)];
        if (!entry || !entry->active || entry->generation != handle.generation)
            return false;

        out_entry = entry;
        return true;
    }

    LineShapeHandle DebugLineShapeManager::CreateShape(const LineShapeDesc &desc,
                                                       const LineColorScheme &colors,
                                                       const math::Matrix4f &world_matrix)
    {
        LineShapeGeometry local;
        if (!BuildLineShape(desc, local))
            return LineShapeHandle{};

        uint32_t index = UINT32_MAX;
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            ShapeEntry *entry = entries_[i];
            if (entry && !entry->active)
            {
                index = static_cast<uint32_t>(i);
                break;
            }
        }

        ShapeEntry *entry = nullptr;
        if (index == UINT32_MAX)
        {
            entry = entries_.Create();
            if (!entry)
                return LineShapeHandle{};
            index = static_cast<uint32_t>(entries_.GetCount() - 1);
        }
        else
        {
            entry = entries_[static_cast<int>(index)];
        }

        entry->active = true;
        entry->generation = next_generation_++;
        if (entry->generation == 0)
            entry->generation = next_generation_++;
        entry->desc = desc;
        entry->colors = colors;
        entry->world_matrix = world_matrix;
        entry->local_geometry.segments = local.segments;
        entry->visible = true;

        MarkDirty();

        LineShapeHandle handle;
        handle.index = index;
        handle.generation = entry->generation;
        return handle;
    }

    bool DebugLineShapeManager::UpdateShape(const LineShapeHandle handle, const LineShapeDesc &desc)
    {
        ShapeEntry *entry = nullptr;
        if (!ValidateHandle(handle, entry))
            return false;

        LineShapeGeometry local;
        if (!BuildLineShape(desc, local))
            return false;

        entry->desc = desc;
        entry->local_geometry.segments = local.segments;
        MarkDirty();
        return true;
    }

    bool DebugLineShapeManager::SetWorldMatrix(const LineShapeHandle handle, const math::Matrix4f &world_matrix)
    {
        ShapeEntry *entry = nullptr;
        if (!ValidateHandle(handle, entry))
            return false;

        if (memcmp(&entry->world_matrix, &world_matrix, sizeof(math::Matrix4f)) != 0)
        {
            entry->world_matrix = world_matrix;
            MarkDirty();
        }
        return true;
    }

    bool DebugLineShapeManager::SetColorScheme(const LineShapeHandle handle, const LineColorScheme &colors)
    {
        ShapeEntry *entry = nullptr;
        if (!ValidateHandle(handle, entry))
            return false;

        if (memcmp(&entry->colors, &colors, sizeof(LineColorScheme)) != 0)
        {
            entry->colors = colors;
            MarkDirty();
        }
        return true;
    }

    bool DebugLineShapeManager::SetVisible(const LineShapeHandle handle, const bool visible)
    {
        ShapeEntry *entry = nullptr;
        if (!ValidateHandle(handle, entry))
            return false;

        if (entry->visible != visible)
        {
            entry->visible = visible;
            MarkDirty();
        }
        return true;
    }

    void DebugLineShapeManager::DestroyShape(const LineShapeHandle handle)
    {
        ShapeEntry *entry = nullptr;
        if (!ValidateHandle(handle, entry))
            return;

        entry->active = false;
        MarkDirty();
    }

    void DebugLineShapeManager::Clear()
    {
        entries_.Clear();
        total_line_count_ = 0;
        line_buffer_.draw_ready = false;
        MarkDirty();
    }

    uint32_t DebugLineShapeManager::GetShapeCount() const
    {
        uint32_t count = 0;
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            const ShapeEntry *entry = entries_[i];
            if (entry && entry->active)
                ++count;
        }
        return count;
    }

    bool DebugLineShapeManager::PrepareFrame()
    {
        return true;
    }

    bool DebugLineShapeManager::WriteSegments(ShapeEntry &entry, const uint32_t transform_id)
    {
        const int segment_count = entry.local_geometry.segments.GetCount();
        for (int i = 0; i < segment_count; ++i)
        {
            const LineSegmentData &seg = entry.local_geometry.segments[i];
            const math::Vector3f from = TransformShapePoint(entry.world_matrix, seg.from);
            const math::Vector3f to = TransformShapePoint(entry.world_matrix, seg.to);

            const size_t role_index = static_cast<size_t>(seg.role);
            const uint8_t color_index =
                (role_index < static_cast<size_t>(LineColorRole::Count))
                    ? entry.colors.palette_index[role_index]
                    : entry.colors.palette_index[0];

            const bool wrote_ok =
                (line_buffer_.va_pos.Write(from)
                 & line_buffer_.va_pos.Write(to)
                 & line_buffer_.va_color.Write(color_index)
                 & line_buffer_.va_color.Write(color_index)
                 & line_buffer_.va_transform.Write(transform_id)
                 & line_buffer_.va_transform.Write(transform_id));

            if (!wrote_ok)
                return false;

            ++line_buffer_.line_count;
        }
        return true;
    }

    void DebugLineShapeManager::RunBuild()
    {
        if (!context_)
            return;

        uint32_t expected_total = 0;
        uint32_t active_count = 0;
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            const ShapeEntry *entry = entries_[i];
            if (!entry || !entry->active)
                continue;
            ++active_count;
            if (!entry->visible)
                continue;

            const uint64_t count = static_cast<uint64_t>(entry->local_geometry.segments.GetCount());
            if (count + expected_total > static_cast<uint64_t>(detail::kSimpleLineMaxLines))
            {
                MLogErrorF(ECSLine, "[DebugLineShapeManager] total line count exceeds kSimpleLineMaxLines; skip frame draw (need={})",
                          static_cast<unsigned long long>(count + expected_total));
                total_line_count_ = 0;
                line_buffer_.draw_ready = false;
                buffer_dirty_ = true;
                return;
            }
            expected_total += static_cast<uint32_t>(count);
        }

        if (active_count == 0 || expected_total == 0)
        {
            total_line_count_ = 0;
            line_buffer_.draw_ready = false;
            buffer_dirty_ = false;
            return;
        }

        if (!initialized_ && !Initialize())
            return;

        SyncTransformBinding();

        if (device_)
        {
            const bool proof_all = device_->IsQuiesceProven() || device_->IsDeviceLost();
            const uint64_t proven = proof_all
                ? UINT64_MAX
                : context_->Environment().GetProvenCompletedSerial();
            line_buffer_.FlushRetired(proven, proof_all);
        }

        line_buffer_.material = material_;

        if (!buffer_dirty_ && line_buffer_.draw_ready && line_buffer_.line_count == expected_total)
        {
            total_line_count_ = line_buffer_.line_count;
            return;
        }

        scene::GraphicsContext *const line_gc = context_->Environment().GetGraphicsContext();
        scene::BufferManager *const line_bm = line_gc ? line_gc->GetBufferManager() : nullptr;

        const uint32_t frame_serial = context_->Runner().FrameCache().frame_serial;
        if (!line_buffer_.EnsureCapacity(expected_total,
                                          device_,
                                          line_bm,
                                          frame_serial,
                                          0u,
                                          detail::LineBufferRetireEpoch(
                                              context_->Environment().GetGraphicsSubmitSerial())))
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] EnsureCapacity failed: need={} cap={}",
                      expected_total, line_buffer_.gpu_capacity);
            total_line_count_ = 0;
            line_buffer_.draw_ready = false;
            buffer_dirty_ = true;
            return;
        }

        line_buffer_.Reset();

        bool build_ok = true;
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            ShapeEntry *entry = entries_[i];
            if (!entry || !entry->active || !entry->visible)
                continue;

            // TransformID 恒 0：世界矩阵已在 CPU 烘焙进顶点，依赖 l2w.mats[0] 单位阵。
            if (!WriteSegments(*entry, 0u))
            {
                build_ok = false;
                MLogErrorF(ECSLine, "[DebugLineShapeManager] WriteSegments failed at shape index={}; abort frame build", i);
                break;
            }
        }

        if (line_buffer_.draw_range && build_ok)
            line_buffer_.draw_range->vertex_count = line_buffer_.line_count * 2u;

        total_line_count_ = build_ok ? line_buffer_.line_count : 0;

        bool params_row_ok = false;
        bool command_ok = false;
        if (build_ok && device_ && total_line_count_ > 0)
        {
            if (!line_buffer_.mesh_draw_params)
                line_buffer_.mesh_draw_params = device_->CreateSSBO(
                    "ECS:DebugLineShape:MeshDrawCommands", sizeof(::hgl::mtl::MeshDrawCommand));

            auto *pool = line_gc ? line_gc->GetGlobalSSBOBufferRegistry() : nullptr;

            if (!line_buffer_.mesh_draw_params)
            {
                MLogErrorF(ECSLine, "[DebugLineShapeManager] per-draw params buffer creation failed (line_count=%u)",
                          total_line_count_);
            }

            if (line_buffer_.geometry && pool && device_)
                line_buffer_.geometry->EnsureMeshDrawParams(pool, device_);

            const uint32_t geometry_id =
                line_buffer_.geometry ? line_buffer_.geometry->GetPublishedGeometryID() : 0;

            if (pool && geometry_id != 0)
            {
                ::hgl::mtl::MeshDrawParams row{};
                row.index_base = 0;
                row.vertex_base = 0;
                row.is_indexed = 0;
                row.vertex_count = total_line_count_ * 2u;
                row.index_count = 0;
                row.data_vertex_count = static_cast<uint32_t>(line_buffer_.geometry->GetVertexCount());
                row.data_index_count = static_cast<uint32_t>(line_buffer_.geometry->GetIndexCount());
                row.first_instance = 0;

                if (auto *rdm = line_gc->GetSSBOBufferRegistry())
                {
                    const uint64_t null_addr = rdm->GetNullRowAddress();
                    row.addr_uv = null_addr;
                    row.addr_ntb = null_addr;
                    row.addr_luminance = null_addr;
                    row.addr_index = null_addr;
                    row.addr_size = null_addr;

                    auto fill_addr = [&](::hgl::render::VertexSemantic semantic, uint64_t &field)
                    {
                        if (auto *vab = line_buffer_.geometry->GetVertexAttribBuffer(semantic))
                            field = device_->GetBufferDeviceAddressAligned16(vab->GetVkBuffer());
                    };

                    fill_addr(::hgl::render::VertexSemantic::Position, row.addr_position);
                    fill_addr(::hgl::render::VertexSemantic::Color, row.addr_color);
                    fill_addr(::hgl::render::VertexSemantic::TransformID, row.addr_transform_id);
                }

                params_row_ok = pool->Write(geometry_id, row);
                if (!params_row_ok)
                {
                    MLogErrorF(ECSLine, "[DebugLineShapeManager] MeshDrawParams row write failed (geometry_id=%u line_count=%u)",
                              geometry_id, total_line_count_);
                }
            }
            else
            {
                MLogErrorF(ECSLine, "[DebugLineShapeManager] MeshDrawParams row not available (pool=%d geometry_id=%u line_count=%u)",
                          pool ? 1 : 0, geometry_id, total_line_count_);
            }

            if (line_buffer_.mesh_draw_params && params_row_ok)
            {
                auto *gpu = line_buffer_.mesh_draw_params->GetGPUBuffer();
                auto *cmd = gpu ? static_cast<::hgl::mtl::MeshDrawCommand *>(
                    gpu->Map(0, sizeof(::hgl::mtl::MeshDrawCommand))) : nullptr;

                if (cmd)
                {
                    cmd->geometry_id = geometry_id;
                    cmd->first_instance = 0;
                    gpu->Unmap();
                    command_ok = true;
                }
                else
                {
                    MLogErrorF(ECSLine, "[DebugLineShapeManager] MeshDrawCommand mapping failed (line_count=%u)",
                              total_line_count_);
                }
            }
        }

        line_buffer_.draw_ready = build_ok && params_row_ok && command_ok;
        buffer_dirty_ = !line_buffer_.draw_ready;

        if (total_line_count_ > 0 && !line_buffer_.draw_ready)
        {
            MLogErrorF(ECSLine, "[DebugLineShapeManager] build incomplete; skip frame draw (line_count=%u build_ok=%d params_row_ok=%d command_ok=%d)",
                      total_line_count_, build_ok ? 1 : 0, params_row_ok ? 1 : 0, command_ok ? 1 : 0);
        }
    }

    void DebugLineShapeManager::Render(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if (!cmd)
            return;

        if (total_line_count_ == 0)
            return;

        if (!initialized_ || !material_)
            return;

        ::hgl::render::vulkan::IRenderTarget *active_target = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        ::hgl::render::vulkan::RenderPass *active_pass = active_target ? active_target->GetRenderPass() : nullptr;
        if (!active_pass)
            return;

        if (context_->Runner().PassScope().IsCardShadowLayerPass())
            return;
        if (active_pass->GetColorCount() == 0)
            return;

        if (pipeline_render_pass_ != active_pass)
        {
            pipeline_ = active_pass->CreatePipeline(material_, pipeline_config_);
            pipeline_render_pass_ = pipeline_ ? active_pass : nullptr;
            pipeline_handle_ = pipeline_ ? active_pass->HandleOfPipeline(pipeline_) : PipelineHandle();
        }

        if (!pipeline_)
            return;

        if (!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "debug-line-shape-pipeline"))
            return;

        cmd->BindPipeline(pipeline_);
        cmd->ApplyPipelineState(pipeline_config_);

        if (auto *rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
        {
            if (auto *gc = rc->GetGraphicsContext())
                gc->BindGlobalDescriptorSets(cmd, material_->GetPipelineLayout());
        }

        line_buffer_.material = material_;

        ::hgl::render::vulkan::GPUBuffer *l2w_gpu = nullptr;
        if (bound_transform_data_buffer_)
            l2w_gpu = bound_transform_data_buffer_->GetGPUBuffer();

        const uint32_t active_cam_row = context_ ? context_->GetActiveCameraRow() : 0;

        scene::GraphicsContext *addr_gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!addr_gc)
        {
            if (auto *addr_rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
                addr_gc = addr_rc->GetGraphicsContext();
        }

        const uint64_t addr_global_addresses =
            addr_gc ? addr_gc->GetGlobalAddressesAddress() : 0;

        scene::PushRootAddresses(
            cmd,
            device_,
            material_->GetPipelineLayout(),
            addr_global_addresses,
            context_ ? context_->GPUResources().GetWorldAddressesAddress() : 0,
            line_buffer_.mesh_draw_params
                ? line_buffer_.mesh_draw_params->GetGPUBuffer() : nullptr,
            l2w_gpu,
            nullptr,
            nullptr,
            0,
            nullptr,
            nullptr,
            nullptr,
            active_cam_row);

        const uint32_t max_group_count_x =
            (device_ && device_->GetPhyDevice())
                ? device_->GetPhyDevice()->GetLimits().maxComputeWorkGroupCount[0]
                : 0u;

        line_buffer_.Draw(cmd, max_group_count_x);
    }

    void DebugLineShapeManager::Shutdown()
    {
        const bool has_gpu_resources = line_buffer_.geometry != nullptr || line_buffer_.mesh_draw_params != nullptr;

        if (has_gpu_resources)
        {
            if (!device_)
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSLine, "[DebugLineShapeManager] Shutdown deferred: no Vulkan device to prove completion");
                return;
            }

            if (!device_->WaitIdle())
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSLine, "[DebugLineShapeManager] Shutdown deferred: GPU completion not proven");
                return;
            }
        }

        line_buffer_.Clear();

        if (auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr)
        {
            auto *mat_mgr = gc->GetMaterialManager();
            if (mat_mgr && material_)
            {
                mat_mgr->Release(material_);
                material_ = nullptr;
            }
        }

        pipeline_ = nullptr;
        device_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
        prepared_frame_ = UINT32_MAX;
        total_line_count_ = 0;
        buffer_dirty_ = true;
        bound_transform_buffer_ = nullptr;
        bound_transform_data_buffer_ = nullptr;
        entries_.Clear();
    }

    DebugLineShapeManager *GetDebugLineShapeManager(ECSContext *context)
    {
        if (!context)
            return nullptr;

        return dynamic_cast<DebugLineShapeManager *>(
            context->PipelineRegistry().Get(DebugLineShapeManager::kName));
    }
}//namespace hgl::ecs
