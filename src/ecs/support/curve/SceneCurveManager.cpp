#include <hgl/ecs/support/curve/SceneCurveManager.h>
#include <hgl/curve/CurvePath.h>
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
#include <cmath>

namespace hgl::ecs
{
    const AnsiString SceneCurveManager::kName{ "SceneCurve" };

    namespace
    {
        scene::GeometryVertexFormat CreateCurveLineGeometryVertexFormat()
        {
            scene::GeometryVertexFormat gvf;
            gvf.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3, sizeof(float) * 3);
            gvf.Add(::hgl::render::VertexSemantic::Color, VK_FORMAT_R8_UINT, 1, sizeof(uint8_t));
            gvf.Add(::hgl::render::VertexSemantic::TransformID, VK_FORMAT_R32_UINT, 1, sizeof(uint32_t));
            return gvf;
        }

        float VecLength(const math::Vector3f &v)
        {
            return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        }

        math::Vector3f VecAdd(const math::Vector3f &a, const math::Vector3f &b)
        {
            return math::Vector3f(a.x + b.x, a.y + b.y, a.z + b.z);
        }

        math::Vector3f VecSub(const math::Vector3f &a, const math::Vector3f &b)
        {
            return math::Vector3f(a.x - b.x, a.y - b.y, a.z - b.z);
        }

        math::Vector3f VecMul(const math::Vector3f &a, const float s)
        {
            return math::Vector3f(a.x * s, a.y * s, a.z * s);
        }

        bool SameSampling(const SceneCurveSamplingSettings &a, const SceneCurveSamplingSettings &b)
        {
            return std::fabs(a.bake_tolerance - b.bake_tolerance) <= 1e-9f
                && a.max_segments == b.max_segments
                && a.frame_sample_count == b.frame_sample_count
                && std::fabs(a.initial_up.x - b.initial_up.x) <= 1e-6f
                && std::fabs(a.initial_up.y - b.initial_up.y) <= 1e-6f
                && std::fabs(a.initial_up.z - b.initial_up.z) <= 1e-6f
                && std::fabs(a.marker_size - b.marker_size) <= 1e-6f
                && std::fabs(a.frame_axis_size - b.frame_axis_size) <= 1e-6f;
        }

        bool ValidSampling(const SceneCurveSamplingSettings &s)
        {
            return std::isfinite(s.bake_tolerance) && s.bake_tolerance > 0.0f
                && s.max_segments >= 1u && s.max_segments <= 1000000u
                && s.frame_sample_count >= 2u && s.frame_sample_count <= 100000u
                && std::isfinite(s.initial_up.x) && std::isfinite(s.initial_up.y) && std::isfinite(s.initial_up.z)
                && (s.initial_up.x * s.initial_up.x + s.initial_up.y * s.initial_up.y + s.initial_up.z * s.initial_up.z) > 1e-10f
                && std::isfinite(s.marker_size) && s.marker_size > 0.0f
                && std::isfinite(s.frame_axis_size) && s.frame_axis_size > 0.0f;
        }
    }

    // -------------------------------------------------------------------------
    // LineBuffer
    // -------------------------------------------------------------------------

    void SceneCurveManager::LineBuffer::Reset()
    {
        line_count = 0;
        draw_ready = false;
        if (va_pos.IsValid()) va_pos.Seek(0);
        if (va_color.IsValid()) va_color.Seek(0);
        if (va_transform.IsValid()) va_transform.Seek(0);
        if (draw_range) draw_range->vertex_count = 0;
    }

    void SceneCurveManager::LineBuffer::Clear()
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

    int SceneCurveManager::LineBuffer::FlushRetired(const uint64_t proven_completed, const bool proof_all)
    {
        return detail::FlushRetiredLineBuffers(retired_buffers, proven_completed, proof_all);
    }

    bool SceneCurveManager::LineBuffer::EnsureCapacity(
        const uint32_t needed,
        ::hgl::render::vulkan::Device *dev,
        scene::BufferManager *bm,
        const uint32_t frame_serial,
        const uint32_t frame_slot,
        const uint64_t retire_epoch)
    {
        if ((gpu_capacity == 0) != (geometry == nullptr)
         || (geometry && (!data_buffer || !draw_range))
         || (!geometry && (data_buffer || draw_range)))
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] LineBuffer state invariant failed (capacity={} geometry={:p} data={:p} range={:p})",
                       gpu_capacity, static_cast<void *>(geometry), static_cast<void *>(data_buffer), static_cast<void *>(draw_range));
            return false;
        }
        if (needed <= gpu_capacity)
        {
            if (geometry && (!va_pos.IsValid() || !va_color.IsValid() || !va_transform.IsValid()))
            {
                MLogErrorF(ECSLine, "[SceneCurveManager] LineBuffer accessors invalid at existing capacity={}", gpu_capacity);
                return false;
            }
            return true;
        }
        if (!dev)
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] Cannot grow LineBuffer without a Vulkan device");
            return false;
        }
        if (!bm)
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] Cannot grow LineBuffer without BufferManager");
            return false;
        }
        uint32_t new_cap = 0;
        if (!detail::ComputeLineBufferTargetCapacity(needed, LINES_GRANULE, gpu_capacity, new_cap))
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] LineBuffer capacity overflow: need={} max={}",
                       needed, static_cast<unsigned long long>(detail::kLineBufferMaxCapacity));
            return false;
        }
        if (dev->IsDrawPhaseActive())
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] Refusing to grow LineBuffer while draw commands are being recorded");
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
                              CreateCurveLineGeometryVertexFormat(),
                              AnsiString("SceneCurveBuffer:Slot") + AnsiString::numberOf(frame_slot),
                              new_cap,
                              "[SceneCurveManager]"))
            return record_failure();

        scene::Geometry *candidate_geometry = candidate.geometry;
        const int pos_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::Position);
        const int color_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::Color);
        const int transform_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::TransformID);
        if (pos_idx < 0 || color_idx < 0 || transform_idx < 0)
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] Replacement LineBuffer is missing a required vertex semantic");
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
                MLogErrorF(ECSLine, "[SceneCurveManager] Replacement LineBuffer accessor map failed (pos={} color={} transform={})",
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

    void SceneCurveManager::LineBuffer::Draw(::hgl::render::vulkan::RenderCmdBuffer *cmd, const uint32_t max_group_count_x)
    {
        if (!cmd)
            return;
        if (line_count == 0)
            return;
        if (!draw_ready)
        {
            MLogWarningF(ECSLine, "[SceneCurveManager] Draw skipped: draw_ready=false line_count={}", line_count);
            return;
        }
        if (!data_buffer || !draw_range || !geometry || !material || !mesh_draw_params)
        {
            MLogWarningF(ECSLine, "[SceneCurveManager] Draw skipped: missing buffer/geometry/material line_count={}", line_count);
            return;
        }
        detail::SimpleLineDispatchPlan plan{};
        if (!detail::ComputeSimpleLineDispatchPlan(line_count, SceneCurveManager::MESH_GROUP_SIZE, max_group_count_x, plan))
        {
            MLogWarningF(ECSLine, "[SceneCurveManager] Draw skipped: dispatch plan rejected (line_count={} max_group_count_x={})",
                        line_count, max_group_count_x);
            return;
        }
        if (!detail::RecordGeometryReadUses(cmd, geometry))
            return;
        if (!detail::RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity(), "SceneCurve:mesh_draw_params"))
            return;
        cmd->DrawMeshTasks(plan.group_count);
    }

    // -------------------------------------------------------------------------
    // SceneCurveManager
    // -------------------------------------------------------------------------

    SceneCurveManager::SceneCurveManager(ECSContext *context)
        : context_(context)
    {
    }

    SceneCurveManager::~SceneCurveManager()
    {
        Shutdown();
        if (shutdown_deferred_)
            MLogErrorF(ECSLine, "[SceneCurveManager] destructor: LineBuffer still holds GPU resources (shutdown deferred; leak reported)");
    }

    const AnsiString &SceneCurveManager::GetName() const
    {
        return kName;
    }

    ECSContext *SceneCurveManager::GetWorld() const
    {
        return context_;
    }

    bool SceneCurveManager::Initialize()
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

        const scene::GeometryVertexFormat line_gvf = CreateCurveLineGeometryVertexFormat();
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

    void SceneCurveManager::SyncTransformBinding()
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
        bound_transform_buffer_ = transform_buffer;
        bound_transform_data_buffer_ = transform_data_buffer;
    }

    SceneCurveManager::VisualSlot *SceneCurveManager::EnsureVisual(const curve::CurveHandle handle)
    {
        while (visuals_.GetCount() <= static_cast<int>(handle.index))
            visuals_.Add(VisualSlot{});
        VisualSlot *v = &visuals_[static_cast<int>(handle.index)];
        if (v->generation != handle.generation)
        {
            *v = VisualSlot{};
            v->generation = handle.generation;
        }
        return v;
    }

    const SceneCurveManager::VisualSlot *SceneCurveManager::FindVisual(const curve::CurveHandle handle) const
    {
        if (handle.index >= static_cast<uint32_t>(visuals_.GetCount()))
            return nullptr;
        const VisualSlot *v = &visuals_[static_cast<int>(handle.index)];
        if (v->generation != handle.generation)
            return nullptr;
        return v;
    }

    SceneCurveManager::RenderCache *SceneCurveManager::EnsureCache(const curve::CurveHandle handle)
    {
        while (caches_.GetCount() <= static_cast<int>(handle.index))
            caches_.Create();
        RenderCache *c = caches_[static_cast<int>(handle.index)];
        if (!c)
        {
            c = caches_.Create();
            if (caches_.GetCount() - 1 != static_cast<int>(handle.index))
                return nullptr;
        }
        return c;
    }

    void SceneCurveManager::InvalidateCache(const curve::CurveHandle handle)
    {
        RenderCache *cache = EnsureCache(handle);
        if (!cache)
            return;
        cache->generation = 0;
        cache->revision = 0;
        cache->has_sampling = false;
        cache->lines.Clear();
    }

    curve::CurveHandle SceneCurveManager::CreateCurve(const curve::CurveData &curve,
                                                      const CurveColorScheme &colors,
                                                      const math::Matrix4f &world_matrix)
    {
        const curve::CurveHandle handle = document_.CreateCurve(curve, world_matrix);
        if (!handle.IsValid())
            return handle;
        InvalidateCache(handle);
        VisualSlot *visual = EnsureVisual(handle);
        if (visual)
        {
            visual->colors = colors;
            visual->layers = kSceneCurveDefaultLayers;
            visual->sampling = SceneCurveSamplingSettings{};
        }
        buffer_dirty_ = true;
        return handle;
    }

    bool SceneCurveManager::DestroyCurve(const curve::CurveHandle handle)
    {
        if (!document_.DestroyCurve(handle))
            return false;
        InvalidateCache(handle);
        buffer_dirty_ = true;
        return true;
    }

    void SceneCurveManager::Clear()
    {
        document_.Clear();
        caches_.Clear();
        visuals_.Clear();
        total_line_count_ = 0;
        line_buffer_.draw_ready = false;
        buffer_dirty_ = true;
    }

    bool SceneCurveManager::SetColorScheme(const curve::CurveHandle handle, const CurveColorScheme &colors)
    {
        if (!document_.ValidateHandle(handle))
            return false;
        VisualSlot *visual = EnsureVisual(handle);
        if (!visual)
            return false;
        if (memcmp(&visual->colors, &colors, sizeof(CurveColorScheme)) != 0)
        {
            visual->colors = colors;
            buffer_dirty_ = true;
        }
        return true;
    }

    bool SceneCurveManager::SetLayerSettings(const curve::CurveHandle handle,
                                             const uint32_t layers,
                                             SceneCurveSamplingSettings sampling)
    {
        if (!document_.ValidateHandle(handle))
            return false;
        if (layers != 0u && (layers & ~(CurveLayer_Body | CurveLayer_ControlPolygon | CurveLayer_Nodes
                                      | CurveLayer_Handles | CurveLayer_Frames)) != 0u)
            return false;
        if (!ValidSampling(sampling))
            return false;
        VisualSlot *visual = EnsureVisual(handle);
        if (!visual)
            return false;
        visual->layers = layers;
        visual->sampling = sampling;
        InvalidateCache(handle);
        buffer_dirty_ = true;
        return true;
    }

    bool SceneCurveManager::SetSampling(const curve::CurveHandle handle, const SceneCurveSamplingSettings &sampling)
    {
        const VisualSlot *visual = FindVisual(handle);
        if (!visual)
            return false;
        return SetLayerSettings(handle, visual->layers, sampling);
    }

    bool SceneCurveManager::SetVisible(const curve::CurveHandle handle, const bool visible)
    {
        if (!document_.SetVisible(handle, visible))
            return false;
        buffer_dirty_ = true;
        return true;
    }

    bool SceneCurveManager::SetWorldMatrix(const curve::CurveHandle handle, const math::Matrix4f &world_matrix)
    {
        if (!document_.SetWorldMatrix(handle, world_matrix))
            return false;
        buffer_dirty_ = true;
        return true;
    }

    bool SceneCurveManager::RebuildCurveCache(const curve::CurveHandle handle,
                                              const curve::CurveData &curve,
                                              const math::Matrix4f &world_matrix,
                                              const VisualSlot &visual,
                                              RenderCache &cache)
    {
        cache.lines.Clear();
        cache.generation = handle.generation;
        cache.revision = document_.GetCurveRevision(handle);
        cache.layers = visual.layers;
        cache.sampling = visual.sampling;
        cache.has_sampling = true;
        ++cache_rebuild_count_;

        const uint32_t layers = visual.layers;
        const auto add_world_segment = [&](const math::Vector3f &a, const math::Vector3f &b, const CurveLineRole role)
        {
            const math::Vector3f d = VecSub(b, a);
            if (d.x * d.x + d.y * d.y + d.z * d.z <= 1e-10f)
                return;
            SceneCurveLineSegment seg;
            seg.from = a;
            seg.to = b;
            seg.role = role;
            cache.lines.Add(seg);
        };
        const auto add_local_segment = [&](const math::Vector3f &a, const math::Vector3f &b, const CurveLineRole role)
        {
            math::Vector3f wa, wb;
            if (curve::TransformCurvePositionToWorld(world_matrix, a, wa) != curve::CurveStatus::Ok
             || curve::TransformCurvePositionToWorld(world_matrix, b, wb) != curve::CurveStatus::Ok)
                return;
            add_world_segment(wa, wb, role);
        };

        const bool need_path = (layers & CurveLayer_Body) != 0u || (layers & CurveLayer_Frames) != 0u;
        curve::CurvePath path;
        bool path_ok = false;
        if (need_path)
        {
            curve::CurveBakeOptions bo;
            bo.tolerance = visual.sampling.bake_tolerance;
            bo.max_segments = visual.sampling.max_segments;
            path_ok = curve::BakeCurvePath(curve, bo, path) == curve::CurveStatus::Ok;
        }

        if ((layers & CurveLayer_Body) != 0u && path_ok)
        {
            for (int i = 0; i < path.samples.GetCount(); ++i)
            {
                const curve::CurveBakedSample &s = path.samples[i];
                if (i == 0 || s.break_before)
                    continue;
                add_local_segment(path.samples[i - 1].position, s.position, CurveLineRole::Body);
            }
        }

        if ((layers & CurveLayer_ControlPolygon) != 0u)
        {
            const int count = curve.nodes.GetCount();
            const uint32_t seg_count = curve::GetCurveSegmentCount(curve);
            for (uint32_t i = 0; i < seg_count; ++i)
            {
                const uint32_t j = curve.closed ? (i + 1u) % static_cast<uint32_t>(count) : i + 1u;
                add_local_segment(curve.nodes[static_cast<int>(i)].position, curve.nodes[static_cast<int>(j)].position,
                                  CurveLineRole::ControlPolygon);
            }
        }

        if ((layers & CurveLayer_Nodes) != 0u)
        {
            const float m = visual.sampling.marker_size;
            for (int i = 0; i < curve.nodes.GetCount(); ++i)
            {
                const math::Vector3f &p = curve.nodes[i].position;
                add_local_segment(VecSub(p, math::Vector3f(m, 0, 0)), VecAdd(p, math::Vector3f(m, 0, 0)), CurveLineRole::Node);
                add_local_segment(VecSub(p, math::Vector3f(0, m, 0)), VecAdd(p, math::Vector3f(0, m, 0)), CurveLineRole::Node);
                add_local_segment(VecSub(p, math::Vector3f(0, 0, m)), VecAdd(p, math::Vector3f(0, 0, m)), CurveLineRole::Node);
            }
        }

        if ((layers & CurveLayer_Handles) != 0u)
        {
            for (int i = 0; i < curve.nodes.GetCount(); ++i)
            {
                const curve::CurveNode &node = curve.nodes[i];
                if (curve.kind == curve::CurveKind::CubicBezier)
                {
                    if (VecLength(node.handle_in) > 1e-7f)
                        add_local_segment(node.position, VecAdd(node.position, node.handle_in), CurveLineRole::Handle);
                    if (VecLength(node.handle_out) > 1e-7f)
                        add_local_segment(node.position, VecAdd(node.position, node.handle_out), CurveLineRole::Handle);
                }
                else if (curve.kind == curve::CurveKind::CubicHermite)
                {
                    if (VecLength(node.arrive_tangent) > 1e-7f)
                        add_local_segment(node.position, VecAdd(node.position, node.arrive_tangent), CurveLineRole::Handle);
                    if (VecLength(node.leave_tangent) > 1e-7f)
                        add_local_segment(node.position, VecAdd(node.position, node.leave_tangent), CurveLineRole::Handle);
                }
            }
        }

        if ((layers & CurveLayer_Frames) != 0u && path_ok)
        {
            curve::CurveFrameOptions fo;
            fo.initial_up = visual.sampling.initial_up;
            fo.correct_closed_twist = true;
            curve::CurveArray<curve::CurveFrame> frames;
            if (curve::SampleCurveFrames(curve, path, visual.sampling.frame_sample_count, true, fo, frames) == curve::CurveStatus::Ok)
            {
                const float axis = visual.sampling.frame_axis_size;
                for (int i = 0; i < frames.GetCount(); ++i)
                {
                    curve::CurveWorldSample ws;
                    if (curve::TransformCurveFrameToWorld(world_matrix, frames[i], ws) != curve::CurveStatus::Ok)
                        continue;
                    add_world_segment(ws.position, VecAdd(ws.position, VecMul(ws.tangent, axis)), CurveLineRole::FrameTangent);
                    add_world_segment(ws.position, VecAdd(ws.position, VecMul(ws.normal, axis)), CurveLineRole::FrameNormal);
                    add_world_segment(ws.position, VecAdd(ws.position, VecMul(ws.binormal, axis)), CurveLineRole::FrameBinormal);
                }
            }
        }
        return true;
    }

    bool SceneCurveManager::WriteSegments(const RenderCache &cache, const VisualSlot &visual, const uint32_t transform_id)
    {
        for (int i = 0; i < cache.lines.GetCount(); ++i)
        {
            const SceneCurveLineSegment &seg = cache.lines[i];
            const size_t role_index = static_cast<size_t>(seg.role);
            const uint8_t color_index = role_index < static_cast<size_t>(CurveLineRole::Count)
                ? visual.colors.palette_index[role_index]
                : visual.colors.palette_index[0];
            const bool wrote_ok =
                (line_buffer_.va_pos.Write(seg.from)
                 & line_buffer_.va_pos.Write(seg.to)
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

    bool SceneCurveManager::PrepareFrame()
    {
        return true;
    }

    void SceneCurveManager::RunBuild()
    {
        if (!context_)
            return;

        curve::CurveArray<curve::CurveHandle> handles;
        document_.GetActiveHandles(handles);
        const uint32_t active_count = static_cast<uint32_t>(handles.GetCount());
        uint32_t expected_total = 0;
        bool any_cache_changed = false;

        for (uint32_t hi = 0; hi < active_count; ++hi)
        {
            const curve::CurveHandle handle = handles[static_cast<int>(hi)];
            if (!document_.IsVisible(handle))
                continue;
            const curve::CurveData *curve = document_.GetCurve(handle);
            const math::Matrix4f *world = document_.GetWorldMatrix(handle);
            if (!curve || !world)
                continue;
            VisualSlot *visual = EnsureVisual(handle);
            RenderCache *cache = EnsureCache(handle);
            if (!visual || !cache)
                continue;

            const uint64_t rev = document_.GetCurveRevision(handle);
            const bool need_rebuild = cache->generation != handle.generation
                || cache->revision != rev
                || !cache->has_sampling
                || cache->layers != visual->layers
                || !SameSampling(cache->sampling, visual->sampling);
            if (need_rebuild)
            {
                if (!RebuildCurveCache(handle, *curve, *world, *visual, *cache))
                    continue;
                any_cache_changed = true;
            }

            const uint64_t count = static_cast<uint64_t>(cache->lines.GetCount());
            if (count + expected_total > static_cast<uint64_t>(detail::kSimpleLineMaxLines))
            {
                MLogErrorF(ECSLine, "[SceneCurveManager] total line count exceeds kSimpleLineMaxLines; skip frame draw (need={})",
                          static_cast<unsigned long long>(count + expected_total));
                total_line_count_ = 0;
                line_buffer_.draw_ready = false;
                buffer_dirty_ = true;
                return;
            }
            expected_total += static_cast<uint32_t>(count);
        }

        if (any_cache_changed)
            buffer_dirty_ = true;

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
            const uint64_t proven = proof_all ? UINT64_MAX : context_->Environment().GetProvenCompletedSerial();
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
        if (!line_buffer_.EnsureCapacity(expected_total, device_, line_bm, frame_serial, 0u,
                                          detail::LineBufferRetireEpoch(context_->Environment().GetGraphicsSubmitSerial())))
        {
            MLogErrorF(ECSLine, "[SceneCurveManager] EnsureCapacity failed: need={} cap={}", expected_total, line_buffer_.gpu_capacity);
            total_line_count_ = 0;
            line_buffer_.draw_ready = false;
            buffer_dirty_ = true;
            return;
        }

        line_buffer_.Reset();
        bool build_ok = true;
        for (uint32_t hi = 0; hi < active_count; ++hi)
        {
            const curve::CurveHandle handle = handles[static_cast<int>(hi)];
            if (!document_.IsVisible(handle))
                continue;
            const VisualSlot *visual = FindVisual(handle);
            RenderCache *cache = EnsureCache(handle);
            if (!visual || !cache)
            {
                build_ok = false;
                break;
            }
            if (!WriteSegments(*cache, *visual, 0u))
            {
                build_ok = false;
                MLogErrorF(ECSLine, "[SceneCurveManager] WriteSegments failed at curve index={}; abort frame build", handle.index);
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
                    "ECS:SceneCurve:MeshDrawCommands", sizeof(::hgl::mtl::MeshDrawCommand));
            auto *pool = line_gc ? line_gc->GetGlobalSSBOBufferRegistry() : nullptr;
            if (!line_buffer_.mesh_draw_params)
                MLogErrorF(ECSLine, "[SceneCurveManager] per-draw params buffer creation failed (line_count=%u)", total_line_count_);
            if (line_buffer_.geometry && pool && device_)
                line_buffer_.geometry->EnsureMeshDrawParams(pool, device_);
            const uint32_t geometry_id = line_buffer_.geometry ? line_buffer_.geometry->GetPublishedGeometryID() : 0;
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
            }
            else
            {
                MLogErrorF(ECSLine, "[SceneCurveManager] MeshDrawParams row not available (pool=%d geometry_id=%u line_count=%u)",
                          pool ? 1 : 0, geometry_id, total_line_count_);
            }
            if (line_buffer_.mesh_draw_params && params_row_ok)
            {
                auto *gpu = line_buffer_.mesh_draw_params->GetGPUBuffer();
                auto *cmd = gpu ? static_cast<::hgl::mtl::MeshDrawCommand *>(gpu->Map(0, sizeof(::hgl::mtl::MeshDrawCommand))) : nullptr;
                if (cmd)
                {
                    cmd->geometry_id = geometry_id;
                    cmd->first_instance = 0;
                    gpu->Unmap();
                    command_ok = true;
                }
            }
        }
        line_buffer_.draw_ready = build_ok && params_row_ok && command_ok;
        buffer_dirty_ = !line_buffer_.draw_ready;
    }

    void SceneCurveManager::Render(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if (!cmd || total_line_count_ == 0 || !initialized_ || !material_)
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
        if (!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "scene-curve-pipeline"))
            return;
        cmd->BindPipeline(pipeline_);
        cmd->ApplyPipelineState(pipeline_config_);
        if (auto *rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
            if (auto *gc = rc->GetGraphicsContext())
                gc->BindGlobalDescriptorSets(cmd, material_->GetPipelineLayout());
        line_buffer_.material = material_;
        ::hgl::render::vulkan::GPUBuffer *l2w_gpu = nullptr;
        if (bound_transform_data_buffer_)
            l2w_gpu = bound_transform_data_buffer_->GetGPUBuffer();
        const uint32_t active_cam_row = context_ ? context_->GetActiveCameraRow() : 0;
        scene::GraphicsContext *addr_gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!addr_gc)
            if (auto *addr_rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
                addr_gc = addr_rc->GetGraphicsContext();
        const uint64_t addr_global_addresses = addr_gc ? addr_gc->GetGlobalAddressesAddress() : 0;
        scene::PushRootAddresses(cmd, device_, material_->GetPipelineLayout(), addr_global_addresses,
                                 context_ ? context_->GPUResources().GetWorldAddressesAddress() : 0,
                                 line_buffer_.mesh_draw_params ? line_buffer_.mesh_draw_params->GetGPUBuffer() : nullptr,
                                 l2w_gpu, nullptr, nullptr, 0, nullptr, nullptr, nullptr, active_cam_row);
        const uint32_t max_group_count_x = (device_ && device_->GetPhyDevice())
            ? device_->GetPhyDevice()->GetLimits().maxComputeWorkGroupCount[0] : 0u;
        line_buffer_.Draw(cmd, max_group_count_x);
    }

    void SceneCurveManager::Shutdown()
    {
        const bool has_gpu_resources = line_buffer_.geometry != nullptr || line_buffer_.mesh_draw_params != nullptr;
        if (has_gpu_resources)
        {
            if (!device_)
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSLine, "[SceneCurveManager] Shutdown deferred: no Vulkan device to prove completion");
                return;
            }
            if (!device_->WaitIdle())
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSLine, "[SceneCurveManager] Shutdown deferred: GPU completion not proven");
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
        pipeline_render_pass_ = nullptr;
        device_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
        total_line_count_ = 0;
        buffer_dirty_ = true;
        cache_rebuild_count_ = 0;
        bound_transform_buffer_ = nullptr;
        bound_transform_data_buffer_ = nullptr;
        visuals_.Clear();
        caches_.Clear();
        document_.Clear();
    }

    SceneCurveManager *GetSceneCurveManager(ECSContext *context)
    {
        if (!context)
            return nullptr;
        return dynamic_cast<SceneCurveManager *>(context->PipelineRegistry().Get(SceneCurveManager::kName));
    }
}//namespace hgl::ecs
