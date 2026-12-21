#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/render/WorldRenderRunner.h>
#include <hgl/ecs/render/vulkan/SystemExtension.h>
#include <hgl/ecs/support/render/ShadowPassUse.h>
#include <hgl/ecs/core/render/RenderItem.h>
#include <hgl/ecs/core/render/MaterialBatch.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/render/frame/RenderSystemCore.h>
#include <hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include <hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/ecs/systems/render/frame/SwapchainNextImageSystem.h>
#include <hgl/ecs/systems/render/frame/SwapchainSubmitSystem.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderSystem.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/support/storage/CameraInfoStorage.h>
#include <hgl/ecs/support/storage/FrameProfiler.h>
#include <hgl/core/ProfileFrameCoordinator.h>
#include <hgl/core/ProfileMerge.h>
#if ULRE_ENABLE_PROFILING
#include <hgl/render/vulkan/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/DebugProfileStore.h>
#endif
#include <hgl/ecs/support/pipeline/PrimitiveState.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/DebugCaptureQueue.h>
#include <hgl/render/vulkan/DebugSnapshotGPU.h>
#include <hgl/render/vulkan/VKSyncTrace.h>
#endif
#include <hgl/scene/render/RenderContext.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/SwapchainModule.h>
#include <hgl/graph/CameraInfo.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/FrameDebugger.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/SyncShadowContrast.h>
#endif
#include <hgl/render/vulkan/VKBufferReadback.h>
#include <hgl/time/Time.h>
#include <hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/log/LogMessage.h>
#include <hgl/sync/Mutex.h>
#include <hgl/util/hash/FNV1a.h>



namespace hgl::ecs
{
    namespace
    {
        struct ScheduledTargetSetup
        {
            ::hgl::render::vulkan::IRenderTarget *target = nullptr;
            ::hgl::render::vulkan::RenderPassOptions options;
            FramePassScheduler::GraphicsRecordFn record = nullptr;
            void *record_user_data = nullptr;
            // 批次 C1：调用方声明的真实资源使用（nullptr = 本步无额外声明，
            // 只走 pass 内附件的常规通道）。
            const FixedPathStepUse *uses = nullptr;
            uint32_t use_count = 0u;
            const char *name = nullptr;   // 仅用于诊断日志
        };

        struct RenderDrawOnlyContext
        {
            WorldRenderRunner *runner = nullptr;
            float delta_time = 0.0f;
        };

        // C5：附件初态优先取调度器的**帧快照**（pending → committed → 本帧声明初态），
        // 不再把对象上的 `GetImageLayout()` 当成帧内唯一事实。
        VkImageLayout FrameAttachmentInitialLayout(FramePassScheduler &scheduler,
                                                   ::hgl::render::vulkan::IRenderTarget *target,
                                                   ::hgl::render::vulkan::Texture2D *texture)
        {
            if(!texture)
                return VK_IMAGE_LAYOUT_UNDEFINED;

            // 交换链附件每帧重建，没有可依赖的历史布局。
            if(target->IsSwapchain())
                return VK_IMAGE_LAYOUT_UNDEFINED;

            VkImageLayout snapshot = VK_IMAGE_LAYOUT_UNDEFINED;
            if(scheduler.GetAttachmentFrameLayout(texture,snapshot))
                return snapshot;

            // 快照没有可证明来源（首帧、或 VkImage 换代后）：保守沿用对象当前布局，
            // UNKNOWN 计数由调度器记录。绝不能凭空当成 UNDEFINED 而丢掉历史内容 ——
            // 那会让 `load_color/load_depth=true` 的 pass 读到未定义数据。
            return texture->GetImageLayout();
        }

        bool SetupScheduledTarget(FramePassScheduler &scheduler,void *user_data)
        {
            auto *setup = static_cast<ScheduledTargetSetup *>(user_data);
            if(!setup || !setup->target)
                return false;

            // C1：把调用方声明的**真实资源使用**登记进本 pass，必须与 pass 内附件走
            // 同一条 UseTexture 通道，并且发生在 BeginRenderPass 之前。生产者的写、
            // 消费者的读因此建立在显式声明的纹理上，而不是录制期的隐式副作用上。
            // 任一声明不可解析就整体失败，由调度器中止帧事务（不会只发一半命令）。
            if(setup->uses && setup->use_count > 0u)
            {
                for(uint32_t i=0;i<setup->use_count;++i)
                {
                    const FixedPathStepUse &use = setup->uses[i];

                    if(!use.texture)
                    {
                        MLogErrorF(ECSRender,"[WorldRenderRunner] step \"{}\" declares use #{} without a texture",
                                  setup->name ? setup->name : "?",static_cast<unsigned>(i));
                        return false;
                    }

                    const FramePassTextureHandle handle = scheduler.TrackTexture(use.texture);

                    if(!handle.IsValid())
                    {
                        MLogErrorF(ECSRender,"[WorldRenderRunner] step \"{}\" cannot track declared texture \"{}\"",
                                  setup->name ? setup->name : "?",
                                  use.name ? use.name : "(unnamed)");
                        return false;
                    }

                    ::hgl::render::vulkan::SyncImageSubresource range;
                    range.aspect      = use.aspect ? use.aspect : use.texture->GetAspect();
                    range.base_mip    = use.base_mip;
                    range.level_count = use.level_count ? use.level_count : 1u;
                    range.base_layer  = use.base_layer;
                    range.layer_count = use.layer_count ? use.layer_count : 1u;

                    if(!scheduler.UseTexture(handle,
                                             static_cast<VkPipelineStageFlags2>(use.stage),
                                             static_cast<VkAccessFlags2>(use.access),
                                             static_cast<VkImageLayout>(use.layout),
                                             range,
                                             use.discard))
                    {
                        MLogErrorF(ECSRender,"[WorldRenderRunner] step \"{}\" use \"{}\" rejected (stage={} access={} layout={} mip=[{},{}) layer=[{},{}) write={} discard={})",
                                  setup->name ? setup->name : "?",
                                  use.name ? use.name : "(unnamed)",
                                  static_cast<unsigned long long>(use.stage),
                                  static_cast<unsigned long long>(use.access),
                                  static_cast<unsigned>(use.layout),
                                  static_cast<unsigned>(range.base_mip),
                                  static_cast<unsigned>(range.base_mip + range.level_count),
                                  static_cast<unsigned>(range.base_layer),
                                  static_cast<unsigned>(range.base_layer + range.layer_count),
                                  use.write ? 1u : 0u,
                                  use.discard ? 1u : 0u);
                        return false;
                    }
                }
            }

            if(setup->options.bind_color)
            {
                for(uint32_t i=0;i<setup->target->GetColorCount();++i)
                {
                    ::hgl::render::vulkan::Texture2D *texture = setup->target->GetColorTexture(i);
                    const VkImageLayout initial_layout = FrameAttachmentInitialLayout(
                        scheduler,setup->target,texture);
                    const FramePassTextureHandle handle = scheduler.TrackTexture(texture,initial_layout);
                    if(!handle.IsValid())
                        return false;

                    VkAccessFlags2 access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                    if(setup->options.load_color)
                        access |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;

                    if(!scheduler.UseTexture(handle,
                                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                             access,
                                             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))
                        return false;
                }
            }

            if(setup->options.bind_depth && setup->target->hasDepth())
            {
                ::hgl::render::vulkan::Texture2D *texture = setup->target->GetDepthTexture();
                // C5：与 color 分支同理，初态取帧快照而非热读对象布局。
                const VkImageLayout initial_layout = FrameAttachmentInitialLayout(
                    scheduler,setup->target,texture);
                const FramePassTextureHandle handle = scheduler.TrackTexture(texture,initial_layout);
                if(!handle.IsValid())
                    return false;

                const VkImageLayout layout = setup->options.depth_read_only
                                           ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                           : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                VkAccessFlags2 access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
                if(!setup->options.depth_read_only)
                    access |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

                if(!scheduler.UseTexture(handle,
                                         VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                                             | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                         access,
                                         layout))
                    return false;
            }

            return true;
        }

        bool RecordScheduledTarget(::hgl::render::vulkan::RenderCmdBuffer *cmd,void *user_data)
        {
            auto *setup = static_cast<ScheduledTargetSetup *>(user_data);
            return setup && setup->record && setup->record(cmd,setup->record_user_data);
        }

        bool RecordInstanceGpuIndirectBeforeRendering(::hgl::render::vulkan::RenderCmdBuffer *cmd, void *user_data)
        {
            auto *context = static_cast<ECSContext *>(user_data);
            if (!context || !context->IsActive() || !cmd)
                return true;
            auto *pipeline = dynamic_cast<InstanceRenderPipeline *>(
                context->PipelineRegistry().Get(InstanceRenderPipeline::kName));
            return !pipeline || pipeline->RecordGpuIndirectBeforeRendering(cmd);
        }

        bool RecordDrawOnlyPass(::hgl::render::vulkan::RenderCmdBuffer *,void *user_data)
        {
            auto *draw = static_cast<RenderDrawOnlyContext *>(user_data);
            if(!draw || !draw->runner)
                return false;

            draw->runner->RecordPreparedRenderPhaseRange(ExecutionPhase::RenderCollect,
                                                         ExecutionPhase::RenderStat,
                                                         draw->delta_time,
                                                         false,
                                                         "[WorldRenderRunner::RenderDrawOnly]");
            return !draw->runner->HasManagedGraphicsRecordFailure();
        }

        struct ScheduledPrimitivePassSetup
        {
            ECSContext *context = nullptr;
            WorldRenderRunner *runner = nullptr;
            PrimitiveRenderSystem *primitive_system = nullptr;
            float delta_time = 0.0f;
            CullOutputStream stream = CullOutputStream::MainEarly;
            PrimitiveBatchRenderMode mode = PrimitiveBatchRenderMode::Standard;
            bool enable_meshlet_hiz = false;
        };

        void RecordTransparentPrimitiveOverride(System *,
                                                ::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                float,
                                                void *user_data)
        {
            auto *setup = static_cast<ScheduledPrimitivePassSetup *>(user_data);
            if(setup)
                PrimitiveRenderSystem::RenderTransparentAndOverlay(
                    setup->context,cmd);
        }

        bool RecordScheduledPrimitivePass(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                          void *user_data)
        {
            auto *setup = static_cast<ScheduledPrimitivePassSetup *>(user_data);
            if(!setup || !setup->context)
                return false;

            switch(setup->mode)
            {
                case PrimitiveBatchRenderMode::DepthPrepass:
                    if(setup->stream==CullOutputStream::MainEarly && setup->runner)
                        setup->runner->RunRenderPhaseUpdates(
                            ExecutionPhase::RenderDrawSubmit,
                            ExecutionPhase::RenderDrawSubmit,
                            setup->delta_time);
                    PrimitiveRenderSystem::RenderDepthPrepass(
                        setup->context,cmd,setup->stream,
                        setup->enable_meshlet_hiz);
                    return true;
                case PrimitiveBatchRenderMode::UnifiedOpaque:
                    PrimitiveRenderSystem::RenderUnifiedOpaque(
                        setup->context,cmd);
                    return true;
                case PrimitiveBatchRenderMode::TransparentAndOverlay:
                    if(!setup->runner)
                        return false;
                    setup->runner->RunRenderPhaseUpdates(
                        ExecutionPhase::RenderDebug,
                        ExecutionPhase::RenderStat,
                        setup->delta_time);
                    setup->runner->RunRenderSystemsInRange(
                        ExecutionPhase::RenderCollect,
                        ExecutionPhase::RenderStat,
                        setup->delta_time,
                        setup->primitive_system,
                        RecordTransparentPrimitiveOverride,
                        setup);
                    return true;
                default:
                    return false;
            }
        }

        struct PrepassTimingAccum
        {
            bool     enabled            = false;
            uint32_t print_interval     = 60;
            uint64_t last_main_frame_ns = 0;
            uint64_t calls = 0, t_total_ns = 0, t_up_ns = 0, t_down_ns = 0;
            uint64_t t_begin_ns = 0, t_draw_ns = 0, t_submit_ns = 0;
            uint64_t frames_total = 0;
            uint32_t frames       = 0;
            uint64_t t_frame_ns   = 0;
        };

        PrepassTimingAccum g_prepass_timing;

        uint64_t NextRenderDiagnosticWorldID()
        {
            static hgl::Mutex mutex;
            static uint64_t next_id = 0;
            hgl::MutexLock lock(&mutex);
            return ++next_id;
        }

        // P3：进程级单调捕获代次分配器。仅最外层主帧入口分配一次，嵌套 CSM/离屏帧
        // 继承同一代次；跨世界即使 frame_serial 相同也保证 epoch 唯一（§3.2）。
        uint64_t NextCaptureEpochID()
        {
            static hgl::Mutex mutex;
            static uint64_t next_epoch = 0;
            hgl::MutexLock lock(&mutex);
            return ++next_epoch;
        }

        inline uint64_t PrepassTimingNow()
        {
            return static_cast<uint64_t>(hgl::GetUptimeUs() * 1000ULL);
        }

        void PrepassTimingInit()
        {
            static bool s_inited = false;
            if (s_inited)
                return;

            s_inited = true;

            if (!ULRE_DEBUG_ON(Perf))
                return;

            g_prepass_timing.enabled = true;

            const int64_t interval =
                hgl::debug::ConfigInt("perf", "prepass_interval", 60);

            if (interval > 0 && interval <= 0xFFFF)
                g_prepass_timing.print_interval = static_cast<uint32_t>(interval);

            MLogInfoF(ECSRender,"[PREPASS-TIMING] 启用（ULRE_DEBUG.toml 的 channels.perf=true，间隔 [perf] prepass_interval={}）：每 {} 个主帧报一次均值；本引擎无 GPU 时间戳 ⇒ 量的是 CPU 可见账（两处 fence 等待 + 其余）",
                     g_prepass_timing.print_interval, g_prepass_timing.print_interval);
        }

        void PrepassTimingFrameBoundary()
        {
            PrepassTimingInit();

            PrepassTimingAccum &T = g_prepass_timing;
            if (!T.enabled)
                return;

            const uint64_t now = PrepassTimingNow();
            if (T.last_main_frame_ns != 0)
            {
                T.t_frame_ns += now - T.last_main_frame_ns;
                ++T.frames;
                ++T.frames_total;
            }
            T.last_main_frame_ns = now;

            if (T.frames < T.print_interval)
                return;

            const double f          = static_cast<double>(T.frames);
            const double frame_us   = static_cast<double>(T.t_frame_ns) / 1000.0 / f;
            const double calls_pf   = static_cast<double>(T.calls) / f;
            const double total_us   = static_cast<double>(T.t_total_ns) / 1000.0 / f;
            const double up_us      = static_cast<double>(T.t_up_ns) / 1000.0 / f;
            const double down_us    = static_cast<double>(T.t_down_ns) / 1000.0 / f;
            const double begin_us  = static_cast<double>(T.t_begin_ns) / 1000.0 / f;
            const double draw_us   = static_cast<double>(T.t_draw_ns) / 1000.0 / f;
            const double submit_us = static_cast<double>(T.t_submit_ns) / 1000.0 / f;
            const double rest_us   = total_us - up_us - down_us - begin_us - draw_us - submit_us;
            const double blocked_us = up_us + down_us;

            MLogInfoF(ECSRender,"[PREPASS-TIMING] 主帧#{}（窗口 {} 帧）：主帧均值={:.0f}us | 离屏 pass={:.2f} 次/帧、合计={:.0f}us/帧〔begin={:.0f}us（collect/装配/派发） draw={:.0f}us submit={:.0f}us | 上沿等主帧={:.0f}us 下沿等自身={:.0f}us | 其余={:.0f}us〕阻塞={:.0f}us（占总 {:.1f}%）⇒ 占主帧 {:.1f}%",
                     static_cast<unsigned long long>(T.frames_total), T.frames, frame_us, calls_pf,
                     total_us, begin_us, draw_us, submit_us, up_us, down_us, rest_us,
                     blocked_us,
                     total_us > 0.0 ? blocked_us / total_us * 100.0 : 0.0,
                     frame_us > 0.0 ? total_us / frame_us * 100.0 : 0.0);

            T.calls       = 0;
            T.t_total_ns  = 0;
            T.t_up_ns     = 0;
            T.t_down_ns   = 0;
            T.t_begin_ns  = 0;
            T.t_draw_ns   = 0;
            T.t_submit_ns = 0;
            T.frames     = 0;
            T.t_frame_ns = 0;
        }
    } // anonymous namespace

    WorldRenderRunner::WorldRenderRunner(ECSContext *ctx)
        : context(ctx)
        , render_diagnostic_world_id(NextRenderDiagnosticWorldID())
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::RegisterDebugBridgeProfileFrameStore(&profile_store);
#endif
    }

    WorldRenderRunner::~WorldRenderRunner()
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::UnregisterDebugBridgeProfileFrameStore(&profile_store);
#endif
        Shutdown();
    }

    void WorldRenderRunner::PublishCpuProfileFrame(const profile::FrameKey &key)
    {
        if (!key.IsValid() || !profile_runtime.Recorder().IsSealed() ||
            !(profile_runtime.Recorder().Key() == key))
            return;

        const profile::ProfileFrameRecorder *lanes[1] = { &profile_runtime.Recorder() };
        const int span_count = profile_runtime.Recorder().GetSpanCount();
        const int value_count = profile_runtime.Recorder().GetValueCount();
        profile::ProfileMergedFrame merged;
        if (profile::MergeProfileLanes(profile::Builtin().registry, lanes, 1, merged,
                                       span_count > 0 ? span_count : 1,
                                       value_count > 0 ? value_count : 1))
        {
            merged.key = key;
            profile::SampleStatus status = merged.status;
            if (status.state == profile::SampleState::Complete &&
                (profile_runtime.Recorder().Unfinished() > 0))
                status = { profile::SampleState::Partial, profile::SampleReason::InvalidTiming };
            profile_store.Publish(key, profile::ProfileSource::Cpu, merged, status, 1);
        }

        profile::ProfileFrameRecorder resource_recorder;
        if (resource_recorder.BeginFrame(key, active_profile_policy, profile::Builtin().registry, 1))
        {
            const ResourceTelemetryLedger::Snapshot snapshot =
                GetResourceTelemetryLedger().GetSnapshot();
            const bool resource_ok = resource_profile_adapter.Sample(
                key, snapshot, 1u, resource_recorder, profile::Builtin().ledger_ids);
            resource_recorder.Seal();

            const profile::ProfileFrameRecorder *resource_lanes[1] = { &resource_recorder };
            const int resource_values = resource_recorder.GetValueCount();
            profile::ProfileMergedFrame resource_merged;
            if (profile::MergeProfileLanes(profile::Builtin().registry, resource_lanes, 1,
                                           resource_merged, 1, resource_values > 0 ? resource_values : 1))
            {
                resource_merged.key = key;
                const profile::SampleStatus resource_status = resource_ok
                    ? profile::SampleStatus{ profile::SampleState::Complete, profile::SampleReason::None }
                    : profile::SampleStatus{ profile::SampleState::Partial, profile::SampleReason::Reset };
                resource_merged.status = resource_status;
                profile_store.Publish(key, profile::ProfileSource::Resource, resource_merged, resource_status, 1);
            }
        }
        profile_store.Seal(key);
    }

    void WorldRenderRunner::PublishGpuProfileFrames()
    {
#if ULRE_ENABLE_PROFILING
        ::hgl::render::vulkan::GpuQueryProfiler *gpu = ::hgl::render::vulkan::GpuQueryProfiler::GetActive();
        if (!gpu)
            return;

        gpu->Collect();
        for (int i = pending_profile_gpu_keys.GetCount() - 1; i >= 0; --i)
        {
            const profile::FrameKey key = pending_profile_gpu_keys[i];
            ::hgl::render::vulkan::GpuQueryProfiler::FrameMetric metric{};
            if (!gpu->GetFrameByKey(key.session, key.frame, metric))
                continue;

            profile::ProfileMergedFrame published;
            published.key = key;
            profile::SampleStatus status{profile::SampleState::Complete, profile::SampleReason::None};
            const profile::MetricID pass_metric =
                static_cast<profile::MetricID>(profile::RenderProfileMetric::PassExecute) + 1;
            if (metric.partial)
            {
                status = metric.pass_count > 0
                    ? profile::SampleStatus{profile::SampleState::Partial, profile::SampleReason::Unavailable}
                    : profile::SampleStatus{profile::SampleState::Dropped, profile::SampleReason::Unavailable};
            }
            uint64_t total_ns = 0;
            for (uint32_t p = 0; p < metric.pass_count; ++p)
            {
                const ::hgl::render::vulkan::GpuQueryProfiler::PassMetric &pass = metric.passes[p];
                if (!(pass.gpu_ms >= 0.0))
                    continue;
                const uint64_t ns = static_cast<uint64_t>(pass.gpu_ms * 1.0e6 + 0.5);
                profile::ProfileSpan span;
                span.context.frame = key;
                span.context.span = p + 1;
                span.context.domain = profile::SpanDomain::GPU;
                span.context.pass_instance = p;
                span.context.element_type = 0;
                span.metric = pass_metric;
                span.begin_ns = 0;
                span.end_ns = ns;
                span.status = { profile::SampleState::Complete, profile::SampleReason::None };
                published.spans.Add(span);
                total_ns += ns;
            }
            profile::ProfileAggregate aggregate;
            aggregate.metric = pass_metric;
            aggregate.value = total_ns;
            aggregate.status = status;
            aggregate.contributors = metric.pass_count;
            published.aggregates.Add(aggregate);
            published.status = status;
            profile_store.Publish(key, profile::ProfileSource::Gpu, published, status, 1);
            pending_profile_gpu_keys.DeleteSwap(i);
        }
        // Bound metadata retained for frames whose GPU result never became available.
        while (pending_profile_gpu_keys.GetCount() > 64)
            pending_profile_gpu_keys.Delete(0, 1);
#endif
    }

    void WorldRenderRunner::SetScenePipelineMode(ScenePipelineMode mode)
    {
        if (scene_pipeline_mode == mode)
            return;

        scene_pipeline_mode = mode;
        main_frame_topology.InvalidateSnapshot();
    }

    void WorldRenderRunner::SetFixedPathOptions(const FixedPathOptions &options)
    {
        if (options == pending_fixed_path_options)
            return;

        pending_fixed_path_options = options;

        // 帧内改动只影响下一帧：冻结快照不动，只留一条可诊断告警。
        if (fixed_path_snapshot.frozen)
        {
            MLogWarningF(ECSRender,"[WorldRenderRunner] 固定路径配置在帧内被修改，本帧仍使用冻结快照（请求附件数={} 下一帧生效）",
                        static_cast<uint32_t>(options.color_attachment_count));
        }

        main_frame_topology.InvalidateSnapshot();
    }

    FixedPathTargetFacts WorldRenderRunner::BuildFixedPathTargetFacts() const
    {
        FixedPathTargetFacts facts;

        if (!context)
            return facts;

        ::hgl::render::vulkan::IRenderTarget *target = context->Environment().GetRenderTarget();
        if (!target)
            return facts;

        const uint32_t color_count = target->GetColorCount();
        facts.color_count = color_count > kFixedPathMaxColorAttachments
                              ? kFixedPathMaxColorAttachments
                              : color_count;
        facts.has_depth = target->hasDepth();
        facts.is_swapchain = target->IsSwapchain();
        facts.available = true;
        return facts;
    }

    void WorldRenderRunner::FreezeFixedPathSnapshot()
    {
        // 一帧只冻结一次：嵌套的托管帧沿用外层快照，帧内快照不可变。
        if (fixed_path_snapshot.frozen)
            return;

        FixedPathSnapshot next;
        next.mode = scene_pipeline_mode;
        next.options = pending_fixed_path_options;
        next.facts = BuildFixedPathTargetFacts();

        // 冻结点的「生产者可用」= 目标真的能提供生产者要写的附件。
        const bool producer_available =
            next.facts.available &&
            next.facts.color_count >= next.options.color_attachment_count &&
            (!next.options.require_depth_attachment || next.facts.has_depth);

        next.status = ValidateFixedPathCombination(next.mode, next.options, next.facts,
                                                   producer_available);

        if (next.status != FixedPathValidation::Ok)
        {
            // 非法组合：拒绝本次冻结的语义，回退到上一帧（或默认）配置，
            // 但保留失败状态供路径入口与测试断言，绝不静默改配置。
            if (next.status != last_fixed_path_invalid_status)
            {
                last_fixed_path_invalid_status = next.status;
                MLogWarningF(ECSRender,"[WorldRenderRunner] 固定路径组合校验失败({})，本帧回退到 mode={}",
                            FixedPathValidationName(next.status),
                            static_cast<int>(fixed_path_snapshot.frozen
                                                ? fixed_path_snapshot.mode
                                                : ScenePipelineMode::StandardLitCSM));
            }

            if (fixed_path_snapshot.frozen)
            {
                next.mode = fixed_path_snapshot.mode;
                next.options = fixed_path_snapshot.options;
            }
            else
            {
                next.mode = ScenePipelineMode::StandardLitCSM;
                next.options = FixedPathOptions();
            }
        }
        else
        {
            last_fixed_path_invalid_status = FixedPathValidation::Ok;
        }

        next.frame_serial = ++fixed_path_frame_serial;
        next.frame_index = frame_index;
        next.frozen = true;
        fixed_path_snapshot = next;
    }

    void WorldRenderRunner::ClearFrameCache()
    {
        render_frame_cache.renderItems.clear();
        render_frame_cache.cameraInfo = nullptr;
        render_frame_cache.renderableCount = 0;
        render_frame_cache.vram_readback_count = 0;
        render_frame_cache.vram_readback_collect = 0;
        render_frame_cache.vram_readback_batch = 0;
        render_frame_cache.vram_readback_other = 0;
    }

    void WorldRenderRunner::ClearMaterialBatches()
    {
        render_frame_cache.materialBatches.Clear();
    }

    void WorldRenderRunner::Shutdown()
    {
        pending_profile_gpu_keys.Clear();
        ClearFrameCache();
        ClearMaterialBatches();
        render_core = nullptr;
        current_render_cmd = nullptr;
        frame_index = 0;
        render_submission_serial = 0;
    }

    void WorldRenderRunner::OnSwapchainTargetChanged(::hgl::render::vulkan::IRenderTarget *target)
    {
        frame_pass_scheduler.ClearTrackedResources();
        if (context)
        {
            context->Environment().SetRenderTarget(target);
            BindRetirementClockQueue(target);
        }
    }

    void WorldRenderRunner::BindRetirementClockQueue(::hgl::render::vulkan::IRenderTarget *target)
    {
        if (!context)
            return;

        ::hgl::render::vulkan::Queue *queue = target ? target->GetQueue() : nullptr;
        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        if (!graphics)
            return;

        if (auto *texture_manager = graphics->GetTextureManager())
            texture_manager->SetRetireClockQueue(queue);

        if (auto *geometry_manager = graphics->GetGeometryManager())
            geometry_manager->SetRetireClockQueue(queue);

        if (auto *geometry_registry = graphics->GetGeometryAssetRegistry())
            geometry_registry->SetRetireClockQueue(queue);
    }

    void WorldRenderRunner::OnRenderTargetResized(::hgl::render::vulkan::IRenderTarget *target, uint32 width, uint32 height)
    {
        if (context && target && context->Environment().GetRenderTarget() == target)
        {
            frame_pass_scheduler.ClearTrackedResources();
            if (auto system = context->GetSystem<RenderSceneUBOSystem>())
                system->SetViewportExtent(width, height);
        }
    }

    bool WorldRenderRunner::EnsureRenderCoreInitialized()
    {
        if (render_core)
            return true;

        render_core = new RenderSystemCore(context);
        if (!render_core->Initialize())
        {
            render_core = nullptr;
            return false;
        }

        return true;
    }

    bool WorldRenderRunner::HasPendingRenderableResources() const
    {
        if (!context)
            return false;

        ValueArray<GeometryData *> primitives;
        context->GetComponents<GeometryData>(primitives);

        for (GeometryData *geometry : primitives)
        {
            if (!geometry)
                continue;

            if (HasPendingMaterialResources(geometry->GetOwner()))
                return true;
        }

        ValueArray<GPUModelRefComponent *> model_refs;
        context->GetComponents<GPUModelRefComponent>(model_refs);
        for (GPUModelRefComponent *ref : model_refs)
        {
            if (!ref || ref->GetTemplateID() == scene::ssbo::kInvalidModelTemplateID)
                continue;

            if (HasPendingMaterialResources(ref->GetOwner()))
                return true;
        }

        return false;
    }

    void WorldRenderRunner::FreezeObserverViewSnapshot()
    {
        observer_view_snapshot_ = ObserverViewSnapshot{};
        observer_snapshot_viewport_changed_ = false;
        ++observer_epoch_counter_;
        if (observer_epoch_counter_ == 0u)
            ++observer_epoch_counter_;

        if (!context || !context->IsActive())
            return;
        auto *camera_system = context->GetSystem<CameraSystem>().get();
        const CameraComponent *camera = camera_system ? camera_system->ResolveActiveCamera() : nullptr;
        ::hgl::render::vulkan::IRenderTarget *target = context->Environment().GetRenderTarget();
        if (!camera || !target)
            return;

        const EntityID observer_id = camera->GetOwnerID();
        const uint64_t observer_identity = static_cast<uint64_t>(observer_id.index)
            | (static_cast<uint64_t>(observer_id.generation) << 32u);
        const VkExtent2D extent = target->GetExtent();
        if (!observer_id.IsValid() || observer_identity == 0u
         || extent.width == 0u || extent.height == 0u)
            return;

        const uint64_t target_identity = static_cast<uint64_t>(
            reinterpret_cast<uintptr_t>(target));
        hgl::hash::FNV1aHasher64 logical_view_hasher;
        logical_view_hasher << observer_identity << target_identity
                            << static_cast<uint64_t>(extent.width)
                            << static_cast<uint64_t>(extent.height);
        const uint64_t logical_view_identity = static_cast<uint64_t>(logical_view_hasher);
        if (logical_view_identity == 0u)
            return;

        ObserverViewSnapshot snapshot{};
        snapshot.valid = true;
        snapshot.world_identity = render_diagnostic_world_id != 0u
            ? render_diagnostic_world_id
            : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
        snapshot.observer_identity = observer_identity;
        snapshot.logical_view_identity = logical_view_identity;
        snapshot.outer_epoch = observer_epoch_counter_;
        snapshot.frame_serial = render_frame_cache.frame_serial;
        snapshot.target_identity = target_identity;
        snapshot.view = camera->camera_info.view;
        snapshot.projection = camera->camera_info.projection;
        snapshot.view_projection = camera->camera_info.projection * camera->camera_info.view;
        snapshot.position = glm::vec4(camera->position.x, camera->position.y,
                                      camera->position.z, 1.0f);
        snapshot.forward = glm::vec4(camera->forward.x, camera->forward.y,
                                     camera->forward.z, 0.0f);
        snapshot.projection_type =
            std::fabs(camera->camera_info.projection[3][2]) < 1.0e-6f ? 1u : 0u;
        snapshot.viewport_width = extent.width;
        snapshot.viewport_height = extent.height;
        observer_view_snapshot_ = snapshot;
    }

    void WorldRenderRunner::ValidateObserverViewSnapshot()
    {
        // Only the outermost managed frame owns the observation authority.
        // Nested CSM/card RenderTo deliberately switches the environment render
        // target; it must neither validate nor mutate the outer snapshot.
        if (managed_frame_depth != 1u)
            return;
        observer_snapshot_viewport_changed_ = false;
        if (!observer_view_snapshot_.valid)
            return;
        ::hgl::render::vulkan::IRenderTarget *target = context ? context->Environment().GetRenderTarget() : nullptr;
        const VkExtent2D extent = target ? target->GetExtent() : VkExtent2D{0u, 0u};
        const uint64_t target_identity = target
            ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target)) : 0u;
        if (!target || extent.width != observer_view_snapshot_.viewport_width
         || extent.height != observer_view_snapshot_.viewport_height
         || target_identity != observer_view_snapshot_.target_identity)
        {
            observer_snapshot_viewport_changed_ = true;
            observer_view_snapshot_.valid = false;
            pass_scope.SetObserverViewSnapshot(observer_view_snapshot_);
            MLogWarningF(ECSRender,
                         "[WorldRenderRunner] observer snapshot viewport/target changed after freeze; shared observation disabled and model fallback retained for this frame");
        }
    }

    void WorldRenderRunner::ExecuteScenePrePassWorkflow(float deltaTime)
    {
        if (!context)
            return;

        switch (GetEffectiveScenePipelineMode())
        {
            case ScenePipelineMode::StandardLitCSM:
            {
                if (auto shadow = context->GetSystem<MainLightShadowSystem>())
                {
                    if (shadow->IsMainLightShadowEnabled())
                    {
                        // Resolve the observer camera from the frozen stable
                        // entity identity. Nested passes must not borrow a
                        // "last active" camera or let main-camera claiming
                        // change which view owns this CSM prepass.
                        CameraComponent *main_cam = nullptr;
                        if (observer_view_snapshot_.valid && observer_view_snapshot_.observer_identity != 0u)
                        {
                            const EntityID observer_id(
                                static_cast<uint32_t>(observer_view_snapshot_.observer_identity & 0xffffffffull),
                                static_cast<uint32_t>(observer_view_snapshot_.observer_identity >> 32u));
                            if (observer_id.IsValid())
                            {
                                const void *world_identity = context->RenderData().GetWorldIdentity();
                                CameraComponent *candidate = context->GetCameraByEntity(observer_id);
                                if (candidate && candidate->GetOwnerID() == observer_id
                                 && (candidate->world_owner == nullptr
                                  || candidate->world_owner == world_identity))
                                    main_cam = candidate;
                            }
                        }
                        if (!main_cam)
                        {
                            // Manual prepass callers (e.g. offscreen card gates) may
                            // run the workflow outside the frozen outer frame. The
                            // ordinary shadow map still renders with original
                            // models; MainLightShadowSystem keeps proxy ownership
                            // invalid because no frozen observer snapshot exists.
                            if (auto cam_sys = context->GetSystem<CameraSystem>())
                                main_cam = cam_sys->GetMainCameraComponent();
                        }
                        if (main_cam)
                            shadow->RenderMainLightShadowPass(main_cam, deltaTime);
                    }
                }
                break;
            }

            case ScenePipelineMode::TestMRT:
                // 固定 MRT 序列自带完整步骤集合，不做 CSM 预处理；
                // 其内容在 ExecuteScheduledTestMRTPath 内按冻结快照构建。
                break;

            case ScenePipelineMode::TopDownRTS:
            case ScenePipelineMode::AerialLowAltitude:
            case ScenePipelineMode::AerialHighAltitude:
            case ScenePipelineMode::Space3D:
            case ScenePipelineMode::SideScroll2D:
                break;

            case ScenePipelineMode::Custom:
            default:
                break;
        }
    }

    void WorldRenderRunner::NoteManagedGraphicsRecordFailure(const char *reason)
    {
        const int n = managed_record_failure_stack_.GetCount();
        if (n > 0)
            managed_record_failure_stack_[n - 1] = 1u;
        MLogErrorF(ECSRender, "[WorldRenderRunner] Managed graphics record closure failed: {}",
                   reason ? reason : "unspecified");
    }

    bool WorldRenderRunner::HasManagedGraphicsRecordFailure() const
    {
        const int n = managed_record_failure_stack_.GetCount();
        return n > 0 && managed_record_failure_stack_[n - 1] != 0u;
    }

    void WorldRenderRunner::AbortPreparedFrame()
    {
        // 最外层入口提前退出：中止已 PrepareFrame 的外层帧上下文（未起帧时 AbortFrame 自noop）。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (managed_frame_depth == 1)
            ::hgl::render::vulkan::DebugSnapshotGPU::AbortFrame(GetRenderDiagnosticWorldID(), capture_epoch_id);
#endif
        const int failure_levels = managed_record_failure_stack_.GetCount();
        if (failure_levels > 0)
            managed_record_failure_stack_.Delete(failure_levels - 1, 1);
        if (managed_frame_depth > 0)
            --managed_frame_depth;
    }

    void WorldRenderRunner::FinishManagedFrame(bool success)
    {
        const int failure_levels = managed_record_failure_stack_.GetCount();
        if (failure_levels > 0)
            managed_record_failure_stack_.Delete(failure_levels - 1, 1);
#if ULRE_ENABLE_DEBUG_BRIDGE
        // 弹栈恢复外层作用域令牌（嵌套帧结束后外层继续持有自己的令牌）。
        const int n = snapshot_token_stack.GetCount();
        snapshot_frame_token = n > 0 ? snapshot_token_stack[n - 1] : 0u;
        if (n > 0)
            snapshot_token_stack.Delete(n - 1, 1);
#endif

        const bool outermost = (managed_frame_depth == 1);
        if (outermost)
        {
            observer_view_snapshot_ = ObserverViewSnapshot{};
            pass_scope.SetObserverViewSnapshot(observer_view_snapshot_);
            pass_scope.ClearShadowObservationOwner();
        }
        if (managed_frame_depth > 0)
            --managed_frame_depth;

        // 帧边界收割推迟销毁载荷（rh-deferred-drain-wiring）。
        //
        // 放在最外层帧收口：此时本帧所有 RAII 借用都已退出，`ReleaseRenderPass` /
        // `ReleasePipeline` / `Destroy` 因借用而扣留的载荷已经进入推迟表。
        // 嵌套帧（CSM / 离屏）不做——外层帧还会再进来一次，没有必要提前回收。
        // 成功与失败都要做：失败帧的借用同样已随栈展开归还，回收不依赖提交结果。
        if (outermost && context && context->IsActive())
        {
            if (auto *gc = context->Environment().GetGraphicsContext())
                gc->DrainDeferredResources();
        }

#if ULRE_ENABLE_DEBUG_BRIDGE
        if (outermost)
        {
            if (success)
                ::hgl::render::vulkan::DebugSnapshotGPU::EndOuterFrame();
            else
                ::hgl::render::vulkan::DebugSnapshotGPU::AbortFrame(GetRenderDiagnosticWorldID(), capture_epoch_id);
        }
#else
        (void)outermost;
        (void)success;
#endif
    }

    bool WorldRenderRunner::BeginManagedRenderFrame(float deltaTime, const bool need_swapchain_acquire, const ::hgl::render::vulkan::RenderPassOptions *options)
    {
        // P3 捕获代次：仅最外层主帧入口分配进程级唯一 epoch；嵌套 CSM/离屏帧继承，
        // 保证本帧（含全部嵌套派生帧）所有边界证据共享同一代次（§3.2）。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (managed_frame_depth == 0)
            capture_epoch_id = NextCaptureEpochID();
#endif
        const bool entering_outer = (managed_frame_depth == 0u);
        ++managed_frame_depth;
        managed_record_failure_stack_.Add(0u);
        if (entering_outer)
        {
            ++outer_frame_epoch_;
            if (outer_frame_epoch_ == 0u)
                ++outer_frame_epoch_;
            FreezeObserverViewSnapshot();
            pass_scope.ClearShadowObservationOwner();
            pass_scope.SetObserverViewSnapshot(observer_view_snapshot_);
        }

        // R2 安全网：上一帧若未走到发布点（异常提前退出），残留 pending 视同
        // 未提交——丢弃并作废被触及的跨帧状态，绝不把它当前提带进新帧。
        if(frame_pass_scheduler.HasUnpublishedState())
            frame_pass_scheduler.PublishCommittedState(false);

        if (!context || !context->IsActive())
        {
            AbortPreparedFrame();
            return false;
        }

        // 帧边界契约：在任何一个可能读配置的调用之前冻结快照（含下面的预处理流程），
        // 本帧之后的路径判断、资源选择与证据只读 fixed_path_snapshot。
        FreezeFixedPathSnapshot();

        // Unified profiler: the outer managed frame owns one logical key before any sampled
        // stage (ScenePrePass is the first one). An early return aborts this key via the guard.
        profile::FrameKey begin_profile_key;
        struct ProfileBeginAbortGuard
        {
            profile::ProfileFrameCoordinator *coordinator = nullptr;
            profile::RenderProfileRuntime *runtime = nullptr;
            profile::ProfileFrameStore *store = nullptr;
            profile::FrameKey key;
            bool keep = false;
#if ULRE_ENABLE_PROFILING
            ::hgl::render::vulkan::GpuQueryProfiler *gpu = nullptr;
#endif
            ~ProfileBeginAbortGuard()
            {
                if (!keep)
                {
#if ULRE_ENABLE_PROFILING
                    if (gpu && gpu->HasPendingLogicalFrame())
                        gpu->AbortLogicalFrame();
#endif
                    if (runtime)
                        runtime->AbortFrame();
                    if (store && key.IsValid())
                        store->Abort(key);
                    if (coordinator && key.IsValid())
                        coordinator->Abort(key);
                }
            }
        } profile_begin_guard;
        if (entering_outer)
        {
            PublishGpuProfileFrames();
            if (active_profile_frame_key.IsValid())
                profile_coordinator.Abort(active_profile_frame_key);
            profile::FrameSource source;
            source.world = GetRenderDiagnosticWorldID();
            source.world_frame = render_frame_cache.frame_serial;
            begin_profile_key = profile_coordinator.BeginFrame(source);
            active_profile_frame_key = begin_profile_key;
            if (begin_profile_key.IsValid())
            {
                active_profile_policy = profile_coordinator.CurrentPolicy();
                if (profile_runtime.BeginFrame(begin_profile_key, active_profile_policy))
                {
                    profile_store.Begin(begin_profile_key, source, active_profile_policy);
                    profile_begin_guard.store = &profile_store;
#if ULRE_ENABLE_PROFILING
                    ::hgl::render::vulkan::GpuQueryProfiler *gpu = ::hgl::render::vulkan::GpuQueryProfiler::GetActive();
                    if (gpu)
                    {
                        if (gpu->HasPendingLogicalFrame())
                            gpu->AbortLogicalFrame();
                        gpu->BeginLogicalFrame(begin_profile_key.session, begin_profile_key.frame);
                        profile_begin_guard.gpu = gpu;
                    }
#endif
                }
            }
            profile_begin_guard.coordinator = &profile_coordinator;
            profile_begin_guard.runtime = &profile_runtime;
            profile_begin_guard.key = begin_profile_key;
        }

        // P3：最外层主帧在 ExecuteScenePrePassWorkflow（含 CSM RenderTo / ShadowCull）
        // 之前冻结捕获计划并起帧，建立外层帧上下文；serial/slot 此刻可能尚未确定，
        // 由首个作用域 BeginFrame 以真实值校正。嵌套帧不重复准备。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (managed_frame_depth == 1)
            ::hgl::render::vulkan::DebugSnapshotGPU::PrepareFrame(GetRenderDiagnosticWorldID(), capture_epoch_id,
                                                  render_frame_cache.frame_serial, 0u);
#endif

        if (need_swapchain_acquire)
            PrepassTimingFrameBoundary();

        if (need_swapchain_acquire)
        {
            FrameProfileSpan prepass_span(FrameProfileSlot::ScenePrePass);
            ExecuteScenePrePassWorkflow(deltaTime);
        }

        if (!EnsureRenderCoreInitialized())
        {
            AbortPreparedFrame();
            return false;
        }

        if (entering_outer && impostor_demand_live_enabled_)
        {
            if (auto *gc = context->Environment().GetGraphicsContext())
            {
                const uint64_t host_token = gc->GetImpostorHostFrameToken();
                if (host_token != 0u)
                    if (auto *coord = gc->PeekImpostorDemandCoordinator())
                        coord->PumpImpostorFrame(host_token);
            }
        }

        if (context->Environment().GetRenderTarget() && need_swapchain_acquire)
        {
            FrameProfileSpan acquire_span(FrameProfileSlot::AcquireSwapchain);
            if (!AcquireSwapchainImage(deltaTime))
            {
                MLogWarningF(ECSRender,"[WorldRenderRunner] AcquireSwapchainImage FAILED");
                AbortPreparedFrame();
                return false;
            }
        }

        {
            FrameProfileSpan prebegin_span(FrameProfileSlot::PreBeginFrame);
            RenderPreBeginFrame(deltaTime);
            SyncRenderTargetViewportToExtent();
            ValidateObserverViewSnapshot();

            if (auto *gc = context->Environment().GetGraphicsContext())
            {
                BindRetirementClockQueue(context->Environment().GetRenderTarget());

                if (auto *tm = gc->GetTextureManager())
                {
                    tm->UpdateUploadQueue(gc->GetBindlessTextureManager());
                }
            }
        }

        {
            FrameProfileSpan begin_span(FrameProfileSlot::RenderCoreBegin);
            if (!render_core->BeginFrame())
            {
                MLogWarningF(ECSRender,"[WorldRenderRunner] BeginFrame FAILED");
                AbortPreparedFrame();
                return false;
            }
        }

        SetCurrentRenderCmd(render_core->GetRenderCmd());
        auto *target = context->Environment().GetRenderTarget();
        PrepareRenderPassSetup(0u, deltaTime);
        frame_render_options = options ? *options : ::hgl::render::vulkan::RenderPassOptions{};

        // 帧作用域：身份与开关在进入时确定；提交结果在 EndManagedRenderFrame 收口。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::RefreshEnabledFromChannel();
        ::hgl::render::vulkan::SyncTrace::BeginFrame(GetRenderDiagnosticWorldID(), render_frame_cache.frame_serial);
        // 附件捕获（独立源深度）与 HZB 缓冲捕获共用此真实帧身份，供 D4 同帧绑定。
        ::hgl::render::vulkan::DebugCaptureQueue::SetFrameSource(GetRenderDiagnosticWorldID(), render_frame_cache.frame_serial);

        // P3：按 Pass 边界快照开启帧作用域（无活跃请求/DebugBridge 关闭时返回 0，零 GPU
        // 工作）。嵌套 CSM/离屏帧继承外层已起帧请求；压栈保存外层令牌，End 时弹栈恢复。
        snapshot_token_stack.Add(snapshot_frame_token);
        snapshot_frame_token = ::hgl::render::vulkan::DebugSnapshotGPU::BeginFrame(
            GetRenderDiagnosticWorldID(), capture_epoch_id,
            render_frame_cache.frame_serial,
            0u,
            render_core->GetRenderCmd());
#endif

        (void)begin_profile_key;
        profile_begin_guard.keep = true;
        return true;
    }

    bool WorldRenderRunner::EndManagedRenderFrame(float deltaTime)
    {
        const bool leaving_outer = (managed_frame_depth == 1u);
        profile::FrameKey end_profile_key = leaving_outer ? active_profile_frame_key : profile::FrameKey{};
        if (leaving_outer)
            active_profile_frame_key = {};
        struct ProfileEndSealGuard
        {
            WorldRenderRunner *owner = nullptr;
            profile::ProfileFrameCoordinator *coordinator = nullptr;
            profile::RenderProfileRuntime *runtime = nullptr;
            profile::FrameKey key;
            ~ProfileEndSealGuard()
            {
                const bool was_active = runtime && runtime->IsActive() &&
                                        runtime->Recorder().Key() == key;
                if (runtime)
                    runtime->SealFrame();
                if (owner && was_active && key.IsValid())
                {
                    owner->PublishCpuProfileFrame(key);
                    owner->pending_profile_gpu_keys.Add(key);
                }
                if (coordinator && key.IsValid())
                    coordinator->Seal(key);
            }
        } profile_end_guard{leaving_outer ? this : nullptr, &profile_coordinator,
                             leaving_outer ? &profile_runtime : nullptr, end_profile_key};
#if ULRE_ENABLE_PROFILING
        ::hgl::render::vulkan::GpuQueryProfiler *gpu_profile_frame = leaving_outer ? ::hgl::render::vulkan::GpuQueryProfiler::GetActive() : nullptr;
        struct GpuLogicalFrameGuard
        {
            ::hgl::render::vulkan::GpuQueryProfiler *gpu = nullptr;
            ~GpuLogicalFrameGuard()
            {
                if (gpu && gpu->HasPendingLogicalFrame())
                    gpu->AbortLogicalFrame();
            }
        } gpu_logical_guard{gpu_profile_frame};
#endif
        const bool record_closure_failed = HasManagedGraphicsRecordFailure();

        if (!render_core)
        {
            // 没有 render_core 也结束了这个托管帧：解除冻结，避免快照跨帧残留。
            fixed_path_snapshot.frozen = false;
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::DebugSnapshotGPU::OnRecordAborted(snapshot_frame_token);
#endif
            FinishManagedFrame(false);
            return false;
        }

        bool ended = false;
        {
            FrameProfileSpan end_span(FrameProfileSlot::EndFrame);
            ended = render_core->EndFrame();
        }

        SetCurrentRenderCmd(nullptr);

        // 帧边界契约的收尾：本帧快照到此失效，下一次 BeginManagedRenderFrame 重新冻结。
        fixed_path_snapshot.frozen = false;

        if (!ended || record_closure_failed)
        {
            // Recording aborted before submit: revoke every GPU-consumable
            // qualification published during this frame so no stale proxy
            // combination can survive into the next submission.
            if (auto cull_system = context->GetSystem<GPUCullSystem>())
            {
                cull_system->CancelModelBatchDemandFeedbackSubmission();
                cull_system->NotifyMainCullSubmitted(false);
            }
            // 录制阶段就被中止，根本没走到提交——不能记成 Failed。
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::SyncTrace::MarkRecordAborted();
            ::hgl::render::vulkan::SyncTrace::EndFrame(::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
#endif
            // R2：录制中止 ⇒ 帧内 pending 一律作废（含已在帧中提交的离屏 RT 的
            // 跨帧状态——无法证明主命令缓冲的前提成立，保守回 UNKNOWN）。
            frame_pass_scheduler.PublishCommittedState(false);
            // P2：录制中止 ⇒ 本帧快照成员显式 record_aborted，绝不静默丢弃。
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::DebugSnapshotGPU::OnRecordAborted(snapshot_frame_token);
#endif
            FinishManagedFrame(false);
#if ULRE_ENABLE_DEBUG_BRIDGE
            hgl::render::vulkan::FrameDebugger::CommitHeldPipelineInspection(
                GetRenderDiagnosticWorldID(),
                render_frame_cache.frame_serial,
                hgl::render::vulkan::FrameDebugger::CullDiagnosticsUpdate{});
#endif
            return false;
        }

        bool submitted = false;
        ::hgl::render::vulkan::SyncSubmitStatus queue_submit = ::hgl::render::vulkan::SyncSubmitStatus::Unknown;
        {
            FrameProfileSpan submit_span(FrameProfileSlot::SubmitPresent);
            submitted = SubmitFrameToRenderTarget(deltaTime, &queue_submit);
            if (!submitted)
            {
                MLogErrorF(ECSRender,"[WorldRenderRunner] SubmitFrameToRenderTarget FAILED");
            }
            // 队列接受与 present 成功分离：present 失败不能否定 GPU 已提交事实；
            // 只有确定未提交才能撤销录制期临时状态，Failed/Unknown 冻结不猜。
            const bool queue_accepted = (queue_submit == ::hgl::render::vulkan::SyncSubmitStatus::Submitted);
            if (auto cull_system = context->GetSystem<GPUCullSystem>())
            {
                if (queue_submit == ::hgl::render::vulkan::SyncSubmitStatus::Submitted)
                {
                    if (context->Environment().GetRenderTarget()
                     && context->Environment().GetRenderTarget()->GetLastQueueSubmission().IsValid())
                        cull_system->CommitModelBatchDemandFeedbackSubmitted(
                            context->Environment().GetRenderTarget()->GetLastQueueSubmission());
                    else
                        cull_system->FreezeModelBatchDemandFeedbackSubmission();
                    cull_system->NotifyMainCullSubmitStatus(::hgl::render::vulkan::SyncSubmitStatus::Submitted);
                    cull_system->NotifyDepthRendered();
                }
                else if (queue_submit == ::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted)
                {
                    cull_system->CancelModelBatchDemandFeedbackSubmission();
                    cull_system->NotifyMainCullSubmitStatus(::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
                }
                else
                {
                    // Failed / Unknown：驱动可能已执行，不取消未明预留、不提交历史相位。
                    cull_system->FreezeModelBatchDemandFeedbackSubmission();
                    cull_system->NotifyMainCullSubmitStatus(queue_submit);
                }
#if ULRE_ENABLE_DEBUG_BRIDGE
                cull_system->ProcessCullDiagnosticCapture(
                    render_frame_cache.frame_serial,
                    GetRenderDiagnosticWorldID(),
                    queue_accepted);
                // P4：主视图 inline 剔除读回只在真实提交成功后发布。
                cull_system->PublishMainCullDiagnostics(queue_accepted);
#endif
            }
        }

#if ULRE_ENABLE_PROFILING
        if (gpu_profile_frame && gpu_profile_frame->HasPendingLogicalFrame())
        {
            ::hgl::render::vulkan::IRenderTarget *submitted_target = context->Environment().GetRenderTarget();
            const bool has_submission = queue_submit == ::hgl::render::vulkan::SyncSubmitStatus::Submitted &&
                                        submitted_target &&
                                        submitted_target->GetLastQueueSubmission().IsValid();
            if (has_submission)
                gpu_profile_frame->SealLogicalFrame(submitted_target->GetQueue(),
                                                    submitted_target->GetLastQueueSubmission(), true);
            else
                gpu_profile_frame->AbortLogicalFrame();
        }
#endif

        // R5-d 引入的帧末退休推进（提交之后）。S1 起它只推进不依赖运行期水印的部分
        // （无池资源的记录即时完成；带池资源的记录保持 pin，等关闭静默点）。
        // 放在提交块之后而不是之前：本帧 draw 已经交出去，CPU 侧此刻不再产生新引用。
        PumpRetirementAfterSubmit();

#if ULRE_ENABLE_DEBUG_BRIDGE
        if (IsMainFrameTopologyPass())
        {
#if ULRE_ENABLE_PROFILING
            hgl::render::vulkan::FrameDebugger::PipelineInspectionSnapshot timings{};
            timings.scene_prepass_us = FrameProfiler::GetUs(FrameProfileSlot::ScenePrePass);
            timings.pre_begin_frame_us = FrameProfiler::GetUs(FrameProfileSlot::PreBeginFrame);
            timings.transform_submit_us = FrameProfiler::GetUs(FrameProfileSlot::TransformSubmit);
            timings.camera_publish_us = FrameProfiler::GetUs(FrameProfileSlot::CameraPublish);
            timings.collect_phase_us = FrameProfiler::GetUs(FrameProfileSlot::CollectPhase);
            timings.collect_cache_replay_us = FrameProfiler::GetUs(FrameProfileSlot::CollectCacheReplay);
            timings.sync_world_addresses_us = FrameProfiler::GetUs(FrameProfileSlot::SyncWorldAddresses);
            timings.batch_phase_us = FrameProfiler::GetUs(FrameProfileSlot::BatchPhase);
            timings.buffer_commit_us = FrameProfiler::GetUs(FrameProfileSlot::BufferCommit);
            timings.buffer_upload_us = FrameProfiler::GetUs(FrameProfileSlot::BufferUpload);
            timings.frame_sync_us = FrameProfiler::GetUs(FrameProfileSlot::FrameSync);
            timings.draw_record_us = FrameProfiler::GetUs(FrameProfileSlot::DrawRecord);
            timings.submit_present_us = FrameProfiler::GetUs(FrameProfileSlot::SubmitPresent);
            timings.vram_readback_count = render_frame_cache.vram_readback_count;
            timings.vram_readback_collect = render_frame_cache.vram_readback_collect;
            timings.vram_readback_batch = render_frame_cache.vram_readback_batch;
            timings.vram_readback_other = render_frame_cache.vram_readback_other;
#endif

            hgl::render::vulkan::FrameDebugger::CullDiagnosticsUpdate cull_update;
            if (auto cull_system = context->GetSystem<GPUCullSystem>())
            {
                const CullDiagnostics diag = cull_system->CollectCullDiagnostics();
                cull_update.available             = diag.available;
                cull_update.counts_available      = diag.counts_available;
                cull_update.early_draw_count      = diag.early_draw_count;
                cull_update.late_draw_count       = diag.late_draw_count;
                cull_update.shadow_draw_count     = diag.shadow_draw_count;
                cull_update.hzb_mode              = diag.hzb_mode;
                cull_update.history_valid         = diag.history_valid;
                cull_update.history_read_index    = diag.history_read_index;
                cull_update.history_write_index   = diag.history_write_index;
                cull_update.zero_gen_active_count = diag.zero_generation_entities;
                cull_update.hzb_width             = diag.hzb_width;
                cull_update.hzb_height            = diag.hzb_height;
                cull_update.hzb_mip_count         = diag.hzb_mip_count;
                cull_update.hzb_reversed_z        = diag.hzb_reversed_z;
                cull_update.hzb_build_mask        = diag.hzb_build_mask;
                cull_update.hzb_reduce_count      = diag.hzb_reduce_count;
            }
            hgl::render::vulkan::FrameDebugger::CommitHeldPipelineInspection(
                GetRenderDiagnosticWorldID(),
                render_frame_cache.frame_serial,
                cull_update);

#if ULRE_ENABLE_PROFILING
            hgl::render::vulkan::FrameDebugger::UpdatePipelineInspectionTimings(
                GetRenderDiagnosticWorldID(),
                render_frame_cache.frame_serial,
                timings);

            hgl::render::vulkan::FrameDebugger::CpuProfileSnapshot cpu_profile;
            cpu_profile.valid = true;
            cpu_profile.frame_time_us = FrameProfiler::SumUs();
            cpu_profile.scene_prepass_us = timings.scene_prepass_us;
            cpu_profile.acquire_swapchain_us = FrameProfiler::GetUs(FrameProfileSlot::AcquireSwapchain);
            cpu_profile.pre_begin_frame_us = timings.pre_begin_frame_us;
            cpu_profile.render_core_begin_us = FrameProfiler::GetUs(FrameProfileSlot::RenderCoreBegin);
            cpu_profile.transform_submit_us = timings.transform_submit_us;
            cpu_profile.camera_publish_us = timings.camera_publish_us;
            cpu_profile.collect_phase_us = timings.collect_phase_us;
            cpu_profile.collect_cache_replay_us = timings.collect_cache_replay_us;
            cpu_profile.collect_main_loop_us = FrameProfiler::GetUs(FrameProfileSlot::CollectMainLoop);
            cpu_profile.sync_world_addresses_us = timings.sync_world_addresses_us;
            cpu_profile.batch_phase_us = timings.batch_phase_us;
            cpu_profile.buffer_commit_us = timings.buffer_commit_us;
            cpu_profile.buffer_upload_us = timings.buffer_upload_us;
            cpu_profile.frame_sync_us = timings.frame_sync_us;
            cpu_profile.begin_render_pass_us = FrameProfiler::GetUs(FrameProfileSlot::BeginRenderPass);
            cpu_profile.draw_record_us = timings.draw_record_us;
            cpu_profile.end_frame_us = FrameProfiler::GetUs(FrameProfileSlot::EndFrame);
            cpu_profile.submit_present_us = timings.submit_present_us;
            cpu_profile.app_tick_us = FrameProfiler::GetUs(FrameProfileSlot::AppTick);
            cpu_profile.collect_items = render_frame_cache.collected_items;
            cpu_profile.vram_readback_count = render_frame_cache.vram_readback_count;
            cpu_profile.vram_readback_collect = render_frame_cache.vram_readback_collect;
            cpu_profile.vram_readback_batch = render_frame_cache.vram_readback_batch;
            cpu_profile.vram_readback_other = render_frame_cache.vram_readback_other;

            hgl::render::vulkan::FrameDebugger::SetCpuProfile(cpu_profile);
#endif
        }
#endif

        // R2：跨帧状态只在**真实 queue submit 成功**后发布为 committed；
        // 失败/未知一律丢弃 pending 并作废被触及项，下一帧退回声明初态（UNKNOWN）。
        // 放在 ::hgl::render::vulkan::SyncTrace::EndFrame 之前：两者共享同一事实来源。
        frame_pass_scheduler.PublishCommittedState(
            queue_submit == ::hgl::render::vulkan::SyncSubmitStatus::Submitted);

        // R3：trace 记录**队列提交**真实结果，不再用"提交+present+重建"合成 bool
        //（旧写法把「队列成功、present 失败」记成 Failed、把「队列失败、重建成功」
        //  记成 Submitted）。拿不到事实来源时保持 Unknown，绝不假 PASS/FAIL。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::EndFrame(queue_submit);

        // P3：关闭本帧快照作用域（未执行 pass → Missing；提交证据已在 OnSubmit 绑定）。
        // 嵌套帧仅弹出作用域；最外层帧随后由 FinishManagedFrame 统一收口外层帧上下文。
        ::hgl::render::vulkan::DebugSnapshotGPU::EndFrame(snapshot_frame_token);
#endif
        FinishManagedFrame(true);

        if(frame_pass_scheduler.IsShadowPlanningEnabled())
            EmitShadowCoverageTable();

        return submitted;
    }

    void WorldRenderRunner::EmitShadowCoverageTable()
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTraceReadLease lease;

        const uint64_t world_id = GetRenderDiagnosticWorldID();

        // 批次 C2/C3/C5：把「零注入」「回退归因」「UNKNOWN 布局缺口」三类不变量
        // 变成每帧可读的诊断行。只在有异常证据时打印，避免正常帧刷屏。
        const uint32_t injection_refusals = frame_pass_scheduler.GetShadowInjectionRefusalCount();
        const uint32_t layout_unknown     = frame_pass_scheduler.GetAttachmentLayoutUnknownCount();
        const auto     fallback           = frame_pass_scheduler.GetFrameSyncFallbackReason();

        if(injection_refusals || layout_unknown
         || fallback != FramePassScheduler::FrameSyncFallbackReason::None)
        {
            MLogInfoF(ECSRender,"[SYNC-SCOPE] fallback={} injection_refusals={} layout_unknown={} transaction={} abort={}",
                     FramePassScheduler::FrameSyncFallbackReasonName(fallback),
                     injection_refusals,
                     layout_unknown,
                     FramePassScheduler::FrameTransactionStateName(
                         frame_pass_scheduler.GetFrameTransactionState()),
                     FramePassScheduler::FrameTransactionAbortReasonName(
                         frame_pass_scheduler.GetLastAbortReason()));
        }

        if(!::hgl::render::vulkan::SyncTrace::AcquireFrame(world_id,render_frame_cache.frame_serial,lease))
        {
            MLogInfoF(ECSRender,"[SYNC-SHADOW] capture unavailable world={} serial={} plan_status={} plan={}",
                     static_cast<unsigned long long>(world_id),
                     static_cast<unsigned long long>(render_frame_cache.frame_serial),
                     static_cast<unsigned>(frame_pass_scheduler.GetShadowPlanStatus()),
                     static_cast<unsigned>(frame_pass_scheduler.GetShadowPlanBarriers().GetCount()));
            return;
        }

        // compute pass 下标表：用于把 manual 事件分到 intra-pass 还是附件转换。
        uint32_t compute_passes[32] = {};
        uint32_t compute_count = 0;
        const uint32_t pass_count = frame_pass_scheduler.GetPassCount();

        for(uint32_t i=0;i<pass_count && compute_count<32u;++i)
            if(frame_pass_scheduler.IsPassCompute(i))
                compute_passes[compute_count++] = i;

        ::hgl::render::vulkan::SyncContrastOptions options;
        options.compute_pass_indices = compute_passes;
        options.compute_pass_count   = compute_count;

        ::hgl::render::vulkan::SyncContrastReport report;
        ::hgl::render::vulkan::BuildSyncContrast(frame_pass_scheduler.GetShadowPlanBarriers(),
                                 frame_pass_scheduler.GetShadowPlanFailures(),
                                 frame_pass_scheduler.GetShadowPlanStatus(),
                                 lease.Get(),
                                 options,
                                 report);

        MLogInfoF(ECSRender,"[SYNC-SHADOW] valid={} plan_status={} plan={} matched={} missing={} actual_auto={} actual_extra={} manual_compute={} manual_graphics={} failures={} dropped={}",
                 report.valid ? 1 : 0,
                 report.plan_status,
                 report.planned_barriers,
                 report.matched,
                 report.planned_missing,
                 report.actual_automatic,
                 report.actual_extra,
                 report.manual_compute,
                 report.manual_graphics,
                 report.planner_failures,
                 lease.Get()->dropped_event_count);

        for(uint32_t i=0;i<report.missing_detail_count;++i)
        {
            const ::hgl::render::vulkan::SyncContrastDetail &detail = report.missing[i];
            MLogInfoF(ECSRender,"[SYNC-SHADOW]   missing resource=0x{:x} kind={} reason=0x{:x}",
                     static_cast<unsigned long long>(detail.resource),
                     detail.kind,detail.reason);
        }

        for(uint32_t i=0;i<report.extra_detail_count;++i)
        {
            const ::hgl::render::vulkan::SyncContrastDetail &detail = report.extra[i];
            MLogInfoF(ECSRender,"[SYNC-SHADOW]   extra resource=0x{:x} kind={} pass={}",
                     static_cast<unsigned long long>(detail.resource),
                     detail.kind,
                     frame_pass_scheduler.GetPassName(detail.pass_index)
                         ? frame_pass_scheduler.GetPassName(detail.pass_index)
                         : "?");
        }

        for(uint32_t i=0;i<report.failure_detail_count;++i)
        {
            const ::hgl::render::vulkan::SyncContrastDetail &detail = report.failures[i];
            MLogInfoF(ECSRender,"[SYNC-SHADOW]   plan-failure use={} status={} detail={}",
                     detail.pass_index,detail.reason,detail.kind);
        }
#endif
    }

    void WorldRenderRunner::RecordPreparedRenderPhaseRange(ExecutionPhase minPhase,
                                                          ExecutionPhase maxPhase,
                                                          float deltaTime,
                                                          bool submit_transforms,
                                                          const char *log_prefix)
    {
        if (!context)
            return;

        if (submit_transforms)
        {
            if (auto transform_system = context->GetSystem<TransformSystem>())
                transform_system->SubmitTransformUpdates();
        }

        if (log_prefix && ULRE_DEBUG_ON(PhaseGraph))
        {
            MLogInfoF(ECSRender,"{} phase range {} to {}",
                     log_prefix,
                     static_cast<int>(minPhase),
                     static_cast<int>(maxPhase));
        }

        RunRenderSystemsInRange(minPhase, maxPhase, deltaTime);
    }

    bool WorldRenderRunner::RenderDrawOnly(::hgl::render::vulkan::RenderCmdBuffer* cmd, float deltaTime)
    {
        if (!context || !context->IsActive())
            return false;

        if (!current_render_cmd && cmd)
            current_render_cmd = cmd;

        RenderDrawOnlyContext draw_context{this,deltaTime};

        const char *pass_name = (frame_render_options.pass_name && frame_render_options.pass_name[0])
            ? frame_render_options.pass_name
            : "ForwardPass";
        const bool ok = ExecuteScheduledMainFrame(pass_name,RecordDrawOnlyPass,
                                                  &draw_context,deltaTime);
        if(!ok)
            NoteManagedGraphicsRecordFailure("RenderDrawOnly scheduled pass failed");

        if (current_render_cmd == cmd)
            current_render_cmd = nullptr;
        return ok && !HasManagedGraphicsRecordFailure();
    }

    void WorldRenderRunner::MergeSchedulerAdvisoryLeases()
    {
        if(!context || !context->IsActive() || !render_core)
            return;

        /* R3-D（§4.6）：把调度器声明的 pass 租约并入交换链主事务。
         * 只有交换链目标需要这一步 —— 离屏目标的事务在 R3-C 里已按各自附件建好。
         * 这里用 dynamic_cast 与 `AcquireSwapchainImage()` 等处取目标的方式保持一致。 */
        auto *swapchain_rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget *>(
            context->Environment().GetRenderTarget());
        if(!swapchain_rt)
            return;

        const uint32_t use_count = frame_pass_scheduler.GetTextureUseCount();

        ValueArray<::hgl::render::vulkan::Texture2D *> leases;
        for(uint32_t i = 0u; i < use_count; ++i)
        {
            ::hgl::render::vulkan::Texture2D *texture = frame_pass_scheduler.GetTextureUseTexture(i);
            if(texture)
                leases.Add(texture);
        }

        if(leases.GetCount() > 0)
            swapchain_rt->MergeAdvisoryLeases(leases.GetData(), leases.GetCount());

        /* R4-pre-c：把调度器声明过的 buffer 用量也并进同一事务，让「一帧覆盖了多少种资源」
         * 在活账本上不再恒为 0（owner 决策：本增量为必做项，完整覆盖要到 R5 BDA 才成立）。
         *
         * 取的是 `UseBufferGroup` 与影子通道声明的**并集**：两者都对应真实的 GPU 访问，
         * 只取一半会让活跃帧的覆盖率取决于调用方用了哪套 API，而不是资源是否被碰过。
         * 身份必须是**生产者的本体身份**（`::hgl::render::vulkan::BufferOwner` 沿声明传进同步登记的
         * `authority_identity`）：只拿原生 `VkBuffer` 的声明保持未知，覆盖游标据此
         * 返回 false，本函数就不覆盖它 —— 用同步规划身份或硬凑一个键都会让同一个
         * buffer 在账本里出现第二种身份，污染覆盖口径。 */
        const uint32_t legacy_count = frame_pass_scheduler.GetBufferUseCount();
        const uint32_t shadow_count = frame_pass_scheduler.GetShadowBufferUseCount();
        if(legacy_count == 0u && shadow_count == 0u)
            return;

        ValueArray<::hgl::render::vulkan::SwapchainAdvisoryBufferLease> buffer_leases;
        for(uint32_t list = 0u; list < 2u; ++list)
        {
            const uint32_t count = (list == 0u) ? legacy_count : shadow_count;
            for(uint32_t i = 0u; i < count; ++i)
            {
                ::hgl::render::vulkan::ResourceIdentity identity;
                bool is_write = false;
                const bool located = (list == 0u)
                    ? frame_pass_scheduler.GetBufferUseIdentity(i,identity,is_write)
                    : frame_pass_scheduler.GetShadowBufferUseIdentity(i,identity,is_write);
                if(!located)
                    continue;

                // 本地去重：同一 buffer 在一个 frame 里被多个 pass 写读很常见，去重后事务
                // 引用数 ≈ 活跃 buffer 数，主车道预留才有意义（同键复用留给事务层判 Already）。
                bool duplicate = false;
                for(int k = 0; k < buffer_leases.GetCount(); ++k)
                {
                    if(::hgl::render::vulkan::SameResourceIdentity(buffer_leases[k].key,identity))
                    {
                        duplicate = true;
                        break;
                    }
                }
                if(duplicate)
                    continue;

                ::hgl::render::vulkan::SwapchainAdvisoryBufferLease lease;
                lease.key = identity;
                // 声明里带写意图就记 Write；Write 与 Read 引用在退休语义上都算「事务持有该键」，
                // 但 Write 更真实地描述当前访问。
                lease.usage = is_write ? ::hgl::render::vulkan::ResourceUsage::Write : ::hgl::render::vulkan::ResourceUsage::Read;
                buffer_leases.Add(lease);
            }
        }

        if(buffer_leases.GetCount() > 0u)
        {
            swapchain_rt->MergeAdvisoryBufferLeases(buffer_leases.GetData(),
                                                    buffer_leases.GetCount());
        }
    }

    bool WorldRenderRunner::ExecuteScheduledGraphicsPass(const char *name,
                                                          FramePassScheduler::GraphicsRecordFn record,
                                                          void *user_data)
    {
        if(!context || !context->IsActive() || !render_core || !name || !record)
            return false;

        ::hgl::render::vulkan::IRenderTarget *target = context->Environment().GetRenderTarget();
        ::hgl::render::vulkan::RenderCmdBuffer *cmd = current_render_cmd
                                    ? current_render_cmd
                                    : render_core->GetRenderCmd();
        if(!target || !cmd)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] Cannot record scheduled pass without a target and command buffer");
            return false;
        }

        if(frame_render_options.bind_color && target->GetColorCount()>0)
            cmd->SetClearColor(0,target->GetClearColor());

        frame_pass_scheduler.ResetFrame();
        ScheduledTargetSetup setup{target,frame_render_options,record,user_data};
        bool pass_ok = false;
        {
            FrameProfileSpan pass_begin_span(FrameProfileSlot::BeginRenderPass);
            pass_ok = true;
            if(!PassScope().IsShadowPass())
            {
                if(auto cull_system = context->GetSystem<GPUCullSystem>())
                {
                    pass_ok = cull_system->AddScheduledCull(
                        frame_pass_scheduler,"MainCull",CullPhaseMode::SinglePhase);
                }
            }

            pass_ok = pass_ok
                   && frame_pass_scheduler.AddGraphicsPass(name,
                                                           target,
                                                           frame_render_options,
                                                           SetupScheduledTarget,
                                                           RecordScheduledTarget,
                                                           &setup,
                                                           RecordInstanceGpuIndirectBeforeRendering,
                                                           context);

            if(pass_ok && !PassScope().IsShadowPass() && target->IsSwapchain())
            {
                if(auto cull_system = context->GetSystem<GPUCullSystem>())
                {
                    const AnsiString pass_name(name);
                    const HZBMode hzb_mode = cull_system->GetHZBMode();
                    if(hzb_mode==HZBMode::Single && pass_name=="ForwardPass")
                    {
                        pass_ok = cull_system->AddScheduledHZBReduction(
                            frame_pass_scheduler,
                            target->GetDepthTexture(),
                            "HZBSingleBuild",
                            HZBReductionPass::Single);
                    }
                    else if(hzb_mode==HZBMode::TwoPhase)
                    {
                        if(pass_name=="EarlyDepthPrepass")
                        {
                            pass_ok = cull_system->AddScheduledHZBReduction(
                                frame_pass_scheduler,
                                target->GetDepthTexture(),
                                "HZBearlyBuild",
                                HZBReductionPass::Early);
                        }
                        else if(pass_name=="LateDepthPrepass")
                        {
                            pass_ok = cull_system->AddScheduledHZBReduction(
                                frame_pass_scheduler,
                                target->GetDepthTexture(),
                                "HZBfinalBuild",
                                HZBReductionPass::Final);
                        }
                        else if(pass_name=="ForwardPass")
                        {
                            MLogErrorF(ECSRender,"[WorldRenderRunner] ULRE_HZB_MODE=two_phase requires EarlyDepthPrepass and LateDepthPrepass; refusing the unsplit ForwardPass");
                            pass_ok = false;
                        }
                    }
                }
            }

            pass_ok = pass_ok && frame_pass_scheduler.Execute(cmd);
            if(pass_ok)
                MergeSchedulerAdvisoryLeases();
        }
        if(!pass_ok || !render_core->CompleteScheduledRenderPass(&frame_render_options))
        {
            NoteManagedGraphicsRecordFailure("FramePassScheduler failed for scheduled pass");
            MLogErrorF(ECSRender,"[WorldRenderRunner] FramePassScheduler failed for pass '{}'",name);
            return false;
        }

        return true;
    }

    bool WorldRenderRunner::ExecuteScheduledMainFrame(
        const char *name,
        FramePassScheduler::GraphicsRecordFn record,
        void *user_data,
        const float deltaTime)
    {
        if(!context)
            return false;

        ::hgl::render::vulkan::IRenderTarget *target = context->Environment().GetRenderTarget();
        auto cull_system = context->GetSystem<GPUCullSystem>();

        // 冻结为固定 MRT 路径时，单 pass 主帧不是合法的降级形态：直接拒绝，
        // 由调用方显式走 ExecuteScheduledTestMRTPath（与 two_phase 拒绝未拆分
        // ForwardPass 的既有策略一致，见 doc/fixed-path-execution-sequence-inventory.md）。
        if(IsEffectiveTestMRTMode()
            && fixed_path_snapshot.status == FixedPathValidation::Ok)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] 本帧快照已冻结为固定 MRT 路径(frame_serial={})，拒绝单 pass 主帧 '{}'；固定序列请用 ExecuteScheduledTestMRTPath",
                      static_cast<unsigned long long>(fixed_path_snapshot.frame_serial),
                      name ? name : "");
            return false;
        }

        if(cull_system
            && cull_system->GetHZBMode()==HZBMode::TwoPhase
            && target && target->IsSwapchain()
            && !PassScope().IsShadowPass())
            return ExecuteScheduledTwoPhaseMainFrame(deltaTime);

        return ExecuteScheduledGraphicsPass(name,record,user_data);
    }

    bool WorldRenderRunner::ExecuteScheduledTwoPhaseMainFrame(const float deltaTime)
    {
        if(!context || !context->IsActive() || !render_core
            || PassScope().IsShadowPass())
            return false;

        ::hgl::render::vulkan::IRenderTarget *target = context->Environment().GetRenderTarget();
        ::hgl::render::vulkan::RenderCmdBuffer *cmd = current_render_cmd
                                    ? current_render_cmd
                                    : render_core->GetRenderCmd();
        auto cull_system = context->GetSystem<GPUCullSystem>();
        auto primitive_system = context->GetSystem<PrimitiveRenderSystem>();
        if(!target || !target->IsSwapchain() || !target->hasDepth()
            || !cmd || !cull_system || !primitive_system)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] Two-phase main frame requires a swapchain depth target, GPUCullSystem, and PrimitiveRenderSystem");
            return false;
        }

        if(target->GetColorCount()>0)
            cmd->SetClearColor(0,target->GetClearColor());

        ::hgl::render::vulkan::RenderPassOptions early_depth_options = frame_render_options;
        early_depth_options.bind_color = false;
        early_depth_options.load_color = false;
        early_depth_options.bind_depth = true;
        early_depth_options.load_depth = false;
        early_depth_options.depth_read_only = false;

        ::hgl::render::vulkan::RenderPassOptions late_depth_options = early_depth_options;
        late_depth_options.load_depth = true;

        ::hgl::render::vulkan::RenderPassOptions unified_options = frame_render_options;
        unified_options.bind_color = true;
        unified_options.load_color = false;
        unified_options.bind_depth = true;
        unified_options.load_depth = true;
        unified_options.depth_read_only = true;

        ::hgl::render::vulkan::RenderPassOptions transparent_options = frame_render_options;
        transparent_options.bind_color = true;
        transparent_options.load_color = true;
        transparent_options.bind_depth = true;
        transparent_options.load_depth = true;
        transparent_options.depth_read_only = false;

        ScheduledPrimitivePassSetup early_draw_setup{
            context, this, primitive_system.get(), deltaTime,
            CullOutputStream::MainEarly,
            PrimitiveBatchRenderMode::DepthPrepass, false};
        ScheduledPrimitivePassSetup late_draw_setup{
            context, this, primitive_system.get(), deltaTime,
            CullOutputStream::MainLate,
            PrimitiveBatchRenderMode::DepthPrepass, true};
        ScheduledPrimitivePassSetup unified_draw_setup{
            context, this, primitive_system.get(), deltaTime,
            CullOutputStream::MainEarly,
            PrimitiveBatchRenderMode::UnifiedOpaque, true};
        ScheduledPrimitivePassSetup transparent_draw_setup{
            context, this, primitive_system.get(), deltaTime,
            CullOutputStream::MainLate,
            PrimitiveBatchRenderMode::TransparentAndOverlay, true};
        ScheduledTargetSetup early_target_setup{
            target,early_depth_options,RecordScheduledPrimitivePass,&early_draw_setup};
        ScheduledTargetSetup late_target_setup{
            target,late_depth_options,RecordScheduledPrimitivePass,&late_draw_setup};
        ScheduledTargetSetup unified_target_setup{
            target,unified_options,RecordScheduledPrimitivePass,&unified_draw_setup};
        ScheduledTargetSetup transparent_target_setup{
            target,transparent_options,RecordScheduledPrimitivePass,&transparent_draw_setup};

        frame_pass_scheduler.ResetFrame();
        bool pass_ok =
            cull_system->AddScheduledCull(
                frame_pass_scheduler,"MainEarlyCull",CullPhaseMode::TwoPhaseEarly)
            && frame_pass_scheduler.AddGraphicsPass(
                "EarlyDepthPrepass",target,early_depth_options,
                SetupScheduledTarget,RecordScheduledTarget,&early_target_setup)
            && cull_system->AddScheduledHZBReduction(
                frame_pass_scheduler,target->GetDepthTexture(),"HZBearlyBuild",
                HZBReductionPass::Early)
            && cull_system->AddScheduledCull(
                frame_pass_scheduler,"MainLateCull",CullPhaseMode::TwoPhaseLate)
            && frame_pass_scheduler.AddGraphicsPass(
                "LateDepthPrepass",target,late_depth_options,
                SetupScheduledTarget,RecordScheduledTarget,&late_target_setup)
            && cull_system->AddScheduledHZBReduction(
                frame_pass_scheduler,target->GetDepthTexture(),"HZBFinalBuild",
                HZBReductionPass::Final)
            && frame_pass_scheduler.AddGraphicsPass(
                "UnifiedOpaquePass",target,unified_options,
                SetupScheduledTarget,RecordScheduledTarget,&unified_target_setup)
            && frame_pass_scheduler.AddGraphicsPass(
                "TransparentAndOverlayPass",target,transparent_options,
                SetupScheduledTarget,RecordScheduledTarget,&transparent_target_setup)
            && frame_pass_scheduler.Execute(cmd);

        if(pass_ok)
            MergeSchedulerAdvisoryLeases();

        if(!pass_ok
            || !render_core->CompleteScheduledRenderPass(&transparent_options))
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] FramePassScheduler failed for the two-phase main-frame sequence");
            return false;
        }

        frame_render_options = transparent_options;
        return true;
    }

    bool WorldRenderRunner::ExecuteScheduledTestMRTPath(const TestMRTStep *steps,
                                                        uint32_t step_count,
                                                        const float deltaTime)
    {
        test_mrt_executed_steps.Clear();
        // 步骤录制是调用方回调，时序上下文由回调自带；此处仅保留与两条主帧路径一致的签名。
        (void)deltaTime;

        if(!steps || step_count == 0u)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列拒绝执行：步骤数组为空");
            return false;
        }

        if(!context || !context->IsActive() || !render_core)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列拒绝执行：runner 未就绪");
            return false;
        }

        // 只信冻结快照：没有快照（未走帧边界）或快照校验未通过 ⇒ 零 GPU 命令。
        if(!fixed_path_snapshot.frozen)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列拒绝执行：{}",
                      FixedPathValidationName(FixedPathValidation::SnapshotNotFrozen));
            return false;
        }

        if(fixed_path_snapshot.status != FixedPathValidation::Ok)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列拒绝执行：本帧快照校验状态={}",
                      FixedPathValidationName(fixed_path_snapshot.status));
            return false;
        }

        // 快照只决定「哪些步骤执行、按什么角色顺序执行」；调用方数组顺序若违反
        // 生产者先于消费者的合同，规划直接失败（不静默重排，见 Test 7 的口径）。
        ValueArray<FixedPathStepDesc> descs;
        descs.Reserve(static_cast<int>(step_count));
        for(uint32_t i=0u;i<step_count;++i)
            descs.Add(steps[i].desc);

        if(PlanFixedPathSteps(fixed_path_snapshot,descs.GetData(),
                              static_cast<uint32_t>(descs.GetCount()),
                              test_mrt_executed_steps)!=FixedPathValidation::Ok)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列规划失败：step_count={}",
                      step_count);
            test_mrt_executed_steps.Clear();
            return false;
        }

        // C1：同步边只建立在「显式声明的真实资源使用」上 —— 生产者声明写、消费者声明读，
        // 且必须给出可解析的纹理/阶段/布局。缺少声明就意味着只能靠录制期的隐式副作用去猜，
        // 那是台账里 M-04/O-02 不允许的闭合方式。校验在任何 GPU 命令之前，失败即零执行。
        ValueArray<FixedPathStepDesc> executed_descs;
        ValueArray<const FixedPathStepUse *> executed_uses;
        ValueArray<uint32_t> executed_use_counts;
        executed_descs.Reserve(static_cast<uint32_t>(test_mrt_executed_steps.GetCount()));
        executed_uses.Reserve(static_cast<uint32_t>(test_mrt_executed_steps.GetCount()));
        executed_use_counts.Reserve(static_cast<uint32_t>(test_mrt_executed_steps.GetCount()));

        for(const uint32_t index:test_mrt_executed_steps)
        {
            const TestMRTStep &step = steps[index];
            executed_descs.Add(step.desc);
            executed_uses.Add(step.uses);
            executed_use_counts.Add(step.use_count);
        }

        const FixedPathValidation use_validation = ValidateFixedPathStepUses(
            executed_descs.GetData(),executed_uses.GetData(),executed_use_counts.GetData(),
            static_cast<uint32_t>(executed_descs.GetCount()));

        if(use_validation != FixedPathValidation::Ok)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 资源使用声明校验失败：{}",
                      FixedPathValidationName(use_validation));
            test_mrt_executed_steps.Clear();
            return false;
        }

        ::hgl::render::vulkan::IRenderTarget *frame_target = context->Environment().GetRenderTarget();
        ::hgl::render::vulkan::RenderCmdBuffer *cmd = current_render_cmd
                                    ? current_render_cmd
                                    : render_core->GetRenderCmd();
        if(!frame_target || !cmd)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列缺少目标或命令缓冲，拒绝执行");
            test_mrt_executed_steps.Clear();
            return false;
        }

        ValueArray<::hgl::render::vulkan::RenderPassOptions> options;
        ValueArray<ScheduledTargetSetup> setups;
        options.Reserve(static_cast<uint32_t>(test_mrt_executed_steps.GetCount()));
        setups.Reserve(static_cast<uint32_t>(test_mrt_executed_steps.GetCount()));

        for(const uint32_t index:test_mrt_executed_steps)
        {
            const TestMRTStep &step = steps[index];
            ::hgl::render::vulkan::IRenderTarget *target = step.target ? step.target : frame_target;
            if(!target || !step.record)
            {
                MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 步骤 '{}' 缺少目标或录制回调",
                          step.desc.name ? step.desc.name : "");
                test_mrt_executed_steps.Clear();
                return false;
            }

            options.Add(step.options ? *step.options : frame_render_options);
        }

        // 快照要求的附件集合必须真的存在（目标可能在帧内被重建过）。
        // 这里校验的是**帧默认目标**：步骤自带目标只受各自 pass 合同约束（批次 C 的边台账负责）。
        const FixedPathTargetFacts planned = BuildFixedPathTargetFacts();
        if(!planned.available ||
           planned.color_count < fixed_path_snapshot.options.color_attachment_count ||
           (fixed_path_snapshot.options.require_depth_attachment && !planned.has_depth))
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 目标附件与冻结快照不符，拒绝执行");
            test_mrt_executed_steps.Clear();
            return false;
        }

        for(uint32_t i=0u;i<static_cast<uint32_t>(test_mrt_executed_steps.GetCount());++i)
        {
            const TestMRTStep &step = steps[test_mrt_executed_steps[i]];
            ::hgl::render::vulkan::IRenderTarget *target = step.target ? step.target : frame_target;

            ScheduledTargetSetup setup;
            setup.target = target;
            setup.options = options[i];
            setup.record = step.record;
            setup.record_user_data = step.user_data;
            setup.uses = step.uses;
            setup.use_count = step.use_count;
            setup.name = step.desc.name;
            setups.Add(setup);
        }

        if(setups.GetCount()>0
            && setups[0].options.bind_color && setups[0].target->GetColorCount()>0)
            cmd->SetClearColor(0,setups[0].target->GetClearColor());

        frame_pass_scheduler.ResetFrame();
        bool pass_ok = true;
        {
            FrameProfileSpan pass_span(FrameProfileSlot::BeginRenderPass);
            for(uint32_t i=0u;i<static_cast<uint32_t>(setups.GetCount());++i)
            {
                const char *name = steps[test_mrt_executed_steps[i]].desc.name;
                pass_ok = pass_ok && frame_pass_scheduler.AddGraphicsPass(
                                name,
                                setups[i].target,
                                setups[i].options,
                                SetupScheduledTarget,
                                RecordScheduledTarget,
                                &setups[i]);
                if(!pass_ok)
                {
                    MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 步骤 '{}' 注册失败，整帧零提交",
                              steps[test_mrt_executed_steps[i]].desc.name ?
                          steps[test_mrt_executed_steps[i]].desc.name : "");
                    break;
                }
            }

            if(pass_ok)
            {
                pass_ok = frame_pass_scheduler.Execute(cmd);
                if(pass_ok)
                    MergeSchedulerAdvisoryLeases();
            }
        }

        const ::hgl::render::vulkan::RenderPassOptions &last_options = setups.GetCount()>0
                                                     ? setups[static_cast<uint32_t>(setups.GetCount())-1u].options
                                                     : frame_render_options;
        if(!pass_ok || !render_core->CompleteScheduledRenderPass(
                           setups.GetCount()>0 ? &last_options : nullptr))
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner] TestMRT 固定序列执行失败（frame_serial={}）",
                      static_cast<unsigned long long>(fixed_path_snapshot.frame_serial));
            return false;
        }

        frame_render_options = last_options;
        return true;
    }

    bool WorldRenderRunner::RenderTo(const TargetPassRequest &req)
    {
        if (!context || !context->IsActive())
            return false;

        PrepassTimingInit();
        const uint64_t probe_t0 = g_prepass_timing.enabled ? PrepassTimingNow() : 0;
        uint64_t probe_up_ns = 0;
        uint64_t probe_down_ns = 0;
        uint64_t probe_begin_ns = 0;
        uint64_t probe_draw_ns = 0;
        uint64_t probe_submit_ns = 0;

        ::hgl::render::vulkan::IRenderTarget *rt = req.target;
        if (!rt)
        {
            MLogErrorF(ECSRender,"[WorldRenderRunner::RenderTo] render target is null");
            return false;
        }

        ::hgl::render::vulkan::IRenderTarget *saved_target = context->Environment().GetRenderTarget();

        if (saved_target)
        {
            if (::hgl::render::vulkan::Semaphore *main_lane = saved_target->GetMainLane())
            {
                const uint64_t main_value = saved_target->GetMainLaneValue();

                if (main_value > 0)
                {
                    const ::hgl::render::vulkan::SemaphoreSubmit main_wait = ::hgl::render::vulkan::SemaphoreSubmit::Wait(main_lane, main_value);
                    SetSubmitWaits(&main_wait, 1);

                    if (ULRE_DEBUG_ON(VkSync))
                    {
                        static bool s_a1_wait_logged = false;
                        if (!s_a1_wait_logged)
                        {
                            s_a1_wait_logged = true;
                            MLogInfoF(ECSRender,"[A1] 离屏提交挂上主帧车道等待 v={}（prepass 覆写阴影前，在途主帧已读完）",
                                     static_cast<unsigned long long>(main_value));
                        }
                    }
                }
            }
        }

        const uint64_t probe_up_begin = (probe_t0 != 0) ? PrepassTimingNow() : 0;
        if (saved_target)
            saved_target->WaitFence();
        if (probe_up_begin != 0)
            probe_up_ns = PrepassTimingNow() - probe_up_begin;

        const hgl::Color4f saved_clear = rt->GetClearColor();
        if (!req.use_target_clear)
            rt->SetClearColor(req.clear);

        auto rts = context->GetSystem<RenderTargetSystem>();
        ::hgl::render::vulkan::IRenderTarget *rts_saved = rts ? rts->GetRenderTarget() : nullptr;
        if (rts)
            rts->SetRenderTarget(rt);

        context->Environment().SetRenderTarget(rt);

        auto camera_system = context->GetSystem<CameraSystem>();
        const bool use_camera_override = (req.camera != nullptr && camera_system);

        struct RenderToStateGuard
        {
            WorldRenderRunner* runner;
            ::hgl::render::vulkan::IRenderTarget* saved_target;
            ::hgl::render::vulkan::IRenderTarget* current_rt;
            const hgl::Color4f saved_clear;
            const uint32_t saved_frame_index;
            bool restore_clear;
            RenderTargetSystem* rts;
            ::hgl::render::vulkan::IRenderTarget* rts_saved;
            CameraSystem* cs;
            bool use_override;
            RenderPassScopeState saved_scope;

            ~RenderToStateGuard()
            {
                if (runner)
                {
                    runner->OnSwapchainTargetChanged(saved_target);
                    runner->SetFrameIndex(saved_frame_index);

                    if (restore_clear && current_rt)
                        current_rt->SetClearColor(saved_clear);

                    if (rts)
                        rts->SetRenderTarget(rts_saved ? rts_saved : saved_target);

                    if (use_override && cs)
                        cs->RestoreMainCamera();

                    runner->PassScope() = saved_scope;
                }
            }
        } state_guard{
            this,
            saved_target,
            rt,
            saved_clear,
            GetFrameIndex(),
            !req.use_target_clear,
            rts.get(),
            rts_saved,
            camera_system.get(),
            use_camera_override,
            pass_scope
        };

        if (use_camera_override)
        {
            camera_system->SetOverrideCamera(req.camera);
            camera_system->Update(req.delta_time);

            const bool camera_in_this_world = (req.camera->world_owner == nullptr)
                                           || (req.camera->world_owner == context);
            const uint32_t override_camera_slot = camera_in_this_world
                                                    ? context->RenderData().GetCameraSlot(req.camera)
                                                    : CameraInfoStorage::INVALID_SLOT;
            pass_scope.SetCameraSlot(CameraInfoStorage::IsValidSlot(override_camera_slot)
                                 ? override_camera_slot
                                 : CameraInfoStorage::kDefaultCameraSlot);
        }
        else
        {
            pass_scope.SetCameraSlot(CameraInfoStorage::kDefaultCameraSlot);
        }

        pass_scope.SetMobilityFilter(req.mobility_filter);

        const bool foreign_target =
            req.target && (req.target != saved_target);

        RenderPassRoute route = req.route;
        if (route == RenderPassRoute::Color)
        {
            route = req.is_shadow_pass
                ? RenderPassRoute::ShadowMap
                : (foreign_target ? RenderPassRoute::GenericShadow : RenderPassRoute::Color);
        }
        pass_scope.BeginRoute(route);
        if (observer_view_snapshot_.valid)
            pass_scope.SetObserverViewSnapshot(observer_view_snapshot_);
        const bool shadow_route = pass_scope.IsShadowPass();

        if (shadow_route)
        {
            if (req.shadow_owner.explicit_owner)
            {
                const ShadowObservationOwner &owner = req.shadow_owner;
                const bool matches_outer =
                    IsShadowObservationOwnerCompatible(observer_view_snapshot_, owner);
                if (matches_outer)
                    pass_scope.SetShadowObservationOwner(owner);
                else
                    MLogWarningF(ECSRender,
                                 "[WorldRenderRunner::RenderTo] shadow observation owner rejected (owner/epoch/view/cascade mismatch); consumer stays fail-closed");
            }
            if (req.shadow_reference_camera)
            {
                pass_scope.SetShadowOrigin(glm::vec3(req.shadow_reference_camera->position));

                const CameraComponent *reference = req.shadow_reference_camera;
                const CameraInfoStorage *camera_rows = context->RenderData().CameraRows();
                const uint32_t slot = camera_rows ? camera_rows->FindSlot(reference)
                                                  : CameraInfoStorage::INVALID_SLOT;
                const bool same_world = reference->world_owner == nullptr
                                     || reference->world_owner == static_cast<const void *>(context);
                if (same_world && CameraInfoStorage::IsValidSlot(slot)
                 && camera_rows->GetSlotOwner(slot) == reference
                 && camera_rows->GetCameraRow(slot, frame_index) != nullptr)
                {
                    pass_scope.SetReferenceCameraSlot(slot);
                }
                else
                {
                    MLogWarningF(ECSRender,"[WorldRenderRunner::RenderTo] shadow reference camera is not a valid row in this world; reference transforms will be skipped");
                }
            }
            else
            {
                const ::hgl::graph::CameraInfo *cam = context->GetActiveCameraInfo();
                if (cam)
                    pass_scope.SetShadowOrigin(glm::vec3(cam->pos.x, cam->pos.y, cam->pos.z));
            }
        }

        ::hgl::render::vulkan::RenderPassOptions pass_options;
        pass_options.load_depth = req.load_depth;
        pass_options.load_color = req.load_color;
        pass_options.use_scissor = req.use_scissor;
        pass_options.scissor = req.scissor;
        pass_options.clear_scissor_depth = req.clear_scissor_depth;
        pass_options.clear_scissor_color = req.clear_scissor_color;
        pass_options.clear_depth_value = 0.0f;
        pass_options.cull_mode = static_cast<int>(req.cull_mode);
        pass_options.pass_name = req.pass_name;
        if (req.load_color)
        {
            if (auto *color_tex = rt->GetColorTexture(0))
                pass_options.color_old_layout = color_tex->GetImageLayout();
        }
        if (req.load_depth)
        {
            if (auto *depth_tex = rt->GetDepthTexture())
                pass_options.depth_old_layout = depth_tex->GetImageLayout();
        }

        const ::hgl::render::vulkan::RenderPassOptions *p_options =
            (req.load_depth || req.load_color || req.use_scissor
             || req.clear_scissor_depth || req.clear_scissor_color
             || req.cull_mode != CullMode::Inherit || req.pass_name) ? &pass_options : nullptr;

        bool ok = false;

        const uint64_t probe_begin_start = (probe_t0 != 0) ? PrepassTimingNow() : 0;

        if (BeginManagedRenderFrame(req.delta_time, false, p_options))
        {
            if (probe_begin_start != 0)
                probe_begin_ns = PrepassTimingNow() - probe_begin_start;

            auto *current_target = context->Environment().GetRenderTarget();

            // 离屏目标的提交上下文由目标自身管理；帧序号是世界提交序号，不是 RT 槽号。
            if (auto cs = context->GetSystem<CameraSystem>())
                cs->PublishCamera(req.camera, frame_index);

            // rh6-shadow：阴影 pass 的写入端附件用途登记。命令缓冲刚 Begin（全新 use_set），
            // 此处把本 pass 要写的颜色/深度附件记成 Write，使阴影深度图在用途账上也被保活；
            // 此前它只有事务引用、用途集合恒空。登记失败必须**放弃本 pass 的绘制**：
            // 证据缺口不能靠"只告警"补上（契约 §12.6）。
            bool shadow_uses_ok = true;

            if (shadow_route)
            {
                uint32_t shadow_use_refused = 0;
                const ::hgl::render::vulkan::FrameDiag shadow_use_diag =
                    RecordShadowTargetUses(render_core->GetRenderCmd(), current_target, &shadow_use_refused);

                if (!shadow_use_diag.Ok())
                {
                    shadow_uses_ok = false;

                    if (!shadow_use_refused_logged_)
                    {
                        shadow_use_refused_logged_ = true;
                        MLogWarningF(ECSRender,"[WorldRenderRunner::RenderTo] 阴影附件用途登记被拒 {} 条：status={} reason={}（放弃本 pass 绘制，避免无账命令）",
                                    shadow_use_refused,
                                    ::hgl::render::vulkan::FrameSubmitStatusName(shadow_use_diag.status), shadow_use_diag.reason);
                    }
                }
            }

            const uint64_t probe_draw_start = (probe_t0 != 0) ? PrepassTimingNow() : 0;

            bool draw_ok = false;
            if (shadow_uses_ok)
                draw_ok = RenderDrawOnly(render_core->GetRenderCmd(), req.delta_time);
            else
                NoteManagedGraphicsRecordFailure("shadow attachment uses refused");

            if (probe_draw_start != 0)
                probe_draw_ns = PrepassTimingNow() - probe_draw_start;

            const uint64_t probe_submit_start = (probe_t0 != 0) ? PrepassTimingNow() : 0;
            const bool frame_ok = EndManagedRenderFrame(req.delta_time);
            ok = draw_ok && frame_ok;
            if (probe_submit_start != 0)
                probe_submit_ns = PrepassTimingNow() - probe_submit_start;
        }

        pass_scope.SetMobilityFilter(-1);
        pass_scope.ClearShadow();

        const uint64_t probe_down_begin = (probe_t0 != 0) ? PrepassTimingNow() : 0;
        if (ok && req.wait_for_fence)
            rt->WaitFence();
        PublishGpuProfileFrames();
        if (probe_down_begin != 0)
            probe_down_ns = PrepassTimingNow() - probe_down_begin;

        if (ok && foreign_target)
            AddFrameLaneWait(rt->GetLane(), rt->GetLaneValue());

        if (foreign_target)
            SetSubmitWaitsFromFrameLanes();
        else
            ClearFrameLaneWaits();

        if (probe_t0 != 0)
        {
            g_prepass_timing.calls       += 1;
            g_prepass_timing.t_total_ns  += PrepassTimingNow() - probe_t0;
            g_prepass_timing.t_up_ns     += probe_up_ns;
            g_prepass_timing.t_down_ns   += probe_down_ns;
            g_prepass_timing.t_begin_ns  += probe_begin_ns;
            g_prepass_timing.t_draw_ns   += probe_draw_ns;
            g_prepass_timing.t_submit_ns += probe_submit_ns;
        }

        return ok;
    }

    bool WorldRenderRunner::RenderTo(::hgl::render::vulkan::IRenderTarget *rt, const hgl::Color4f &clear, float deltaTime, CullMode cull_mode)
    {
        TargetPassRequest req;
        req.target           = rt;
        req.clear            = clear;
        req.use_target_clear = false;
        req.delta_time       = deltaTime;
        req.cull_mode        = cull_mode;
        return RenderTo(req);
    }

    void WorldRenderRunner::OnResize(const VkExtent2D &extent)
    {
        if (!context || !context->IsActive())
            return;

        frame_pass_scheduler.ClearTrackedResources();
        MLogInfoF(ECSRender,"[WorldRenderRunner] OnResize: {} {}x{}", context->GetName().c_str(), extent.width, extent.height);

        main_frame_topology.MarkTopology(TopologyChange::PassAndTarget);
        main_frame_topology.InvalidateSnapshot();

        auto *target = context->Environment().GetRenderTarget();
        if (target)
            target->OnResize(extent);

        auto cull_system = context->GetSystem<GPUCullSystem>();
        if (cull_system)
            cull_system->OnResize(extent);

        auto render_target_system = context->GetSystem<RenderTargetSystem>();
        if (render_target_system)
        {
            render_target_system->SetRenderTarget(target);
        }
        else
        {
            auto camera_system = context->GetSystem<CameraSystem>();
            if (camera_system && target)
                camera_system->SetViewportInfo(target->GetViewportInfo());
        }

        auto camera_system = context->GetSystem<CameraSystem>();
        if (camera_system)
        {
            camera_system->MarkAllCameraMatricesDirty();
            camera_system->ForceRefreshSelectedCamera();
        }
    }

    void WorldRenderRunner::InvalidateCullHistory()
    {
        if(auto cull_system = context ? context->GetSystem<GPUCullSystem>() : nullptr)
            cull_system->InvalidateHistory();
    }

    void WorldRenderRunner::RenderPreBeginFrame(float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        RunRenderPhaseUpdates(ExecutionPhase::RenderPreBeginFrame, deltaTime);
    }

    void WorldRenderRunner::RenderSwapchainNextImage(float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        RunRenderPhaseUpdates(ExecutionPhase::RenderSwapchainNextImage, deltaTime);
    }

    bool WorldRenderRunner::AcquireSwapchainImage(float deltaTime)
    {
        if (!context || !context->IsActive())
            return false;

        if (!RecreateSwapchainIfNeeded())
        {
            if (auto *target = context->Environment().GetRenderTarget())
            {
                auto *swapchain_rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget *>(target);
                if (swapchain_rt && swapchain_rt->NeedsResize())
                    return false;
            }
        }

        bool swapchain_ok = true;
        bool swapchain_system_present = false;

        RenderSwapchainNextImage(deltaTime);

        if (auto swapchain_system = context->GetSystem<SwapchainNextImageSystem>())
        {
            swapchain_system_present = true;
            swapchain_ok = swapchain_system->WasSuccessful();
        }

        if (!swapchain_system_present)
        {
            if (auto* target = context->Environment().GetRenderTarget())
            {
                if (auto swapchain_rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget*>(target))
                    swapchain_ok = swapchain_rt->NextFrame();
            }
        }

        if (!swapchain_ok)
            RecreateSwapchainIfNeeded();

        return swapchain_ok;
    }

    void WorldRenderRunner::SyncRenderTargetViewportToExtent()
    {
        if (!context || !context->IsActive())
            return;

        auto *target = context->Environment().GetRenderTarget();
        if (!target)
            return;

        const VkExtent2D &ext = target->GetExtent();
        const auto *vp_info = target->GetViewportInfo();

        if (vp_info && (vp_info->GetViewport().x != ext.width || vp_info->GetViewport().y != ext.height))
            target->OnResize(ext);
    }

    void WorldRenderRunner::RenderBufferCommit(float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        RunRenderPhaseUpdates(ExecutionPhase::RenderBufferCommit, deltaTime);
    }

    void WorldRenderRunner::RenderBufferUpload(float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        RunRenderPhaseUpdates(ExecutionPhase::RenderBufferUpload, deltaTime);
    }

    void WorldRenderRunner::RenderFrameSync(float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        RunRenderPhaseUpdates(ExecutionPhase::RenderFrameSync, deltaTime);
    }

    void WorldRenderRunner::PrepareRenderPassSetup(uint32_t frameIndex, float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        // 单版本世界数据：CPU 即将重写静态共享表/L2W/相机地址，必须先证明此前提交
        // 不再读取这些 GPU 数据。设备静默经 tracker 记账（可审计），不使用全局帧槽。
        if (auto *device = context->Environment().GetGPUDevice())
        {
            const uint64_t wait_begin = PrepassTimingNow();
            const VkResult idle = ::hgl::render::vulkan::RunRawQueueOp(
                device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                [device]() { return device->WaitIdleResult(); });
            prepare_wait_idle_calls_ += 1u;
            prepare_wait_idle_ns_ += PrepassTimingNow() - wait_begin;
            if (idle != VK_SUCCESS)
            {
                MLogErrorF(ECSRender,"[WorldRenderRunner] PrepareRenderPassSetup WaitIdle 失败 result={}",
                          static_cast<int>(idle));
                return;
            }
        }

        (void)frameIndex;
        SetFrameIndex(GetFrameIndex() + 1u);
        render_frame_cache.BeginFrame();
        hgl::logger::SetLogFrameSerial(render_frame_cache.frame_serial);

        if (auto transform_system = context->GetSystem<TransformSystem>())
        {
            FrameProfileSpan transform_span(FrameProfileSlot::TransformSubmit);
            transform_system->SubmitTransformUpdates();
        }

        if (auto cs = context->GetSystem<CameraSystem>())
        {
            FrameProfileSpan camera_span(FrameProfileSlot::CameraPublish);
            cs->PublishCameraRows(frameIndex);
        }

        {
            FrameProfileSpan collect_span(FrameProfileSlot::CollectPhase);
            RunRenderPhaseUpdates(ExecutionPhase::RenderCollect, deltaTime);
        }

        {
            FrameProfileSpan sync_span(FrameProfileSlot::SyncWorldAddresses);
            context->SyncGPUResourceAddresses();
        }

        {
            FrameProfileSpan batch_span(FrameProfileSlot::BatchPhase);
            RunRenderPhaseUpdates(ExecutionPhase::RenderBatch, deltaTime);
        }

        {
            FrameProfileSpan commit_span(FrameProfileSlot::BufferCommit);
            RenderBufferCommit(deltaTime);
        }

        {
            FrameProfileSpan upload_span(FrameProfileSlot::BufferUpload);
            RenderBufferUpload(deltaTime);
        }

        {
            FrameProfileSpan framesync_span(FrameProfileSlot::FrameSync);
            RenderFrameSync(deltaTime);
        }
    }

    void WorldRenderRunner::RenderSubmit(float deltaTime)
    {
        if (!context || !context->IsActive())
            return;

        RunRenderPhaseUpdates(ExecutionPhase::RenderSubmit, deltaTime);
    }

    void WorldRenderRunner::PumpRetirementAfterSubmit()
    {
        if (!context)
            return;

        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        if (!graphics)
            return;

        auto *geometry_registry = graphics->GetGeometryAssetRegistry();
        auto *row_registry      = graphics->GetGlobalSSBOBufferRegistry();

        // ① 时钟绑定（幂等）：render_target 可能在 resize 后重建 ⇒ 每帧重设，代价是一次指针赋值。
        //    绑定动作本身不解引用该队列。
        //    ⚠ 绑定队列**不**构成 GPU 静默证明，所以这里不解除全局卸载门禁；
        //    注册表在门禁未解除时也不会读水位（见 GeometryAssetRegistry::IsBoundedRetireEvidenceActive）。
        //    S3（rh7-open-geometry-gate）走的是另一条通道：不可变提交 token + 完成证明，
        //    由下面的 oracle 逐条查询，与这条 legacy 水位线互不相干。
        ::hgl::render::vulkan::IRenderTarget *target = context->Environment().GetRenderTarget();
        ::hgl::render::vulkan::Queue    *queue  = target ? target->GetQueue() : nullptr;

        // 纹理本体与 bindless 槽的退休时钟（rh7-texture-bindless-clock-migration）：
        // 与 geometry 取**同一个** Queue，保证阈值与水位同域（R3-G）。
        // 放在注册表早退之前 —— 纹理回收不依赖 geometry / row 注册表是否存在。
        BindRetirementClockQueue(target);
        if (auto *texture_manager = graphics->GetTextureManager())
            texture_manager->SetRetireClockQueue(queue);

        // L3-3b：共享顶点池的子范围复用也以同一个队列水位线为证据 ——
        // 几何销毁时挂起的子范围，只有覆盖它的提交被证明完成后才会交回 allocator。
        if (auto *geometry_manager = graphics->GetGeometryManager())
        {
            geometry_manager->SetRetireClockQueue(queue);
            geometry_manager->PumpRetiredRanges();
        }

        // 凭据退休派发 + 资产侧泵（rh7-production-retire-wiring）。
        // 凭据只取**真实提交成功瞬间保存**的 token：上一帧的 token 覆盖不了「本帧
        // 已录制未提交」的命令，所以本函数只能在提交完成之后的帧边界调用。
        // 放在注册表早退之前 —— 资产退休不依赖 geometry / row 注册表是否存在。
        if (target && target->HasValidQueueSubmission())
            graphics->DispatchCredentialRetires(target->GetLastQueueSubmission());

        graphics->PumpAssetRetirement();

        if (!geometry_registry || !row_registry)
            return;

        geometry_registry->SetRetireClockQueue(queue);

        // ② 推进退休阶段。记录预算把突发摊到多帧；到上限计数进 budget 桶，
        //    所以「在分摊」与「卡住」在关闭报告里能分辨。
        //    S3：带凭据的记录由 oracle 逐条查完成证明后放行；没有凭据的记录仍保持 pin，
        //    由 DeviceOwner 关闭序列在证明静默的点上排空（leak_and_report 口径）。
        //    oracle 必须栈上短生命周期 —— 它只存来源裸指针，队列随 RT 重建即失效。
        //    只登记 RT 的图形队列：几何记录的行资源全部由该队列上的绘制命令消费。
        constexpr int kRecordBudgetPerFrame = 64;
        ::hgl::render::vulkan::MultiQueueCompletionOracle geometry_oracle;
        if (queue)
            geometry_oracle.Add(queue);
        geometry_registry->PumpGeometryRetirement(kRecordBudgetPerFrame, &geometry_oracle);

        // ③（原 R5-d1 运行期有界回收）已移除：`CollectRetiredRowPools(提交水印, 行预算)`
        //    会在没有完成凭据的情况下清零并复用行号 —— 提交计数覆盖不了「已录制未提交」的命令，
        //    而且每个 Queue wrapper 一套序号，水印与阈值可能不同域。
        //    到期行改由关闭静默点的 CollectRetiredRowPools(UINT64_MAX) 统一回收；
        //    S3 交出「不可变提交 token + 完成证明租约」后再按证据接回运行期回收。
    }

    bool WorldRenderRunner::SubmitFrameToRenderTarget(float deltaTime,
                                                      ::hgl::render::vulkan::SyncSubmitStatus *queue_submit)
    {
        if (queue_submit)
            *queue_submit = ::hgl::render::vulkan::SyncSubmitStatus::Unknown;

        if (!context || !context->IsActive())
            return false;

        bool submit_ok = false;
        bool submit_system_present = false;
        ::hgl::render::vulkan::SyncSubmitStatus queue_status = ::hgl::render::vulkan::SyncSubmitStatus::Unknown;

        RenderSubmit(deltaTime);

        if (auto submit_system = context->GetSystem<SwapchainSubmitSystem>())
        {
            submit_system_present = true;
            submit_ok = submit_system->WasSuccessful();
            queue_status = submit_system->LastQueueSubmit();
        }

        if (!submit_system_present)
        {
            if (auto* target = context->Environment().GetRenderTarget())
            {
                submit_ok = target->Submit();
                queue_status = target->LastQueueSubmitStatus();
            }
        }

        if (queue_submit)
            *queue_submit = queue_status;

        if(!PassScope().IsShadowPass())
        {
            if(auto cull_system = context->GetSystem<GPUCullSystem>())
            {
                // R1-G：历史相位按真实队列提交三态收敛 —— Submitted 提交；
                // NotSubmitted 撤销本录制；Failed/Unknown 冻结不猜、不回退。
                const bool history_commit_ok =
                    cull_system->CommitPartHistoryFrameStatus(queue_status);
                if(queue_status == ::hgl::render::vulkan::SyncSubmitStatus::Submitted && !history_commit_ok)
                    MLogErrorF(ECSRender,"[WorldRenderRunner] Failed to commit part-history buffers");
            }
        }

        const bool recreated = RecreateSwapchainIfNeeded();
        return submit_ok || recreated;
    }

    bool WorldRenderRunner::RecreateSwapchainIfNeeded()
    {
        if (!context)
            return false;

        auto *target = context->Environment().GetRenderTarget();
        auto *swapchain_rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget *>(target);
        if (!swapchain_rt || !swapchain_rt->NeedsResize() || !context->Environment().GetGraphicsContext())
            return false;

        auto *module_manager = context->Environment().GetGraphicsContext()->GetModuleManager();
        auto *swapchain_module = module_manager ? module_manager->Get<scene::SwapchainModule>() : nullptr;
        if (!swapchain_module)
            return false;

        VkExtent2D current_extent = swapchain_rt->GetExtent();
        swapchain_module->OnResize(current_extent);
        auto *new_target = swapchain_module->GetRenderTarget();
        context->Environment().SetRenderTarget(new_target);
        if (new_target)
        {
            OnResize(new_target->GetExtent());
        }
        return new_target != nullptr;
    }

    void WorldRenderRunner::RunRenderPhaseUpdates(ExecutionPhase phase, float deltaTime)
    {
        if (!context)
            return;

        auto &registry = context->GetSystemRegistry();
        registry.SortDomain(kRenderSystemDomain);

        for (auto& entry : registry.DomainOrder(kRenderSystemDomain))
        {
            if (!entry.system)
                continue;

            if (entry.phase != static_cast<int>(phase))
                continue;

            RunSystemUpdate(entry.system.get(), deltaTime);
        }
    }

    void WorldRenderRunner::RunRenderPhaseUpdates(ExecutionPhase minPhase, ExecutionPhase maxPhase, float deltaTime)
    {
        if (!context)
            return;

        auto &registry = context->GetSystemRegistry();
        registry.SortDomain(kRenderSystemDomain);

        const int min_phase = static_cast<int>(minPhase);
        const int max_phase = static_cast<int>(maxPhase);

        for (auto& entry : registry.DomainOrder(kRenderSystemDomain))
        {
            if (!entry.system)
                continue;

            if (entry.phase < min_phase || entry.phase > max_phase)
                continue;

            RunSystemUpdate(entry.system.get(), deltaTime);
        }
    }

    void WorldRenderRunner::RunSystemUpdate(System *system, float deltaTime)
    {
        if (!system || !system->IsEnabled())
            return;

        if (FrameProfiler::IsEnabled())
        {
            const uint64_t t0 = GetUptimeUs();
            {
                profile::RenderProfileScope profile_scope(&profile_runtime,
                    profile::RenderProfileMetric::SystemUpdate,
                    profile_runtime.MakeContext(reinterpret_cast<uint64_t>(system), 0, 0, 0,
                                                reinterpret_cast<uint64_t>(system)));
                system->Update(deltaTime);
            }

            AnsiString name = system->GetName();
            if (name.IsEmpty())
                name = AnsiString(typeid(*system).name());

            SystemProfiler::Add(name, system->GetRenderElementType(),
                                static_cast<uint32_t>(system->GetSchedule().order),
                                GetUptimeUs() - t0);
        }
        else
        {
            profile::RenderProfileScope profile_scope(&profile_runtime,
                profile::RenderProfileMetric::SystemUpdate,
                profile_runtime.MakeContext(reinterpret_cast<uint64_t>(system), 0, 0, 0,
                                            reinterpret_cast<uint64_t>(system)));
            system->Update(deltaTime);
        }
    }

    void WorldRenderRunner::RunRenderSystemsInRange(
        const ExecutionPhase minPhase,
        const ExecutionPhase maxPhase,
        const float deltaTime,
        System *override_system,
        const RenderSystemOverrideFn override_fn,
        void *override_user_data)
    {
        if (!context)
            return;

        auto &registry = context->GetSystemRegistry();
        registry.SortDomain(kRenderSystemDomain);

        auto *device = context->Environment().GetGPUDevice();
        if (device)
            device->SetDrawPhaseActive(true);

        const int min_phase = static_cast<int>(minPhase);
        const int max_phase = static_cast<int>(maxPhase);

        for (auto& entry : registry.DomainOrder(kRenderSystemDomain))
        {
            if (!entry.system || !entry.system->IsEnabled())
                continue;

            if (entry.phase < min_phase || entry.phase > max_phase)
                continue;

            if (FrameProfiler::IsEnabled())
            {
                const uint64_t t0 = GetUptimeUs();
                {
                    profile::RenderProfileScope profile_scope(&profile_runtime,
                        profile::RenderProfileMetric::SystemRender,
                        profile_runtime.MakeContext(reinterpret_cast<uint64_t>(entry.system.get()),
                                                    0, 0, 0, reinterpret_cast<uint64_t>(entry.system.get())));
                    if(entry.system.get()==override_system && override_fn)
                        override_fn(entry.system.get(),current_render_cmd,deltaTime,override_user_data);
                    else
                        InvokeVulkanRenderCommand(entry.system.get(), current_render_cmd, deltaTime);
                }

                AnsiString name = entry.system->GetName();
                if (name.IsEmpty())
                    name = AnsiString(typeid(*entry.system).name());

                SystemProfiler::Add(name, entry.system->GetRenderElementType(),
                                    static_cast<uint32_t>(entry.phase),
                                    GetUptimeUs() - t0);
            }
            else
            {
                profile::RenderProfileScope profile_scope(&profile_runtime,
                    profile::RenderProfileMetric::SystemRender,
                    profile_runtime.MakeContext(reinterpret_cast<uint64_t>(entry.system.get()),
                                                0, 0, 0, reinterpret_cast<uint64_t>(entry.system.get())));
                if(entry.system.get()==override_system && override_fn)
                    override_fn(entry.system.get(),current_render_cmd,deltaTime,override_user_data);
                else
                    InvokeVulkanRenderCommand(entry.system.get(), current_render_cmd, deltaTime);
            }

            if(HasManagedGraphicsRecordFailure())
                break;
        }

        if (device)
            device->SetDrawPhaseActive(false);
    }
} // namespace hgl::ecs
