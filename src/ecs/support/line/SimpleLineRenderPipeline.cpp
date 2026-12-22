#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/components/SimpleLinesComponent.h>
#include <hgl/ecs/support/cull/BoundingBoxAccessor.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/SSBOBufferRegistry.h>
#include <hgl/scene/render/RenderContext.h>
#include <hgl/scene/ubo/GlobalAddresses.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/scene/mesh/GeometryDrawRange.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKShaderProgram.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/RootAddressPush.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/math/geometry/Frustum.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/debug/DebugChannel.h>
#include <hgl/common/RenderOptions.h>
#include <glm/glm.hpp>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    // A5 限流日志：日志系统无级别过滤（GLogVerbose 与 GLogInfo 同输出），
    // 每帧高频日志用计数器限流——每 60 帧输出一次
    static uint32_t s_simpleline_log_ticks[16] = {};

    template<typename... Args>
    void SimpleLinePeriodicLog(uint32_t &tick, const char *fmt, Args... args)
    {
        if ((++tick % 60u) == 1u)
            MLogInfo(ECSLine, fmt, args...);
    }
    namespace
    {
        // 标准 Line 顶点 ABI：Position(V3F) + Color(R8_UINT 调色板索引) + TransformID(R32_UINT)。
        // 与 VertexPaletteLines 领域契约一致——**没有 Size**（原生 1px 线图元无宽度）。
        scene::GeometryVertexFormat CreateSimpleLineGeometryVertexFormat()
        {
            scene::GeometryVertexFormat gvf;

            gvf.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3, sizeof(float) * 3);
            gvf.Add(::hgl::render::VertexSemantic::Color, VK_FORMAT_R8_UINT, 1, sizeof(uint8_t));
            gvf.Add(::hgl::render::VertexSemantic::TransformID,
                    VK_FORMAT_R32_UINT,
                    1,
                    sizeof(uint32_t));

            return gvf;
        }
    }

    // -------------------------------------------------------------------------
    const AnsiString SimpleLineRenderPipeline::kName{ "SimpleLine" };

    // -------------------------------------------------------------------------
    // LineBuffer helpers（单 buffer——同 Line P2 形态）
    // -------------------------------------------------------------------------

    void SimpleLineRenderPipeline::LineBuffer::Reset()
    {
        line_count = 0;
        draw_ready = false;
        bool pos_valid = va_pos.IsValid();
        bool color_valid = va_color.IsValid();
        bool transform_valid = va_transform.IsValid();

        if (pos_valid)   va_pos.Seek(0);
        if (color_valid) va_color.Seek(0);
        if (transform_valid) va_transform.Seek(0);
        if (draw_range)  draw_range->vertex_count = 0;
    }

    void SimpleLineRenderPipeline::LineBuffer::Clear()
    {
        draw_ready = false;
        va_pos.Bind(nullptr);
        va_color.Bind(nullptr);
        va_transform.Bind(nullptr);

        // 关闭/丢设备路径：旧三元组一律当场释放（调用方已证明静默或设备已丢失）。
        detail::FlushRetiredLineBuffers(retired_buffers, 0ull, true);
        retired_buffers.Clear();

        SAFE_CLEAR(data_buffer);
        SAFE_CLEAR(draw_range);
        hgl::scene::GeometryFactoryInternal::DestroyRef(geometry);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(mesh_draw_params); mesh_draw_params=nullptr;
        line_count   = 0;
        gpu_capacity = 0;
        backoff.Reset();
    }

    int SimpleLineRenderPipeline::LineBuffer::FlushRetired(const uint64_t proven_completed,
                                                           const bool proof_all)
    {
        return detail::FlushRetiredLineBuffers(retired_buffers, proven_completed, proof_all);
    }

    bool SimpleLineRenderPipeline::LineBuffer::EnsureCapacity(
        uint32_t needed,
        ::hgl::render::vulkan::Device*     dev,
        scene::BufferManager*    bm,
        uint32_t                 frame_serial,
        uint32_t                 frame_slot,
        uint64_t                 retire_epoch)
    {
        if ((gpu_capacity == 0) != (geometry == nullptr)
         || (geometry && (!data_buffer || !draw_range))
         || (!geometry && (data_buffer || draw_range)))
        {
            MLogErrorF(ECSLine, "[SimpleLineRenderPipeline] LineBuffer state invariant failed (capacity={} geometry={:p} data={:p} range={:p})",
                       gpu_capacity,
                       static_cast<void *>(geometry),
                       static_cast<void *>(data_buffer),
                       static_cast<void *>(draw_range));
            return false;
        }

        if (needed <= gpu_capacity)
        {
            if (geometry
             && (!va_pos.IsValid() || !va_color.IsValid()
              || !va_transform.IsValid()))
            {
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] LineBuffer accessors invalid at existing capacity={}",
                          gpu_capacity);
                return false;
            }
            return true;
        }

        if (!dev)
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Cannot grow LineBuffer without a Vulkan device");
            return false;
        }

        // 设备直连几何（无 BufferManager）没有份额、没有退休环，关闭期无法证明
        // 收敛，因此不当作可用的降级路径：宁可跳帧，也不建无人负责的几何。
        if (!bm)
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Cannot grow LineBuffer without BufferManager (device-direct geometry is not a supported path)");
            return false;
        }

        // Build replacement resources before touching the live buffer. Geometric growth avoids
        // repeated reallocations when the visible line count increases gradually.
        uint32_t new_cap = 0;
        if (!detail::ComputeLineBufferTargetCapacity(needed,
                                                     LINES_GRANULE,
                                                     gpu_capacity,
                                                     new_cap))
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] LineBuffer capacity overflow: need={} max={}",
                      needed,
                      static_cast<unsigned long long>(detail::kLineBufferMaxCapacity));
            return false;
        }

        if (dev->IsDrawPhaseActive())
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Refusing to grow LineBuffer while draw commands are being recorded");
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
                              CreateSimpleLineGeometryVertexFormat(),
                              AnsiString("SimpleLineBuffer:Slot") + AnsiString::numberOf(frame_slot),
                              new_cap,
                              "[SimpleLineRenderPipeline]"))
        {
            return record_failure();
        }

        scene::Geometry *candidate_geometry = candidate.geometry;

        const int pos_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::Position);
        const int color_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::Color);
        const int transform_idx = candidate_geometry->GetVertexAttribBufferIndex(::hgl::render::VertexSemantic::TransformID);

        if (pos_idx < 0 || color_idx < 0 || transform_idx < 0)
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Replacement LineBuffer is missing a required vertex semantic");
            candidate.Discard();
            return record_failure();
        }

        bool replacement_installed = false;
        {
            ::hgl::render::vulkan::TypedArrayView3f candidate_va_pos(candidate_geometry->GetVertexAttribBuffer(pos_idx));
            ::hgl::render::vulkan::TypedArrayView1u8 candidate_va_color(candidate_geometry->GetVertexAttribBuffer(color_idx));
            TransformIDAccessor candidate_va_transform(candidate_geometry->GetVertexAttribBuffer(transform_idx));
            const bool pos_valid = candidate_va_pos.IsValid();
            const bool color_valid = candidate_va_color.IsValid();
            const bool transform_valid = candidate_va_transform.IsValid();
            if (!pos_valid || !color_valid || !transform_valid)
            {
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Replacement LineBuffer accessor map failed (pos={} color={} transform={})",
                          pos_valid ? 1 : 0,
                          color_valid ? 1 : 0,
                          transform_valid ? 1 : 0);
            }
            else
            {
                va_pos = static_cast<::hgl::render::vulkan::TypedArrayView3f &&>(candidate_va_pos);
                va_color = static_cast<::hgl::render::vulkan::TypedArrayView1u8 &&>(candidate_va_color);
                va_transform = static_cast<TransformIDAccessor &&>(candidate_va_transform);

                if (geometry || data_buffer || draw_range)
                {
                    if (dev->IsDeviceLost())
                    {
                        // 设备已丢失 ⇒ GPU 已停止访问内存，旧三元组可直接放手。
                        SAFE_CLEAR(draw_range);
                        SAFE_CLEAR(data_buffer);
                        hgl::scene::GeometryFactoryInternal::DestroyRef(geometry);
                    }
                    else
                    {
                        // L3-line-watermark：与 `LineRenderPipeline` 同一策略 —— 正常替换
                        // 走有界退休（共用 `detail::FlushRetiredLineBuffers`）。
                        retired_buffers.Add({ geometry, data_buffer, draw_range, retire_epoch });

                        geometry    = nullptr;
                        data_buffer = nullptr;
                        draw_range  = nullptr;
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

        SimpleLinePeriodicLog(s_simpleline_log_ticks[1], "[SimpleLineRenderPipeline] LineBuffer after Bind: pos_valid=%d color_valid=%d transform_valid=%d",
                 va_pos.IsValid() ? 1 : 0,
                 va_color.IsValid() ? 1 : 0,
                 va_transform.IsValid() ? 1 : 0);

        va_pos.Seek(0);
        va_color.Seek(0);
        va_transform.Seek(0);

        line_count = 0;
        gpu_capacity = new_cap;
        backoff.Reset();
        return true;
    }

    bool SimpleLineRenderPipeline::LineBuffer::AddSegment(
        const hgl::math::Vector3f& from,
        const hgl::math::Vector3f& to,
        uint8_t                     color_index,
        uint32_t                    transform_index)
    {
        bool pos_valid = va_pos.IsValid();
        bool color_valid = va_color.IsValid();
        bool transform_valid = va_transform.IsValid();

        if (!pos_valid || !color_valid || !transform_valid)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] AddSegment accessor invalid: pos={} color={} transform={}",
                        pos_valid ? 1 : 0,
                        color_valid ? 1 : 0,
                        transform_valid ? 1 : 0);
            return false;
        }

        // §3-⑤ 同款防御：**三个写入流必须同进同退**。任一失败 ⇒ 三流一律回退到上次成功的游标
        // （回退点 = line_count * 2：每线段 2 顶点锁步写；常见路径不可达，防御性措施）。
        const uint32_t rollback_cursor = line_count * 2u;

        const bool wrote_ok = va_pos.Write(from)
                            & va_pos.Write(to)
                            & va_color.Write(color_index)
                            & va_color.Write(color_index)
                            & va_transform.Write(transform_index)
                            & va_transform.Write(transform_index);

        if (!wrote_ok)
        {
            const bool rolled_back = detail::SeekAllViews(rollback_cursor,
                                                          va_pos, va_color, va_transform);

            SimpleLinePeriodicLog(s_simpleline_log_ticks[4],
                            "[SimpleLineRenderPipeline] AddSegment 写入失败：本次线段整体丢弃"
                            "（三流回退到游标 %u，回退成功=%d；缓冲到容量末尾时该回退不适用）",
                            rollback_cursor, rolled_back ? 1 : 0);
            return false;
        }

        ++line_count;
        if (draw_range)
            draw_range->vertex_count = line_count * 2;
        return true;
    }

    void SimpleLineRenderPipeline::LineBuffer::Draw(::hgl::render::vulkan::RenderCmdBuffer* cmd, const uint32_t max_group_count_x)
    {
        if (!cmd)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] Draw skipped: cmd is null");
            return;
        }

        if (line_count == 0)
            return;

        if (!draw_ready)
        {
            SimpleLinePeriodicLog(s_simpleline_log_ticks[11],
                                  "[SimpleLineRenderPipeline] Draw skipped: draw_ready=false (per-draw params not fully prepared) line_count=%u",
                                  line_count);
            return;
        }

        if (!data_buffer || !draw_range || !geometry || !material || !mesh_draw_params)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] Draw skipped: data_buffer/draw_range/geometry/material/mesh_draw_params null while line_count={}", line_count);
            return;
        }

        detail::SimpleLineDispatchPlan plan{};
        if (!detail::ComputeSimpleLineDispatchPlan(line_count,
                                                   SimpleLineRenderPipeline::MESH_GROUP_SIZE,
                                                   max_group_count_x,
                                                   plan))
        {
            SimpleLinePeriodicLog(s_simpleline_log_ticks[12],
                                  "[SimpleLineRenderPipeline] Draw skipped: dispatch plan rejected (line_count=%u group_size=%u max_group_count_x=%u)",
                                  line_count,
                                  SimpleLineRenderPipeline::MESH_GROUP_SIZE,
                                  max_group_count_x);
            return;
        }

        // 发命令前登记几何 VertexAttribBuffer 的 Read 用途：登记被拒即放弃本次绘制。
        if (!detail::RecordGeometryReadUses(cmd, geometry))
        {
            SimpleLinePeriodicLog(s_simpleline_log_ticks[2],
                                  "[SimpleLineRenderPipeline] 用途登记失败，跳过本次绘制：line_count=%u",
                                  line_count);
            return;
        }

        // L3-2a：per-draw 参数表经 BDA 被 shader 读取，须单独登记。
        if (!detail::RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity(),
                                         "SimpleLine:mesh_draw_params"))
        {
            SimpleLinePeriodicLog(s_simpleline_log_ticks[2],
                                  "[SimpleLineRenderPipeline] 参数表用途登记失败，跳过本次绘制：line_count=%u",
                                  line_count);
            return;
        }

        // 顶点数据已 BDA 化：per-draw 参数经 pc_root（push constant）下发——
        // mesh_draw_params 行 0 地址与 l2w 表地址由 Render 在 draw 前 PushRootAddresses。
        // LineList mesh 绘制：每线程 1 线段（2 顶点 1 线图元），threadgroup = MESH_GROUP_SIZE
        cmd->DrawMeshTasks(plan.group_count);
    }

    // -------------------------------------------------------------------------
    // SimpleLineRenderPipeline
    // -------------------------------------------------------------------------

    SimpleLineRenderPipeline::SimpleLineRenderPipeline(ECSContext* context)
        : context_(context)
    {
    }

    SimpleLineRenderPipeline::~SimpleLineRenderPipeline()
    {
        Shutdown();

        if (shutdown_deferred_)
        {
            uint32_t pending = 0;
            for (const auto &buffer : line_buffers_)
                if (buffer.geometry || buffer.mesh_draw_params)
                    ++pending;

            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] destructor: {} LineBuffer slot(s) still hold GPU resources (shutdown deferred; leak reported, not silently dropped)",
                      pending);
        }
    }

    const AnsiString& SimpleLineRenderPipeline::GetName() const { return kName; }
    ECSContext*         SimpleLineRenderPipeline::GetWorld() const { return context_; }

    bool SimpleLineRenderPipeline::Initialize()
    {
        if (initialized_)
            return true;

        MLogInfoF(ECSLine, "[SimpleLineRenderPipeline] Initialize: START");

        auto* gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!gc)
        {
            if (auto* rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
                gc = rc->GetGraphicsContext();
        }

        if (!gc)
            return false;

        auto* rt = context_->Environment().GetRenderTarget();
        if (!rt)
            return false;

        ::hgl::render::vulkan::RenderPass* rp = rt->GetRenderPass();
        if (!rp)
            return false;

        device_ = gc->GetDevice();
        if (!device_)
            return false;

        const scene::GeometryVertexFormat line_gvf = CreateSimpleLineGeometryVertexFormat();

        // ------- Create material -------
        // VertexPaletteLines 领域契约携带 mesh_shader_mode = LineList（唯一出处）
        ::hgl::mtl::MaterialRecipe recipe{};
        recipe.domain = ::hgl::mtl::MaterialDomain::VertexPaletteLines;

        auto* mat_mgr = gc->GetMaterialManager();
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

        // ------- Create pipeline -------
        // 管线按 ::hgl::render::vulkan::RenderPass 创建；初始化时不绑定当前 RT，Render() 按实际 pass 重建。
        pipeline_config_ = ::hgl::mtl::MakeLineMeshConfig();

        SyncTransformBinding();

        initialized_ = true;

        return true;
    }

    bool SimpleLineRenderPipeline::PrepareFrame()
    {
        if (!context_)
            return false;

        // 键用世界内帧序列号（`RenderFrameCache::frame_serial`）而非 `GetFrameIndex()`：
        // 后者是驱动相机的帧槽号，离屏 pass 恒为固定槽（永不推进）⇒ 同槽后续帧会被误判为"本帧已准备"。
        const uint32_t frame = context_->Runner().FrameCache().frame_serial;
        if (frame == prepared_frame_)
            return true;

        current_line_buffer_ = nullptr;
        total_line_count_ = 0;
        constexpr uint32_t slot = 0u;

        if (!initialized_ && !Initialize())
            return false;

        SyncTransformBinding();

        current_line_buffer_ = &line_buffers_[slot];
        current_line_buffer_->Reset();

        // L3-line-watermark：本帧先尝试释放已到期的旧三元组。
        {
            ::hgl::render::vulkan::Device *const flush_dev = device_;
            const bool proof_all = flush_dev
                && (flush_dev->IsQuiesceProven() || flush_dev->IsDeviceLost());
            const uint64_t proven = proof_all
                ? UINT64_MAX
                : context_->Environment().GetProvenCompletedSerial();
            current_line_buffer_->FlushRetired(proven, proof_all);
        }

        collected_.Clear();
        stats_ = SimpleLineCollectStats{};
        total_line_count_ = 0;
        prepared_frame_ = frame;

        return true;
    }

    void SimpleLineRenderPipeline::RunCollect()
    {
        if (!context_)
            return;

        // 收集 = 池的活跃集视图（裸指针）。先取池快照，再决定是否进入帧流程：
        // Line 与 SimpleLine 两套管线成组安装（DefaultSystems::InstallLineGroup），
        // 当前场景没有本管线的组件时保持**完全空闲**——不 PrepareFrame、不 Initialize
        // （不创建材质/PSO/缓冲等 GPU 资源）、不 SyncTransformBinding、不输出任何日志。
        ValueArray<SimpleLinesComponent *> all;
        context_->GetComponents<SimpleLinesComponent>(all);
        if (all.IsEmpty())
        {
            collected_.Clear();
            stats_ = SimpleLineCollectStats{};
            total_line_count_ = 0;
            current_line_buffer_ = nullptr;
            return;
        }

        if (!PrepareFrame())
            return;

        collected_.Clear();
        stats_ = SimpleLineCollectStats{};

        // Build frustum from camera
        bool frustum_valid = false;
        hgl::math::Frustum frustum;

        auto camera_system = context_->GetSystem<CameraSystem>();
        if (camera_system)
        {
            const auto* cam = context_->GetActiveCameraInfo();
            if (cam)
            {
                frustum.SetMatrix(cam->vp);
                frustum_valid = true;
            }
        }

        // 语义不变：仍是**全场景收集 + 末次一次绘制**（all 为本函数开头已取的池快照）
        for (const auto& comp : all)
        {
            if (!comp) continue;
            ++stats_.total_components;

            if (comp->lines.IsEmpty())
            {
                // 空线段不是**可见性剔除**——单列一项，别污染真视锥/可见性统计。
                ++stats_.skipped_empty;
                continue;
            }

            Entity* owner = comp->GetOwner();
            if (!owner) continue;

            // 可见性检查：真值只在实体级
            if (!context_->Spatial().IsEntityVisible(owner->GetEntityID()))
            {
                ++stats_.culled_by_visibility;
                continue;
            }

            // Frustum cull
            if (frustum_valid)
            {
                const BoundingBoxAccessor bbox = context_->Spatial().GetBoundingBoxByEntity(owner->GetEntityID());

                if (bbox.IsValid() && bbox.HasWorldBounds())
                {
                    const auto aabb    = bbox.GetWorldBounds();
                    const glm::vec3 c  = aabb.GetCenter();
                    const glm::vec3 e  = aabb.GetExtent();
                    if (frustum.SphereIn(c, glm::length(e)) ==
                        hgl::math::Frustum::Scope::OUTSIDE)
                    {
                        ++stats_.culled_by_frustum;
                        continue;
                    }
                }
            }

            collected_.Add(comp);
            ++stats_.visible_components;
        }
    }

    void SimpleLineRenderPipeline::RunBuild()
    {
        if (collected_.empty())
        {
            // 闲置管线（本场景无 SimpleLinesComponent）每帧走到这里是正常空态而非异常
            // ⇒ 空跳过日志受 line 通道门控；也**先于**未初始化检查，避免空闲期刷 Warning
            if (ULRE_DEBUG_ON(Line))
                MLogInfoF(ECSLine,"[SimpleLineRenderPipeline] RunBuild skipped: no collected line components");
            return;
        }

        if (!initialized_)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] RunBuild skipped: pipeline not initialized");
            return;
        }

        if (!current_line_buffer_)
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] RunBuild skipped: no prepared frame buffer");
            return;
        }
        LineBuffer &line_buffer_ = *current_line_buffer_;

        auto transform_system_sp = context_ ? context_->GetSystem<TransformSystem>() : nullptr;
        TransformSystem* transform_system = transform_system_sp.get();
        uint32_t dynamic_base = 0;
        if (transform_system)
        {
            // Keep line animation independent of external tick ordering:
            // apply pending movable transform dirty updates right before resolving IDs/upload.
            transform_system->Update(0.0f);

            // Ensure transform handle ordering / index maps / buffer layout are up-to-date
            // before resolving per-component TransformID for line vertices.
            transform_system->SubmitTransformUpdates();

            // First frame may create L2W buffer during submit; re-sync descriptor binding
            // immediately so current frame draw does not see an uninitialized set=2 binding.
            SyncTransformBinding();

            dynamic_base = transform_system->GetDynamicBaseIndex();   // B1b：预算决定
        }

        // 单 Line buffer——first pass 只算总数
        uint32_t expected_total = 0;
        for (const auto& comp : collected_)
        {
            const uint64_t component_line_count = static_cast<uint64_t>(comp->lines.GetCount());
            if (component_line_count > static_cast<uint64_t>(0xFFFFFFFFu))
            {
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Total line count exceeds the supported 32-bit capacity");
                return;
            }
            const uint64_t total_after = static_cast<uint64_t>(expected_total) + component_line_count;
            if (total_after > static_cast<uint64_t>(detail::kSimpleLineMaxLines))
            {
                MLogErrorF(ECSLine, "[SimpleLineRenderPipeline] Total line count exceeds the supported vertex_count range (max_lines={} total={})",
                          detail::kSimpleLineMaxLines,
                          static_cast<unsigned long long>(total_after));
                return;
            }
            expected_total = static_cast<uint32_t>(total_after);
        }

        // Ensure GPU capacity（单 buffer，按总数）
        const uint32_t frame_serial = context_
            ? context_->Runner().FrameCache().frame_serial
            : 0;

        scene::GraphicsContext *const line_gc =
            context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        scene::BufferManager *const line_bm = line_gc ? line_gc->GetBufferManager() : nullptr;

        if (!line_buffer_.EnsureCapacity(expected_total, device_, line_bm, frame_serial,
                                         0u,
                                         detail::LineBufferRetireEpoch(
                                             context_->Environment().GetGraphicsSubmitSerial())))
        {
            SimpleLinePeriodicLog(s_simpleline_log_ticks[10],
                            "[SimpleLineRenderPipeline] EnsureCapacity failed: need=%u cap=%u",
                            expected_total,
                            line_buffer_.gpu_capacity);
            return; // Allocation failure: skip frame
        }

        if (line_buffer_.gpu_capacity < expected_total)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] LineBuffer capacity insufficient after ensure: cap={} need={}",
                        line_buffer_.gpu_capacity, expected_total);
        }

        line_buffer_.Reset(); // seek back to 0

        // Second pass: write segments
        bool build_ok = true;
        for (const auto& comp : collected_)
        {
            uint32_t transform_id = 0;
            if (transform_system)
            {
                Entity* owner = comp ? comp->GetOwner() : nullptr;
                const TransformAccessor transform = owner ? context_->Spatial().GetTransformByEntity(owner->GetEntityID())
                                                          : TransformAccessor{};
                if (transform.IsValid())
                {
                    const TransformDataStorage::HandleID handle = transform.GetID();
                    uint32_t slot = 0;
                    if (handle != TransformDataStorage::INVALID_HANDLE
                        && context_->Spatial().TryGetTransformSlot(handle, transform.IsMovable(), slot))
                    {
                        // L2W 行号约定（具名权威 = `TransformAssignmentBuffer.h`）：静态 `kFirstObjectL2WSlot + slot`
                        // / 动态 `预算基址 + slot`
                        transform_id = transform.IsMovable() ? (dynamic_base + slot)
                                                             : (kFirstObjectL2WSlot + slot);
                    }
                }
            }

            for (const auto& seg : comp->lines)
            {
                if (!line_buffer_.AddSegment(seg.from, seg.to, seg.color_index, transform_id))
                {
                    build_ok = false;
                    MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] AddSegment failed while writing segments; abort frame build (line_count=%u)",
                              line_buffer_.line_count);
                    break;
                }
            }
            if (!build_ok)
                break;
        }

        // Tally total
        total_line_count_ = line_buffer_.line_count;

        // IndirectMeshDraw：写 mesh per-draw 参数（单 draw 非实例化——
        // 绘制时 gl_DrawID=0；shader 经 MeshDrawCommand -> geometry_id 查全局池）
        bool params_row_ok = false;
        bool command_ok = false;
        if (build_ok && device_ && total_line_count_ > 0)
        {
            if (!line_buffer_.mesh_draw_params)
                line_buffer_.mesh_draw_params = device_->CreateSSBO(
                    "ECS:SimpleLine:MeshDrawCommands", sizeof(::hgl::mtl::MeshDrawCommand));

            auto *gc_l = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
            auto *pool = gc_l ? gc_l->GetGlobalSSBOBufferRegistry() : nullptr;

            if (!line_buffer_.mesh_draw_params)
            {
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] per-draw params buffer creation failed; skip frame draw (line_count=%u)",
                          total_line_count_);
            }

            if (line_buffer_.geometry && pool && device_)
                line_buffer_.geometry->EnsureMeshDrawParams(pool, device_);

            // S2：这份命令进 GPU 常驻 SSBO，行号只认「已发布」状态（不变量 I1）。
            const uint32_t geometry_id =
                line_buffer_.geometry ? line_buffer_.geometry->GetPublishedGeometryID() : 0;

            if (pool && geometry_id != 0)
            {
                ::hgl::mtl::MeshDrawParams row{};
                row.index_base      = 0;
                row.vertex_base     = 0;
                row.is_indexed         = 0;
                row.vertex_count       = total_line_count_ * 2u;   // 绘制顶点数 = 线段数 × 2
                row.index_count        = 0;
                row.data_vertex_count  = static_cast<uint32_t>(line_buffer_.geometry->GetVertexCount());
                row.data_index_count   = static_cast<uint32_t>(line_buffer_.geometry->GetIndexCount());
                row.first_instance  = 0;

                if (auto *rdm = gc_l->GetSSBOBufferRegistry())
                {
                    const uint64_t null_addr = rdm->GetNullRowAddress();
                    row.addr_uv        = null_addr;
                    row.addr_ntb       = null_addr;
                    row.addr_luminance = null_addr;
                    row.addr_index     = null_addr;
                    row.addr_size      = null_addr;   // LineList 无宽度流

                    if (line_buffer_.geometry && device_)
                    {
                        auto fill_addr = [&](::hgl::render::VertexSemantic semantic, uint64_t &field)
                        {
                            if (auto *vab = line_buffer_.geometry->GetVertexAttribBuffer(semantic))
                                field = device_->GetBufferDeviceAddressAligned16(vab->GetVkBuffer());
                        };

                        fill_addr(::hgl::render::VertexSemantic::Position,    row.addr_position);
                        fill_addr(::hgl::render::VertexSemantic::Color,       row.addr_color);
                        fill_addr(::hgl::render::VertexSemantic::TransformID, row.addr_transform_id);
                    }
                }

                params_row_ok = pool->Write(geometry_id, row);
                if (!params_row_ok)
                {
                    MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] MeshDrawParams row write failed (geometry_id=%u line_count=%u); skip frame draw",
                              geometry_id, total_line_count_);
                }
            }
            else
            {
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] MeshDrawParams row not available (pool=%d geometry_id=%u line_count=%u); skip frame draw",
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
                    MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] MeshDrawCommand mapping failed; skip frame draw (line_count=%u)",
                              total_line_count_);
                }
            }
        }

        line_buffer_.draw_ready = build_ok && params_row_ok && command_ok;

        if (total_line_count_ > 0 && !line_buffer_.draw_ready)
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] build incomplete; skip frame draw (line_count=%u build_ok=%d params_row_ok=%d command_ok=%d)",
                      total_line_count_,
                      build_ok ? 1 : 0,
                      params_row_ok ? 1 : 0,
                      command_ok ? 1 : 0);
        }
    }

    void SimpleLineRenderPipeline::Render(hgl::render::vulkan::RenderCmdBuffer* cmd)
    {
        if (!cmd)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] Render skipped: cmd is null");
            return;
        }

        if (total_line_count_ == 0)
        {
            // 无组件时的空渲染为正常状态（闲置管线同样命中），line 通道开启时才输出；
            // 先于未初始化检查，避免空闲期刷 Warning
            if (ULRE_DEBUG_ON(Line))
                MLogInfoF(ECSLine,"[SimpleLineRenderPipeline] Render skipped: total_line_count=0 (visible_components={} total_components={})",
                         stats_.visible_components, stats_.total_components);
            return;
        }

        if (!initialized_)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] Render skipped: pipeline not initialized");
            return;
        }

        if (!material_)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] Render skipped: invalid material");
            return;
        }

        ::hgl::render::vulkan::IRenderTarget* active_target = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        ::hgl::render::vulkan::RenderPass* active_pass = active_target ? active_target->GetRenderPass() : nullptr;
        if (!active_pass)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] Render skipped: no active ::hgl::render::vulkan::RenderPass");
            return;
        }
        if (context_->Runner().PassScope().IsCardShadowLayerPass())
            return;
        if (active_pass->GetColorCount() == 0)
            return;
        if (pipeline_render_pass_ != active_pass)
        {
            pipeline_ = active_pass->CreatePipeline(material_, pipeline_config_);
            pipeline_render_pass_ = pipeline_ ? active_pass : nullptr;
            pipeline_handle_ = pipeline_ ? active_pass->HandleOfPipeline(pipeline_)
                                         : PipelineHandle();
        }

        if (!pipeline_)
            return;

        if (!current_line_buffer_)
        {
            MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Render skipped: no prepared frame buffer");
            return;
        }
        LineBuffer &line_buffer_ = *current_line_buffer_;

        // C03：先登记管线本体 Read 用途，失败即放弃本次绘制。
        if (!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "simple-line-pipeline"))
            return;

        cmd->BindPipeline(pipeline_);

        // EDS 1/2/3：pipeline 只保留 shader 部分——渲染侧动态应用管线状态。
        cmd->ApplyPipelineState(pipeline_config_);

        // 全局集（Scene/Bindless）绑定：每 cmd 首绑一次（守卫），重复调用跳过。
        if (auto* rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
        {
            if (auto* gc = rc->GetGraphicsContext())
                gc->BindGlobalDescriptorSets(cmd, material_->GetPipelineLayout());
        }

        line_buffer_.material = material_;

        // RootAddresses push constant：单 draw（参数表 row 0，gl_DrawID=0）——
        // mesh shader 经 pc_root.addr_batch_mesh_draw_params 解引用参数表（A3-1）；
        // l2w 表地址（A3-2：palette 材质走 transform_id 流直查 l2w.mats[transform_id]）。
        ::hgl::render::vulkan::GPUBuffer *l2w_gpu = nullptr;
        if (bound_transform_data_buffer_)
            l2w_gpu = bound_transform_data_buffer_->GetGPUBuffer();

        // 相机行号（槽号 * 槽总数 + 本帧槽）：着色器用它索引 cameras[]。
        const uint32_t active_cam_row = context_ ? context_->GetActiveCameraRow() : 0;

        // 全局地址表基址 = 本次 push 的根入口
        scene::GraphicsContext *addr_gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!addr_gc)
            if (auto *addr_rc = context_ ? context_->Environment().GetRenderContext() : nullptr)
                addr_gc = addr_rc->GetGraphicsContext();
        // 表按帧槽多份：用本批次所属帧槽（= active_cam_row 的低位）取本槽表地址。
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

    void SimpleLineRenderPipeline::Shutdown()
    {
        bool has_gpu_resources = false;
        uint32_t pending_slots = 0;
        for (const auto &buffer : line_buffers_)
            if (buffer.geometry || buffer.mesh_draw_params)
            {
                has_gpu_resources = true;
                ++pending_slots;
            }

        if (has_gpu_resources)
        {
            // L3-2c：设备不可用或未静默 ⇒ 保留全部 GPU 资源与 owner，标记推迟关闭。
            if (!device_)
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Shutdown deferred: no Vulkan device to prove completion ({} slot(s) retained)",
                          pending_slots);
                return;
            }

            if (!device_->WaitIdle())
            {
                shutdown_deferred_ = true;
                MLogErrorF(ECSLine,"[SimpleLineRenderPipeline] Shutdown deferred: GPU completion not proven ({} slot(s) retained)",
                          pending_slots);
                return;
            }
        }

        current_line_buffer_ = nullptr;
        for (auto &buffer : line_buffers_)
            buffer.Clear();

        if (auto* gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr)
        {
            auto* mat_mgr = gc->GetMaterialManager();
            if (mat_mgr)
            {
                if (material_)
                {
                    mat_mgr->Release(material_); material_ = nullptr;
                }
            }
        }

        pipeline_    = nullptr; // owned by ::hgl::render::vulkan::RenderPass
        device_      = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
        prepared_frame_ = UINT32_MAX;
        collected_.Clear();
        stats_ = SimpleLineCollectStats{};
        total_line_count_ = 0;
        bound_transform_buffer_ = nullptr;
        bound_transform_data_buffer_ = nullptr;
    }

    void SimpleLineRenderPipeline::SyncTransformBinding()
    {
        if (!context_ || !material_)
            return;

        auto transform_system_sp = context_->GetSystem<TransformSystem>();
        auto* transform_system = transform_system_sp.get();
        if (!transform_system)
            return;

        transform_system->EnsureTransformBuffer();
        auto* transform_buffer = transform_system->GetTransformBuffer();
        if (!transform_buffer)
            return;

        auto* transform_data_buffer = transform_buffer->GetTransformDataBuffer();
        if (!transform_data_buffer)
        {
            MLogWarningF(ECSLine,"[SimpleLineRenderPipeline] SyncTransformBinding: transform_data_buffer is null");
            return;
        }

        const uint32_t static_count = transform_system->GetStaticCount();
        const uint32_t dynamic_count = transform_system->GetDynamicCount();
        transform_buffer->EnsureBudget(static_count, dynamic_count);

        // BDA（A5-2）：l2w 表地址经 pc_root.addr_l2w 由 Render 在 draw 前 push——
        // 仍缓存 buffer 供 Render 取地址（重建变化时 push 新地址）。
        if (transform_buffer != bound_transform_buffer_
         || transform_data_buffer != bound_transform_data_buffer_)
        {
            bound_transform_buffer_ = transform_buffer;
            bound_transform_data_buffer_ = transform_data_buffer;

            MLogInfoF(ECSLine,"[SimpleLineRenderPipeline] SyncTransformBinding: transform buffer changed (l2w addr pushed via pc_root)");
        }
    }

}  // namespace hgl::ecs
