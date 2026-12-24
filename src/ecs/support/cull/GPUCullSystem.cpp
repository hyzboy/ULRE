#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/ecs/support/cull/CullDiagnosticController.h>
#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>
#endif
#include <hgl/ecs/support/cull/HZBProductionEvidenceBaseline.generated.h>
#include <hgl/ecs/support/cull/HZBDiagnosticOracle.h>
#include <hgl/ecs/support/cull/CullComputeUse.h>
#include <hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include <hgl/ecs/support/render/FramePassScheduler.h>
#include <hgl/ecs/support/storage/CameraInfoStorage.h>
#include <hgl/ecs/support/storage/PerfTimer.h>
#include <hgl/ecs/core/render/MaterialBatch.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <hgl/ecs/core/entity/EntityGPU.h>
#include <hgl/ecs/support/storage/EntityGPUTable.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include<hgl/scene/impostor/ImpostorDirectionState.h>
#include <hgl/scene/impostor/ImpostorFeedbackLedger.h>
#include <hgl/scene/ssbo/MeshletWorkItem.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/scene/geo/ClusterReferenceCut.h>
#include <hgl/type/MemoryUtil.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/mtl/MeshShaderLimits.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/buffer/BufferPolicy.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/render/vulkan/VKBufferReadback.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>   // 提交凭据：Submit 输出参数需完整类型
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#if ULRE_ENABLE_PROFILING
#include <hgl/render/vulkan/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/DebugCaptureQueue.h>
#include <hgl/render/vulkan/DebugSnapshotQueue.h>
#include <hgl/render/vulkan/DebugSnapshotGPU.h>
#endif
#if ULRE_ENABLE_DEBUG_VIEW
#include <hgl/render/vulkan/DebugViewState.h>
#endif
#include <hgl/render/contracts/DebugViewMode.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/Smart.h>
#include <hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
// 生成器开关（`#if ULRE_ENABLE_SHADER_PROGRAM_BUILD`）的唯一定义处：ON 时头内默认 1，
// OFF 时 CMake 全局下发 0。必须显式包含，不能靠间接包含。
#include <hgl/common/RenderOptions.h>
#include <hgl/time/Time.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace
    {
        template<typename BufferT>
        bool ReleaseManagedBuffer(scene::BufferManager *manager,
                                  BufferT *&buffer,
                                  BufferHandle &handle,
                                  const char *name)
        {
            if (!buffer && !handle.IsValid())
                return true;

            if (!manager || !buffer || !handle.IsValid())
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] {} retirement unavailable; buffer identity retained", name);
                return false;
            }

            const scene::BufferReleaseStatus status = manager->ReleaseByHandle(buffer->GetHandle(), buffer->GetBufferKind(), "gpu-cull");
            if (status == scene::BufferReleaseStatus::Failed)
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] {} retirement rejected; buffer identity retained", name);
                return false;
            }

            buffer = nullptr;
            handle = BufferHandle();
            return true;
        }

        // Push constants 结构（必须与 GLSL 侧 entity_gpu_cull.glsl 的
        // layout(push_constant) **逐字段同序同型**：u64 全部前置（8B 对齐自然成链），
        // u32 收尾。布局漂移 = shader 读错字段 = 静默剔错，门抓不到（push constant
        // 不经描述符 schema）。
        struct CullPushConstants
        {
            uint64_t addr_world_addresses;
            uint64_t addr_global_addresses;
            uint64_t visible_indices_addr;
            uint64_t indirect_commands_addr;
            uint64_t l2w_out_addr;
            uint64_t cmds_out_addr;
            uint64_t mtl_out_addr;
            uint64_t draw_count_addr;
            uint64_t batch_tag_addr;      // T3i：批标签数组（当前帧槽；0xFFFFFFFF = 无批）
            uint64_t batch_info_addr;     // T3i：批分区表（{row_base, capacity} × batch_count）
            uint64_t batch_counter_addr;  // T3i：每批计数（末位 = overflow 计数）
            uint64_t bone_offset_out_addr; // Phase 3：实例骨骼调色板偏移输出（u32×4B/行）
            uint32_t entity_count;
            uint32_t max_visible_count;
            uint32_t camera_row;          // ECSContext::GetActiveCameraRow()
            uint32_t batch_count;         // T3i：本帧主帧批数（0 = 无接管批）
            uint32_t batch_block_stride;  // T4c2：批行/计数每 pass 块的行数（= kBatchBlockStride）
            uint32_t batch_count_shadow;  // 本帧阴影批数（0 = 无阴影接管批）
            /// Low 8 bits = CullPhaseMode; bits 8..15 = process-unique 8-bit
            /// card-shadow world domain. Packed to preserve the 128-byte
            /// Vulkan guaranteed push-constant ceiling.
            uint32_t cull_phase_mode;
            uint32_t active_output_stream;
        };

        // 12×u64(96) + 8×u32(32) = 128; exactly at Vulkan's guaranteed minimum.
        static_assert(sizeof(CullPushConstants) <= 128, "CullPushConstants exceeds Vulkan's minimum limit");
        static_assert(offsetof(CullPushConstants, batch_tag_addr) == 64, "T3i pc 段偏移");
        static_assert(offsetof(CullPushConstants, bone_offset_out_addr) == 88, "Phase 3 pc 段偏移");
        static_assert(offsetof(CullPushConstants, batch_count) == 108, "T3i pc 段偏移");
        static_assert(offsetof(CullPushConstants, batch_block_stride) == 112, "T4c2 pc 段偏移");
        static_assert(offsetof(CullPushConstants, batch_count_shadow) == 116, "shadow batch count pc offset");
        static_assert(offsetof(CullPushConstants, cull_phase_mode) == 120, "cull phase pc 段偏移");
        static_assert(offsetof(CullPushConstants, active_output_stream) == 124, "output stream pc 段偏移");

    }

    GPUCullSystem::GPUCullSystem()
        : System("GPUCullSystem")
    {
        // 默认模式由**实测证据**决定：五项齐 ⇒ TwoPhase，否则 Single。
        // 配置来源：[cull] mode / hzb；历史环境变量 ULRE_HZB_MODE / ULRE_HZB_CULL 仍优先。
        const bool evidence_default_two_phase =
            IsTwoPhaseDefaultAllowed(hgl::ecs::generated::kMeasuredEvidence);
        hzb_mode_ = evidence_default_two_phase ? HZBMode::TwoPhase : HZBMode::Single;

        const AnsiString env_mode = hgl::debug::ConfigString("cull","mode","ULRE_HZB_MODE","");
        const AnsiString env_hzb = hgl::debug::ConfigString("cull","hzb","ULRE_HZB_CULL","");
        if(!env_mode.IsEmpty())
        {
            const AnsiString &mode = env_mode;
            if(mode == "off")
                hzb_mode_ = HZBMode::Off;
            else if(mode == "single")
                hzb_mode_ = HZBMode::Single;
            else if(mode == "two_phase")
                hzb_mode_ = HZBMode::TwoPhase;
            else
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] Invalid cull mode='{}' (expected off|single|two_phase)",
                          mode.c_str());
                hzb_mode_config_valid_ = false;
            }
        }
        else if(!env_hzb.IsEmpty())
        {
            hzb_mode_ = atoi(env_hzb.c_str()) != 0 ? HZBMode::Single : HZBMode::Off;
        }

        // 故障注入（验收台架 D1-D4）：非法名称必须 fail-fast，
        // 否则拼写错误会静默退化成"无故障"，让误剔除检测假绿。
#if ULRE_ENABLE_DEBUG_BRIDGE
        const AnsiString env_fault = hgl::debug::ConfigString("cull","fault","ULRE_CULL_FAULT","");
        if (!env_fault.IsEmpty())
        {
            if (!CullDiagnosticComparator::ParseFaultList(env_fault, cull_fault_env_mask_))
            {
                cull_fault_env_mask_ = 0u;
                cull_fault_config_valid_ = false;
                MLogErrorF(ECSCull,"[GPUCullSystem] Invalid cull fault='{}' (expected wrong_z_comparison|shrink_bounds|reverse_cone|force_hzb_miss|force_mip0|wrong_identity|wrong_world_transform|none)",
                          env_fault.c_str());
            }
            else
            {
                MLogInfoF(ECSCull,"[GPUCullSystem] cull fault='{}' -> mask=0x{:X}",
                         env_fault.c_str(), cull_fault_env_mask_);
            }
        }
#endif

        // Shadow cull consumes the current pass layout after RenderBatch and remains in
        // RenderFrameSync; MainEarly is recorded later by FramePassScheduler with its draw.
        SetExecutionPhase(ExecutionPhase::RenderFrameSync);
    }

    void GPUCullSystem::Shutdown()
    {
        if (!buffer_manager_ && context_)
        {
            if (auto *graphics = context_->Environment().GetGraphicsContext())
                buffer_manager_ = graphics->GetBufferManager();
        }

        // 幂等：只有 Released/Accepted 才清本地身份；Failed 保留句柄供显式重试，
        // 并阻止重初始化覆盖。析构若已留下失败项，不再访问可能已关闭的管理器。
        //
        // compute_pipeline_ 的所有权（rh4-compute-pipeline）：由 ShaderProgramManager 拥有，
        // 创建时即发放代际身份。本系统只断引用，**不得** delete —— 否则管理器在
        // Release() 里会二次销毁。需要提前释放时调 ReleaseComputePipeline(指针)（借用中会被拒绝）。
        // 旧注释写的「必须由这里 delete」与 ClusterCutProbe / ClusterWorkItemGen 的
        // 「归 ShaderProgramManager 所有」互相矛盾，正是两条约定并存导致的泄漏/双重释放风险。
        const bool had_pipeline = (compute_pipeline_ != nullptr);
        compute_pipeline_ = nullptr;
        hzb_compute_pipeline_ = nullptr;
        bool buffers_retired = true;
        auto retire_buffer = [this, &buffers_retired](auto *&buffer,
                                                       BufferHandle &handle,
                                                       const char *name)
        {
            if (!ReleaseManagedBuffer(buffer_manager_, buffer, handle, name))
                buffers_retired = false;
        };

        // 派发资源显式释放（T3g 泄漏修复的另一半：与 CreateDispatchResources 一次
        // new 对应；fence/cmd 的最终归属由 Queue/::hgl::render::vulkan::Buffer 析构链处理）
        // rh6-compute：关闭前收敛在飞提交的用途（阻塞等待证据，最多 1 秒/槽）。
        // 必须在释放 cull_queue_ 之前做——回报完成需要队列的证明链。
        for (uint32_t i = 0; i < kCullSubmissionSlots; ++i)
        {
            if (!cull_cmd_submitted_[i])
                continue;
            const ::hgl::render::vulkan::FrameDiag settle = SettleComputeSubmission(cull_cmds_[i],
                                                                    cull_queue_,
                                                                    cull_submit_tokens_[i],
                                                                    true);
            if(::hgl::render::vulkan::FrameSubmitStatus::Ok!=settle.status
               && ::hgl::render::vulkan::FrameSubmitStatus::Already!=settle.status)
            {
                MLogWarningF(ECSCull,"[GPUCullSystem] shutdown cannot settle cull slot={}: {}",
                            i,settle.reason);
            }
        }
        SAFE_CLEAR(cull_queue_);
        for (::hgl::render::vulkan::ComputeCmdBuffer *&cmd : cull_cmds_)
            SAFE_CLEAR(cmd);
        for (uint32_t i = 0; i < kCullSubmissionSlots; ++i)
        {
            cull_cmd_submitted_[i] = false;
            cull_cmd_fence_slots_[i] = 0;
            cull_submit_tokens_[i] = ::hgl::render::vulkan::GpuSubmissionToken{};
        }

        AbortBatchTagWrite();
        retire_buffer(visible_indices_buffer_, visible_indices_handle_, "visible-indices");
        retire_buffer(indirect_commands_buffer_, indirect_commands_handle_, "indirect-commands");
        retire_buffer(draw_count_buffer_, draw_count_handle_, "draw-count");
        draw_count_capture_id_ = 0;
        draw_count_capture_serial_ = 0;
        hzb_capture_id_ = 0;
        hzb_capture_serial_ = 0;
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (cull_diagnostic_capture_id_)
            ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(
                cull_diagnostic_capture_id_);
#endif
        cull_diagnostic_capture_id_ = 0;
        cull_diagnostic_capture_serial_ = 0;
        retire_buffer(l2w_out_buffer_, l2w_out_handle_, "l2w-output");
        retire_buffer(cmds_out_buffer_, cmds_out_handle_, "commands-output");
        retire_buffer(mtl_out_buffer_, mtl_out_handle_, "material-output");
        retire_buffer(custom_data_out_buffer_, custom_data_out_handle_, "custom-data-output");
        retire_buffer(bone_offset_out_buffer_, bone_offset_out_handle_, "bone-offset-output");
        retire_buffer(meshlet_work_item_buffer_, meshlet_work_item_handle_, "meshlet-work-items");
        retire_buffer(meshlet_work_item_count_buffer_, meshlet_work_item_count_handle_, "meshlet-work-item-count");
        retire_buffer(late_meshlet_work_item_buffer_, late_meshlet_work_item_handle_, "late-meshlet-work-items");
        retire_buffer(late_meshlet_work_item_count_buffer_, late_meshlet_work_item_count_handle_, "late-meshlet-work-item-count");
        retire_buffer(cull_diagnostic_buffer_, cull_diagnostic_handle_, "cull-diagnostic");
        if (!ReleaseHZBDepthBuffer())
            buffers_retired = false;
        scheduled_hzb_depth_ = nullptr;
        meshlet_work_item_addr_ = 0;
        meshlet_work_item_count_addr_ = 0;
        late_meshlet_work_item_addr_ = 0;
        late_meshlet_work_item_count_addr_ = 0;
        cull_diagnostic_addr_ = 0;
        hzb_depth_addr_ = 0;
        hzb_width_ = 0;
        hzb_height_ = 0;
        hzb_mip_count_ = 0;
        hzb_initialized_ = false;
        if (!part_history_buffer_.Shutdown())
            buffers_retired = false;
        if (!cluster_lod_.Shutdown())
            buffers_retired = false;
        history_visibility_buffer_.Invalidate();
        custom_data_out_addr_ = 0;
        custom_data_out_seeded_ = false;
        custom_data_out_seed_pending_ = false;
        bone_offset_out_addr_ = 0;
        bone_offset_out_seeded_ = false;
        bone_offset_out_seed_pending_ = false;
        cull_submission_unknown_ = false;
        model_batch_history_frozen_ = false;
        model_batch_history_backup_valid_ = false;
        model_batch_history_backup_serial_ = 0u;
        retire_buffer(batch_tag_buffer_, batch_tag_handle_, "batch-tags");
        retire_buffer(batch_info_buffer_, batch_info_handle_, "batch-info");
        retire_buffer(batch_counter_buffer_, batch_counter_handle_, "batch-counters");
        retire_buffer(expansion_arena_buffer_, expansion_arena_handle_, "expansion-arena");
        expansion_arena_addr_ = 0;
        model_batch_output_ready_ = false;
        retire_buffer(model_batch_decision_buffer_, model_batch_decision_handle_, "model-batch-decisions");
        retire_buffer(model_batch_row_buffer_, model_batch_row_handle_, "model-batch-rows");
        retire_buffer(model_batch_command_buffer_, model_batch_command_handle_, "model-batch-commands");
        retire_buffer(model_batch_counter_buffer_, model_batch_counter_handle_, "model-batch-counters");
        retire_buffer(model_batch_history_buffer_, model_batch_history_handle_, "model-batch-history");
        model_batch_history_addr_ = 0;
        retire_buffer(model_batch_ready_bitmap_buffer_, model_batch_ready_bitmap_handle_, "model-batch-ready-bitmaps");
        model_batch_ready_bitmap_addr_ = 0;
        retire_buffer(model_batch_demand_buffer_, model_batch_demand_handle_, "model-batch-demand");
        model_batch_demand_addr_ = 0;
        retire_buffer(model_batch_observation_buffer_, model_batch_observation_handle_,
                      "model-batch-observation");
        model_batch_observation_addr_ = 0;
        for (uint32_t s = 0u; s < kCullSubmissionSlots; ++s)
            model_batch_demand_selected_[s] = 0u;
        retire_buffer(model_batch_demand_feedback_buffer_,
                      model_batch_demand_feedback_handle_,
                      "model-batch-demand-feedback");
        for (ModelBatchDemandFeedbackSlot &slot : model_batch_demand_feedback_slots_)
            slot = ModelBatchDemandFeedbackSlot{};
        model_batch_demand_feedback_recording_slot_ = UINT32_MAX;
        retire_buffer(model_batch_params_buffer_, model_batch_params_handle_, "model-batch-params");
        model_batch_params_addr_ = 0;
        model_batch_classify_pipeline_ = nullptr;
        model_batch_classify_pipeline_handle_ = PipelineHandle();
        model_batch_finalize_pipeline_ = nullptr;
        model_batch_finalize_pipeline_handle_ = PipelineHandle();
        for (uint32_t p = 0; p < kArenaPasses; ++p)
        {
            model_batch_classify_requests_[p].Clear();
            model_batch_gpu_bindings_[p].Clear();
        }
        if (context_ && model_batch_demand_bindings_.GetCount() > 0)
            if (auto *gc = context_->Environment().GetGraphicsContext())
            {
                if (auto *coord = gc->PeekImpostorDemandCoordinator())
                {
                    const uint64_t domain = model_batch_demand_tickets_.GetProducerDomain();
                    for (int i = 0; i < model_batch_demand_bindings_.GetCount(); ++i)
                        coord->GetFeedbackLedger().UnregisterProducer(
                            domain, model_batch_demand_bindings_[i].ticket);
                }
            }
        model_batch_demand_bindings_.Clear();
        model_batch_demand_tickets_.Clear();
        model_batch_demand_requests_.Clear();
        model_batch_decision_addr_ = 0;
        model_batch_row_addr_ = 0;
        model_batch_command_addr_ = 0;
        model_batch_counter_addr_ = 0;
        model_group_routes.Release();

        // 映射指针随 buffer 一起失效，必须同时复位（否则重建后仍指向旧映射）
        batch_counter_cpu_ = nullptr;

        initialized_ = false;
        shutdown_resources_pending_ = !buffers_retired;
        device_ = nullptr;
        if (buffers_retired)
        {
            context_ = nullptr;
            buffer_manager_ = nullptr;
        }

        if (buffers_retired)
        {
            MLogInfoF(ECSCull,"[GPUCullSystem] Shutdown 完成：compute pipeline {}，派发资源与缓冲退休请求已处理",
                     had_pipeline ? u8"已解除引用，交由 ShaderProgramManager 回收" : u8"无持有引用");
        }
        else
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Shutdown incomplete: buffer retirement rejected; unresolved identities retained for retry/context reconciliation");
        }
    }

    GPUCullSystem::~GPUCullSystem()
    {
        // 兜底：ECSContext 的 inactive 路径直接清系统容器、不经 System::Shutdown；
        // 那时成员已在 Shutdown 里置空（若之前调过），重复调用不会碰设备。
        if (!shutdown_resources_pending_)
            Shutdown();
    }

    bool GPUCullSystem::Initialize(ECSContext* context)
    {
        MLogInfoF(ECSCull,"[GPUCullSystem] Initialize started (deferred)");

        if(!hzb_mode_config_valid_)
            return false;
        if (shutdown_resources_pending_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Initialize refused: previous buffer retirement is still pending");
            return false;
        }
        if(!cull_fault_config_valid_)
        {
            // 配置错误必须 fail-closed，但不能在引擎库内终止宿主进程。
            // 初始化失败会阻止剔除系统启动，调用方可正常处理关闭或切换世界。
            MLogErrorF(ECSCull,"[GPUCullSystem] cull fault 配置非法，拒绝初始化");
            return false;
        }
        
        if (!context) 
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Initialize failed: context is null");
            return false;
        }
        context_ = context;
        
        // 延迟初始化：设备可能还没准备好，等到第一次 Update 时再初始化
        MLogInfoF(ECSCull,"[GPUCullSystem] Initialize registered, will init on first Update");
        return true;
    }

    bool GPUCullSystem::EnsureInitialized()
    {
        if (shutdown_resources_pending_)
            return false;

        if (initialized_)
            return true;
            
        if (!context_)
            return false;
            
        device_ = context_->Environment().GetGPUDevice();
        if (!device_) 
        {
            return false;  // 设备还没准备好，继续等待
        }

        buffer_manager_ = context_->Environment().GetGraphicsContext()->GetBufferManager();
        if (!buffer_manager_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] BufferManager unavailable");
            return false;
        }

        auto cleanup_failed_initialization = [this]()
        {
            ECSContext *const retry_context = context_;
            Shutdown();
            if (!shutdown_resources_pending_)
                context_ = retry_context;
        };

        MLogInfoF(ECSCull,"[GPUCullSystem] Deferred initialization started");

        if (!CreateComputePipeline())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Failed to create compute pipeline");
            cleanup_failed_initialization();
            return false;
        }

        // D0a: optional classifier pipeline. Missing shader/SPV disables the GPU
        // classify path (extensions stay unbound) instead of breaking cull.
        if (!CreateModelBatchClassifyPipeline())
            MLogWarningF(ECSCull,"[GPUCullSystem] classifier pipeline unavailable; GPU batch classification disabled");

        if (!CreateOutputBuffers())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Failed to create output buffers");
            cleanup_failed_initialization();
            return false;
        }

        if (!cluster_lod_.Init(context_->Environment().GetGraphicsContext()))
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Cluster LOD initialization failed");
            cleanup_failed_initialization();
            return false;
        }

        if (!CreateDispatchResources())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Failed to create dispatch resources");
            cleanup_failed_initialization();
            return false;
        }

#if ULRE_ENABLE_DEBUG_BRIDGE
        if (ULRE_DEBUG_ON(DebugBridge))
        {
            draw_count_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                draw_count_buffer_, "GPUCullSystem.DrawCount");

            // 两阶段诊断必需：Late 侧工作项/计数与 arena 头（历史有效位、Late 扇区偏移、
            // 各段地址）此前完全不可读，"ICB 有命令但无几何"无法在 GPU 侧收敛。
            if (expansion_arena_buffer_)
                expansion_arena_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    expansion_arena_buffer_, "GPUCullSystem.ModelExpansionArena");
            if (meshlet_work_item_buffer_)
                meshlet_work_item_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    meshlet_work_item_buffer_, "GPUCullSystem.MeshletWorkItems");
            if (meshlet_work_item_count_buffer_)
                meshlet_work_item_count_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    meshlet_work_item_count_buffer_, "GPUCullSystem.MeshletWorkItemCount");
            if (late_meshlet_work_item_buffer_)
                late_meshlet_work_item_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    late_meshlet_work_item_buffer_, "GPUCullSystem.LateMeshletWorkItems");
            if (late_meshlet_work_item_count_buffer_)
                late_meshlet_work_item_count_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    late_meshlet_work_item_count_buffer_, "GPUCullSystem.LateMeshletWorkItemCount");
            if (cmds_out_buffer_)
                cmds_out_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    cmds_out_buffer_, "GPUCullSystem.CmdsOut");
            if (batch_counter_buffer_)
                batch_counter_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    batch_counter_buffer_, "GPUCullSystem.BatchCounter");
            if (batch_info_buffer_)
                batch_info_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    batch_info_buffer_, "GPUCullSystem.BatchInfo");
            if (batch_tag_buffer_)
                batch_tag_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    batch_tag_buffer_, "GPUCullSystem.BatchTag");
            if (visible_indices_buffer_)
                visible_indices_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    visible_indices_buffer_, "GPUCullSystem.VisibleIndices");
            if (l2w_out_buffer_)
                l2w_out_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    l2w_out_buffer_, "GPUCullSystem.L2WOut");
            if (mtl_out_buffer_)
                mtl_out_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    mtl_out_buffer_, "GPUCullSystem.MtlOut");
            if (custom_data_out_buffer_)
                custom_data_out_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                    custom_data_out_buffer_, "GPUCullSystem.CustomDataOut");
        }
#endif

        // P2-2 诊断台架：HZB 缓冲由 Update 首帧惰性创建并注册（此处渲染目标可能尚未就位）。

        initialized_ = true;
        MLogInfoF(ECSCull,"[GPUCullSystem] Initialized: max_visible={}, work_group={}",
                 kMaxVisibleEntities, kWorkGroupSize);
        return true;
    }

    bool GPUCullSystem::CreateComputePipeline()
    {
        auto* gc = context_->Environment().GetGraphicsContext();
        if (!gc) 
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] CreateComputePipeline: GetGraphicsContext returned null");
            return false;
        }

        auto* shader_manager = gc->GetMaterialManager();
        if (!shader_manager) 
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] CreateComputePipeline: GetMaterialManager returned null");
            return false;
        }

        const AnsiString kProgramName("GPUCullSystem.Pipeline");

        // 重入保护（rh4-compute-pipeline）：管线归 ShaderProgramManager 所有，覆盖指针前
        // 必须先把旧管线交回，否则管理器表里会累积再也无人引用的孤儿（借用中会被拒绝，
        // 此时管理器仍持有它，由 Release()/帧边界收割）。
        if (compute_pipeline_)
        {
            shader_manager->ReleaseComputePipeline(compute_pipeline_);
            compute_pipeline_ = nullptr;
        }
        if (hzb_compute_pipeline_)
        {
            shader_manager->ReleaseComputePipeline(hzb_compute_pipeline_);
            hzb_compute_pipeline_ = nullptr;
        }

    #if ULRE_ENABLE_SHADER_PROGRAM_BUILD
        // 开发形态：GLSL 单源是唯一事实源，现编并顺手把 SPV 烘焙进 shader-cache。
        // 包内访问：经 pack(ShaderLibrary) 读着色器源码（未挂载时回退物理根）。
        const OSString shader_rel(OS_TEXT("module/descriptor/ecs/entity_gpu_cull.glsl"));
        AnsiString shader_source;
        if (!::hgl::scene::assets::ReadShaderLibraryText(shader_rel, shader_source)
            || shader_source.IsEmpty())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] CreateComputePipeline: Failed to load shader source: {}",
                      shader_rel.c_str());
            return false;
        }

        MLogInfoF(ECSCull,"[GPUCullSystem] Shader source loaded, size={}", shader_source.Length());

        compute_pipeline_ = shader_manager->CreateComputePipeline(
            kProgramName,
            shader_source,
            sizeof(CullPushConstants)
        );
    #else
        // 发行形态：没有生成器，也没有 GLSL 源（发行包不带 ShaderLibrary/*.glsl）。
        // 只从烘焙好的 compute_manifest.pmf 查表取 SPV。未命中即失败——绝不回落。
        compute_pipeline_ = shader_manager->CreateComputePipelineFromCache(
            kProgramName,
            sizeof(CullPushConstants)
        );
    #endif

        if (!compute_pipeline_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] CreateComputePipeline failed (pipeline is null)");
            return false;
        }

        // C03：取本体身份，派发前据此登记 Read 用途（裸指针退休侧不可见）。
        compute_pipeline_handle_ = shader_manager->HandleOfComputePipeline(compute_pipeline_);

        MLogInfoF(ECSCull,"[GPUCullSystem] Compute pipeline created successfully");
        return true;
    }

    bool GPUCullSystem::CreateModelBatchClassifyPipeline()
    {
        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *shader_manager = gc ? gc->GetMaterialManager() : nullptr;
        if (!shader_manager)
            return false;
        if (model_batch_classify_pipeline_ && model_batch_finalize_pipeline_)
            return true;

        constexpr uint32_t kClassifyPushBytes = 24u;
        constexpr uint32_t kFinalizePushBytes = 16u;
    #if ULRE_ENABLE_SHADER_PROGRAM_BUILD
        auto create_from_source = [&](::hgl::render::vulkan::ComputePipeline *&pipeline,
                                      PipelineHandle &handle,
                                      const char *program_name,
                                      const OSString &shader_rel,
                                      uint32_t push_bytes) -> bool
        {
            AnsiString shader_source;
            if (!::hgl::scene::assets::ReadShaderLibraryText(shader_rel, shader_source) || shader_source.IsEmpty())
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] Failed to load shader: {}", shader_rel.c_str());
                return false;
            }
            pipeline = shader_manager->CreateComputePipeline(
                AnsiString(program_name), shader_source, push_bytes);
            if (!pipeline)
                return false;
            handle = shader_manager->HandleOfComputePipeline(pipeline);
            return true;
        };
        if (!model_batch_classify_pipeline_
         && !create_from_source(model_batch_classify_pipeline_,
                                model_batch_classify_pipeline_handle_,
                                "GPUCullSystem.ModelBatchClassify",
                                OS_TEXT("module/cull/model_batch_classify.comp"),
                                kClassifyPushBytes))
            return false;
        if (!model_batch_finalize_pipeline_
         && !create_from_source(model_batch_finalize_pipeline_,
                                model_batch_finalize_pipeline_handle_,
                                "GPUCullSystem.ModelBatchFinalize",
                                OS_TEXT("module/cull/model_batch_finalize.comp"),
                                kFinalizePushBytes))
            return false;
    #else
        if (!model_batch_classify_pipeline_)
        {
            model_batch_classify_pipeline_ = shader_manager->CreateComputePipelineFromCache(
                "GPUCullSystem.ModelBatchClassify", kClassifyPushBytes);
            if (!model_batch_classify_pipeline_)
                return false;
            model_batch_classify_pipeline_handle_ =
                shader_manager->HandleOfComputePipeline(model_batch_classify_pipeline_);
        }
        if (!model_batch_finalize_pipeline_)
        {
            model_batch_finalize_pipeline_ = shader_manager->CreateComputePipelineFromCache(
                "GPUCullSystem.ModelBatchFinalize", kFinalizePushBytes);
            if (!model_batch_finalize_pipeline_)
                return false;
            model_batch_finalize_pipeline_handle_ =
                shader_manager->HandleOfComputePipeline(model_batch_finalize_pipeline_);
        }
    #endif
        return true;
    }

    void GPUCullSystem::ClearModelBatchDemandRequested(const uint32_t pass_index,
                                                       const uint32_t entity_index)
    {
        for (int i = model_batch_demand_requests_.GetCount() - 1; i >= 0; --i)
            if (model_batch_demand_requests_[i].pass == pass_index
             && model_batch_demand_requests_[i].entity == entity_index)
                model_batch_demand_requests_.Delete(i, 1);
    }

    void GPUCullSystem::PollModelBatchDemandRequests()
    {
        uint32_t ring_slot = UINT32_MAX;
        uint32_t packet_count = 0u;
        uint32_t drained = 0u;
        while (drained < scene::impostor::kImpostorDemandFeedbackRingSlots
            && PollModelBatchDemandFeedback(ring_slot, packet_count))
        {
            ++drained;
            for (uint32_t p = 0u; p < packet_count; ++p)
            {
                scene::impostor::ImpostorDemandPacket packet{};
                if (!ReadModelBatchDemandFeedback(ring_slot, p, packet))
                    continue;
                const scene::impostor::ImpostorDemandHeader &header = packet.header;
                if (header.subscription_ticket == 0u || header.producer_domain == 0u
                 || header.layer_count == 0u
                 || header.layer_count > scene::impostor::kImpostorDemandMaxLayers
                 || header.requested_count > header.layer_count
                 || ((header.flags >> scene::impostor::kImpostorDemandWireVersionShift)
                        & scene::impostor::kImpostorDemandWireVersionMask)
                        != scene::impostor::kImpostorDemandWireVersion
                 || (header.flags & ~scene::impostor::kImpostorDemandFlagAllowedMask) != 0u
                 || header.reserved != 0u
                 || (((header.flags & scene::impostor::kImpostorDemandFlagRequested) != 0u)
                        != (header.requested_count != 0u)))
                    continue;
                const ModelBatchDemandBinding *binding = nullptr;
                for (int i = 0; i < model_batch_demand_bindings_.GetCount(); ++i)
                    if (model_batch_demand_bindings_[i].ticket
                            == packet.header.subscription_ticket)
                    {
                        binding = &model_batch_demand_bindings_[i];
                        break;
                    }
                if (!binding)
                    continue;
                ModelBatchDemandRequested *entry = nullptr;
                for (int i = 0; i < model_batch_demand_requests_.GetCount(); ++i)
                    if (model_batch_demand_requests_[i].pass == binding->pass
                     && model_batch_demand_requests_[i].entity == binding->entity)
                    {
                        entry = &model_batch_demand_requests_[i];
                        break;
                    }
                if (!entry)
                {
                    entry = model_batch_demand_requests_.Add();
                    entry->pass = binding->pass;
                    entry->entity = binding->entity;
                }
                if (header.layer_count > entry->layer_count)
                    entry->layer_count = header.layer_count;
                // Multiple cameras/observers can feed the same batch across
                // submissions. Keep the union of still-pending requests instead
                // of letting the latest packet overwrite earlier cameras.
                for (uint32_t w = 0u; w < scene::impostor::kImpostorDemandWordCount; ++w)
                {
                    const uint32_t first_bit = w * 32u;
                    if (first_bit >= entry->layer_count)
                    {
                        entry->words[w] = 0u;
                        continue;
                    }
                    const uint32_t bits = entry->layer_count - first_bit >= 32u
                        ? 32u : entry->layer_count - first_bit;
                    const uint32_t mask = bits == 32u ? 0xFFFFFFFFu : ((1u << bits) - 1u);
                    entry->words[w] |= packet.words[w] & mask;
                }
            }
            ReleaseModelBatchDemandFeedback(ring_slot);
        }
    }

    bool GPUCullSystem::GetModelBatchDemandRequested(const uint32_t pass_index,
                                                     const uint32_t entity_index,
                                                     uint32_t *out_words,
                                                     uint32_t &out_layer_count) const
    {
        out_layer_count = 0u;
        if (!out_words)
            return false;
        for (int i = 0; i < model_batch_demand_requests_.GetCount(); ++i)
        {
            const ModelBatchDemandRequested &entry = model_batch_demand_requests_[i];
            if (entry.pass != pass_index || entry.entity != entity_index)
                continue;
            out_layer_count = entry.layer_count;
            for (uint32_t w = 0u; w < scene::impostor::kImpostorDemandWordCount; ++w)
                out_words[w] = entry.words[w];
            return true;
        }
        return false;
    }

    void GPUCullSystem::ReleaseModelBatchDemandBinding(const uint32_t pass_index,
                                                       const uint32_t entity_index)
    {
        ClearModelBatchDemandRequested(pass_index, entity_index);
        for (int i = model_batch_demand_bindings_.GetCount() - 1; i >= 0; --i)
        {
            ModelBatchDemandBinding &binding = model_batch_demand_bindings_[i];
            if (binding.pass != pass_index || binding.entity != entity_index)
                continue;
            if (context_)
                if (auto *gc = context_->Environment().GetGraphicsContext())
                {
                    if (auto *coord = gc->PeekImpostorDemandCoordinator())
                        coord->GetFeedbackLedger().UnregisterProducer(
                            model_batch_demand_tickets_.GetProducerDomain(), binding.ticket);
                }
            model_batch_demand_tickets_.Release(binding.ticket);
            model_batch_demand_bindings_.Delete(i, 1);
        }
    }

    uint32_t GPUCullSystem::ReconcileModelBatchDemandBindings(
        const uint32_t pass_index, const uint32_t *active_entity_indices,
        const uint32_t active_count)
    {
        uint32_t released = 0u;
        for (int i = model_batch_demand_bindings_.GetCount() - 1; i >= 0; --i)
        {
            const ModelBatchDemandBinding &binding = model_batch_demand_bindings_[i];
            if (binding.pass != pass_index)
                continue;
            bool active = false;
            for (uint32_t a = 0u; a < active_count; ++a)
                if (active_entity_indices && active_entity_indices[a] == binding.entity)
                {
                    active = true;
                    break;
                }
            if (active)
                continue;
            ClearModelBatchDemandRequested(pass_index, binding.entity);
            if (context_)
                if (auto *gc = context_->Environment().GetGraphicsContext())
                {
                    if (auto *coord = gc->PeekImpostorDemandCoordinator())
                        coord->GetFeedbackLedger().UnregisterProducer(
                            model_batch_demand_tickets_.GetProducerDomain(), binding.ticket);
                }
            model_batch_demand_tickets_.Release(binding.ticket);
            model_batch_demand_bindings_.Delete(i, 1);
            ++released;
        }
        return released;
    }

    bool GPUCullSystem::ReleaseModelBatchDemandTicket(const uint64_t ticket)
    {
        if (ticket == 0u || !model_batch_demand_tickets_.Release(ticket))
            return false;
        if (context_)
            if (auto *gc = context_->Environment().GetGraphicsContext())
            {
                if (auto *coord = gc->PeekImpostorDemandCoordinator())
                    coord->GetFeedbackLedger().UnregisterProducer(
                        model_batch_demand_tickets_.GetProducerDomain(), ticket);
            }
        for (int i = model_batch_demand_bindings_.GetCount() - 1; i >= 0; --i)
            if (model_batch_demand_bindings_[i].ticket == ticket)
                model_batch_demand_bindings_.Delete(i, 1);
        return true;
    }

    bool GPUCullSystem::AcquireModelBatchDemandTicket(
        const uint32_t pass_index, const uint32_t entity_index,
        const scene::impostor::ImpostorDemandSubscriptionKey &key,
        uint64_t &out_ticket)
    {
        out_ticket = 0u;
        for (int i = 0; i < model_batch_demand_bindings_.GetCount(); ++i)
        {
            const ModelBatchDemandBinding &binding = model_batch_demand_bindings_[i];
            if (binding.pass != pass_index || binding.entity != entity_index)
                continue;
            if (binding.key == key)
            {
                scene::impostor::ImpostorDemandSubscriptionKey live{};
                if (model_batch_demand_tickets_.Find(binding.ticket, live))
                {
                    out_ticket = binding.ticket;
                    return true;
                }
            }
            ReleaseModelBatchDemandBinding(pass_index, entity_index);
            break;
        }
        const uint64_t ticket = model_batch_demand_tickets_.GetOrCreate(key);
        if (ticket == 0u)
        {
            ++model_batch_demand_ticket_refusals_;
            return false;
        }
        if (context_)
            if (auto *gc = context_->Environment().GetGraphicsContext())
            {
                if (auto *coord = gc->GetImpostorDemandCoordinator())
                {
                    if (!coord->GetFeedbackLedger().RegisterProducer(
                            model_batch_demand_tickets_.GetProducerDomain(), ticket))
                    {
                        model_batch_demand_tickets_.Release(ticket);
                        ++model_batch_demand_ticket_refusals_;
                        return false;
                    }
                }
            }
        ModelBatchDemandBinding binding{};
        binding.pass = pass_index;
        binding.entity = entity_index;
        binding.key = key;
        binding.ticket = ticket;
        model_batch_demand_bindings_.Add(binding);
        out_ticket = ticket;
        return true;
    }

    bool GPUCullSystem::SetModelBatchClassifyParams(const uint32_t pass_index, const uint32_t entity_index,
                                                    const scene::ModelBatchClassifyParams &params,
                                                    const uint32_t *ready_bitmap_words,
                                                    BufferHandle view_meta_handle,
                                                    const scene::impostor::ImpostorDemandSource *demand)
    {
        if (!model_batch_output_ready_ || !model_batch_classify_pipeline_
         || pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount)
            return false;
        if (model_batch_classify_requests_[pass_index].GetCount() >=
            static_cast<int>(scene::kModelBatchGpuMaxClassifyBatches))
            return false;
        scene::ModelBatchClassifyParams p = params;
        if (p.decision_addr == 0u
         && model_batch_extensions_[pass_index].GetCount() == static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            const scene::ModelBatchExtensionDesc &ext =
                model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
            if ((ext.version_flags & scene::kModelBatchExtensionFlagValid) == 0u)
                return false;
            p.decision_addr = ext.decision_addr;
        }
        if (p.decision_addr == 0u || p.instance_count == 0u)
            return false;
        const uint32_t request_index =
            static_cast<uint32_t>(model_batch_classify_requests_[pass_index].GetCount());
        const uint32_t slot = context_
            ? context_->Runner().GetFrameIndex() % kCullSubmissionSlots : 0u;
        const ModelBatchGpuOutputRegion region = GetModelBatchGpuOutputRegion(slot, pass_index);
        if (p.history_addr == 0u && p.history_write_addr == 0u
         && model_batch_history_addr_ != 0u && p.view_identity != 0u
         && model_batch_extensions_[pass_index].GetCount() ==
                static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            const scene::ModelBatchExtensionDesc &ext =
                model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
            const uint32_t history_view = AcquireModelBatchHistoryView(pass_index, p.view_identity);
            if (history_view < kModelBatchHistoryViewSlots)
            {
                const VkDeviceSize history_region_bytes =
                    VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                    * sizeof(scene::ModelBatchHistoryEntry);
                const VkDeviceSize history_view_base = VkDeviceSize(pass_index * kModelBatchHistoryViewSlots
                                                                    + history_view)
                                                     * 2u * history_region_bytes;
                const VkDeviceSize entry_offset =
                    VkDeviceSize(ext.GetDecisionOffset()) * sizeof(scene::ModelBatchHistoryEntry);
                const uint32_t read_phase =
                    model_batch_history_views_[pass_index][history_view].read_phase;
                p.history_addr = model_batch_history_addr_ + history_view_base
                               + VkDeviceSize(read_phase) * history_region_bytes + entry_offset;
                p.history_write_addr = model_batch_history_addr_ + history_view_base
                                     + VkDeviceSize(read_phase ^ 1u) * history_region_bytes + entry_offset;
            }
        }
        const bool have_reservation =
            model_batch_gpu_bindings_[pass_index].GetCount() ==
                static_cast<int>(scene::kModelExpansionBatchDescCount)
            && model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)].valid;
        if (have_reservation)
        {
            const ModelBatchOutputReservation &reservation =
                model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)].reservation;
            p.row_addr = region.row_addr
                + VkDeviceSize(reservation.proxy_row_offset) * sizeof(scene::ssbo::InstanceTransformRow);
            p.command_addr = region.command_addr
                + VkDeviceSize(reservation.command_offset) * sizeof(VkDrawMeshTasksIndirectCommandEXT);
            p.counter_addr = region.counter_addr
                + VkDeviceSize(request_index) * scene::kModelBatchGpuCountersPerRequest * sizeof(uint32_t);
            p.row_capacity = reservation.proxy_row_count;
            p.segment_offset = reservation.command_offset;
            p.segment_count = reservation.segment_count;
            p.rows_per_segment = reservation.rows_per_segment;
            if (p.command_groups_x == 0u)
                p.command_groups_x = scene::kModelBatchProxyMeshGroupsX;
            if (p.row_addr == 0u || region.counter_addr == 0u || p.segment_count == 0u
             || p.rows_per_segment == 0u || p.row_capacity == 0u)
                return false;
            const ObserverViewSnapshot &observation_snapshot = context_
                ? context_->Runner().GetObserverViewSnapshot() : ObserverViewSnapshot{};
            if (pass_index == 0u && observation_snapshot.valid
             && region.observation_addr != 0u)
                p.observation_addr = region.observation_addr
                    + VkDeviceSize(reservation.decision_offset)
                        * sizeof(scene::ModelBatchObservationRecord);
        }
        else if (region.row_addr != 0u && model_batch_extensions_[pass_index].GetCount() ==
                 static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            const scene::ModelBatchExtensionDesc &ext =
                model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
            if (p.row_addr == 0u)
                p.row_addr = region.row_addr
                    + VkDeviceSize(ext.GetDecisionOffset()) * sizeof(scene::ssbo::InstanceTransformRow);
            if (p.command_addr == 0u)
                p.command_addr = region.command_addr;
            if (p.counter_addr == 0u)
                p.counter_addr = region.counter_addr;
        }
        ModelBatchClassifyRequest req{};
        req.view_meta_handle = view_meta_handle;
        req.entity_index = entity_index;
        req.pass = pass_index;
        if (demand && demand->source_id != 0u && demand->binding_generation != 0u
         && demand->layer_count > 0u && p.layout_view_count > 0u
         && p.view_identity != 0u && p.topology_generation != 0u && pass_index == 0u)
        {
            scene::impostor::ImpostorDemandSubscriptionKey key{};
            key.source_id = demand->source_id;
            key.world_identity = context_
                ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context_)) : 1u;
            key.entity_identity = demand->entity_identity != 0u
                ? demand->entity_identity : static_cast<uint64_t>(entity_index) + 1u;
            key.observer_identity = p.view_identity;
            key.topology_generation = p.topology_generation;
            key.binding_generation = demand->binding_generation;
            key.layout_identity = demand->layout_identity;
            key.layer_count = demand->layer_count < p.layout_view_count
                ? demand->layer_count : p.layout_view_count;
            if (key.layer_count > scene::impostor::kImpostorDemandMaxLayers)
                key.layer_count = scene::impostor::kImpostorDemandMaxLayers;
            key.route_subset = pass_index;
            uint64_t ticket = 0u;
            if (AcquireModelBatchDemandTicket(pass_index, entity_index, key, ticket))
            {
                req.demand = *demand;
                req.demand_ticket = ticket;
                req.demand_enabled = true;
            }
        }
        else if (pass_index == 0u)
            ReleaseModelBatchDemandBinding(pass_index, entity_index);
        if (ready_bitmap_words)
        {
            if (p.layout_view_count == 0u || p.layout_view_count > scene::impostor::kImpostorReadyBitmapBitCount
             || model_batch_ready_bitmap_addr_ == 0u)
                return false;
            const VkDeviceSize ready_slot_bytes =
                VkDeviceSize(scene::kModelBatchGpuMaxClassifyBatches)
                * sizeof(scene::impostor::ImpostorReadyBitmap);
            p.ready_bitmap_addr = model_batch_ready_bitmap_addr_
                + VkDeviceSize(slot * kArenaPasses + pass_index) * ready_slot_bytes
                + VkDeviceSize(request_index) * sizeof(scene::impostor::ImpostorReadyBitmap);
            for (uint32_t w = 0u; w < scene::impostor::kImpostorReadyBitmapWordCount; ++w)
                req.ready_bitmap_words[w] = ready_bitmap_words[w];
        }
        req.params = p;
        model_batch_classify_requests_[pass_index].Add(req);
        if (have_reservation
         && model_batch_gpu_bindings_[pass_index].GetCount() ==
                static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            ModelBatchGpuBinding &binding =
                model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)];
            if (binding.valid)
            {
                binding.topology_generation = p.topology_generation;
                binding.view_identity = p.view_identity;
                binding.history_key = p.history_key;
                const ObserverViewSnapshot &observation_snapshot = context_
                    ? context_->Runner().GetObserverViewSnapshot() : ObserverViewSnapshot{};
                binding.world_identity = observation_snapshot.world_identity;
                binding.observer_identity = observation_snapshot.observer_identity;
                binding.logical_view_identity = observation_snapshot.logical_view_identity;
                binding.outer_epoch = observation_snapshot.outer_epoch;
                binding.entity_identity = demand ? demand->entity_identity : 0u;
                binding.binding_generation = demand ? demand->binding_generation : 0u;
                binding.layout_identity = demand ? demand->layout_identity : 0u;
            }
        }
        return true;
    }

    bool GPUCullSystem::CreateHZBComputePipeline()
    {
        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *shader_manager = gc ? gc->GetMaterialManager() : nullptr;
        if (!shader_manager)
            return false;

        const AnsiString kProgramName("GPUCullSystem.HZBReduce");
        struct HZBPushConstants
        {
            uint64_t hzb_addr;
            uint32_t depth_handle;
            uint32_t sampler_index;
            uint32_t mip_index;
            uint32_t src_offset;
            uint32_t dst_offset;
            uint32_t src_width;
            uint32_t src_height;
            uint32_t dst_width;
            uint32_t dst_height;
            uint32_t reversed_z;
        };
        static_assert(sizeof(HZBPushConstants) == 48,
                      "HZBPushConstants layout mismatch");
        constexpr uint32_t kHZBPushConstantSize = 48;

    #if ULRE_ENABLE_SHADER_PROGRAM_BUILD
        const OSString shader_rel(OS_TEXT("module/cull/hzb_reduce.comp"));
        AnsiString shader_source;
        if (!::hgl::scene::assets::ReadShaderLibraryText(shader_rel, shader_source)
            || shader_source.IsEmpty())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Failed to load HZB shader: {}",
                      shader_rel.c_str());
            return false;
        }
        hzb_compute_pipeline_ = shader_manager->CreateComputePipeline(
            kProgramName, shader_source, kHZBPushConstantSize);
    #else
        hzb_compute_pipeline_ = shader_manager->CreateComputePipelineFromCache(
            kProgramName, kHZBPushConstantSize);
    #endif

        if (!hzb_compute_pipeline_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] HZB compute pipeline is null");
            return false;
        }

        // C03：同上，HZB 核也需要可登记的本体身份。
        hzb_compute_pipeline_handle_ =
            shader_manager->HandleOfComputePipeline(hzb_compute_pipeline_);
        return true;
    }

    bool GPUCullSystem::ReleaseHZBDepthBuffer()
    {
        if (!hzb_depth_handle_.IsValid())
        {
            if (hzb_depth_buffer_)
                MLogErrorF(ECSCull,"[GPUCullSystem] HZB buffer has no managed handle; refusing direct delete");
            return hzb_depth_buffer_ == nullptr;
        }

        if (!buffer_manager_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] BufferManager unavailable; HZB retirement responsibility retained");
            return false;
        }

        const scene::BufferReleaseStatus status =
            buffer_manager_->ReleaseDeviceBuffer(hzb_depth_handle_);
        if (status == scene::BufferReleaseStatus::Failed)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] HZB retirement was not accepted; handle retained for retry");
            return false;
        }

        hzb_depth_buffer_ = nullptr;
        hzb_depth_handle_ = BufferHandle();
        return true;
    }

    void GPUCullSystem::OnResize(const VkExtent2D &extent)
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (hzb_capture_id_)
        {
            ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(hzb_capture_id_);
            hzb_capture_id_ = 0;
        }
#endif

        if (cull_queue_)
            cull_queue_->WaitLastSubmitFence();
        if (device_)
            device_->WaitIdle();

        const bool retired = ReleaseHZBDepthBuffer();
        scheduled_hzb_depth_ = nullptr;
        hzb_depth_addr_ = 0;
        hzb_width_ = retired ? extent.width : 0;
        hzb_height_ = retired ? extent.height : 0;
        hzb_mip_count_ = 0;
        hzb_initialized_ = false;
        depth_rendered_frames_ = 0;
        InvalidateHistory();

        if (!retired)
            MLogWarningF(ECSCull,"[GPUCullSystem] HZB resize deferred until the old buffer can be retired");
    }

    void GPUCullSystem::InvalidateHistory()
    {
        history_visibility_buffer_.Invalidate();
        part_history_buffer_.Invalidate();
    }

    bool GPUCullSystem::ShouldPublishPartHistory(::hgl::render::DebugViewMode mode)
    {
        // CullIdentity 旁路剔除后 gather 出的部件集合与两阶段剔除结果无关，
        // 发布它等于把"全可见"冒充成本帧剔除产物 ⇒ 只对常规属性视图发布。
        return mode != ::hgl::render::DebugViewMode::CullIdentity;
    }

    bool GPUCullSystem::CommitPartHistoryFrame(const bool submission_succeeded)
    {
        return CommitPartHistoryFrameStatus(submission_succeeded
            ? ::hgl::render::vulkan::SyncSubmitStatus::Submitted
            : ::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
    }

    bool GPUCullSystem::CommitPartHistoryFrameStatus(const ::hgl::render::vulkan::SyncSubmitStatus status)
    {
#if ULRE_ENABLE_DEBUG_VIEW
        if(!ShouldPublishPartHistory(::hgl::render::vulkan::DebugViewState::GetRequestedMode()))
        {
            InvalidateHistory();
            return true;
        }
#endif
        return part_history_buffer_.CommitFrameStatus(status);
    }

    bool GPUCullSystem::MarkPartHistoryWriteContentsProduced()
    {
        return part_history_buffer_.MarkWriteContentsProduced();
    }

    CullDiagnostics GPUCullSystem::CollectCullDiagnostics()
    {
        CullDiagnostics diag;
        diag.available = true;
        diag.hzb_mode = static_cast<uint32_t>(hzb_mode_);

        const PartHistoryFrameState &frame_state = part_history_buffer_.GetFrameState();
        diag.history_valid = frame_state.valid;
        diag.history_read_index = frame_state.read_index;
        diag.history_write_index = frame_state.GetWriteIndex();

        const uint32_t frame = context_ ? context_->Runner().GetFrameIndex()
                                        : 0xFFFFFFFFu;
        diag.hzb_width = hzb_width_;
        diag.hzb_height = hzb_height_;
        diag.hzb_mip_count = hzb_mip_count_;
        if (hzb_stats_frame_ == frame)
        {
            diag.hzb_build_mask = hzb_build_mask_;
            diag.hzb_reduce_count = hzb_reduce_count_;
            diag.hzb_reversed_z = hzb_stats_reversed_z_;
        }
        else
        {
            const auto *camera = context_ ? context_->GetActiveCameraInfo() : nullptr;
            diag.hzb_reversed_z = camera ? camera->use_reversed_z : false;
        }

        // 世代哨兵：仅诊断会话做全表扫描（40960×128B ≈ 5MB，约 0.1–0.5ms/帧）。
        if (context_ && ULRE_DEBUG_ON(DebugBridge))
        {
            diag.zero_generation_entities =
                context_->EntityRenderState().EntityGPU().CountActiveZeroGeneration();
        }

        // 分流计数由 GPU 原子累加。生产路径不等待 fence，因此只在两阶段诊断会话中
        // 最多每帧同步一次再回读；未同步/回读失败 ⇒ counts_available=false。
        if (device_ && draw_count_buffer_ && hzb_mode_ == HZBMode::TwoPhase
            && ULRE_DEBUG_ON(DebugBridge))
        {
            if (counters_sync_frame_ != frame)
                SyncForParityReadback();

            if (counters_sync_frame_ == frame)
            {
                uint32_t counts[kCullOutputStreamCount] = {};
                if (::hgl::render::vulkan::ReadbackBuffer(draw_count_buffer_, 0, sizeof(counts), counts))
                {
                    diag.counts_available = true;
                    diag.early_draw_count =
                        counts[static_cast<uint32_t>(CullOutputStream::MainEarly)];
                    diag.shadow_draw_count =
                        counts[static_cast<uint32_t>(CullOutputStream::Shadow)];
                    diag.late_draw_count =
                        counts[static_cast<uint32_t>(CullOutputStream::MainLate)];
                }
            }
        }

        return diag;
    }

    bool GPUCullSystem::EnsureHZBResources()
    {
        if (shutdown_resources_pending_)
            return false;

        if (!device_ || !context_)
            return false;

        // HZB 遮挡剔除专为主相机交换链主帧设计，绝不为离屏/阴影 Pass 创建或重建。
        // 主帧身份只由目标与 pass 语义判定，不能依赖全局槽号范围。
        if (context_->Runner().PassScope().IsShadowPass())
            return false;

        auto *render_target = context_->Environment().GetRenderTarget();
        if (!render_target || !render_target->IsSwapchain())
            return false;

        auto *depth = render_target->GetDepthTexture();
        if (!depth)
            return false;

        const VkExtent3D *extent = depth->GetExtent();
        if (!extent || extent->width == 0 || extent->height == 0)
            return false;

        const uint32_t width = extent->width;
        const uint32_t height = extent->height;
        if (hzb_depth_buffer_ && hzb_width_ == width && hzb_height_ == height)
            return true;

        // 重建前先注销旧的读回目标：注册表里留着指向已销毁缓冲的条目会让捕获读野指针。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (hzb_capture_id_)
        {
            ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(hzb_capture_id_);
            hzb_capture_id_ = 0;
        }
#endif

        if (cull_queue_)
            cull_queue_->WaitLastSubmitFence();
        if (device_)
            device_->WaitIdle();

        scheduled_hzb_depth_ = nullptr;
        hzb_depth_addr_ = 0;
        hzb_width_ = 0;
        hzb_height_ = 0;
        hzb_mip_count_ = 0;
        hzb_initialized_ = false;
        depth_rendered_frames_ = 0;
        InvalidateHistory();

        // 失败表示管理侧尚未接管退休责任：保留旧句柄并停止重建，不能覆盖它。
        if (!ReleaseHZBDepthBuffer())
        {
            MLogWarningF(ECSCull,"[GPUCullSystem] HZB rebuild deferred until the old buffer can be retired");
            return false;
        }

        uint32_t mip_count = HZBDiagnosticOracle::CalcMipCount(width, height);
        const VkDeviceSize total_floats =
            VkDeviceSize(HZBDiagnosticOracle::CalcLayoutElementCount(width, height));

        const VkDeviceSize bytes = total_floats * sizeof(float);

        // 整条 Mip 链由 HZB reduce 逐层全量写出 ⇒ 不需要初始内容（省一次 4.7 MB 上传）。
        hzb_depth_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.HZBDepth",
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            bytes, bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::GPUOnly, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!hzb_depth_buffer_)
            return false;
        hzb_depth_handle_ = buffer_manager_->RegisterDeviceBuffer(hzb_depth_buffer_);
        if (!hzb_depth_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(hzb_depth_buffer_); hzb_depth_buffer_=nullptr; return false; }

        // P2-2 诊断台架：整条 Mip 链是普通 SSBO，按区间读回即可与 CPU Oracle 逐层对拍。
        // 只在 DebugBridge 打开时注册（生产路径不产生额外注册表项）。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (ULRE_DEBUG_ON(DebugBridge) && !hzb_capture_id_)
        {
            const auto *hzb_camera = context_ ? context_->GetActiveCameraInfo() : nullptr;
            const bool hzb_reversed_z =
                hzb_camera ? hzb_camera->use_reversed_z : false;
            hzb_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                hzb_depth_buffer_, "GPUCullSystem.HZBDepth",
                width, height, mip_count, hzb_reversed_z);
        }
#endif
        hzb_depth_addr_ =
            buffer_manager_->GetDeviceBufferAddressAligned16(hzb_depth_handle_).Resolve();
        hzb_width_ = width;
        hzb_height_ = height;
        hzb_mip_count_ = mip_count;

        MLogInfoF(ECSCull,"[GPUCullSystem] HZB resources: {}x{}, mip={}, bytes={}",
                 width, height, mip_count,
                 static_cast<unsigned long long>(bytes));
        return true;
    }

    bool GPUCullSystem::DispatchHZB(::hgl::render::vulkan::ComputeCmdBuffer *cmd, uint32_t)
    {
        if (depth_rendered_frames_ < 1)
            return false;

        if (!cmd)
            return false;

        if (!context_
            || context_->Runner().PassScope().IsShadowPass())
        {
            return false;
        }

        auto *render_target = context_->Environment().GetRenderTarget();
        if (!render_target || !render_target->IsSwapchain())
            return false;

        return RecordHZBReduction(cmd,render_target->GetDepthTexture(),true);
    }

    bool GPUCullSystem::AddScheduledHZBReduction(FramePassScheduler &scheduler,
                                                  ::hgl::render::vulkan::Texture2D *depth_tex,
                                                  const char *pass_name,
                                                  const HZBReductionPass pass)
    {
        if(!depth_tex || !pass_name || !pass_name[0])
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Scheduled HZB reduction requires a depth texture and pass name");
            return false;
        }

        if(!EnsureInitialized() || !EnsureHZBResources())
            return false;

        if(!hzb_compute_pipeline_ && !CreateHZBComputePipeline())
            return false;

        // 同 AddScheduledCull：帧槽号在离屏 RT 上恒定，不能当"每帧"键用。
        const uint32_t frame = context_ ? context_->Runner().FrameCache().frame_serial
                                        : 0xFFFFFFFFu;
        if(scheduled_hzb_context_frame_ != frame)
        {
            scheduled_hzb_context_frame_ = frame;
            scheduled_hzb_context_count_ = 0u;
        }
        if(scheduled_hzb_context_count_ >= kMaxScheduledHZBReductions)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Too many scheduled HZB reductions in one frame");
            return false;
        }

        ScheduledHZBReductionContext &context =
            scheduled_hzb_contexts_[scheduled_hzb_context_count_++];
        context.system = this;
        context.mask = static_cast<uint32_t>(pass);

        scheduled_hzb_depth_ = depth_tex;
        return scheduler.AddComputePass(pass_name,
                                        SetupScheduledHZBReduction,
                                        RecordScheduledHZBReduction,
                                        &context);
    }

    VkDeviceSize GPUCullSystem::CullDrawCountOffset(const CullOutputStream stream)
    {
        return VkDeviceSize(stream) * sizeof(uint32_t);
    }

    VkDeviceSize GPUCullSystem::CullCounterOffset(const uint32_t batch_slot,
                                                  const CullOutputStream stream)
    {
        return VkDeviceSize(batch_slot)
                   * VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride)
                   * sizeof(uint32_t)
             + VkDeviceSize(stream) * kBatchBlockStride * sizeof(uint32_t);
    }

    VkDeviceSize GPUCullSystem::CullCounterBytes()
    {
        return VkDeviceSize(kBatchBlockStride) * sizeof(uint32_t);
    }

    VkDeviceSize GPUCullSystem::CullCommandOffset(const CullOutputStream stream)
    {
        return VkDeviceSize(stream) * kBatchBlockStride
             * sizeof(VkDrawMeshTasksIndirectCommandEXT);
    }

    VkDeviceSize GPUCullSystem::CullCommandBytes()
    {
        return VkDeviceSize(kBatchBlockStride)
             * sizeof(VkDrawMeshTasksIndirectCommandEXT);
    }

    VkDeviceSize GPUCullSystem::CullWorkItemOffset(const uint32_t batch_slot)
    {
        return VkDeviceSize(batch_slot) * kMeshletWorkItemCountSlotBytes;
    }

    VkDeviceSize GPUCullSystem::CullCustomRowsBytes()
    {
        return VkDeviceSize(kCullOutputRows) * 16;
    }

    VkDeviceSize GPUCullSystem::CullBoneOffsetRowsBytes()
    {
        return VkDeviceSize(kCullOutputRows) * sizeof(uint32_t);
    }

    bool GPUCullSystem::AddScheduledCull(FramePassScheduler &scheduler,
                                         const char *pass_name,
                                         const CullPhaseMode phase_mode)
    {
        if(!pass_name || !pass_name[0])
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Scheduled cull requires a pass name");
            return false;
        }

        if(phase_mode != CullPhaseMode::SinglePhase
        && phase_mode != CullPhaseMode::TwoPhaseEarly
        && phase_mode != CullPhaseMode::TwoPhaseLate)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Scheduled cull phase mode is invalid");
            return false;
        }

        // 重置键必须是**帧序数**，不是帧槽号：`GetFrameIndex()` 对离屏 RT 恒为同一个
        // 槽值 ⇒ 用槽号做"每帧"键会让计数永不归零，几帧后同一世界的主 pass cull
        // 一律被拒（表现为每帧 "Too many scheduled cull phases"）。
        // `RenderFrameCache::frame_serial` 由每次渲染 pass 准备时自增，是可靠口径。
        const uint32_t frame = context_ ? context_->Runner().FrameCache().frame_serial
                                        : 0xFFFFFFFFu;
        if(scheduled_cull_context_frame_ != frame)
        {
            scheduled_cull_context_frame_ = frame;
            scheduled_cull_context_count_ = 0u;
        }
        if(scheduled_cull_context_count_ >= kMaxScheduledCulls)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Too many scheduled cull phases in one frame");
            return false;
        }

        ScheduledCullContext &context = scheduled_cull_contexts_[scheduled_cull_context_count_++];
        context.system = this;
        context.phase = phase_mode;

        return scheduler.AddComputePass(pass_name,
                                        SetupScheduledCull,
                                        RecordScheduledCull,
                                        &context);
    }

    bool GPUCullSystem::SetupScheduledCull(FramePassScheduler &scheduler,
                                           void *user_data)
    {
        auto *context = static_cast<ScheduledCullContext *>(user_data);
        GPUCullSystem *system = context ? context->system : nullptr;

        if(!system)
            return false;

        if(!system->DeclareCullBufferRanges(scheduler,context->phase))
            return false;

        // S5：cull 经 device-address 采样 HZB，读侧必须显式声明，否则规划器看不到消费点。
        // 门控与 GetHZBDepthAddress() 完全一致：只有 hzb_initialized_ 时 cull 才真正采样，
        // 否则地址为 0、shader 不读，声明读会凭空产生一条无历史的依赖。
        if(system->hzb_depth_buffer_ && system->hzb_initialized_)
        {
            if(!scheduler.DeclareShadowBufferRead(system->hzb_depth_buffer_,
                                                  0,
                                                  0,
                                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                                  VK_ACCESS_2_SHADER_READ_BIT))
                return false;
        }

        return true;
    }

    bool GPUCullSystem::RecordScheduledCull(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                            void *user_data)
    {
        auto *context = static_cast<ScheduledCullContext *>(user_data);
        GPUCullSystem *system = context ? context->system : nullptr;
        if (!system)
            return false;
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(system), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementCull), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementCull, profile_context);
        const bool ok = system->RecordInlineMainCull(cmd,context->phase);
        if (profile_runtime)
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems, 1,
                                           reinterpret_cast<uint64_t>(system));
        return ok;
    }

    bool GPUCullSystem::DeclareCullBufferRanges(FramePassScheduler &scheduler,
                                                const CullPhaseMode phase_mode)
    {
        // 与 RecordInlineMainCull 的短路条件保持一致：没有实体就不产生任何区间。
        if(!context_ || !device_)
            return true;

        const auto &entity_table = context_->EntityRenderState().EntityGPU();
        if(entity_table.kCapacity == 0)
            return true;

        const uint32_t batch_slot = context_->Runner().GetFrameIndex() % kCullSubmissionSlots;

        const CullOutputStream output_stream =
            phase_mode == CullPhaseMode::TwoPhaseLate
                ? CullOutputStream::MainLate
                : CullOutputStream::MainEarly;

        constexpr VkPipelineStageFlags2 cull_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr VkAccessFlags2 cull_access = VK_ACCESS_2_SHADER_READ_BIT
                                             | VK_ACCESS_2_SHADER_WRITE_BIT;

        if(phase_mode == CullPhaseMode::TwoPhaseEarly)
        {
            ::hgl::render::vulkan::Buffer *history = part_history_buffer_.GetWriteBuffer();

            if(history && part_history_buffer_.GetLayout().total_bytes
                        > PartHistoryVisibilityLayout::kHeaderBytes)
            {
                const uint64_t offset = PartHistoryVisibilityLayout::kHeaderBytes;
                const uint64_t size = part_history_buffer_.GetLayout().total_bytes - offset;

                if(!scheduler.DeclareShadowBuffer(history,offset,size,cull_stage,cull_access,true))
                    return false;
            }
        }

        if(draw_count_buffer_)
        {
            if(!scheduler.DeclareShadowBuffer(draw_count_buffer_,
                                              CullDrawCountOffset(output_stream),
                                              sizeof(uint32_t),
                                              cull_stage,cull_access,true))
                return false;
        }

        CullOutputStream streams[2] = {};
        uint32_t stream_count = 0u;
        if(phase_mode == CullPhaseMode::SinglePhase)
        {
            streams[stream_count++] = CullOutputStream::MainEarly;
            streams[stream_count++] = CullOutputStream::Shadow;
        }
        else
        {
            streams[stream_count++] = output_stream;
        }

        for(uint32_t i=0;i<stream_count;++i)
        {
            const CullOutputStream stream = streams[i];

            if(batch_counter_buffer_)
            {
                if(!scheduler.DeclareShadowBuffer(batch_counter_buffer_,
                                                  CullCounterOffset(batch_slot,stream),
                                                  CullCounterBytes(),
                                                  cull_stage,cull_access,true))
                    return false;
            }

            if(indirect_commands_buffer_)
            {
                ::hgl::render::vulkan::GPUBuffer *gpu = indirect_commands_buffer_->GetGPUBuffer();
                const uint64_t indirect_bytes = gpu
                                              ? static_cast<uint64_t>(gpu->GetSize())
                                              : static_cast<uint64_t>(indirect_commands_buffer_->GetSize());

                if(!scheduler.DeclareShadowBuffer(buffer_manager_->GetIndirectVkBuffer(indirect_commands_handle_),
                                                  indirect_bytes,
                                                  CullCommandOffset(stream),
                                                  CullCommandBytes(),
                                                  cull_stage,cull_access,true))
                    return false;
            }
        }

        ::hgl::render::vulkan::Buffer *work_item_count_buffer =
            output_stream == CullOutputStream::MainLate
                ? late_meshlet_work_item_count_buffer_
                : meshlet_work_item_count_buffer_;

        if(work_item_count_buffer)
        {
            if(!scheduler.DeclareShadowBuffer(work_item_count_buffer,
                                              CullWorkItemOffset(batch_slot),
                                              sizeof(uint32_t) * 2u,
                                              cull_stage,cull_access,true))
                return false;
        }

        if(!custom_data_out_seeded_ && custom_data_out_buffer_)
        {
            if(!scheduler.DeclareShadowBuffer(custom_data_out_buffer_,
                                              0,CullCustomRowsBytes(),
                                              cull_stage,cull_access,true))
                return false;
        }

        if(!bone_offset_out_seeded_ && bone_offset_out_buffer_)
        {
            if(!scheduler.DeclareShadowBuffer(bone_offset_out_buffer_,
                                              0,CullBoneOffsetRowsBytes(),
                                              cull_stage,cull_access,true))
                return false;
        }

        if(GetCullDiagnosticRecordCapacity() != 0u && cull_diagnostic_buffer_)
        {
            if(!scheduler.DeclareShadowBuffer(cull_diagnostic_buffer_,0,0,
                                              cull_stage,cull_access,true))
                return false;
        }

        if (!batch_layout.HasMeshletBatch(0u))
            return true;

        return cluster_lod_.Declare(scheduler, batch_slot,
                                    output_stream == CullOutputStream::MainLate);
    }

    bool GPUCullSystem::SetupScheduledHZBReduction(FramePassScheduler &scheduler,
                                                   void *user_data)
    {
        auto *context = static_cast<ScheduledHZBReductionContext *>(user_data);
        GPUCullSystem *system = context ? context->system : nullptr;
        if(!system || !system->scheduled_hzb_depth_ || !system->hzb_depth_buffer_)
            return false;

        const FramePassTextureHandle depth_handle =
            scheduler.TrackTexture(system->scheduled_hzb_depth_);
        if(!depth_handle.IsValid()
            || !scheduler.UseTexture(depth_handle,
                                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL))
            return false;

        const FramePassBufferGroupHandle hzb_group =
            scheduler.TrackBufferGroup(0x485A4201u);

        if(!scheduler.UseBufferGroup(
               hzb_group,
               system->buffer_manager_->GetDeviceVkBuffer(system->hzb_depth_handle_),
               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_WRITE_BIT))
            return false;

        // S3：影子声明——精确 range，只进规划器。
        // aspect 必须与 legacy 声明同源（纹理真实 aspect），否则规划器会把
        // DEPTH 读与 DEPTH|STENCIL 写当成不同段，丢掉写者依赖。
        ::hgl::render::vulkan::SyncImageSubresource depth_range;
        depth_range.aspect      = system->scheduled_hzb_depth_->GetAspect();
        if(depth_range.aspect==0)
            depth_range.aspect  = VK_IMAGE_ASPECT_DEPTH_BIT;
        depth_range.base_mip    = 0;
        depth_range.level_count = system->scheduled_hzb_depth_->GetMipLevel() > 0
                                ? system->scheduled_hzb_depth_->GetMipLevel()
                                : 1u;
        depth_range.base_layer  = 0;
        depth_range.layer_count = 1u;

        if(!scheduler.DeclareShadowTexture(depth_handle,
                                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                           VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                                           VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                                           depth_range))
            return false;

        return scheduler.DeclareShadowBuffer(system->hzb_depth_buffer_,
                                             0,
                                             static_cast<uint64_t>(system->hzb_depth_buffer_->GetBufferSize()),
                                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                             VK_ACCESS_2_SHADER_WRITE_BIT,
                                             system->hzb_initialized_ ? false : true);
    }

    bool GPUCullSystem::RecordScheduledHZBReduction(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                    void *user_data)
    {
        auto *context = static_cast<ScheduledHZBReductionContext *>(user_data);
        GPUCullSystem *system = context ? context->system : nullptr;
        if (!system)
            return false;
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(system), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementBuild), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementBuild, profile_context);
        if (!system->RecordReduceToCmd(cmd,system->scheduled_hzb_depth_))
            return false;

        const uint32_t frame = system->context_
                             ? system->context_->Runner().GetFrameIndex()
                             : 0xFFFFFFFFu;
        if(system->hzb_stats_frame_ != frame)
        {
            system->hzb_stats_frame_ = frame;
            system->hzb_build_mask_ = 0u;
            system->hzb_reduce_count_ = 0u;
            const auto *camera = system->context_
                               ? system->context_->GetActiveCameraInfo()
                               : nullptr;
            system->hzb_stats_reversed_z_ = camera ? camera->use_reversed_z : false;
        }
        system->hzb_build_mask_ |= context->mask;
        ++system->hzb_reduce_count_;
        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           system->hzb_reduce_count_,
                                           reinterpret_cast<uint64_t>(system));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           system->GetHZBMipCount(),
                                           reinterpret_cast<uint64_t>(system));
        }
        return true;
    }

    bool GPUCullSystem::RecordReduceToCmd(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                           ::hgl::render::vulkan::Texture2D *depth_tex)
    {
        if(!cmd || !cmd->IsBegin() || !depth_tex)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] RecordReduceToCmd requires a recording command buffer and depth texture");
            return false;
        }

        if(depth_tex->GetImageLayout()!=VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && depth_tex->GetImageLayout()!=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] Scheduled depth texture was not transitioned to a sampled layout");
            return false;
        }

        return RecordHZBReduction(cmd,depth_tex,false);
    }

    bool GPUCullSystem::RecordHZBReduction(::hgl::render::vulkan::CommandBuffer *cmd,
                                            ::hgl::render::vulkan::Texture2D *depth,
                                            const bool transition_depth_layout)
    {
        if(!cmd || !context_ || !hzb_compute_pipeline_ || !hzb_depth_buffer_ || !depth)
            return false;

        auto *gc = context_->Environment().GetGraphicsContext();
        auto *bindless = gc ? gc->GetBindlessTextureManager() : nullptr;
        if(!bindless || !bindless->IsValid())
            return false;

        const VkImage depth_image = depth->GetImage();
        const VkImageLayout old_depth_layout = depth->GetImageLayout();
        if (depth_image == VK_NULL_HANDLE || old_depth_layout == VK_IMAGE_LAYOUT_UNDEFINED)
            return false;

        if(!transition_depth_layout
            && old_depth_layout!=VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && old_depth_layout!=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            return false;

        const uint32_t depth_handle = bindless->RegisterTexture(depth);
        if (depth_handle == 0)
            return false;

        const VkImageAspectFlags aspect_mask = depth->GetAspect();
        if(transition_depth_layout)
        {
            VkImageSubresourceRange range{};
            range.aspectMask = aspect_mask;
            range.baseMipLevel = 0;
            range.levelCount = 1;
            range.baseArrayLayer = 0;
            range.layerCount = 1;
            cmd->ImageMemoryBarrier2(depth_image,
                                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                                         | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                     VK_ACCESS_2_SHADER_READ_BIT,
                                     old_depth_layout,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     range);
            depth->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }

        struct HZBPushConstants
        {
            uint64_t hzb_addr;
            uint32_t depth_handle;
            uint32_t sampler_index;
            uint32_t mip_index;
            uint32_t src_offset;
            uint32_t dst_offset;
            uint32_t src_width;
            uint32_t src_height;
            uint32_t dst_width;
            uint32_t dst_height;
            uint32_t reversed_z;
        };
        static_assert(sizeof(HZBPushConstants)==48u,
                      "HZB reduction push constant layout mismatch");

        // R0：HZB 归约前输出一次用途登记摘要（仅 ULRE_USE_TRACE 启用时有效）。
        cmd->GetUseSet().LogUseTraceSummary("hzb-reduce",false);

        // C03：登记管线本体 Read 用途，失败即放弃本次派发。
        if (!detail::RecordPipelineReadUse(cmd, hzb_compute_pipeline_handle_, "hzb-reduce"))
            return false;

        // c24a-texture-use-reg：HZB 归约逐 mip 采样这张深度纹理 ⇒ 登记纹理本体 Read 用途。
        // 没有它，纹理退休侧对「归约命令仍在飞时采样它」完全无证可查。
        {
            const ::hgl::render::vulkan::FrameDiag depth_use =
                RecordComputeTextureUse(cmd, depth, ::hgl::render::vulkan::ResourceUsage::Read);

            if (!depth_use.Ok())
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] HZB 深度纹理用途登记被拒 status={} reason={}",
                          ::hgl::render::vulkan::FrameSubmitStatusName(depth_use.status),
                          depth_use.reason ? depth_use.reason : "");
                return false;
            }
        }

        bindless->BindToCmd(static_cast<VkCommandBuffer>(*cmd),
                            hzb_compute_pipeline_->GetPipelineLayout(),
                            0,
                            VK_PIPELINE_BIND_POINT_COMPUTE);
        cmd->BindPipeline(hzb_compute_pipeline_);

        // 归约极值方向必须跟随相机深度约定（reversed-Z 取 min，普通 Z 取 max）。
        const auto *hzb_camera = context_ ? context_->GetActiveCameraInfo() : nullptr;
        const uint32_t hzb_reversed_z =
            (hzb_camera && hzb_camera->use_reversed_z) ? 1u : 0u;

        // R1-F：归约缓冲在循环前一次性登记真实的读写持有（HZB 逐 mip 写目标/读上级）；
        // 不再每个 mip 重复登记，也不因写后读冲突而依赖忽略返回值。
        if(!RequireComputeUse(cmd,buffer_manager_,hzb_depth_handle_,::hgl::render::vulkan::ResourceUsage::Write).Ok()
         || !RequireComputeUse(cmd,buffer_manager_,hzb_depth_handle_,::hgl::render::vulkan::ResourceUsage::Read).Ok())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] HZB buffer use rejected; abort reduction");
            return false;
        }

        cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(hzb_depth_handle_),
                                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_WRITE_BIT);

        for (uint32_t mip = 0; mip < hzb_mip_count_; ++mip)
        {
            const uint32_t src_mip = mip > 0u ? mip - 1u : 0u;
            const uint32_t dst_width =
                HZBDiagnosticOracle::CalcMipWidth(hzb_width_, mip);
            const uint32_t dst_height =
                HZBDiagnosticOracle::CalcMipHeight(hzb_height_, mip);
            const uint32_t src_width =
                HZBDiagnosticOracle::CalcMipWidth(hzb_width_, src_mip);
            const uint32_t src_height =
                HZBDiagnosticOracle::CalcMipHeight(hzb_height_, src_mip);
            const uint32_t src_offset =
                HZBDiagnosticOracle::CalcMipOffset(src_mip, hzb_width_, hzb_height_);
            const uint32_t dst_offset =
                HZBDiagnosticOracle::CalcMipOffset(mip, hzb_width_, hzb_height_);

            HZBPushConstants pc{};
            pc.hzb_addr = hzb_depth_addr_;
            pc.depth_handle = depth_handle;
            pc.sampler_index = 7u;
            pc.mip_index = mip;
            pc.src_offset = src_offset;
            pc.dst_offset = dst_offset;
            pc.src_width = src_width;
            pc.src_height = src_height;
            pc.dst_width = dst_width;
            pc.dst_height = dst_height;
            pc.reversed_z = hzb_reversed_z;

            vkCmdPushConstants(static_cast<VkCommandBuffer>(*cmd),
                               hzb_compute_pipeline_->GetPipelineLayout(),
                               VK_SHADER_STAGE_COMPUTE_BIT,
                               0,
                               sizeof(pc),
                               &pc);
            // R1-F：持有与读写掩码已在归约循环前建立；这里只保留真实逐 mip
            // dispatch 与屏障，不再重复登记。深度纹理是纹理资源而非 BufferHandle。
            cmd->Dispatch((dst_width + 7u) >> 3,
                          (dst_height + 7u) >> 3, 1);

            if (mip + 1u < hzb_mip_count_)
            {
                cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(hzb_depth_handle_),
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                          VK_ACCESS_2_SHADER_WRITE_BIT,
                                          VK_ACCESS_2_SHADER_READ_BIT);
            }
        }

        // 后置屏障保留（S5 结论）：本 HZB 的两个消费者中，
        //  · cull shader 经 device-address 采样 → 已由 S5 的 per-buffer 计划边
        //    （COMPUTE WRITE → COMPUTE READ）覆盖；
        //  · ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer 用独立 transfer 命令读回（诊断捕获），
        //    计划器不覆盖 transfer 读，只有这里的 ALL_COMMANDS 能表达。
        // 因此按"未覆盖消费者保留旧屏障"的规则，这条屏障不删；重复覆盖无害。
        cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(hzb_depth_handle_),
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                  VK_ACCESS_2_SHADER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT);

        // 诊断调用点可能位于帧中任意位置（当前：cull 派发批内）。把主深度布局恢复成
        // 调用前的状态，避免污染后续附件绑定的布局假设。
        if (transition_depth_layout
            && depth_image != VK_NULL_HANDLE
            && old_depth_layout != VK_IMAGE_LAYOUT_UNDEFINED
            && old_depth_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        {
            VkImageSubresourceRange restore_range{};
            restore_range.aspectMask = aspect_mask;
            restore_range.baseMipLevel = 0;
            restore_range.levelCount = 1;
            restore_range.baseArrayLayer = 0;
            restore_range.layerCount = 1;
            cmd->ImageMemoryBarrier2(depth_image,
                                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                     VK_ACCESS_2_SHADER_READ_BIT,
                                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     old_depth_layout,
                                     restore_range);
            depth->SetImageLayout(old_depth_layout);
        }

        hzb_initialized_ = true;
        return true;
    }

    bool GPUCullSystem::CreateOutputBuffers()
    {
        if (!device_) return false;

        // 可见实体索引表（uint32_t * kMaxVisibleEntities）
        visible_indices_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.VisibleIndices",
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
            kMaxVisibleEntities * sizeof(uint32_t),
            kMaxVisibleEntities * sizeof(uint32_t),
            nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto,
            ::hgl::render::vulkan::SharingMode::Exclusive
        );
        if (!visible_indices_buffer_) return false;
        visible_indices_handle_ = buffer_manager_->RegisterDeviceBuffer(visible_indices_buffer_);
        if (!visible_indices_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(visible_indices_buffer_); visible_indices_buffer_=nullptr; return false; }
        visible_indices_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(visible_indices_handle_).Resolve();

        // 间接绘制命令表（::hgl::render::vulkan::IndirectMeshTaskBuffer）
        // VkDrawMeshTasksIndirectCommandEXT = { groupCountX, groupCountY, groupCountZ }
        // 每个物理输出流都有独立的 batch-command block；MainLate 不得覆盖 MainEarly。
        indirect_commands_buffer_ = device_->CreateIndirectMeshTaskBuffer(
            kCullOutputCommandCount,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto,
            "GPUCullSystem.IndirectCommands",
            // T5：ICB 现在**每桶一条命令、每帧先清零再原子累加实例数** ⇒ 必须带
            // TRANSFER_DST（`vkCmdFillBuffer` 的 VUID-vkCmdFillBuffer-dstBuffer-00031）。
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
        );
        if (!indirect_commands_buffer_) return false;
        indirect_commands_handle_ = buffer_manager_->RegisterDeviceBuffer(indirect_commands_buffer_);
        if (!indirect_commands_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(indirect_commands_buffer_); indirect_commands_buffer_=nullptr; return false; }
        indirect_commands_addr_ = buffer_manager_->GetIndirectBufferAddressAligned16(indirect_commands_handle_).Resolve();

        // 可见计数（每个 CullOutputStream 一个 u32，末尾填充到 16B 对齐）
        // ⚠ usage 必带 TRANSFER_DST：T3g 起计数清零走 `vkCmdFillBuffer`
        //（VUID-vkCmdFillBuffer-dstBuffer-00031：dst 必须建缓冲时就带该位）
        draw_count_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.DrawCount",
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
            kDrawCountBufferBytes,
            kDrawCountBufferBytes,
            nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto,
            ::hgl::render::vulkan::SharingMode::Exclusive
        );
        if (!draw_count_buffer_) return false;
        draw_count_handle_ = buffer_manager_->RegisterDeviceBuffer(draw_count_buffer_);
        if (!draw_count_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(draw_count_buffer_); draw_count_buffer_=nullptr; return false; }
        draw_count_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(draw_count_handle_).Resolve();

        // ── 形态 B（T3f-2）gather 输出表：输入 pass 两块 + MainLate 独立第三扇区 ──
        // 行距契约（与着色器镜像逐字段一致，§8.2d 的"读真源零复制"口径）：
        //   l2w_out  = uint32 × 4 B/行；cmds_out = MeshDrawCommand 8 B/行；
        //   mtl_out  = MaterialInstanceAddresses 24 B/行（含 64 位接收者 owner）。
        // usage：STORAGE（CS 写）+ INDIRECT（icb/count 已有；三张行表被 mesh shader
        // 经 BDA 解引用 ⇒ SHADER_DEVICE_ADDRESS 必带，与 §7.6 设备地址纪律一致）。
        const VkDeviceSize l2w_bytes  = VkDeviceSize(kCullOutputRows) * sizeof(uint32_t);
        const VkDeviceSize cmds_bytes = VkDeviceSize(kCullOutputCommandCount) * 8; // MeshDrawCommand
        const VkDeviceSize mtl_bytes  = VkDeviceSize(kCullOutputRows)
                                      * sizeof(::hgl::mtl::MaterialInstanceAddresses);
        const VkDeviceSize custom_data_bytes = VkDeviceSize(kCullOutputRows) * 16; // InstanceCustomData (16 B)

        ::hgl::render::vulkan::BufferUsageFlags gather_usage =
            ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
        if (ULRE_DEBUG_ON(DebugBridge))
            gather_usage |= ::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc;

        l2w_out_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.L2WOut", gather_usage, l2w_bytes, l2w_bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!l2w_out_buffer_) return false;
        l2w_out_handle_ = buffer_manager_->RegisterDeviceBuffer(l2w_out_buffer_);
        if (!l2w_out_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(l2w_out_buffer_); l2w_out_buffer_=nullptr; return false; }
        l2w_out_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(l2w_out_handle_).Resolve();

        cmds_out_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.CmdsOut", gather_usage, cmds_bytes, cmds_bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!cmds_out_buffer_) return false;
        cmds_out_handle_ = buffer_manager_->RegisterDeviceBuffer(cmds_out_buffer_);
        if (!cmds_out_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(cmds_out_buffer_); cmds_out_buffer_=nullptr; return false; }
        cmds_out_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(cmds_out_handle_).Resolve();

        mtl_out_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.MtlOut", gather_usage, mtl_bytes, mtl_bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!mtl_out_buffer_) return false;
        mtl_out_handle_ = buffer_manager_->RegisterDeviceBuffer(mtl_out_buffer_);
        if (!mtl_out_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(mtl_out_buffer_); mtl_out_buffer_=nullptr; return false; }
        mtl_out_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(mtl_out_handle_).Resolve();

        // ⚠ usage 必带 TRANSFER_DST：首帧派发时用 `vkCmdFillBuffer` 把整表充填为中性色
        //（1,1,1,1）。VUID-vkCmdFillBuffer-dstBuffer-00031：dst 必须建缓冲时就带该位。
        custom_data_out_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.CustomDataOut",
            gather_usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            custom_data_bytes, custom_data_bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!custom_data_out_buffer_) return false;
        custom_data_out_handle_ = buffer_manager_->RegisterDeviceBuffer(custom_data_out_buffer_);
        if (!custom_data_out_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(custom_data_out_buffer_); custom_data_out_buffer_=nullptr; return false; }
        custom_data_out_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(custom_data_out_handle_).Resolve();

        const VkDeviceSize bone_offset_bytes = CullBoneOffsetRowsBytes();
        bone_offset_out_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.BoneOffsetOut",
            gather_usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            bone_offset_bytes, bone_offset_bytes, nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!bone_offset_out_buffer_) return false;
        bone_offset_out_handle_ = buffer_manager_->RegisterDeviceBuffer(bone_offset_out_buffer_);
        if (!bone_offset_out_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(bone_offset_out_buffer_); bone_offset_out_buffer_=nullptr; return false; }
        bone_offset_out_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(bone_offset_out_handle_).Resolve();

        // Meshlet work-item pool（每帧槽一份，32 B/项，初值全零）。
        // Capacity is fixed by kMeshletWorkItemCapacity; overflow must be diagnosed and fail the batch,
        // never silently truncate.
        {
            const VkDeviceSize item_bytes =
                VkDeviceSize(kMeshletWorkItemCapacity) * sizeof(scene::ssbo::MeshletWorkItem);
            const VkDeviceSize work_item_bytes =
                item_bytes * VkDeviceSize(kCullSubmissionSlots);
            hgl::ValueArray<hgl::uint8> work_item_init;
            if (!work_item_init.Resize(static_cast<int>(work_item_bytes)))
                return false;
            hgl::mem_fill(work_item_init.GetData(), hgl::uint8(0),
                          static_cast<size_t>(work_item_init.GetCount()));
            meshlet_work_item_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.MeshletWorkItems",
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                    | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                work_item_bytes, work_item_bytes, work_item_init.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!meshlet_work_item_buffer_)
                return false;
            meshlet_work_item_handle_ = buffer_manager_->RegisterDeviceBuffer(meshlet_work_item_buffer_);
            if (!meshlet_work_item_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(meshlet_work_item_buffer_); meshlet_work_item_buffer_=nullptr; return false; }
            meshlet_work_item_addr_ =
                buffer_manager_->GetDeviceBufferAddressAligned16(meshlet_work_item_handle_).Resolve();

            hgl::ValueArray<uint32_t> meshlet_work_item_count_init;
            if (!meshlet_work_item_count_init.Resize(
                    static_cast<int>(4u * kCullSubmissionSlots)))
                return false;
            uint32_t *count_init =
                meshlet_work_item_count_init.GetData();
            hgl::mem_fill(count_init, uint32_t(0),
                          static_cast<size_t>(meshlet_work_item_count_init.GetCount()));
            for (uint32_t slot = 0; slot < kCullSubmissionSlots; ++slot)
            {
                const int base = static_cast<int>(slot * 4u);
                count_init[base + 2] = kMeshletWorkItemCapacity;
            }

            meshlet_work_item_count_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.MeshletWorkItemCount",
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                    | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                VkDeviceSize(kMeshletWorkItemCountSlotBytes) * kCullSubmissionSlots,
                VkDeviceSize(kMeshletWorkItemCountSlotBytes) * kCullSubmissionSlots,
                count_init,
                ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!meshlet_work_item_count_buffer_)
                return false;
            meshlet_work_item_count_handle_ = buffer_manager_->RegisterDeviceBuffer(meshlet_work_item_count_buffer_);
            if (!meshlet_work_item_count_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(meshlet_work_item_count_buffer_); meshlet_work_item_count_buffer_=nullptr; return false; }
            meshlet_work_item_count_addr_ =
                buffer_manager_->GetDeviceBufferAddressAligned16(meshlet_work_item_count_handle_).Resolve();
        }

        {
            const VkDeviceSize item_bytes =
                VkDeviceSize(kLateMeshletWorkItemCapacity)
                * sizeof(scene::ssbo::MeshletWorkItem);
            const VkDeviceSize work_item_bytes =
                item_bytes * VkDeviceSize(kCullSubmissionSlots);
            hgl::ValueArray<hgl::uint8> work_item_init;
            if(!work_item_init.Resize(static_cast<int>(work_item_bytes)))
                return false;
            hgl::mem_fill(work_item_init.GetData(),hgl::uint8(0),
                          static_cast<size_t>(work_item_init.GetCount()));

            late_meshlet_work_item_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.LateMeshletWorkItems",
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                    | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                    | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                work_item_bytes,work_item_bytes,work_item_init.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto,::hgl::render::vulkan::SharingMode::Exclusive);
            if(!late_meshlet_work_item_buffer_)
                return false;
            late_meshlet_work_item_handle_ = buffer_manager_->RegisterDeviceBuffer(late_meshlet_work_item_buffer_);
            if (!late_meshlet_work_item_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(late_meshlet_work_item_buffer_); late_meshlet_work_item_buffer_=nullptr; return false; }
            late_meshlet_work_item_addr_ =
                buffer_manager_->GetDeviceBufferAddressAligned16(late_meshlet_work_item_handle_).Resolve();

            hgl::ValueArray<uint32_t> count_init;
            if(!count_init.Resize(static_cast<int>(4u * kCullSubmissionSlots)))
                return false;
            hgl::mem_fill(count_init.GetData(),uint32_t(0),
                          static_cast<size_t>(count_init.GetCount()));
            for(uint32_t slot=0;slot<kCullSubmissionSlots;++slot)
                count_init[static_cast<int>(slot*4u+2u)] = kLateMeshletWorkItemCapacity;

            const VkDeviceSize count_bytes =
                VkDeviceSize(kMeshletWorkItemCountSlotBytes) * kCullSubmissionSlots;
            late_meshlet_work_item_count_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.LateMeshletWorkItemCount",
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                    | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                    | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                count_bytes,count_bytes,count_init.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto,::hgl::render::vulkan::SharingMode::Exclusive);
            if(!late_meshlet_work_item_count_buffer_)
                return false;
            late_meshlet_work_item_count_handle_ = buffer_manager_->RegisterDeviceBuffer(late_meshlet_work_item_count_buffer_);
            if (!late_meshlet_work_item_count_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(late_meshlet_work_item_count_buffer_); late_meshlet_work_item_count_buffer_=nullptr; return false; }
            late_meshlet_work_item_count_addr_ =
                buffer_manager_->GetDeviceBufferAddressAligned16(late_meshlet_work_item_count_handle_).Resolve();
        }

        {
            const VkDeviceSize diagnostic_bytes =
                kCullDiagnosticSlotBytes * VkDeviceSize(kCullSubmissionSlots);
            cull_diagnostic_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.CullDiagnostic",
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                    | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                diagnostic_bytes, diagnostic_bytes, nullptr,
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!cull_diagnostic_buffer_)
                return false;
            cull_diagnostic_handle_ = buffer_manager_->RegisterDeviceBuffer(cull_diagnostic_buffer_);
            if (!cull_diagnostic_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(cull_diagnostic_buffer_); cull_diagnostic_buffer_=nullptr; return false; }
            cull_diagnostic_addr_ =
                buffer_manager_->GetDeviceBufferAddressAligned16(cull_diagnostic_handle_).Resolve();
#if ULRE_ENABLE_DEBUG_BRIDGE
            if (ULRE_DEBUG_ON(DebugBridge))
            {
                cull_diagnostic_capture_id_ =
                    ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                        cull_diagnostic_buffer_,
                        "GPUCullSystem.CullDiagnostic");
                if (!cull_diagnostic_capture_id_)
                    MLogErrorF(ECSCull,"[GPUCullSystem] Failed to register diagnostic buffer capture");
            }
#endif
        }

        // ── T3i（③ 多批）：批标签 / 分区 / 每批计数（按帧槽分份；CPU 只写当前份）──
        // tag = kSlots × kMaxVisibleEntities × u32；info = kSlots × kArenaPasses × kBatchBlockStride × 8 B；
        // counter = kSlots × kArenaPasses × kBatchBlockStride × u32（每块末位 = 该块 overflow 槽）。
        // usage：STORAGE（CS 读写）+ SHADER_DEVICE_ADDRESS（BDA 下发）；counter 另带
        // TRANSFER_DST（cull cmd 内 FillBuffer 清零，VUID-vkCmdFillBuffer-dstBuffer-00031）。
        // T4c2 同族：标签表**按 pass 分块**（块步长 = kMaxVisibleEntities，与实体 4-ID 表同口径）。
        // 此前只有帧槽维度 => 一帧内两个 pass 共用一张表，而 `BeginBatchTagWrite` 整表清空重填
        // => 后装配的 pass 盖掉先装配的标签 => 静止物体按**另一 pass 的批索引**写行 =>
        // 挤进批 0（其 capacity=1）=> 切片溢出、该行被丢
        //（实测 AlphaTestShadow/CascadeShadowMap 每图一帧地面消失；见计划 §11.9）。
        const VkDeviceSize tag_slot_bytes     = VkDeviceSize(kArenaPasses * kMaxVisibleEntities) * sizeof(uint32_t);
        const VkDeviceSize info_slot_bytes    = VkDeviceSize(kArenaPasses * kBatchBlockStride) * sizeof(BatchLayoutStaging::Row);
        const VkDeviceSize counter_slot_bytes =
            VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride) * sizeof(uint32_t);
        const VkDeviceSize batch_slots        = VkDeviceSize(kCullSubmissionSlots);

        ::hgl::render::vulkan::BufferUsageFlags batch_usage =
            ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
        if (ULRE_DEBUG_ON(DebugBridge))
            batch_usage |= ::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc;

        // ── T4c-ini：三个按帧槽分份的缓冲**建缓冲即填初值** ──────────────────────
        // 每个帧槽的布局只在"轮到它的那一帧"才被写；未写过的槽（头几帧 / 离屏 RT 的槽 4/5）
        // 若被当成有效布局 ⇒ gather 按垃圾 `capacity`/`row_base` 往**共享竞技场**写行；
        // 主帧侧则表现为"布局未初始化 ⇒ count=0 ⇒ 该帧不画"（实测 AlphaTestShadow 第 1 帧）。
        // 约定：标签初值 = `kInvalidBatchTag`（cull 直接跳过）；布局/计数初值 = 0
        // （`capacity == 0` ⇒ 该 pass 该批跳过，与"未接管"同口径）。
        std::vector<uint32_t> tag_init(tag_slot_bytes * batch_slots / sizeof(uint32_t),
                                       GPUCullSystem::kInvalidBatchTag);
        std::vector<uint8_t>  zero_init(size_t(info_slot_bytes * batch_slots), 0);
        std::vector<uint8_t>  counter_zero_init(size_t(counter_slot_bytes * batch_slots), 0);

        batch_tag_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.BatchTag", batch_usage,
            tag_slot_bytes * batch_slots, tag_slot_bytes * batch_slots, tag_init.data(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!batch_tag_buffer_) return false;
        batch_tag_handle_ = buffer_manager_->RegisterDeviceBuffer(batch_tag_buffer_);
        if (!batch_tag_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(batch_tag_buffer_); batch_tag_buffer_=nullptr; return false; }
        batch_tag_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(batch_tag_handle_).Resolve();

        batch_info_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.BatchInfo", batch_usage,
            info_slot_bytes * batch_slots, info_slot_bytes * batch_slots, zero_init.data(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!batch_info_buffer_) return false;
        batch_info_handle_ = buffer_manager_->RegisterDeviceBuffer(batch_info_buffer_);
        if (!batch_info_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(batch_info_buffer_); batch_info_buffer_=nullptr; return false; }
        batch_info_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(batch_info_handle_).Resolve();

        // ⚠ 必带 INDIRECT_BUFFER：本缓冲当 `vkCmdDrawMeshTasksIndirectCountEXT` 的
        // countBuffer 用（VUID-vkCmdDrawMeshTasksIndirectCountEXT-countBuffer-02715）；
        // 另需 TRANSFER_DST 供 cull cmd 内 FillBuffer 清零。
        batch_counter_buffer_ = device_->CreateBuffer(
            "GPUCullSystem.BatchCounter",
            batch_usage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            counter_slot_bytes * batch_slots, counter_slot_bytes * batch_slots, counter_zero_init.data(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
        if (!batch_counter_buffer_) return false;
        batch_counter_handle_ = buffer_manager_->RegisterDeviceBuffer(batch_counter_buffer_);
        if (!batch_counter_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(batch_counter_buffer_); batch_counter_buffer_=nullptr; return false; }
        batch_counter_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(batch_counter_handle_).Resolve();

        MLogInfoF(ECSCull,"[GPUCullSystem] T3i batch buffers ready: tag={:p} info={:p} counter={:p}（slots={}, max_batches={}）",
                 (void*)batch_tag_addr_, (void*)batch_info_addr_, (void*)batch_counter_addr_,
                 uint32_t(kCullSubmissionSlots), kMaxBatches);

        // ── T3.1：GPU 模型展开竞技场（按帧槽分份；CPU 每帧写当前槽）──
        // 槽内容 = 头部（`scene::ModelExpansionArena`）+ 实体桶组基址表（u32 一行）。
        {
            const VkDeviceSize arena_slot_bytes = kExpansionSlotBytes;
            const VkDeviceSize arena_bytes = arena_slot_bytes * VkDeviceSize(kCullSubmissionSlots)
                                           * VkDeviceSize(kArenaPasses);
            std::vector<uint8_t> arena_init(size_t(arena_bytes), 0);

            // 实体桶组基址表初值 = 哨兵（"该实体本帧未分配模板素材桶组"）
            // 二级组基址表同理（"该组本 pass 不参与渲染"）。
            for (uint32_t s = 0; s < uint32_t(kCullSubmissionSlots * kArenaPasses); ++s)
            {
                uint8_t *slot_base = arena_init.data() + size_t(arena_slot_bytes) * s;
                // Every slice header publishes the pass stride so the shader can
                // derive pass-local arena addresses even before pass 0 is written.
                auto *hdr = reinterpret_cast<scene::ModelExpansionArena *>(slot_base);
                hdr->batch_padding = GetExpansionArenaPassStrideValue();

                uint32_t *table = reinterpret_cast<uint32_t *>(
                    slot_base + size_t(kExpansionHeaderBytes));

                for (uint32_t r = 0; r < scene::kModelExpansionMaxBucketBaseRows; ++r)
                    table[r] = scene::kModelExpansionInvalidBucketBase;

                auto *group_table = reinterpret_cast<math::Vector4u *>(
                    slot_base + size_t(kExpansionGroupBucketOffset));

                for (uint32_t r = 0; r < scene::kModelExpansionMaxGroupBucketSlots; ++r)
                    group_table[r] = {scene::kModelExpansionInvalidBucketBase, 0u, 0u, 0u};
            }

            expansion_arena_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelExpansionArena",
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | (ULRE_DEBUG_ON(DebugBridge) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                arena_bytes, arena_bytes, arena_init.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!expansion_arena_buffer_) return false;
            expansion_arena_handle_ = buffer_manager_->RegisterDeviceBuffer(expansion_arena_buffer_);
            if (!expansion_arena_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(expansion_arena_buffer_); expansion_arena_buffer_=nullptr; return false; }
            expansion_arena_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(expansion_arena_handle_).Resolve();

            model_group_routes.Create();

            MLogInfoF(ECSCull,"[GPUCullSystem] T3.1 model expansion arena ready: addr={:p}（slots={}, passes={}, slot_bytes={}, bucket_base_rows={}, group_slots={}）",
                     (void*)expansion_arena_addr_, uint32_t(kCullSubmissionSlots),
                     uint32_t(kArenaPasses), (unsigned long long)arena_slot_bytes,
                     scene::kModelExpansionMaxBucketBaseRows, scene::kModelExpansionMaxGroupBucketSlots);
        }

        // ── C3a：GPU 批次分类输出区（按帧槽 × pass 分份）──
        // decisions = 32 B × kModelBatchGpuDecisionCapacity
        // rows      = 64 B × kModelBatchGpuProxyRowCapacity
        // commands  = 12 B × kModelBatchGpuMaxSegments（INDIRECT_BUFFER）
        // counters  = 4 B × kModelBatchGpuCounterCount
        {
            const VkDeviceSize per_pass_decision = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                                 * sizeof(scene::ModelBatchDecision);
            const VkDeviceSize per_pass_row = VkDeviceSize(scene::kModelBatchGpuProxyRowCapacity)
                                            * sizeof(scene::ssbo::InstanceTransformRow);
            const VkDeviceSize per_pass_command = VkDeviceSize(scene::kModelBatchGpuMaxSegments)
                                                * sizeof(VkDrawMeshTasksIndirectCommandEXT);
            const VkDeviceSize per_pass_counter = VkDeviceSize(scene::kModelBatchGpuCounterCount)
                                                * sizeof(uint32_t);
            const VkDeviceSize regions = VkDeviceSize(kCullSubmissionSlots) * VkDeviceSize(kArenaPasses);
            const ::hgl::render::vulkan::BufferUsageFlags output_usage =
                batch_usage | ::hgl::render::vulkan::BufferUsageFlagBits::eTransferDst;
            const ::hgl::render::vulkan::BufferUsageFlags command_usage =
                output_usage | ::hgl::render::vulkan::BufferUsageFlagBits::eIndirectBuffer;
            std::vector<uint8_t> zero_decision(size_t(per_pass_decision * regions), 0);
            std::vector<uint8_t> zero_row(size_t(per_pass_row * regions), 0);
            std::vector<uint8_t> zero_command(size_t(per_pass_command * regions), 0);
            std::vector<uint8_t> zero_counter(size_t(per_pass_counter * regions), 0);

            model_batch_decision_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchDecisions",
                output_usage | ::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc,
                per_pass_decision * regions, per_pass_decision * regions, zero_decision.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_decision_buffer_) return false;
            model_batch_decision_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_decision_buffer_);
            if (!model_batch_decision_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_decision_buffer_); model_batch_decision_buffer_=nullptr; return false; }
            model_batch_decision_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_decision_handle_).Resolve();

            model_batch_row_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchRows", output_usage,
                per_pass_row * regions, per_pass_row * regions, zero_row.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_row_buffer_) return false;
            model_batch_row_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_row_buffer_);
            if (!model_batch_row_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_row_buffer_); model_batch_row_buffer_=nullptr; return false; }
            model_batch_row_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_row_handle_).Resolve();

            model_batch_command_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchCommands", command_usage,
                per_pass_command * regions, per_pass_command * regions, zero_command.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_command_buffer_) return false;
            model_batch_command_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_command_buffer_);
            if (!model_batch_command_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_command_buffer_); model_batch_command_buffer_=nullptr; return false; }
            model_batch_command_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_command_handle_).Resolve();

            model_batch_counter_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchCounters", output_usage,
                per_pass_counter * regions, per_pass_counter * regions, zero_counter.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_counter_buffer_) return false;
            model_batch_counter_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_counter_buffer_);
            if (!model_batch_counter_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_counter_buffer_); model_batch_counter_buffer_=nullptr; return false; }
            model_batch_counter_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_counter_handle_).Resolve();

            // D5b: per-view, read/write separated history (history_key validated).
            const VkDeviceSize history_stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                              * sizeof(scene::ModelBatchHistoryEntry);
            const VkDeviceSize history_total = history_stride * 2u
                                            * VkDeviceSize(kModelBatchHistoryViewSlots)
                                            * VkDeviceSize(kArenaPasses);
            ClearModelBatchHistoryState();
            std::vector<uint8_t> zero_history(size_t(history_total), 0);
            model_batch_history_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchHistory", output_usage,
                history_total, history_total, zero_history.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_history_buffer_) return false;
            model_batch_history_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_history_buffer_);
            if (!model_batch_history_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_history_buffer_); model_batch_history_buffer_=nullptr; return false; }
            model_batch_history_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_history_handle_).Resolve();

            // G2c: per-request ready bitmap table uploaded alongside classify params.
            const VkDeviceSize ready_bitmap_slot_bytes =
                VkDeviceSize(scene::kModelBatchGpuMaxClassifyBatches)
                * sizeof(scene::impostor::ImpostorReadyBitmap);
            const VkDeviceSize ready_bitmap_total = ready_bitmap_slot_bytes * regions;
            std::vector<uint8_t> zero_ready_bitmap(size_t(ready_bitmap_total), 0);
            model_batch_ready_bitmap_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchReadyBitmaps", output_usage,
                ready_bitmap_total, ready_bitmap_total, zero_ready_bitmap.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_ready_bitmap_buffer_) return false;
            model_batch_ready_bitmap_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_ready_bitmap_buffer_);
            if (!model_batch_ready_bitmap_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_ready_bitmap_buffer_); model_batch_ready_bitmap_buffer_=nullptr; return false; }
            model_batch_ready_bitmap_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_ready_bitmap_handle_).Resolve();

            // F1: sidecar observation intent records, independent from color visibility.
            const VkDeviceSize observation_stride =
                VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                * sizeof(scene::ModelBatchObservationRecord);
            const VkDeviceSize observation_total =
                VkDeviceSize(kCullSubmissionSlots) * observation_stride;
            hgl::ValueArray<uint8_t> zero_observation;
            zero_observation.Resize(static_cast<int>(observation_total));
            model_batch_observation_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchObservation", output_usage,
                observation_total, observation_total, zero_observation.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_observation_buffer_) return false;
            model_batch_observation_handle_ =
                buffer_manager_->RegisterDeviceBuffer(model_batch_observation_buffer_);
            if (!model_batch_observation_handle_.IsValid())
            {
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_observation_buffer_);
                model_batch_observation_buffer_ = nullptr;
                return false;
            }
            model_batch_observation_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(
                model_batch_observation_handle_).Resolve();

            // G3: bounded per-frame demand feedback packets (header + 2048-bit bitmap).
            const VkDeviceSize demand_total =
                VkDeviceSize(kCullSubmissionSlots) * VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes);
            hgl::ValueArray<uint8_t> zero_demand;
            zero_demand.Resize(int(demand_total));
            model_batch_demand_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchDemand", output_usage | ::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc,
                demand_total, demand_total, zero_demand.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_demand_buffer_) return false;
            model_batch_demand_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_demand_buffer_);
            if (!model_batch_demand_handle_.IsValid()) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_demand_buffer_); model_batch_demand_buffer_=nullptr; return false; }
            model_batch_demand_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_demand_handle_).Resolve();
            for (uint32_t s = 0u; s < kCullSubmissionSlots; ++s)
                model_batch_demand_selected_[s] = 0u;
            const VkDeviceSize feedback_total =
                VkDeviceSize(scene::impostor::kImpostorDemandFeedbackRingSlots)
                * VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes);
            model_batch_demand_feedback_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchDemandFeedback",
                ::hgl::render::vulkan::BufferUsageFlagBits::eTransferDst,
                feedback_total, feedback_total, nullptr,
                ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible, ::hgl::render::vulkan::SharingMode::Exclusive,
                ::hgl::render::vulkan::BufferUpdateClass::Default);
            if (!model_batch_demand_feedback_buffer_) return false;
            model_batch_demand_feedback_handle_ =
                buffer_manager_->RegisterDeviceBuffer(model_batch_demand_feedback_buffer_);
            if (!model_batch_demand_feedback_handle_.IsValid())
            {
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_demand_feedback_buffer_);
                model_batch_demand_feedback_buffer_ = nullptr;
                return false;
            }
            for (ModelBatchDemandFeedbackSlot &feedback_slot : model_batch_demand_feedback_slots_)
                feedback_slot = ModelBatchDemandFeedbackSlot{};
            model_batch_demand_feedback_recording_slot_ = UINT32_MAX;

            // D0a: per-slot classify params table (one row per active batch).
            const VkDeviceSize params_slot_bytes =
                VkDeviceSize(scene::kModelBatchGpuMaxClassifyBatches)
                * sizeof(scene::ModelBatchClassifyParams);
            const VkDeviceSize params_total = params_slot_bytes * VkDeviceSize(kCullSubmissionSlots)
                                            * VkDeviceSize(kArenaPasses);
            std::vector<uint8_t> zero_params(size_t(params_total), 0);
            model_batch_params_buffer_ = device_->CreateBuffer(
                "GPUCullSystem.ModelBatchClassifyParams", output_usage,
                params_total, params_total, zero_params.data(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!model_batch_params_buffer_) return false;
            model_batch_params_handle_ = buffer_manager_->RegisterDeviceBuffer(model_batch_params_buffer_);
            if (!model_batch_params_handle_.IsValid()) { hgl::render::vulkan::BufferLifecycleAccess::Destroy(model_batch_params_buffer_); model_batch_params_buffer_=nullptr; return false; }
            model_batch_params_addr_ = buffer_manager_->GetDeviceBufferAddressAligned16(model_batch_params_handle_).Resolve();

            model_batch_output_ready_ = true;
            MLogInfoF(ECSCull,"[GPUCullSystem] C3a model batch output ready: decision={:p} row={:p} command={:p} counter={:p}（slots={}, passes={}）",
                     (void*)model_batch_decision_addr_, (void*)model_batch_row_addr_,
                     (void*)model_batch_command_addr_, (void*)model_batch_counter_addr_,
                     uint32_t(kCullSubmissionSlots), uint32_t(kArenaPasses));
        }

        auto *graphics_context = context_
                               ? context_->Environment().GetGraphicsContext()
                               : nullptr;
        auto *global_registry = graphics_context
                              ? graphics_context->GetGlobalSSBOBufferRegistry()
                              : nullptr;
        const auto *model_part_pool = global_registry
                                    ? global_registry->GetPool(scene::GlobalSSBOType::ModelPartPool)
                                    : nullptr;
        if(!model_part_pool)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] ModelPartPool unavailable for part-history allocation");
            return false;
        }

        const uint32_t entity_capacity =
            context_->EntityRenderState().EntityGPU().kCapacity;
        if(!part_history_buffer_.Initialize(device_,buffer_manager_,entity_capacity,
                                             model_part_pool->GetRowCapacity()))
            return false;

        MLogInfoF(ECSCull,"[GPUCullSystem] Output buffers created: visible_indices={:p}, indirect_commands={:p}, draw_count={:p}, gather_l2w={:p} cmds={:p} mtl={:p}",
                 (void*)visible_indices_addr_, (void*)indirect_commands_addr_, (void*)draw_count_addr_,
                 (void*)l2w_out_addr_, (void*)cmds_out_addr_, (void*)mtl_out_addr_);
        return true;
    }

    // ── T3i（③ 多批）批标签 / 分区 / 计数 ─────────────────────────────

    // ── T3.1：GPU 模型展开竞技场 ─────────────────────────────────────────

    uint64_t GPUCullSystem::GetModelExpansionArenaAddress() const
    {
        if (!expansion_arena_addr_)
            return 0;

        // 槽步长在内部算好：本系统按**当前帧槽**给出地址，
        // 所以写表侧（ECSContext::SyncWorldAddresses）不需要知道槽步长。
        const uint32_t slot = context_ ? (context_->Runner().GetFrameIndex() % kCullSubmissionSlots) : 0u;
        return expansion_arena_addr_ + uint64_t(slot) * uint64_t(kExpansionSlotBytes);
    }

    uint64_t GPUCullSystem::GetCullDiagnosticAddress() const
    {
        if (!cull_diagnostic_addr_)
            return 0u;

        const uint32_t slot = context_
            ? context_->Runner().GetFrameIndex() % kCullSubmissionSlots
            : 0u;
        return cull_diagnostic_addr_
            + uint64_t(slot) * uint64_t(kCullDiagnosticSlotBytes);
    }

    uint32_t GPUCullSystem::GetCullDiagnosticRecordCapacity() const
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (!cull_diagnostic_capture_id_)
            return 0u;

        const CullDiagnosticController &diagnostic =
            CullDiagnosticController::GetActive();
        const uint64_t run_id = diagnostic.GetActiveRunId();
        if (run_id == 0u)
            return 0u;

        CullDiagnosticSnapshot snapshot;
        const CullDiagnosticRequest *request = diagnostic.GetRequest(run_id);
        if (!request
            || !diagnostic.GetSnapshot(run_id, snapshot)
            || (snapshot.status != CullDiagnosticStatus::Waiting
                && snapshot.status != CullDiagnosticStatus::Running))
            return 0u;

        const uint32_t recorded_stages =
            CullDiagnosticStageMask(CullDiagnosticFilterStage::S3EntityFrustum)
            | CullDiagnosticStageMask(CullDiagnosticFilterStage::S4PartFrustum)
            | CullDiagnosticStageMask(CullDiagnosticFilterStage::S5PartHiZ)
            | CullDiagnosticStageMask(CullDiagnosticFilterStage::S6MeshletFrustum)
            | CullDiagnosticStageMask(CullDiagnosticFilterStage::S7MeshletCone)
            | CullDiagnosticStageMask(CullDiagnosticFilterStage::S8MeshletHiZ);
        if ((request->stage_mask & recorded_stages) == 0u)
            return 0u;

        return request->max_records < kCullDiagnosticRecordCapacity
            ? request->max_records
            : kCullDiagnosticRecordCapacity;
#else
        return 0u;
#endif
    }

    void GPUCullSystem::ProcessCullDiagnosticCapture(
        const uint64_t frame_serial,
        const uint64_t world_id,
        const bool submission_succeeded)
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (!device_ || !cull_diagnostic_buffer_
            || !cull_diagnostic_capture_id_)
            return;

        CullDiagnosticController &diagnostic =
            CullDiagnosticController::GetActive();
        const uint64_t run_id = diagnostic.GetActiveRunId();
        CullDiagnosticSnapshot snapshot;
        CullDiagnosticCaptureInfo capture;
        const bool has_run = run_id != 0u
            && diagnostic.GetSnapshot(run_id, snapshot)
            && diagnostic.GetCaptureInfo(run_id, capture);

        if (!submission_succeeded)
        {
            ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(
                cull_diagnostic_capture_id_, "submission_failed");
            if (has_run
                && (snapshot.status == CullDiagnosticStatus::Running
                    || snapshot.status == CullDiagnosticStatus::Waiting))
                diagnostic.Fail(run_id, CullDiagnosticError::GPUIncomplete);
            return;
        }

        if (has_run
            && (snapshot.status == CullDiagnosticStatus::Running
                || snapshot.status == CullDiagnosticStatus::Waiting))
        {
            if (frame_serial != capture.frame_serial
                || world_id != snapshot.source_world_id)
            {
                diagnostic.Fail(run_id, CullDiagnosticError::InvalidSnapshot);
                return;
            }

            device_->WaitIdle();
            CullDiagnosticGPUBufferHeader header;
            if (!::hgl::render::vulkan::ReadbackBuffer(
                    cull_diagnostic_buffer_,
                    capture.buffer_offset,
                    sizeof(header),
                    &header))
            {
                diagnostic.Fail(run_id, CullDiagnosticError::GPUIncomplete);
                return;
            }

            diagnostic.SetRecordCounts(run_id, header.count, header.overflow);
            if (header.frame_serial != capture.frame_serial)
            {
                diagnostic.Fail(run_id, CullDiagnosticError::InvalidSnapshot);
                return;
            }
            if (header.capacity != capture.record_capacity
                || header.overflow != 0u
                || header.count > header.capacity)
            {
                MLogWarningF(ECSCull,"[GPUCullSystem] Cull diagnostic capture invalid: frame={} header_frame={} count={} overflow={} header_capacity={} capture_capacity={}",
                            static_cast<unsigned long long>(frame_serial),
                            header.frame_serial,
                            header.count,
                            header.overflow,
                            header.capacity,
                            capture.record_capacity);
                diagnostic.Fail(run_id, CullDiagnosticError::Overflow);
                return;
            }

            hgl::ValueArray<CullDiagnosticGPURecord> gpu_records;
            if (!gpu_records.Resize(static_cast<int>(header.count)))
            {
                diagnostic.Fail(run_id, CullDiagnosticError::Overflow);
                return;
            }
            const VkDeviceSize record_bytes =
                VkDeviceSize(header.count) * sizeof(CullDiagnosticGPURecord);
            if (record_bytes != 0u
                && !::hgl::render::vulkan::ReadbackBuffer(
                    cull_diagnostic_buffer_,
                    capture.buffer_offset + sizeof(header),
                    record_bytes,
                    gpu_records.GetData()))
            {
                diagnostic.Fail(run_id, CullDiagnosticError::GPUIncomplete);
                return;
            }

            const CullDiagnosticRequest *request =
                diagnostic.GetRequest(run_id);
            hgl::ValueArray<CullDiagnosticIdentity> history_visible;
            for (uint32_t i = 0u; i < header.count; ++i)
            {
                const CullDiagnosticGPURecord &gpu = gpu_records[i];
                CullDiagnosticDecision decision;
                decision.identity.entity_index = gpu.entity_index;
                decision.identity.entity_generation = gpu.entity_generation;
                decision.identity.template_id = gpu.template_id;
                decision.identity.part_row = gpu.part_row;
                decision.identity.meshlet_row = gpu.meshlet_row;
                decision.identity.geometry_id = gpu.geometry_id;
                const uint32_t record_phase =
                    UnpackCullDiagnosticCullPhase(gpu.hzb_sampled_and_phase);
                if (record_phase == 1u)
                    decision.temporal_phase = CullDiagnosticTemporalPhase::Early;
                else if (record_phase == 2u)
                    decision.temporal_phase = CullDiagnosticTemporalPhase::Late;
                else if (record_phase == 0u)
                    decision.temporal_phase = CullDiagnosticTemporalPhase::Reference;
                else
                    decision.temporal_phase = request
                        ? request->temporal_phase
                        : CullDiagnosticTemporalPhase::Reference;
                decision.hzb_mip = gpu.hzb_mip;
                decision.screen_texel_min_x = gpu.screen_texel_min_x;
                decision.screen_texel_min_y = gpu.screen_texel_min_y;
                decision.screen_texel_max_x = gpu.screen_texel_max_x;
                decision.screen_texel_max_y = gpu.screen_texel_max_y;
                decision.nearest_depth = gpu.nearest_depth;
                decision.hzb_max_depth = gpu.hzb_extreme_depth;

                for (uint32_t stage = static_cast<uint32_t>(
                         CullDiagnosticFilterStage::S3EntityFrustum);
                     stage <= static_cast<uint32_t>(
                         CullDiagnosticFilterStage::S8MeshletHiZ);
                     ++stage)
                {
                    if ((gpu.rejected_stage_mask & (1u << stage)) != 0u)
                    {
                        decision.first_reject_stage = stage;
                        decision.filter_stage =
                            static_cast<CullDiagnosticFilterStage>(stage);
                        decision.outcome = CullDiagnosticOutcome::Rejected;
                        break;
                    }
                    if ((gpu.evaluated_stage_mask & (1u << stage)) != 0u)
                    {
                        decision.filter_stage =
                            static_cast<CullDiagnosticFilterStage>(stage);
                        decision.outcome = CullDiagnosticOutcome::Passed;
                    }
                }

                if (!diagnostic.AddDecision(run_id, decision))
                {
                    MLogWarningF(ECSCull,"[GPUCullSystem] Cull diagnostic record rejected entity={} generation={} template={} part={} meshlet={} geometry={} evaluated=0x{:X} rejected=0x{:X} decisions={} max_records={}",
                                gpu.entity_index,
                                gpu.entity_generation,
                                gpu.template_id,
                                gpu.part_row,
                                gpu.meshlet_row,
                                gpu.geometry_id,
                                gpu.evaluated_stage_mask,
                                gpu.rejected_stage_mask,
                                static_cast<uint32_t>(
                                    diagnostic.GetDecisions(run_id).GetCount()),
                                request ? request->max_records : 0u);
                    diagnostic.Fail(run_id,
                                    CullDiagnosticError::GPUIncomplete);
                    return;
                }

                if (gpu.rejected_stage_mask == 0u
                    && decision.identity.IsValid())
                    history_visible.Add(decision.identity);
            }

            if (request
                && request->mode == CullDiagnosticMode::TwoPhase
                && request->temporal_phase
                    == CullDiagnosticTemporalPhase::Final
                && request->IsCapturePointEnabled(
                    CullDiagnosticCapturePoint::T7HistoryPublish)
                && !history_visibility_buffer_.Publish(
                    snapshot.source_world_id,
                    capture.frame_serial,
                    history_visible,
                    true,
                    header.overflow))
            {
                diagnostic.Fail(run_id, CullDiagnosticError::HistoryInvalid);
                return;
            }

            if (request
                && request->mode == CullDiagnosticMode::TwoPhase
                && request->temporal_phase
                    == CullDiagnosticTemporalPhase::Final
                && request->IsCapturePointEnabled(
                    CullDiagnosticCapturePoint::T7HistoryPublish))
            {
                hgl::ValueArray<CullDiagnosticIdentity> visible_history;
                for (uint32_t i = 0u; i < header.count; ++i)
                {
                    if (gpu_records[i].rejected_stage_mask != 0u)
                        continue;

                    CullDiagnosticIdentity identity;
                    identity.entity_index = gpu_records[i].entity_index;
                    identity.entity_generation =
                        gpu_records[i].entity_generation;
                    identity.template_id = gpu_records[i].template_id;
                    identity.part_row = gpu_records[i].part_row;
                    identity.meshlet_row = gpu_records[i].meshlet_row;
                    identity.geometry_id = gpu_records[i].geometry_id;
                    if (identity.IsValid())
                        visible_history.Add(identity);
                }

                if (!history_visibility_buffer_.Publish(
                        snapshot.source_world_id,
                        capture.frame_serial,
                        visible_history,
                        true,
                        header.overflow))
                    diagnostic.Fail(
                        run_id, CullDiagnosticError::HistoryInvalid);
            }
        }

        const uint64_t capture_world_id =
            has_run && capture.resource_id != 0u
                ? snapshot.source_world_id
                : world_id;
        const uint64_t capture_frame_serial =
            has_run && capture.resource_id != 0u
                ? capture.frame_serial
                : frame_serial;
        ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer(
            cull_diagnostic_capture_id_,
            cull_diagnostic_buffer_,
            ++cull_diagnostic_capture_serial_,
            device_->GetGraphicsQueue(),
            true,
            capture_world_id,
            capture_frame_serial);

        if (has_run
            && (snapshot.status == CullDiagnosticStatus::Running
                || snapshot.status == CullDiagnosticStatus::Waiting))
        {
            if (capture.request_id != 0u)
            {
                ::hgl::render::vulkan::DebugCaptureQueue::Result capture_result;
                if (!::hgl::render::vulkan::DebugCaptureQueue::GetResult(
                        capture.request_id, capture_result)
                    || capture_result.state
                        != ::hgl::render::vulkan::DebugCaptureQueue::State::Succeeded)
                {
                    diagnostic.Fail(
                        run_id, CullDiagnosticError::GPUIncomplete);
                    return;
                }
            }
            diagnostic.MarkReady(run_id);
        }
#else
        (void)frame_serial;
        (void)world_id;
        (void)submission_succeeded;
#endif
    }

    void GPUCullSystem::ResetModelBatches(const uint32_t pass_index)
    {
        const uint32_t first = (pass_index == UINT32_MAX) ? 0u : pass_index;
        const uint32_t last = (pass_index == UINT32_MAX) ? kArenaPasses - 1u : pass_index;
        if (first >= kArenaPasses)
            return;
        if (!model_batch_history_frozen_ && !model_batch_history_backup_valid_)
        {
            // 在首帧参数装配改动历史视图之前保存事务快照；确定未提交时完整还原。
            for (uint32_t p = 0u; p < kArenaPasses; ++p)
                for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
                    model_batch_history_views_backup_[p][s] = model_batch_history_views_[p][s];
            model_batch_history_backup_serial_ = model_batch_history_use_serial_;
            model_batch_history_backup_valid_ = true;
        }
        for (uint32_t p = first; p <= last && p < kArenaPasses; ++p)
        {
            model_batch_descs_[p].Resize(static_cast<int>(scene::kModelExpansionBatchDescCount));
            if (model_batch_descs_[p].GetCount() > 0)
                std::memset(model_batch_descs_[p].GetData(), 0,
                            size_t(model_batch_descs_[p].GetCount()) * sizeof(scene::ModelBatchEntityDesc));
            model_batch_external_handles_[p].Clear();
            model_batch_output_usage_[p] = ModelBatchOutputUsage{};
            model_batch_classify_requests_[p].Clear();
            if (p == 0u)
            {
                for (uint32_t s = 0u; s < kCullSubmissionSlots; ++s)
                    model_batch_demand_selected_[s] = 0u;
            }
            model_batch_extensions_[p].Resize(static_cast<int>(scene::kModelExpansionBatchDescCount));
            if (model_batch_extensions_[p].GetCount() > 0)
                std::memset(model_batch_extensions_[p].GetData(), 0,
                            size_t(model_batch_extensions_[p].GetCount()) * sizeof(scene::ModelBatchExtensionDesc));
            model_batch_matrices_[p].Clear();
            model_batch_colors_[p].Clear();
            for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
                model_batch_history_slot_used_[p][s] = false;
            model_batch_history_commit_ready_[p] = false;
            for (uint32_t slot = 0u; slot < kCullSubmissionSlots; ++slot)
                model_batch_results_[slot][p].Invalidate();
            model_batch_gpu_bindings_[p].Resize(static_cast<int>(scene::kModelExpansionBatchDescCount));
            if (model_batch_gpu_bindings_[p].GetCount() > 0)
                std::memset(model_batch_gpu_bindings_[p].GetData(), 0,
                            size_t(model_batch_gpu_bindings_[p].GetCount()) * sizeof(ModelBatchGpuBinding));
        }
    }

    bool GPUCullSystem::SetModelBatchEmpty(const uint32_t pass_index, const uint32_t entity_index)
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount)
            return false;
        if (model_batch_descs_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount))
            ResetModelBatches(pass_index);
        scene::ModelBatchEntityDesc &desc = model_batch_descs_[pass_index][static_cast<int>(entity_index)];
        desc = scene::ModelBatchEntityDesc{};
        desc.flags = scene::kModelBatchDescFlagPresent;
        if (model_batch_extensions_[pass_index].GetCount() ==
            static_cast<int>(scene::kModelExpansionBatchDescCount))
            model_batch_extensions_[pass_index][static_cast<int>(entity_index)] =
                scene::ModelBatchExtensionDesc{};
        if (model_batch_gpu_bindings_[pass_index].GetCount() ==
            static_cast<int>(scene::kModelExpansionBatchDescCount))
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)] =
                ModelBatchGpuBinding{};
        if (pass_index == 0u)
            ReleaseModelBatchDemandBinding(pass_index, entity_index);
        return true;
    }

    bool GPUCullSystem::SetModelBatchMatrices(const uint32_t pass_index, const uint32_t entity_index,
                                              const math::Matrix4f *matrices,
                                              const uint32_t count,
                                              const math::Vector4f *custom_colors)
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount
         || !matrices || count == 0u || count > scene::kModelExpansionBatchMatrixCapacity)
            return false;
        if (model_batch_descs_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount))
            ResetModelBatches(pass_index);
        const uint32_t offset = static_cast<uint32_t>(model_batch_matrices_[pass_index].GetCount());
        if (static_cast<uint64_t>(offset) + count > scene::kModelExpansionBatchMatrixCapacity)
            return false;
        for (uint32_t i = 0u; i < count; ++i)
            model_batch_matrices_[pass_index].Add(matrices[i]);
        const uint32_t color_offset = static_cast<uint32_t>(model_batch_colors_[pass_index].GetCount());
        for (uint32_t i = 0u; i < count; ++i)
            model_batch_colors_[pass_index].Add(custom_colors ? custom_colors[i] : math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f));
        scene::ModelBatchEntityDesc &desc = model_batch_descs_[pass_index][static_cast<int>(entity_index)];
        desc.matrix_addr = 0u;
        desc.matrix_offset = offset;
        desc.matrix_count = count;
        desc.custom_addr = 0u;
        desc.custom_offset = color_offset;
        desc.flags = scene::kModelBatchDescFlagPresent;
        return true;
    }

    bool GPUCullSystem::SetModelBatchExternalMatrices(const uint32_t pass_index, const uint32_t entity_index,
                                                      const uint64_t matrix_addr,
                                                      const uint32_t count,
                                                      const uint64_t custom_colors_addr,
                                                      const BufferHandle &managed_matrix_buffer)
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount
         || matrix_addr == 0u || count == 0u || count > scene::kModelExpansionBatchMatrixCapacity)
            return false;
        if (model_batch_descs_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount))
            ResetModelBatches(pass_index);
        scene::ModelBatchEntityDesc &desc = model_batch_descs_[pass_index][static_cast<int>(entity_index)];
        desc.matrix_addr = matrix_addr;
        desc.matrix_offset = 0u;
        desc.matrix_count = count;
        desc.custom_addr = custom_colors_addr;
        desc.custom_offset = 0u;
        desc.flags = scene::kModelBatchDescFlagPresent | scene::kModelBatchDescFlagExternal;
        if (managed_matrix_buffer.IsValid())
        {
            if (model_batch_external_handles_[pass_index].GetCount() < model_batch_descs_[pass_index].GetCount())
                model_batch_external_handles_[pass_index].Resize(model_batch_descs_[pass_index].GetCount());
            model_batch_external_handles_[pass_index][static_cast<int>(entity_index)] = managed_matrix_buffer;
        }
        else if (entity_index < static_cast<uint32_t>(model_batch_external_handles_[pass_index].GetCount()))
            model_batch_external_handles_[pass_index][static_cast<int>(entity_index)] = BufferHandle{};
        return true;
    }

    bool GPUCullSystem::SetModelBatchExtension(const uint32_t pass_index, const uint32_t entity_index,
                                               const scene::ModelBatchExtensionDesc &extension)
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount)
            return false;
        if (model_batch_descs_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount))
            ResetModelBatches(pass_index);
        if ((model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags & scene::kModelBatchDescFlagPresent) == 0u)
            return false;
        if ((extension.version_flags & scene::kModelBatchExtensionVersionMask) != scene::kModelBatchExtensionVersion)
            return false;
        scene::ModelBatchExtensionDesc sanitized = extension;
        // Application code may supply diagnostics metadata only; graphics
        // takeover qualification can only be granted by PublishModelBatchGpuDrawable.
        sanitized.version_flags &= ~scene::kModelBatchExtensionFlagDrawable;
        sanitized.reserved = static_cast<uint64_t>(sanitized.GetDecisionOffset());
        model_batch_extensions_[pass_index][static_cast<int>(entity_index)] = sanitized;
        model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags |= scene::kModelBatchDescFlagHasExtension;
        return true;
    }

    ModelBatchOutputReservation GPUCullSystem::ReserveModelBatchOutput(
        const uint32_t pass_index, const uint32_t instance_count, const uint32_t parts_per_instance,
        const ModelBatchOutputEnvelope &limits)
    {
        if (pass_index >= kArenaPasses)
        {
            ModelBatchOutputReservation rejected{};
            rejected.result = ModelBatchReserveResult::CapacityExceeded;
            return rejected;
        }
        return PlanModelBatchOutput(instance_count, parts_per_instance, limits, model_batch_output_usage_[pass_index]);
    }

    GPUCullSystem::ModelBatchGpuOutputRegion GPUCullSystem::GetModelBatchGpuOutputRegion(
        const uint32_t slot, const uint32_t pass) const
    {
        ModelBatchGpuOutputRegion region{};
        if (!model_batch_output_ready_ || slot >= kCullSubmissionSlots || pass >= kArenaPasses)
            return region;
        const uint32_t index = slot * kArenaPasses + pass;
        const VkDeviceSize decision_stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                           * sizeof(scene::ModelBatchDecision);
        const VkDeviceSize row_stride = VkDeviceSize(scene::kModelBatchGpuProxyRowCapacity)
                                      * sizeof(scene::ssbo::InstanceTransformRow);
        const VkDeviceSize command_stride = VkDeviceSize(scene::kModelBatchGpuMaxSegments)
                                          * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        const VkDeviceSize counter_stride = VkDeviceSize(scene::kModelBatchGpuCounterCount)
                                          * sizeof(uint32_t);
        const VkDeviceSize history_stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                          * sizeof(scene::ModelBatchHistoryEntry);
        region.decision_addr = model_batch_decision_addr_ + VkDeviceSize(index) * decision_stride;
        region.row_addr = model_batch_row_addr_ + VkDeviceSize(index) * row_stride;
        region.command_addr = model_batch_command_addr_ + VkDeviceSize(index) * command_stride;
        region.counter_addr = model_batch_counter_addr_ + VkDeviceSize(index) * counter_stride;
        region.history_addr = model_batch_history_addr_
            + VkDeviceSize(pass) * 2u * VkDeviceSize(kModelBatchHistoryViewSlots) * history_stride;
        const VkDeviceSize observation_stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
            * sizeof(scene::ModelBatchObservationRecord);
        region.observation_addr = model_batch_observation_addr_ != 0u
            ? model_batch_observation_addr_ + VkDeviceSize(slot) * observation_stride : 0u;
        return region;
    }

    uint32_t GPUCullSystem::AcquireModelBatchHistoryView(const uint32_t pass, const uint64_t view_identity)
    {
        if (pass >= kArenaPasses || view_identity == 0u
         || model_batch_history_frozen_ || cull_submission_unknown_)
            return UINT32_MAX;
        ++model_batch_history_use_serial_;
        if (model_batch_history_use_serial_ == 0u)
            model_batch_history_use_serial_ = 1u;
        uint32_t free_slot = UINT32_MAX;
        uint32_t oldest_slot = 0u;
        uint64_t oldest_serial = UINT64_MAX;
        for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
        {
            ModelBatchHistoryView &view = model_batch_history_views_[pass][s];
            if (view.valid && view.view_identity == view_identity)
            {
                view.last_use_serial = model_batch_history_use_serial_;
                model_batch_history_slot_used_[pass][s] = true;
                return s;
            }
            if (!view.valid && free_slot == UINT32_MAX)
                free_slot = s;
            if (view.valid && view.last_use_serial < oldest_serial)
            {
                oldest_serial = view.last_use_serial;
                oldest_slot = s;
            }
        }
        const uint32_t slot = free_slot != UINT32_MAX ? free_slot : oldest_slot;
        ModelBatchHistoryView &view = model_batch_history_views_[pass][slot];
        view.view_identity = view_identity;
        view.last_use_serial = model_batch_history_use_serial_;
        view.read_phase = 0u;
        view.valid = true;
        model_batch_history_slot_used_[pass][slot] = true;
        return slot;
    }

    void GPUCullSystem::ClearModelBatchHistoryState()
    {
        for (uint32_t p = 0u; p < kArenaPasses; ++p)
        {
            for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
            {
                model_batch_history_views_[p][s] = ModelBatchHistoryView{};
                model_batch_history_views_backup_[p][s] = ModelBatchHistoryView{};
                model_batch_history_slot_used_[p][s] = false;
            }
            model_batch_history_commit_ready_[p] = false;
        }
        model_batch_history_use_serial_ = 0u;
        model_batch_history_backup_serial_ = 0u;
        model_batch_history_backup_valid_ = false;
        model_batch_history_frozen_ = false;
    }

    void GPUCullSystem::NotifyMainCullSubmitted(const bool submission_succeeded)
    {
        NotifyMainCullSubmitStatus(submission_succeeded
            ? ::hgl::render::vulkan::SyncSubmitStatus::Submitted
            : ::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
    }

    void GPUCullSystem::NotifyMainCullSubmitStatus(const ::hgl::render::vulkan::SyncSubmitStatus status)
    {
        if (cull_submission_unknown_ || model_batch_history_frozen_)
            return;

        if (status == ::hgl::render::vulkan::SyncSubmitStatus::Failed || status == ::hgl::render::vulkan::SyncSubmitStatus::Unknown)
        {
            // Failed/Unknown：驱动可能已执行。冻结所有 CPU 侧“下一帧复用”状态：
            // 不提交相位、不撤销预留、不清种子/绑定；后续录制必须拒绝，直到关闭重建。
            cull_submission_unknown_ = true;
            model_batch_history_frozen_ = true;
            cluster_lod_.CommitSubmission(status);
            return;
        }

        const bool submitted = (status == ::hgl::render::vulkan::SyncSubmitStatus::Submitted);
        const bool not_submitted = (status == ::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
        if (!submitted && !not_submitted)
            return;

        if (submitted)
        {
            if (custom_data_out_seed_pending_)
            {
                custom_data_out_seeded_ = true;
                custom_data_out_seed_pending_ = false;
            }
            if (bone_offset_out_seed_pending_)
            {
                bone_offset_out_seeded_ = true;
                bone_offset_out_seed_pending_ = false;
            }
        }
        else
        {
            // 确定未提交：本次录制从未在 GPU 执行，撤销一次性种子 pending。
            custom_data_out_seed_pending_ = false;
            bone_offset_out_seed_pending_ = false;
        }

        cluster_lod_.CommitSubmission(status);

        if (model_batch_history_backup_valid_)
        {
            if (not_submitted)
            {
                for (uint32_t p = 0u; p < kArenaPasses; ++p)
                    for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
                        model_batch_history_views_[p][s] = model_batch_history_views_backup_[p][s];
                model_batch_history_use_serial_ = model_batch_history_backup_serial_;
            }
            model_batch_history_backup_valid_ = false;
        }

        for (uint32_t p = 0u; p < kArenaPasses; ++p)
        {
            const bool commit = submitted && model_batch_history_commit_ready_[p];
            if (commit)
            {
                for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
                    if (model_batch_history_slot_used_[p][s])
                        model_batch_history_views_[p][s].read_phase ^= 1u;
            }
            for (uint32_t s = 0u; s < kModelBatchHistoryViewSlots; ++s)
                model_batch_history_slot_used_[p][s] = false;
            model_batch_history_commit_ready_[p] = false;
            if (not_submitted)
            {
                for (uint32_t slot = 0u; slot < kCullSubmissionSlots; ++slot)
                    model_batch_results_[slot][p].Invalidate();
                if (model_batch_gpu_bindings_[p].GetCount() ==
                    static_cast<int>(scene::kModelExpansionBatchDescCount))
                {
                    for (int i = 0; i < model_batch_gpu_bindings_[p].GetCount(); ++i)
                        model_batch_gpu_bindings_[p][i] = ModelBatchGpuBinding{};
                }
                if (model_batch_extensions_[p].GetCount() ==
                    static_cast<int>(scene::kModelExpansionBatchDescCount))
                {
                    for (int i = 0; i < model_batch_extensions_[p].GetCount(); ++i)
                        model_batch_extensions_[p][i].version_flags &=
                            ~scene::kModelBatchExtensionFlagDrawable;
                }
            }
        }
    }

    bool GPUCullSystem::BindModelBatchGpuOutput(const uint32_t pass_index, const uint32_t entity_index,
                                                const ModelBatchOutputReservation &reservation,
                                                uint32_t *out_submission_version)
    {
        if (out_submission_version)
            *out_submission_version = 0u;
        if (!model_batch_output_ready_ || pass_index >= kArenaPasses
         || entity_index >= scene::kModelExpansionBatchDescCount)
            return false;
        if (model_batch_descs_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount)
         || model_batch_extensions_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount))
            return false;
        const uint32_t desc_flags = model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags;
        if ((desc_flags & scene::kModelBatchDescFlagPresent) == 0u)
            return false;
        if (reservation.result != ModelBatchReserveResult::Ok
         || reservation.decision_offset >= scene::kModelBatchGpuDecisionCapacity
         || reservation.proxy_row_offset >= scene::kModelBatchGpuProxyRowCapacity
         || reservation.command_offset >= scene::kModelBatchGpuMaxSegments
         || reservation.segment_count == 0u || reservation.rows_per_segment == 0u
         || reservation.proxy_row_count == 0u
         || reservation.segment_count > scene::kModelBatchGpuMaxSegments - reservation.command_offset
         || reservation.proxy_row_count > scene::kModelBatchGpuProxyRowCapacity - reservation.proxy_row_offset)
        {
            InvalidateModelBatchExtension(pass_index, entity_index);
            return false;
        }
        const uint32_t slot = context_
            ? context_->Runner().GetFrameIndex() % kCullSubmissionSlots : 0u;
        const ModelBatchGpuOutputRegion region = GetModelBatchGpuOutputRegion(slot, pass_index);
        if (region.decision_addr == 0u)
        {
            InvalidateModelBatchExtension(pass_index, entity_index);
            return false;
        }
        if (model_batch_gpu_bindings_[pass_index].GetCount() !=
            static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            model_batch_gpu_bindings_[pass_index].Resize(
                static_cast<int>(scene::kModelExpansionBatchDescCount));
            if (model_batch_gpu_bindings_[pass_index].GetCount() > 0)
                std::memset(model_batch_gpu_bindings_[pass_index].GetData(), 0,
                            size_t(model_batch_gpu_bindings_[pass_index].GetCount())
                                * sizeof(ModelBatchGpuBinding));
        }
        if (model_batch_gpu_bindings_[pass_index].GetCount() !=
            static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            InvalidateModelBatchExtension(pass_index, entity_index);
            return false;
        }
        ++model_batch_gpu_binding_serial_;
        if (model_batch_gpu_binding_serial_ == 0u)
            model_batch_gpu_binding_serial_ = 1u;
        uint32_t draw_version = static_cast<uint32_t>(
            model_batch_gpu_binding_serial_ & scene::kModelBatchDecisionVersionMask);
        if (draw_version == 0u)
            draw_version = 1u;
        scene::ModelBatchExtensionDesc &extension =
            model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
        extension.decision_addr = region.decision_addr
            + VkDeviceSize(reservation.decision_offset) * sizeof(scene::ModelBatchDecision);
        extension.max_rows = reservation.rows_per_segment;
        extension.version_flags = scene::kModelBatchExtensionVersion
            | scene::kModelBatchExtensionFlagValid;
        extension.SetQualification(reservation.decision_offset, draw_version);
        if (out_submission_version)
            *out_submission_version = draw_version;
        model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags
            |= scene::kModelBatchDescFlagHasExtension;
        ModelBatchGpuBinding &binding =
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)];
        binding = ModelBatchGpuBinding{};
        binding.reservation = reservation;
        binding.valid = true;
        binding.frame_slot = slot;
        binding.source_generation = model_batch_gpu_binding_serial_;
        binding.draw_version = draw_version;
        binding.frame_serial = context_
            ? context_->Runner().FrameCache().frame_serial : 0u;
        return true;
    }

    bool GPUCullSystem::PublishModelBatchGpuDrawable(const uint32_t pass_index,
                                                     const uint32_t entity_index,
                                                     const uint64_t source_generation,
                                                     const uint32_t draw_version)
    {
        if (!model_batch_output_ready_ || pass_index >= kArenaPasses
         || entity_index >= scene::kModelExpansionBatchDescCount
         || model_batch_gpu_bindings_[pass_index].GetCount() !=
                static_cast<int>(scene::kModelExpansionBatchDescCount)
         || model_batch_extensions_[pass_index].GetCount() !=
                static_cast<int>(scene::kModelExpansionBatchDescCount))
            return false;
        const ModelBatchGpuBinding &binding =
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)];
        if (!binding.valid || binding.source_generation == 0u
         || binding.source_generation != source_generation
         || binding.draw_version == 0u || binding.draw_version != draw_version)
            return false;
        scene::ModelBatchExtensionDesc &extension =
            model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
        const uint32_t required_desc_flags =
            scene::kModelBatchDescFlagPresent | scene::kModelBatchDescFlagHasExtension;
        if ((extension.version_flags & scene::kModelBatchExtensionVersionMask)
                != scene::kModelBatchExtensionVersion
         || extension.GetSubmissionVersion() != draw_version
         || extension.GetDecisionOffset() != binding.reservation.decision_offset
         || extension.decision_addr == 0u
         || (model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags
                & required_desc_flags) != required_desc_flags)
            return false;
        extension.version_flags |= scene::kModelBatchExtensionFlagDrawable;
        return true;
    }

    bool GPUCullSystem::GetModelBatchGpuReservation(const uint32_t pass_index, const uint32_t entity_index,
                                                    ModelBatchOutputReservation &out) const
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount
         || model_batch_gpu_bindings_[pass_index].GetCount() !=
                static_cast<int>(scene::kModelExpansionBatchDescCount))
            return false;
        const ModelBatchGpuBinding &binding =
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)];
        if (!binding.valid)
            return false;
        out = binding.reservation;
        return true;
    }

    bool GPUCullSystem::GetModelBatchGpuDrawSource(const uint32_t pass_index, const uint32_t entity_index,
                                                   ModelBatchGpuDrawSource &out) const
    {
        out = ModelBatchGpuDrawSource{};
        if (!model_batch_output_ready_ || pass_index >= kArenaPasses
         || entity_index >= scene::kModelExpansionBatchDescCount
         || model_batch_gpu_bindings_[pass_index].GetCount() !=
                static_cast<int>(scene::kModelExpansionBatchDescCount)
         || !model_batch_row_handle_.IsValid() || !model_batch_command_handle_.IsValid())
            return false;
        const ModelBatchGpuBinding &binding =
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)];
        if (!binding.valid || binding.source_generation == 0u
         || binding.topology_generation == 0u)
            return false;
        const uint64_t current_frame_serial = context_
            ? context_->Runner().FrameCache().frame_serial : 0u;
        if (binding.frame_serial != current_frame_serial)
            return false;
        const ModelBatchOutputReservation &reservation = binding.reservation;
        if (reservation.result != ModelBatchReserveResult::Ok
         || reservation.proxy_row_count == 0u
         || reservation.segment_count == 0u
         || reservation.rows_per_segment == 0u
         || reservation.proxy_row_offset >= scene::kModelBatchGpuProxyRowCapacity
         || reservation.proxy_row_count > scene::kModelBatchGpuProxyRowCapacity - reservation.proxy_row_offset
         || reservation.command_offset >= scene::kModelBatchGpuMaxSegments
         || reservation.segment_count > scene::kModelBatchGpuMaxSegments - reservation.command_offset)
            return false;
        const ModelBatchGpuOutputRegion region =
            GetModelBatchGpuOutputRegion(binding.frame_slot, pass_index);
        if (region.row_addr == 0u || region.command_addr == 0u)
            return false;
        out.row_buffer = model_batch_row_handle_;
        out.command_buffer = model_batch_command_handle_;
        out.row_address = region.row_addr
            + VkDeviceSize(reservation.proxy_row_offset)
                * sizeof(scene::ssbo::InstanceTransformRow);
        out.command_address = region.command_addr
            + VkDeviceSize(reservation.command_offset)
                * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        const VkDeviceSize command_region_offset =
            (VkDeviceSize(binding.frame_slot) * VkDeviceSize(kArenaPasses) + pass_index)
                * VkDeviceSize(scene::kModelBatchGpuMaxSegments)
                * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        out.indirect_offset = command_region_offset
            + VkDeviceSize(reservation.command_offset)
                * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        if (out.command_address != model_batch_command_addr_ + out.indirect_offset)
            return false;
        out.row_capacity = reservation.proxy_row_count;
        out.command_count = reservation.segment_count;
        out.rows_per_segment = reservation.rows_per_segment;
        out.pass_index = pass_index;
        out.frame_slot = binding.frame_slot;
        out.source_generation = binding.source_generation;
        out.draw_version = binding.draw_version;
        out.topology_generation = binding.topology_generation;
        out.view_identity = binding.view_identity;
        out.history_key = binding.history_key;
        out.frame_serial = binding.frame_serial;
        return true;
    }

    void GPUCullSystem::InvalidateModelBatchExtension(const uint32_t pass_index, const uint32_t entity_index)
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount)
            return;
        if (model_batch_descs_[pass_index].GetCount() == static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags
                &= ~scene::kModelBatchDescFlagHasExtension;
            model_batch_descs_[pass_index][static_cast<int>(entity_index)].flags
                |= scene::kModelBatchDescFlagPresent;
        }
        if (model_batch_extensions_[pass_index].GetCount() == static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            scene::ModelBatchExtensionDesc &extension =
                model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
            extension.version_flags &= ~(scene::kModelBatchExtensionFlagValid
                                      | scene::kModelBatchExtensionFlagDrawable);
            extension.decision_addr = 0u;
            extension.max_rows = 0u;
            extension.reserved = 0u;
        }
        if (model_batch_gpu_bindings_[pass_index].GetCount() == static_cast<int>(scene::kModelExpansionBatchDescCount))
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)] = ModelBatchGpuBinding{};
    }

    bool GPUCullSystem::PrepareModelBatchDemand(const uint32_t slot, const uint32_t pass_index)
    {
        if (slot >= kCullSubmissionSlots || pass_index >= kArenaPasses)
            return false;
        model_batch_demand_selected_[slot] = 0u;
        ValueArray<ModelBatchClassifyRequest> &requests = model_batch_classify_requests_[pass_index];
        for (int i = 0; i < requests.GetCount(); ++i)
            requests[i].demand_addr = 0u;
        if (pass_index != 0u || !model_batch_demand_buffer_
         || !model_batch_demand_handle_.IsValid() || model_batch_demand_addr_ == 0u)
            return false;

        const VkDeviceSize slot_bytes = VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes);
        void *dst = buffer_manager_->MapDeviceBuffer(
            model_batch_demand_handle_, VkDeviceSize(slot) * slot_bytes, slot_bytes).Resolve();
        if (!dst)
            return false;
        std::memset(dst, 0, size_t(slot_bytes));

        ValueArray<uint32_t> eligible;
        for (int i = 0; i < requests.GetCount(); ++i)
        {
            const ModelBatchClassifyRequest &req = requests[i];
            if (req.demand_enabled && req.demand_ticket != 0u)
                eligible.Add(static_cast<uint32_t>(i));
        }

        const uint32_t eligible_count = static_cast<uint32_t>(eligible.GetCount());
        const scene::impostor::ImpostorDemandSlotPlan plan =
            scene::impostor::PlanImpostorDemandSlots(eligible_count, model_batch_demand_rotation_);
        model_batch_demand_rotation_ = plan.next_rotation;

        const uint32_t packet_bytes = scene::impostor::kImpostorDemandPacketBytes;
        const uint64_t producer_domain = model_batch_demand_tickets_.GetProducerDomain();
        scene::impostor::ImpostorFeedbackLedger *ledger = nullptr;
        uint64_t host_frame_token = 0u;
        if (context_)
            if (auto *gc = context_->Environment().GetGraphicsContext())
            {
                host_frame_token = gc->GetImpostorHostFrameToken();
                if (host_frame_token != 0u)
                    if (auto *coord = gc->PeekImpostorDemandCoordinator())
                        ledger = &coord->GetFeedbackLedger();
            }
        uint32_t selected = 0u;
        for (uint32_t k = 0u; k < plan.count; ++k)
        {
            ModelBatchClassifyRequest &req =
                requests[static_cast<int>(eligible[static_cast<int>((plan.start + k) % eligible_count)])];
            uint32_t layer_count = req.demand.layer_count < req.params.layout_view_count
                ? req.demand.layer_count : req.params.layout_view_count;
            if (layer_count > scene::impostor::kImpostorDemandMaxLayers)
                layer_count = scene::impostor::kImpostorDemandMaxLayers;
            if (layer_count == 0u)
                continue;
            if (ledger && (ledger->GetHostFrameToken() != host_frame_token
                        || ledger->Reserve(host_frame_token, producer_domain,
                                           req.demand_ticket, 1u) == 0u))
                continue;
            uint64_t sequence = 0u;
            if (!model_batch_demand_tickets_.NextSequence(req.demand_ticket, sequence))
                continue;
            scene::impostor::ImpostorDemandPacket packet{};
            packet.header.subscription_ticket = req.demand_ticket;
            packet.header.producer_domain = producer_domain;
            packet.header.topology_generation = req.params.topology_generation;
            packet.header.binding_generation = req.demand.binding_generation;
            packet.header.sequence_generation = sequence;
            packet.header.view_identity = req.params.view_identity;
            packet.header.layer_count = layer_count;
            packet.header.requested_count = 0u;
            packet.header.flags =
                scene::impostor::kImpostorDemandWireVersion
                << scene::impostor::kImpostorDemandWireVersionShift;
            packet.header.reserved = 0u;
            const uint64_t packet_addr = model_batch_demand_addr_
                + VkDeviceSize(slot) * slot_bytes + VkDeviceSize(selected) * packet_bytes;
            std::memcpy(static_cast<uint8_t *>(dst) + VkDeviceSize(selected) * packet_bytes,
                        &packet, sizeof(packet));
            req.demand_addr = packet_addr;
            ++selected;
        }
        buffer_manager_->UnmapDeviceBuffer(model_batch_demand_handle_);
        model_batch_demand_selected_[slot] = selected;
        return true;
    }

    void GPUCullSystem::WriteModelExpansionArena(const uint32_t slot, const uint32_t pass_index)
    {
        constexpr VkDeviceSize kArenaSlotBytes = kExpansionSlotBytes;
        static bool s_map_warned = false;

        if (!expansion_arena_buffer_ || pass_index >= kArenaPasses || slot >= kCullSubmissionSlots)
            return;
        const uint32_t slice_index = slot * kArenaPasses + pass_index;
        const VkDeviceSize slice_offset = VkDeviceSize(slice_index) * kArenaSlotBytes;

        // D0c/D0c2: upload this pass's classify params before publishing the
        // extension table. If the upload fails, extensions for this pass are
        // invalidated so stale command/decision ranges cannot be consumed.
        model_batch_params_upload_failed_[pass_index] = false;
        if (model_batch_classify_requests_[pass_index].GetCount() > 0)
        {
            bool uploaded = false;
            if (model_batch_params_buffer_)
            {
                const VkDeviceSize params_slot_bytes =
                    VkDeviceSize(scene::kModelBatchGpuMaxClassifyBatches)
                    * sizeof(scene::ModelBatchClassifyParams);
                void *pdst = buffer_manager_->MapDeviceBuffer(model_batch_params_handle_,
                                                              VkDeviceSize(slice_index) * params_slot_bytes,
                                                              params_slot_bytes).Resolve();
                if (pdst)
                {
                    for (int i = 0; i < model_batch_classify_requests_[pass_index].GetCount(); ++i)
                        std::memcpy(static_cast<uint8_t *>(pdst)
                                        + size_t(i) * sizeof(scene::ModelBatchClassifyParams),
                                    &model_batch_classify_requests_[pass_index][i].params,
                                    sizeof(scene::ModelBatchClassifyParams));
                    buffer_manager_->UnmapDeviceBuffer(model_batch_params_handle_);
                    uploaded = true;
                }
            }
            if (uploaded)
            {
                bool any_ready_bitmap = false;
                for (int i = 0; i < model_batch_classify_requests_[pass_index].GetCount(); ++i)
                    if (model_batch_classify_requests_[pass_index][i].params.ready_bitmap_addr != 0u)
                    { any_ready_bitmap = true; break; }
                if (any_ready_bitmap)
                {
                    const VkDeviceSize ready_slot_bytes =
                        VkDeviceSize(scene::kModelBatchGpuMaxClassifyBatches)
                        * sizeof(scene::impostor::ImpostorReadyBitmap);
                    void *rdst = model_batch_ready_bitmap_buffer_
                        ? buffer_manager_->MapDeviceBuffer(model_batch_ready_bitmap_handle_,
                                                           VkDeviceSize(slice_index) * ready_slot_bytes,
                                                           ready_slot_bytes).Resolve()
                        : nullptr;
                    if (rdst)
                    {
                        for (int i = 0; i < model_batch_classify_requests_[pass_index].GetCount(); ++i)
                        {
                            const ModelBatchClassifyRequest &req = model_batch_classify_requests_[pass_index][i];
                            if (req.params.ready_bitmap_addr != 0u)
                                std::memcpy(static_cast<uint8_t *>(rdst)
                                                + size_t(i) * sizeof(scene::impostor::ImpostorReadyBitmap),
                                            req.ready_bitmap_words,
                                            sizeof(scene::impostor::ImpostorReadyBitmap));
                        }
                        buffer_manager_->UnmapDeviceBuffer(model_batch_ready_bitmap_handle_);
                    }
                    else
                        uploaded = false;
                }
            }
            if (!uploaded)
            {
                model_batch_params_upload_failed_[pass_index] = true;
                InvalidateModelBatchPassExtensions(pass_index);
            }
        }
        if (pass_index == 0u)
            PrepareModelBatchDemand(slot, pass_index);

        void *dst = buffer_manager_->MapDeviceBuffer(expansion_arena_handle_, slice_offset, kArenaSlotBytes).Resolve();
        if (!dst)
        {
            if (!s_map_warned)
            {
                s_map_warned = true;
                MLogErrorF(ECSCull,"[GPUCullSystem] T3.1 展开竞技场 map 失败（slot={}）——本帧不展开", slot);
            }
            InvalidateModelBatchPassExtensions(pass_index);
            return;
        }

        uint8_t *base = static_cast<uint8_t *>(dst);
        scene::ModelExpansionArena arena{};

        uint32_t l2w_base = 0;
        uint32_t prev_l2w_base = 0;
        uint32_t late_l2w_base = 0;
        uint32_t shadow_l2w_base = 0;
        uint32_t l2w_capacity = 0;
        if (auto ts = context_ ? context_->GetSystem<TransformSystem>() : nullptr)
        {
            if (auto *tb = ts->GetTransformBuffer())
            {
                l2w_base      = tb->GetModelExpansionBaseIndex();
                prev_l2w_base = tb->GetModelExpansionPrevBaseIndex();
                late_l2w_base = tb->GetModelExpansionLateBaseIndex();
                shadow_l2w_base = tb->GetModelExpansionShadowBaseIndex();
                l2w_capacity  = kMaxVisibleEntities;
                l2w_data_buffer_ = tb->GetTransformDataBuffer();
            }
        }

        // 无 L2W 展开段 ⇒ 关掉展开（否则 shader 会往段外写矩阵 = 越界写）。
        arena.flags = (model_expansion_enabled_ && l2w_capacity > 0)
                          ? scene::kModelExpansionFlagEnabled : 0u;
#if ULRE_ENABLE_DEBUG_VIEW
        if (::hgl::render::vulkan::DebugViewState::GetRequestedMode()
            == ::hgl::render::DebugViewMode::CullIdentity)
            arena.flags |= scene::kModelExpansionFlagCullBypass;
#endif
        arena.flags |= cull_diagnostic_flags_ | cull_fault_env_mask_;
        arena.l2w_base_row      = l2w_base;
        arena.l2w_row_capacity  = l2w_capacity;
        arena.bucket_base_count = scene::kModelExpansionMaxBucketBaseRows;
        arena.bucket_base_addr  = expansion_arena_addr_
                                + uint64_t(slice_index) * uint64_t(kExpansionSlotBytes)
                                + uint64_t(kExpansionHeaderBytes);
        arena.prev_l2w_base_row = uint64_t(prev_l2w_base);
        arena.custom_data_addr  = custom_data_out_addr_;
        arena.group_bucket_base_addr = expansion_arena_addr_
                                + uint64_t(slice_index) * uint64_t(kExpansionSlotBytes)
                                + uint64_t(kExpansionGroupBucketOffset);
        arena.part_history_read_addr = part_history_buffer_.GetReadAddress();
        arena.part_history_write_addr = part_history_buffer_.GetWriteAddress();
        arena.history_flags = part_history_buffer_.IsHistoryValid()
                                ? scene::kModelExpansionHistoryFlagValid
                                : 0u;
        arena.late_l2w_base_row = late_l2w_base;
        arena.shadow_l2w_base_row = shadow_l2w_base;
        arena.late_instance_sector_offset = kLateInstanceSectorOffset;
        arena.cluster_lod_early_addr = cluster_lod_.Address(slot, false);
        arena.cluster_lod_late_addr = cluster_lod_.Address(slot, true);
        const uint64_t slot_addr = expansion_arena_addr_
                                 + uint64_t(slice_index) * uint64_t(kExpansionSlotBytes);
        arena.batch_entity_desc_addr = slot_addr + uint64_t(kExpansionBatchDescOffset);
        arena.batch_matrix_addr = slot_addr + uint64_t(kExpansionBatchMatrixOffset);
        arena.batch_matrix_capacity = scene::kModelExpansionBatchMatrixCapacity;
        // Shader derives pass-local arena slice address from this stride.
        arena.batch_padding = GetExpansionArenaPassStrideValue();
        if(late_meshlet_work_item_addr_)
        {
            arena.late_meshlet_work_items_addr =
                late_meshlet_work_item_addr_
                + VkDeviceSize(slot) * VkDeviceSize(kLateMeshletWorkItemCapacity)
                    * sizeof(scene::ssbo::MeshletWorkItem);
        }
        if(late_meshlet_work_item_count_addr_)
        {
            arena.late_meshlet_work_item_count_addr =
                late_meshlet_work_item_count_addr_
                + VkDeviceSize(slot) * VkDeviceSize(kMeshletWorkItemCountSlotBytes);
        }

        // No classify request means no extension can be consumed this pass;
        // invalidate CPU extension/binding rows before publishing the arena so
        // stale decisions/commands never reach the GPU.
        if (model_batch_classify_requests_[pass_index].GetCount() == 0)
            InvalidateModelBatchOutputs(pass_index);

        std::memcpy(base, &arena, sizeof(arena));

        // 实体桶组基址表（整表上传：32 KB/槽，且内容逐帧重写 ⇒ 不做脏区间跟踪）
        if (const uint32_t *src = model_group_routes.BucketBaseData())
            std::memcpy(base + kExpansionHeaderBytes, src,
                        size_t(scene::kModelExpansionMaxBucketBaseRows) * sizeof(uint32_t));

        // 二级组路由表（每槽 16 B，同样整表上传）
        if (const auto *src = model_group_routes.GroupRouteData())
            std::memcpy(base + kExpansionGroupBucketOffset, src,
                        size_t(scene::kModelExpansionMaxGroupBucketSlots) * sizeof(math::Vector4u));

        if (model_batch_descs_[pass_index].GetCount() == static_cast<int>(scene::kModelExpansionBatchDescCount))
            std::memcpy(base + kExpansionBatchDescOffset, model_batch_descs_[pass_index].GetData(),
                        size_t(scene::kModelExpansionBatchDescCount) * sizeof(scene::ModelBatchEntityDesc));
        if (model_batch_matrices_[pass_index].GetCount() > 0)
            std::memcpy(base + kExpansionBatchMatrixOffset, model_batch_matrices_[pass_index].GetData(),
                        size_t(model_batch_matrices_[pass_index].GetCount()) * sizeof(math::Matrix4f));
        const VkDeviceSize color_offset = kExpansionBatchMatrixOffset
            + VkDeviceSize(scene::kModelExpansionBatchMatrixCapacity) * sizeof(math::Matrix4f);
        if (model_batch_colors_[pass_index].GetCount() > 0)
            std::memcpy(base + color_offset, model_batch_colors_[pass_index].GetData(),
                        size_t(model_batch_colors_[pass_index].GetCount()) * sizeof(math::Vector4f));
        std::memset(base + kExpansionBatchExtensionOffset, 0,
                    size_t(scene::kModelExpansionBatchDescCount) * sizeof(scene::ModelBatchExtensionDesc));
        if (model_batch_extensions_[pass_index].GetCount() == static_cast<int>(scene::kModelExpansionBatchDescCount))
            std::memcpy(base + kExpansionBatchExtensionOffset, model_batch_extensions_[pass_index].GetData(),
                        size_t(scene::kModelExpansionBatchDescCount) * sizeof(scene::ModelBatchExtensionDesc));

        buffer_manager_->UnmapDeviceBuffer(expansion_arena_handle_);
    }

    bool GPUCullSystem::GetModelBatchExtension(const uint32_t pass_index, const uint32_t entity_index,
                                               scene::ModelBatchExtensionDesc &out) const
    {
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount
         || model_batch_extensions_[pass_index].GetCount() != static_cast<int>(scene::kModelExpansionBatchDescCount))
            return false;
        out = model_batch_extensions_[pass_index][static_cast<int>(entity_index)];
        return true;
    }

    uint64_t GPUCullSystem::GetModelExpansionArenaAddress(const uint32_t slot, const uint32_t pass_index) const
    {
        if (!expansion_arena_addr_ || slot >= kCullSubmissionSlots || pass_index >= kArenaPasses)
            return 0u;
        return expansion_arena_addr_
             + uint64_t(slot * kArenaPasses + pass_index) * uint64_t(kExpansionSlotBytes);
    }

    bool GPUCullSystem::ReadbackModelBatchDecision(const uint32_t slot, const uint32_t pass,
                                                   const uint32_t index,
                                                   scene::ModelBatchDecision &out) const
    {
        return ReadbackModelBatchDecisionRange(slot, pass, index, 1u, &out);
    }

    bool GPUCullSystem::ReadbackModelBatchDecisionRange(
        const uint32_t slot, const uint32_t pass, const uint32_t first_index,
        const uint32_t count, scene::ModelBatchDecision *out) const
    {
        if (!out || count == 0u)
            return false;
        std::memset(out, 0, size_t(count) * sizeof(scene::ModelBatchDecision));
        if (!model_batch_output_ready_ || !model_batch_decision_buffer_
         || slot >= kCullSubmissionSlots || pass >= kArenaPasses
         || first_index >= scene::kModelBatchGpuDecisionCapacity
         || count > scene::kModelBatchGpuDecisionCapacity - first_index)
            return false;
        // Empty/invalid generations never expose stale decision rows.
        if (!model_batch_results_[slot][pass].IsConsumable())
            return true;
        const VkDeviceSize stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                  * sizeof(scene::ModelBatchDecision);
        const VkDeviceSize offset = (VkDeviceSize(slot) * kArenaPasses + pass) * stride
                                  + VkDeviceSize(first_index) * sizeof(scene::ModelBatchDecision);
        return ::hgl::render::vulkan::ReadbackBuffer(model_batch_decision_buffer_, offset,
                                  VkDeviceSize(count) * sizeof(scene::ModelBatchDecision), out);
    }

    bool GPUCullSystem::ReadbackModelBatchObservation(
        const uint32_t slot, const uint32_t index,
        scene::ModelBatchObservationRecord &out) const
    {
        std::memset(&out, 0, sizeof(out));
        if (!model_batch_output_ready_ || !model_batch_observation_buffer_
         || slot >= kCullSubmissionSlots
         || index >= scene::kModelBatchGpuDecisionCapacity)
            return false;
        if (!model_batch_results_[slot][0u].IsConsumable())
            return true;
        const VkDeviceSize stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                  * sizeof(scene::ModelBatchObservationRecord);
        const VkDeviceSize offset = VkDeviceSize(slot) * stride
                                  + VkDeviceSize(index) * sizeof(scene::ModelBatchObservationRecord);
        return ::hgl::render::vulkan::ReadbackBuffer(model_batch_observation_buffer_, offset,
                                  sizeof(scene::ModelBatchObservationRecord), &out);
    }

    bool GPUCullSystem::GetModelBatchObservationLease(
        const uint32_t pass_index, const uint32_t entity_index,
        ModelBatchObservationLease &out) const
    {
        out = ModelBatchObservationLease{};
        if (pass_index >= kArenaPasses || entity_index >= scene::kModelExpansionBatchDescCount
         || model_batch_gpu_bindings_[pass_index].GetCount() !=
                static_cast<int>(scene::kModelExpansionBatchDescCount))
            return false;
        const ModelBatchGpuBinding &binding =
            model_batch_gpu_bindings_[pass_index][static_cast<int>(entity_index)];
        if (!binding.valid || binding.world_identity == 0u || binding.observer_identity == 0u
         || binding.logical_view_identity == 0u || binding.outer_epoch == 0u
         || binding.entity_identity == 0u || binding.topology_generation == 0u
         || binding.binding_generation == 0u || binding.source_generation == 0u
         || binding.draw_version == 0u || binding.frame_serial == 0u)
            return false;
        if (!GetModelBatchResultState(binding.frame_slot, pass_index).IsConsumable())
            return false;
        out.valid = true;
        out.world_identity = binding.world_identity;
        out.observer_identity = binding.observer_identity;
        out.logical_view_identity = binding.logical_view_identity;
        out.outer_epoch = binding.outer_epoch;
        out.entity_identity = binding.entity_identity;
        out.topology_generation = binding.topology_generation;
        out.binding_generation = binding.binding_generation;
        out.layout_identity = binding.layout_identity;
        out.source_generation = binding.source_generation;
        out.draw_version = binding.draw_version;
        out.frame_serial = binding.frame_serial;
        return true;
    }

    void GPUCullSystem::ClearModelBatchShadowObservationPass()
    {
        model_batch_shadow_observations_.Clear();
    }

    void GPUCullSystem::BeginModelBatchShadowObservationPass(
        const math::Matrix4f &light_view, const math::Matrix4f &light_proj)
    {
        model_batch_shadow_observations_.Clear();
        if (!context_)
            return;
        RenderPassScopeState &scope = context_->Runner().PassScope();
        if (!scope.HasShadowObservationOwner())
            return;
        const ShadowObservationOwner &owner = scope.GetShadowObservationOwner();
        const ObserverViewSnapshot &snapshot = scope.GetObserverViewSnapshot();
        if (!snapshot.valid || snapshot.outer_epoch != owner.outer_epoch
         || snapshot.logical_view_identity != owner.observer_view_identity
         || !IsShadowObservationOwnerCompatible(snapshot, owner))
            return;
        if (model_batch_gpu_bindings_[0].GetCount() !=
            static_cast<int>(scene::kModelExpansionBatchDescCount))
            return;

        math::Vector4f light_forward(
            -light_view[0][2], -light_view[1][2], -light_view[2][2], 0.0f);
        const float len2 = light_forward.x * light_forward.x
                         + light_forward.y * light_forward.y
                         + light_forward.z * light_forward.z;
        if (!(len2 > 1.0e-12f))
            return;
        const float inv_len = 1.0f / std::sqrt(len2);
        light_forward.x *= inv_len;
        light_forward.y *= inv_len;
        light_forward.z *= inv_len;
        const bool orthographic = light_proj[3][3] > 0.5f;
        ++model_batch_shadow_observation_sequence_;
        if (model_batch_shadow_observation_sequence_ == 0u)
            ++model_batch_shadow_observation_sequence_;

        for (uint32_t entity = 0u; entity < scene::kModelExpansionBatchDescCount; ++entity)
        {
            if (model_batch_shadow_observations_.GetCount()
                    >= static_cast<int>(scene::impostor::kImpostorDemandMaxActiveTickets))
                break;
            ModelBatchObservationLease lease{};
            if (!GetModelBatchObservationLease(0u, entity, lease))
                continue;
            const ModelBatchGpuBinding &binding =
                model_batch_gpu_bindings_[0][static_cast<int>(entity)];
            if (!binding.valid)
                continue;
            // F2a: a slice describes the exact observation that produced it.
            // Never relabel a previous-frame/foreign view binding with the
            // current owner identity. On the real CSM prepass the pass-0
            // bindings belong to the previous frame, so this rejects them and
            // leaves the slice list empty (original model shadow stays intact).
            if (lease.world_identity != snapshot.world_identity
             || lease.observer_identity != snapshot.observer_identity
             || lease.logical_view_identity != snapshot.logical_view_identity
             || lease.logical_view_identity != owner.observer_view_identity
             || lease.outer_epoch != snapshot.outer_epoch
             || lease.outer_epoch != owner.outer_epoch
             || lease.entity_identity == 0u
             || lease.topology_generation == 0u
             || lease.binding_generation == 0u
             || lease.source_generation == 0u
             || lease.draw_version == 0u)
                continue;
            ModelBatchShadowObservationSlice slice{};
            slice.valid = true;
            slice.diagnostic_only = true;
            slice.suppress_model = false;
            slice.orthographic = orthographic;
            slice.observation_owner_identity = owner.owner_identity;
            slice.outer_epoch = lease.outer_epoch;
            slice.observer_view_identity = lease.logical_view_identity;
            slice.entity_identity = lease.entity_identity;
            slice.topology_generation = lease.topology_generation;
            slice.binding_generation = lease.binding_generation;
            slice.layout_identity = lease.layout_identity;
            slice.source_generation = lease.source_generation;
            slice.draw_version = lease.draw_version;
            slice.cascade_index = owner.cascade_index;
            slice.cascade_count = owner.cascade_count;
            slice.pass_kind = owner.pass_kind;
            slice.command_slot = binding.reservation.command_offset;
            slice.command_count = binding.reservation.segment_count;
            slice.rows_per_segment = binding.reservation.rows_per_segment;
            slice.row_capacity = binding.reservation.proxy_row_count;
            slice.render_sequence = model_batch_shadow_observation_sequence_;
            slice.light_forward = light_forward;
            model_batch_shadow_observations_.Add(slice);
        }
    }

    GPUCullSystem::ShadowProxyEligibilityResult GPUCullSystem::EvaluateShadowProxyEligibility(
        const ShadowProxyEligibilityInputs &inputs)
    {
        ShadowProxyEligibilityResult result{};
        auto reject = [&](ShadowProxyEligibilityReason reason) -> ShadowProxyEligibilityResult
        {
            result.replace_model = false;
            result.diagnostic_only = true;
            result.reason = reason;
            return result;
        };
        if (!inputs.ordinary_shadow_pass)
            return reject(ShadowProxyEligibilityReason::NotOrdinaryShadowPass);
        if (inputs.card_or_generic_route)
            return reject(ShadowProxyEligibilityReason::CardOrGenericRoute);
        if (!inputs.world_size)
            return reject(ShadowProxyEligibilityReason::NotWorldSize);
        if (inputs.fixed_pixel_size_proxy)
            return reject(ShadowProxyEligibilityReason::FixedPixelSizeProxy);
        if (!inputs.pure_far)
            return reject(ShadowProxyEligibilityReason::NotPureFar);
        if (!inputs.observation_valid)
            return reject(ShadowProxyEligibilityReason::ObservationInvalid);
        if (!inputs.ready_light_layer)
            return reject(ShadowProxyEligibilityReason::MissingReadyLightLayer);
        if (!inputs.light_direction_matches)
            return reject(ShadowProxyEligibilityReason::LightDirectionMismatch);
        if (!inputs.transform_supported)
            return reject(ShadowProxyEligibilityReason::UnsupportedTransform);
        if (!inputs.original_caster_filter_passed)
            return reject(ShadowProxyEligibilityReason::OriginalCasterFilterFailed);
        if (!inputs.capacity_ok)
            return reject(ShadowProxyEligibilityReason::CapacityExceeded);
        if (!inputs.proxy_row_committed)
            return reject(ShadowProxyEligibilityReason::ProxyRowNotCommitted);
        if (!inputs.command_range_recorded)
            return reject(ShadowProxyEligibilityReason::IndirectCommandNotRecorded);
        if (!inputs.barrier_ready)
            return reject(ShadowProxyEligibilityReason::BarrierNotReady);
        result.replace_model = true;
        result.diagnostic_only = false;
        result.reason = ShadowProxyEligibilityReason::Ok;
        return result;
    }

    bool GPUCullSystem::GetModelBatchShadowObservation(
        const uint32_t index, ModelBatchShadowObservationSlice &out) const
    {
        out = ModelBatchShadowObservationSlice{};
        if (index >= static_cast<uint32_t>(model_batch_shadow_observations_.GetCount()))
            return false;
        out = model_batch_shadow_observations_[static_cast<int>(index)];
        return out.valid;
    }

    bool GPUCullSystem::ReadbackModelBatchRow(const uint32_t slot, const uint32_t pass,
                                              const uint32_t index,
                                              scene::ssbo::InstanceTransformRow &out) const
    {
        std::memset(&out, 0, sizeof(out));
        if (!model_batch_output_ready_ || !model_batch_row_buffer_
         || slot >= kCullSubmissionSlots || pass >= kArenaPasses
         || index >= scene::kModelBatchGpuProxyRowCapacity)
            return false;
        if (!model_batch_results_[slot][pass].IsConsumable())
            return true;
        const VkDeviceSize stride = VkDeviceSize(scene::kModelBatchGpuProxyRowCapacity)
                                  * sizeof(scene::ssbo::InstanceTransformRow);
        const VkDeviceSize offset = (VkDeviceSize(slot) * kArenaPasses + pass) * stride
                                  + VkDeviceSize(index) * sizeof(scene::ssbo::InstanceTransformRow);
        return ::hgl::render::vulkan::ReadbackBuffer(model_batch_row_buffer_, offset,
                                  sizeof(scene::ssbo::InstanceTransformRow), &out);
    }

    bool GPUCullSystem::ReadbackModelBatchCustomColor(const uint32_t index,
                                                      math::Vector4f &out) const
    {
        if (!custom_data_out_buffer_ || index >= kCullOutputRows)
            return false;
        return ::hgl::render::vulkan::ReadbackBuffer(custom_data_out_buffer_,
                                  VkDeviceSize(index) * 16u, 16u, &out);
    }

    bool GPUCullSystem::ReadbackModelBatchIndirectCommand(const uint32_t slot, const uint32_t pass,
                                                           const uint32_t index,
                                                           VkDrawMeshTasksIndirectCommandEXT &out) const
    {
        std::memset(&out, 0, sizeof(out));
        if (!model_batch_output_ready_ || !model_batch_command_buffer_
         || slot >= kCullSubmissionSlots || pass >= kArenaPasses
         || index >= scene::kModelBatchGpuMaxSegments)
            return false;
        if (!model_batch_results_[slot][pass].IsConsumable())
            return true;
        const VkDeviceSize stride = VkDeviceSize(scene::kModelBatchGpuMaxSegments)
                                  * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        const VkDeviceSize offset = (VkDeviceSize(slot) * kArenaPasses + pass) * stride
                                  + VkDeviceSize(index) * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        return ::hgl::render::vulkan::ReadbackBuffer(model_batch_command_buffer_, offset,
                                  sizeof(VkDrawMeshTasksIndirectCommandEXT), &out);
    }

    bool GPUCullSystem::ReadbackModelBatchCounter(const uint32_t slot, const uint32_t pass,
                                                   const uint32_t request_index,
                                                   uint32_t &out_count, uint32_t &out_overflow) const
    {
        out_count = 0u;
        out_overflow = 0u;
        if (!model_batch_output_ready_ || !model_batch_counter_buffer_
         || slot >= kCullSubmissionSlots || pass >= kArenaPasses
         || request_index >= scene::kModelBatchGpuMaxClassifyBatches)
            return false;
        if (!model_batch_results_[slot][pass].IsConsumable())
            return true;
        const VkDeviceSize stride = VkDeviceSize(scene::kModelBatchGpuCounterCount) * sizeof(uint32_t);
        const VkDeviceSize offset = (VkDeviceSize(slot) * kArenaPasses + pass) * stride
            + VkDeviceSize(request_index) * scene::kModelBatchGpuCountersPerRequest * sizeof(uint32_t);
        uint32_t words[scene::kModelBatchGpuCountersPerRequest] = {};
        if (!::hgl::render::vulkan::ReadbackBuffer(model_batch_counter_buffer_, offset, sizeof(words), words))
            return false;
        out_count = words[0];
        out_overflow = words[1];
        return true;
    }

    bool GPUCullSystem::ReadbackModelBatchDemandPacket(
        const uint32_t slot, const uint32_t packet_index,
        scene::impostor::ImpostorDemandPacket &out) const
    {
        out = scene::impostor::ImpostorDemandPacket{};
        if (!model_batch_output_ready_ || !model_batch_demand_buffer_
         || slot >= kCullSubmissionSlots
         || packet_index >= scene::impostor::kImpostorDemandMaxPackets)
            return false;
        const VkDeviceSize offset =
            VkDeviceSize(slot) * VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes)
            + VkDeviceSize(packet_index) * sizeof(scene::impostor::ImpostorDemandPacket);
        return ::hgl::render::vulkan::ReadbackBuffer(model_batch_demand_buffer_, offset,
                                  sizeof(out), &out);
    }

    void GPUCullSystem::PollModelBatchDemandFeedbackSlots()
    {
        auto *target = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        auto *queue = target ? target->GetQueue() : nullptr;
        if (!queue)
            return;
        const ::hgl::render::vulkan::DeviceQueueCompletionOracle oracle(queue);
        for (ModelBatchDemandFeedbackSlot &slot : model_batch_demand_feedback_slots_)
        {
            if (slot.state != DemandFeedbackSlotState::InFlight || !slot.token.IsValid())
                continue;
            if (oracle.Query(slot.token) != ::hgl::render::vulkan::SubmissionCompletion::Complete)
                continue;
            slot.state = DemandFeedbackSlotState::Ready;
            slot.token.Reset();
        }
    }

    bool GPUCullSystem::PollModelBatchDemandFeedback(uint32_t &out_ring_slot,
                                                     uint32_t &out_packet_count)
    {
        out_ring_slot = UINT32_MAX;
        out_packet_count = 0u;
        if (!model_batch_demand_feedback_buffer_)
            return false;
        PollModelBatchDemandFeedbackSlots();
        for (uint32_t i = 0u; i < scene::impostor::kImpostorDemandFeedbackRingSlots; ++i)
        {
            const ModelBatchDemandFeedbackSlot &slot = model_batch_demand_feedback_slots_[i];
            if (slot.state != DemandFeedbackSlotState::Ready)
                continue;
            out_ring_slot = i;
            out_packet_count = slot.packet_count;
            return true;
        }
        return false;
    }

    bool GPUCullSystem::ReadModelBatchDemandFeedback(
        const uint32_t ring_slot, const uint32_t packet_index,
        scene::impostor::ImpostorDemandPacket &out) const
    {
        out = scene::impostor::ImpostorDemandPacket{};
        if (!model_batch_demand_feedback_buffer_
         || ring_slot >= scene::impostor::kImpostorDemandFeedbackRingSlots
         || packet_index >= model_batch_demand_feedback_slots_[ring_slot].packet_count
         || model_batch_demand_feedback_slots_[ring_slot].state != DemandFeedbackSlotState::Ready)
            return false;
        ::hgl::render::vulkan::GPUBuffer *gpu = model_batch_demand_feedback_buffer_->GetGPUBuffer();
        if (!gpu)
            return false;
        const VkDeviceSize offset =
            VkDeviceSize(ring_slot) * VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes)
            + VkDeviceSize(packet_index) * sizeof(scene::impostor::ImpostorDemandPacket);
        void *mapped = gpu->Map(offset, sizeof(out));
        if (!mapped)
            return false;
        // CPUVisible is allocated HOST_COHERENT; still request an explicit
        // invalidate so non-coherent implementations remain covered.
        if (auto *memory = model_batch_demand_feedback_buffer_->GetMemory())
        {
            if (!memory->InvalidateMapped())
            {
                gpu->Unmap();
                return false;
            }
        }
        std::memcpy(&out, mapped, sizeof(out));
        gpu->Unmap();
        return true;
    }

    bool GPUCullSystem::ReleaseModelBatchDemandFeedback(const uint32_t ring_slot)
    {
        if (ring_slot >= scene::impostor::kImpostorDemandFeedbackRingSlots
         || model_batch_demand_feedback_slots_[ring_slot].state != DemandFeedbackSlotState::Ready)
            return false;
        model_batch_demand_feedback_slots_[ring_slot] = ModelBatchDemandFeedbackSlot{};
        return true;
    }

    void GPUCullSystem::CommitModelBatchDemandFeedbackSubmitted(
        const ::hgl::render::vulkan::GpuSubmissionToken &token)
    {
        const uint32_t ring_slot = model_batch_demand_feedback_recording_slot_;
        model_batch_demand_feedback_recording_slot_ = UINT32_MAX;
        if (ring_slot >= scene::impostor::kImpostorDemandFeedbackRingSlots)
            return;
        ModelBatchDemandFeedbackSlot &slot = model_batch_demand_feedback_slots_[ring_slot];
        if (!token.IsValid())
        {
            // 没有真实凭据就无法证明提交事实：保留槽位并冻结，不猜成功也不回滚。
            if (slot.state == DemandFeedbackSlotState::Recording)
            {
                slot.state = DemandFeedbackSlotState::Unknown;
                slot.token.Reset();
            }
            return;
        }
        if (slot.state != DemandFeedbackSlotState::Recording)
        {
            slot = ModelBatchDemandFeedbackSlot{};
            return;
        }
        slot.token = token;
        slot.state = DemandFeedbackSlotState::InFlight;
    }

    void GPUCullSystem::CancelModelBatchDemandFeedbackSubmission()
    {
        const uint32_t ring_slot = model_batch_demand_feedback_recording_slot_;
        model_batch_demand_feedback_recording_slot_ = UINT32_MAX;
        if (ring_slot < scene::impostor::kImpostorDemandFeedbackRingSlots
         && model_batch_demand_feedback_slots_[ring_slot].state == DemandFeedbackSlotState::Recording)
            model_batch_demand_feedback_slots_[ring_slot] = ModelBatchDemandFeedbackSlot{};
    }

    void GPUCullSystem::FreezeModelBatchDemandFeedbackSubmission()
    {
        const uint32_t ring_slot = model_batch_demand_feedback_recording_slot_;
        model_batch_demand_feedback_recording_slot_ = UINT32_MAX;
        if (ring_slot < scene::impostor::kImpostorDemandFeedbackRingSlots
         && model_batch_demand_feedback_slots_[ring_slot].state == DemandFeedbackSlotState::Recording)
        {
            ModelBatchDemandFeedbackSlot &slot = model_batch_demand_feedback_slots_[ring_slot];
            slot.state = DemandFeedbackSlotState::Unknown;
            slot.token.Reset();
        }
    }

    void GPUCullSystem::InvalidateModelBatchOutputs(const uint32_t pass_index)
    {
        if (pass_index >= kArenaPasses)
            return;
        if (model_batch_descs_[pass_index].GetCount() ==
            static_cast<int>(scene::kModelExpansionBatchDescCount))
        {
            for (int i = 0; i < model_batch_descs_[pass_index].GetCount(); ++i)
                model_batch_descs_[pass_index][i].flags &=
                    ~scene::kModelBatchDescFlagHasExtension;
        }
        if (model_batch_extensions_[pass_index].GetCount() ==
            static_cast<int>(scene::kModelExpansionBatchDescCount))
            std::memset(model_batch_extensions_[pass_index].GetData(), 0,
                        size_t(model_batch_extensions_[pass_index].GetCount())
                            * sizeof(scene::ModelBatchExtensionDesc));
        if (model_batch_gpu_bindings_[pass_index].GetCount() ==
            static_cast<int>(scene::kModelExpansionBatchDescCount))
            std::memset(model_batch_gpu_bindings_[pass_index].GetData(), 0,
                        size_t(model_batch_gpu_bindings_[pass_index].GetCount())
                            * sizeof(ModelBatchGpuBinding));
    }

    void GPUCullSystem::InvalidateModelBatchResult(const uint32_t slot, const uint32_t pass)
    {
        if (slot >= kCullSubmissionSlots || pass >= kArenaPasses)
            return;
        model_batch_results_[slot][pass].Invalidate();
    }

    void GPUCullSystem::InvalidateModelBatchPassExtensions(const uint32_t pass_index)
    {
        if (pass_index >= kArenaPasses)
            return;
        InvalidateModelBatchOutputs(pass_index);
        for (uint32_t slot = 0u; slot < kCullSubmissionSlots; ++slot)
            InvalidateModelBatchResult(slot, pass_index);
    }

    bool GPUCullSystem::GetModelBatchResultInfo(const uint32_t slot, const uint32_t pass,
                                                ModelBatchResultInfo &out) const
    {
        out = ModelBatchResultInfo{};
        if (!model_batch_output_ready_ || slot >= kCullSubmissionSlots || pass >= kArenaPasses)
            return false;
        const ModelBatchResultState &state = model_batch_results_[slot][pass];
        out.generation = state.generation;
        out.request_count = state.request_count;
        out.valid = state.valid;
        out.empty = state.empty;
        return true;
    }

    bool GPUCullSystem::RecordModelBatchClassify(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                 const uint32_t slot, const uint32_t pass)
    {
        if (!cmd || !model_batch_output_ready_
         || slot >= kCullSubmissionSlots || pass >= kArenaPasses)
            return false;
        if (cull_submission_unknown_ || model_batch_history_frozen_)
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        model_batch_history_commit_ready_[pass] = false;

        if (model_batch_params_upload_failed_[pass])
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        const ModelBatchGpuOutputRegion region = GetModelBatchGpuOutputRegion(slot, pass);
        if (region.decision_addr == 0u || model_batch_params_addr_ == 0u)
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }

        const bool has_requests = model_batch_classify_requests_[pass].GetCount() > 0;
        const VkDeviceSize decision_stride = VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                                           * sizeof(scene::ModelBatchDecision);
        const VkDeviceSize row_stride = VkDeviceSize(scene::kModelBatchGpuProxyRowCapacity)
                                      * sizeof(scene::ssbo::InstanceTransformRow);
        const VkDeviceSize command_stride = VkDeviceSize(scene::kModelBatchGpuMaxSegments)
                                          * sizeof(VkDrawMeshTasksIndirectCommandEXT);
        const VkDeviceSize counter_stride = VkDeviceSize(scene::kModelBatchGpuCounterCount)
                                          * sizeof(uint32_t);
        const uint32_t index = slot * kArenaPasses + pass;

        if (!has_requests || !model_batch_classify_pipeline_ || !model_batch_finalize_pipeline_)
        {
            if (has_requests)
            {
                InvalidateModelBatchPassExtensions(pass);
                return false;
            }

            // No classify request: publish a verifiable empty result. Only the
            // small counter and command header ranges are cleared; expensive
            // decision/proxy/observation rows are invalidated by generation and
            // binding removal instead of being rewritten every empty pass.
            InvalidateModelBatchOutputs(pass);
            if (!RequireComputeUse(cmd, buffer_manager_, model_batch_command_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok()
             || !RequireComputeUse(cmd, buffer_manager_, model_batch_counter_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok())
            {
                InvalidateModelBatchPassExtensions(pass);
                return false;
            }
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(model_batch_command_handle_),
                            VkDeviceSize(index) * command_stride, command_stride, 0u);
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(model_batch_counter_handle_),
                            VkDeviceSize(index) * counter_stride, counter_stride, 0u);
            cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                    | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                                VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT
                                    | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
            ++model_batch_result_serial_;
            if (model_batch_result_serial_ == 0u)
                model_batch_result_serial_ = 1u;
            model_batch_results_[slot][pass].Publish(model_batch_result_serial_, 0u);
            return true;
        }

        // C4: clear this pass's decisions, commands and counters before classify.
        // R1-F: 全部必需输出表必须在清零/派发之前成功取得持有。
        if (!RequireComputeUse(cmd, buffer_manager_, model_batch_decision_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok()
         || !RequireComputeUse(cmd, buffer_manager_, model_batch_row_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok()
         || !RequireComputeUse(cmd, buffer_manager_, model_batch_command_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok()
         || !RequireComputeUse(cmd, buffer_manager_, model_batch_counter_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok())
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        if (pass == 0u && model_batch_observation_buffer_)
        {
            if (!model_batch_observation_handle_.IsValid()
             || !RequireComputeUse(cmd, buffer_manager_, model_batch_observation_handle_,
                                   ::hgl::render::vulkan::ResourceUsage::Write).Ok())
            {
                InvalidateModelBatchPassExtensions(pass);
                return false;
            }
            const VkDeviceSize observation_stride =
                VkDeviceSize(scene::kModelBatchGpuDecisionCapacity)
                * sizeof(scene::ModelBatchObservationRecord);
            cmd->FillBuffer(model_batch_observation_buffer_->GetBuffer(),
                            VkDeviceSize(slot) * observation_stride,
                            observation_stride, 0u);
        }
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(model_batch_decision_handle_),
                        VkDeviceSize(index) * decision_stride, decision_stride, 0u);
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(model_batch_row_handle_),
                        VkDeviceSize(index) * row_stride, row_stride, 0u);
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(model_batch_command_handle_),
                        VkDeviceSize(index) * command_stride, command_stride, 0u);
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(model_batch_counter_handle_),
                        VkDeviceSize(index) * counter_stride, counter_stride, 0u);
        cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_TRANSFER_BIT
                                | VK_PIPELINE_STAGE_2_HOST_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT,
                            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

        if (!detail::RecordPipelineReadUse(cmd, model_batch_classify_pipeline_handle_,
                                           "model-batch-classify"))
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        bool demand_write_recorded = false;
        if (model_batch_demand_selected_[slot] > 0u)
        {
            if (!model_batch_demand_handle_.IsValid()
             || !RequireComputeUse(cmd, buffer_manager_, model_batch_demand_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok())
            {
                InvalidateModelBatchPassExtensions(pass);
                return false;
            }
            demand_write_recorded = true;
        }

        const VkDeviceSize params_slot_bytes =
            VkDeviceSize(scene::kModelBatchGpuMaxClassifyBatches)
            * sizeof(scene::ModelBatchClassifyParams);
        const VkDeviceSize params_slice_base =
            VkDeviceSize(slot * kArenaPasses + pass) * params_slot_bytes;

        // R1-F：params/history/ready/view-meta 在首条绑定/派发前一次性登记。
        if (!RequireComputeUse(cmd, buffer_manager_, model_batch_params_handle_, ::hgl::render::vulkan::ResourceUsage::Read).Ok()
         || !RequireComputeUse(cmd, buffer_manager_, model_batch_history_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok())
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        if (model_batch_ready_bitmap_handle_.IsValid()
         && !RequireComputeUse(cmd, buffer_manager_, model_batch_ready_bitmap_handle_, ::hgl::render::vulkan::ResourceUsage::Read).Ok())
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        for (int i = 0; i < model_batch_classify_requests_[pass].GetCount(); ++i)
        {
            const ModelBatchClassifyRequest &req = model_batch_classify_requests_[pass][i];
            if (req.view_meta_handle.IsValid()
             && !RequireComputeUse(cmd, buffer_manager_, req.view_meta_handle, ::hgl::render::vulkan::ResourceUsage::Read).Ok())
            {
                InvalidateModelBatchPassExtensions(pass);
                return false;
            }
        }

        cmd->BindPipeline(model_batch_classify_pipeline_);
        for (int i = 0; i < model_batch_classify_requests_[pass].GetCount(); ++i)
        {
            const ModelBatchClassifyRequest &req = model_batch_classify_requests_[pass][i];
            struct ClassifyPush { uint64_t params_addr; uint64_t demand_addr; uint32_t instance_count; uint32_t reserved; };
            ClassifyPush push{};
            push.params_addr = model_batch_params_addr_
                             + params_slice_base
                             + VkDeviceSize(i) * sizeof(scene::ModelBatchClassifyParams);
            push.demand_addr = req.demand_addr;
            push.instance_count = req.params.instance_count;
            cmd->PushConstants(model_batch_classify_pipeline_->GetPipelineLayout(),
                               ::hgl::render::vulkan::ShaderStageFlags(VK_SHADER_STAGE_COMPUTE_BIT),
                               0u, sizeof(push), &push);
            cmd->Dispatch((req.params.instance_count + 63u) / 64u, 1u, 1u);
        }
        // Classify counters/rows must be visible to the independent finalize pass.
        cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_WRITE_BIT,
                            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

        if (!detail::RecordPipelineReadUse(cmd, model_batch_finalize_pipeline_handle_,
                                           "model-batch-finalize"))
        {
            InvalidateModelBatchPassExtensions(pass);
            return false;
        }
        cmd->BindPipeline(model_batch_finalize_pipeline_);
        struct FinalizePush { uint64_t params_addr; uint32_t request_count; uint32_t reserved; };
        FinalizePush finalize_push{};
        finalize_push.params_addr = model_batch_params_addr_ + params_slice_base;
        finalize_push.request_count = static_cast<uint32_t>(model_batch_classify_requests_[pass].GetCount());
        cmd->PushConstants(model_batch_finalize_pipeline_->GetPipelineLayout(),
                           ::hgl::render::vulkan::ShaderStageFlags(VK_SHADER_STAGE_COMPUTE_BIT),
                           0u, sizeof(finalize_push), &finalize_push);
        cmd->Dispatch((finalize_push.request_count + 63u) / 64u, 1u, 1u);

        // Decisions/commands must be visible to model expansion and indirect consumers.
        cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                            VK_ACCESS_2_SHADER_WRITE_BIT,
                            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT
                                | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);

        // C5c2/G3: copy only the bounded demand header+bitmap into a host-visible
        // ring slot, with explicit compute→transfer and transfer→host visibility.
        if (pass == 0u && model_batch_demand_selected_[slot] > 0u
         && demand_write_recorded
         && model_batch_demand_buffer_ && model_batch_demand_handle_.IsValid()
         && model_batch_demand_feedback_buffer_
         && model_batch_demand_feedback_handle_.IsValid())
        {
            if (model_batch_demand_feedback_recording_slot_ != UINT32_MAX)
                CancelModelBatchDemandFeedbackSubmission();
            PollModelBatchDemandFeedbackSlots();
            uint32_t ring_slot = UINT32_MAX;
            for (uint32_t i = 0u; i < scene::impostor::kImpostorDemandFeedbackRingSlots; ++i)
            {
                if (model_batch_demand_feedback_slots_[i].state == DemandFeedbackSlotState::Free)
                {
                    ring_slot = i;
                    break;
                }
            }
            if (ring_slot != UINT32_MAX)
            {
                ModelBatchDemandFeedbackSlot &feedback =
                    model_batch_demand_feedback_slots_[ring_slot];
                feedback = ModelBatchDemandFeedbackSlot{};
                const uint32_t packet_count = model_batch_demand_selected_[slot];
                const VkDeviceSize bytes = VkDeviceSize(packet_count)
                    * sizeof(scene::impostor::ImpostorDemandPacket);
                const VkDeviceSize src_offset =
                    VkDeviceSize(slot) * VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes);
                const VkDeviceSize dst_offset =
                    VkDeviceSize(ring_slot) * VkDeviceSize(scene::impostor::kImpostorDemandFrameBytes);
                const VkBuffer demand_vk = buffer_manager_->GetDeviceVkBuffer(model_batch_demand_handle_);
                const VkBuffer ring_vk = buffer_manager_->GetDeviceVkBuffer(model_batch_demand_feedback_handle_);
                ::hgl::render::vulkan::BufferBorrow demand_borrow =
                    buffer_manager_->BorrowDeviceBuffer(model_batch_demand_handle_);
                ::hgl::render::vulkan::BufferBorrow ring_borrow =
                    buffer_manager_->BorrowDeviceBuffer(model_batch_demand_feedback_handle_);
                bool uses_ok = demand_vk != VK_NULL_HANDLE && ring_vk != VK_NULL_HANDLE
                    && static_cast<bool>(demand_borrow) && static_cast<bool>(ring_borrow);
                if (uses_ok)
                {
                    ::hgl::render::vulkan::ResourceLease source_read_lease;
                    const ::hgl::render::vulkan::FrameDiag read_diag = cmd->RecordConsumerReadUse(
                        demand_borrow->GetResourceIdentity(), source_read_lease);
                    if (!read_diag.Ok() && read_diag.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
                        uses_ok = false;
                }
                if (uses_ok)
                {
                    ::hgl::render::vulkan::ResourceLease ring_write_lease;
                    const ::hgl::render::vulkan::FrameDiag write_diag = cmd->RecordResourceUse(
                        ring_borrow->GetResourceIdentity(),
                        ::hgl::render::vulkan::ResourceUsage::Write, ring_write_lease);
                    if (!write_diag.Ok())
                        uses_ok = false;
                }
                if (!uses_ok)
                {
                    feedback = ModelBatchDemandFeedbackSlot{};
                    if (model_batch_demand_feedback_recording_slot_ == ring_slot)
                        model_batch_demand_feedback_recording_slot_ = UINT32_MAX;
                    MLogWarningF(ECSCull, "[GPUCullSystem] demand feedback use registration refused; feedback canceled without affecting classify");
                }
                else
                {
                    feedback.state = DemandFeedbackSlotState::Recording;
                    feedback.packet_count = packet_count;
                    model_batch_demand_feedback_recording_slot_ = ring_slot;
                    cmd->BufferMemoryBarrier2(
                        demand_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_ACCESS_2_TRANSFER_READ_BIT,
                        src_offset, bytes);
                    VkBufferCopy region{};
                    region.srcOffset = src_offset;
                    region.dstOffset = dst_offset;
                    region.size = bytes;
                    vkCmdCopyBuffer(VkCommandBuffer(*cmd), demand_vk, ring_vk, 1u, &region);
                    cmd->BufferMemoryBarrier2(
                        ring_vk,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_2_HOST_BIT,
                        VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_ACCESS_2_HOST_READ_BIT,
                        dst_offset, bytes);
                }
            }
        }
        model_batch_history_commit_ready_[pass] = true;
        ++model_batch_result_serial_;
        if (model_batch_result_serial_ == 0u)
            model_batch_result_serial_ = 1u;
        model_batch_results_[slot][pass].Publish(
            model_batch_result_serial_,
            static_cast<uint32_t>(model_batch_classify_requests_[pass].GetCount()));
        return true;
    }

    void GPUCullSystem::AbortBatchTagWrite()
    {
        if (batch_tag_cpu_ && batch_tag_buffer_)
            buffer_manager_->UnmapDeviceBuffer(batch_tag_handle_);
        if (batch_tag_cpu_pass_ < kArenaPasses)
            batch_layout.Abort(batch_tag_cpu_pass_);
        batch_tag_cpu_ = nullptr;
        batch_tag_cpu_slot_ = UINT32_MAX;
        batch_tag_cpu_pass_ = UINT32_MAX;
    }

    uint32_t *GPUCullSystem::BeginBatchTagWrite(uint32_t pass_index)
    {
        if (!batch_tag_buffer_ || !context_ || pass_index >= kArenaPasses)
            return nullptr;

        if (batch_tag_cpu_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] batch tag write already active in slot={}", batch_tag_cpu_slot_);
            return nullptr;
        }

        const uint32_t slot = context_->Runner().GetFrameIndex() % kCullSubmissionSlots;
        if (!WaitForCullSlot(slot))
        {
            batch_layout.Abort(pass_index);
            return nullptr;
        }

        // T4c2：本 pass 那一块批分区清零——**必须每帧清**，否则上一帧写过、本帧没写的批
        // 会留下残留行（capacity 非零），被本帧仍有效的标签引用 ⇒ 凭空写行。
        batch_layout.ResetPass(pass_index);

        const VkDeviceSize slot_bytes = VkDeviceSize(kArenaPasses * kMaxVisibleEntities) * sizeof(uint32_t);
        const VkDeviceSize block_bytes = VkDeviceSize(kMaxVisibleEntities) * sizeof(uint32_t);

        // 只 Map / 只清**本 pass 那一块**（整表清空会盖掉另一 pass 的标签）。
        uint32_t *p = static_cast<uint32_t *>(
            buffer_manager_->MapDeviceBuffer(batch_tag_handle_, VkDeviceSize(slot) * slot_bytes
                                       + VkDeviceSize(pass_index) * block_bytes,
                                   block_bytes).Resolve());
        if (!p)
        {
            batch_layout.Abort(pass_index);
            MLogErrorF(ECSCull,"[GPUCullSystem] cannot map batch tags slot={} pass={}", slot, pass_index);
            return nullptr;
        }

        batch_tag_cpu_ = p;
        batch_tag_cpu_slot_ = slot;
        batch_tag_cpu_pass_ = pass_index;

        // 整表打"无批"初值：本帧未上标签的实体（未接管批 / 未进批）一律被 cull 跳过。
        for (uint32_t i = 0; i < kMaxVisibleEntities; ++i)
            p[i] = kInvalidBatchTag;

        return p;
    }

    void GPUCullSystem::SetBatchLayout(uint32_t pass_index, uint32_t batch_index, uint32_t row_base,
                                       uint32_t capacity, uint32_t topology, uint32_t group_size,
                                       uint32_t dispatch_mode, uint32_t dispatch_flags)
    {
        // 越界 fail-fast、切片 4 行对齐契约、行字段写法全部在 BatchLayoutStaging（分区唯一权威）
        batch_layout.SetLayout(pass_index, batch_index, row_base, capacity, topology,
                               group_size, dispatch_mode, dispatch_flags);
    }

    bool GPUCullSystem::EndBatchLayout(uint32_t pass_index, uint32_t batch_count)
    {
        if (!context_ || pass_index >= kArenaPasses)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] cannot finish batch layout: invalid context or pass={}", pass_index);
            AbortBatchTagWrite();
            return false;
        }

        const uint32_t slot = context_->Runner().GetFrameIndex() % kCullSubmissionSlots;
        if (!batch_tag_cpu_ || batch_tag_cpu_slot_ != slot
            || batch_tag_cpu_pass_ != pass_index || !batch_tag_buffer_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] cannot finish batch layout slot={} pass={} mapped_slot={} mapped_pass={}",
                      slot, pass_index, batch_tag_cpu_slot_, batch_tag_cpu_pass_);
            AbortBatchTagWrite();
            batch_layout.Abort(pass_index);
            return false;
        }

        if (!BatchLayoutStaging::IsValidBatchCount(batch_count))
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] 批数越界：{} > kMaxBatches({}) ⇒ 拒绝写入",
                      batch_count, kMaxBatches);
            AbortBatchTagWrite();
            batch_layout.Abort(pass_index);
            return false;
        }

        // 1) 标签 unmap（Map 期内已直写；host-visible ⇒ unmap 后对后续提交可见）
        buffer_manager_->UnmapDeviceBuffer(batch_tag_handle_);
        batch_tag_cpu_ = nullptr;
        batch_tag_cpu_slot_ = UINT32_MAX;
        batch_tag_cpu_pass_ = UINT32_MAX;

        // 2) 分区表落**当前帧槽**那一份（T4c2：整张两块一起落——未写的那块是零，
        //    shader 据 `capacity == 0` 跳过该 pass）
        if (batch_count > 0)
        {
            const VkDeviceSize slot_bytes = VkDeviceSize(kArenaPasses * kBatchBlockStride) * sizeof(BatchLayoutStaging::Row);

            void *dst = batch_info_buffer_ ? buffer_manager_->MapDeviceBuffer(batch_info_handle_, VkDeviceSize(slot) * slot_bytes, slot_bytes).Resolve() : nullptr;
            if (!dst)
            {
                batch_layout.Abort(pass_index);
                MLogErrorF(ECSCull,"[GPUCullSystem] cannot map batch layout slot={} pass={}", slot, pass_index);
                return false;
            }
            std::memcpy(dst, batch_layout.Data(),
                        size_t(kArenaPasses * kBatchBlockStride) * sizeof(BatchLayoutStaging::Row));
            buffer_manager_->UnmapDeviceBuffer(batch_info_handle_);
        }
        batch_layout.Commit(pass_index, batch_count);
        return true;
    }

    uint32_t GPUCullSystem::GetBatchCounterByteOffset(uint32_t pass_index, uint32_t batch_index) const
    {
        const uint32_t slot = context_ ? (context_->Runner().GetFrameIndex() % kCullSubmissionSlots) : 0u;
        const VkDeviceSize slot_bytes =
            VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride) * sizeof(uint32_t);

        return uint32_t(VkDeviceSize(slot) * slot_bytes
                      + VkDeviceSize(BatchBlockBase(pass_index) + batch_index) * sizeof(uint32_t));
    }

    uint32_t GPUCullSystem::GetOverflowCounterByteOffset(uint32_t pass_index) const
    {
        // 块内溢出槽 = 块内第 `batch_count` 行（与 GLSL 口径一致）
        // 与着色器同口径：GLSL 溢出槽 = `block_base + pc.batch_count`，而 pc 下发的是**主帧**
        // 那份批数 ⇒ 读侧也用主帧那份（pass 1 的该槽仅为信息量，不作判据）。
        return GetBatchCounterByteOffset(pass_index, batch_layout.BatchCount(0));
    }

    uint32_t *GPUCullSystem::MapCurrentBatchCounters(uint32_t pass_index)
    {
        if (!batch_counter_buffer_ || !context_)
            return nullptr;

        // 契约（§9 M6）：Map 之前必须 `SyncForParityReadback()` 把队列排到**本帧** dispatch 完成
        // ——Host Coherent ≠ 已执行（异步派发后直接 Map 读到的是上一已定帧的残影：对拍会"全绿"
        // 而数据是旧的）。违反 = 台架接线错 ⇒ 响亮一次 + **不给数据**（返回 null 让调用方跳过）。
        if (counters_sync_frame_ != context_->Runner().GetFrameIndex())
        {
            if (!reported_unsynced_map_)
            {
                reported_unsynced_map_ = true;
                MLogErrorF(ECSCull,"[GPUCullSystem] MapCurrentBatchCounters 未先 SyncForParityReadback（本帧={} / 已同步帧={}）⇒ 读数是残影，拒绝返回（契约 §9 M6）",
                          context_->Runner().GetFrameIndex(), counters_sync_frame_);
            }
            return nullptr;
        }

        const uint32_t slot = context_->Runner().GetFrameIndex() % kCullSubmissionSlots;
        const VkDeviceSize slot_bytes =
            VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride) * sizeof(uint32_t);
        const VkDeviceSize block_off  = VkDeviceSize(BatchBlockBase(pass_index)) * sizeof(uint32_t);

        // 返回**该 pass 块的起点**：调用方按 `counters[b]`（b < batch_count）+ `counters[batch_count]`
        // （块内溢出槽）解读，与单块时代口径一致。
        batch_counter_cpu_ = static_cast<uint32_t *>(
            buffer_manager_->MapDeviceBuffer(batch_counter_handle_, VkDeviceSize(slot) * slot_bytes + block_off, slot_bytes - block_off).Resolve());

        return batch_counter_cpu_;
    }

    void GPUCullSystem::UnmapCurrentBatchCounters()
    {
        if (batch_counter_cpu_ && batch_counter_buffer_)
        {
            buffer_manager_->UnmapDeviceBuffer(batch_counter_handle_);
            batch_counter_cpu_ = nullptr;
        }
    }

    bool GPUCullSystem::ReadbackBatchMaterialRows(
        const uint32_t pass_index, const uint32_t batch_index,
        ::hgl::mtl::MaterialInstanceAddresses *out_rows,
        const uint32_t capacity, uint32_t &out_count) const
    {
        out_count = 0u;
        if (!context_ || !mtl_out_buffer_ || !batch_counter_cpu_)
            return false;
        if (counters_sync_frame_ != context_->Runner().GetFrameIndex())
            return false;

        uint32_t row_base = 0u;
        uint32_t row_capacity = 0u;
        if (!GetBatchLayout(pass_index, batch_index, row_base, row_capacity))
            return false;

        const uint32_t count = batch_counter_cpu_[batch_index];
        if (count > row_capacity || count > capacity || (count != 0u && !out_rows))
            return false;
        if (count == 0u)
            return true;

        ::hgl::render::vulkan::GPUBuffer *gpu = mtl_out_buffer_->GetGPUBuffer();
        if (!gpu)
            return false;
        const auto *rows = static_cast<const ::hgl::mtl::MaterialInstanceAddresses *>(
            gpu->Map(VkDeviceSize(row_base) * sizeof(::hgl::mtl::MaterialInstanceAddresses),
                     VkDeviceSize(count) * sizeof(::hgl::mtl::MaterialInstanceAddresses)));
        if (!rows)
            return false;
        for (uint32_t i = 0u; i < count; ++i)
            out_rows[i] = rows[i];
        gpu->Unmap();
        out_count = count;
        return true;
    }

    bool GPUCullSystem::SyncForParityReadback()
    {
        // The inline main cull completes with the render-target submission. Wait only
        // on parity samples; production culling never blocks the CPU.
        auto *target = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        auto *queue = target ? target->GetQueue() : nullptr;
        if (!queue)
            return false;

        if (!queue->WaitLastSubmitFence())
            return false;

        // 契约（§9 M6）：记下"本帧已同步"，供 `MapCurrentBatchCounters` 校验
        // （台架的 Sync → Map 在同一采样帧内成套执行；跨帧复用即残影）。
        counters_sync_frame_ = context_ ? context_->Runner().GetFrameIndex() : 0u;
        return true;
    }

    bool GPUCullSystem::ValidateClusterLodSelection(const bool late, uint32_t &checked)
    {
        checked = 0;
        if (!context_ || !SyncForParityReadback())
            return false;
        const uint32_t slot = context_->Runner().GetFrameIndex() % kCullSubmissionSlots;
        ValueArray<uint32_t> selection;
        ClusterLodStats header;
        auto *graphics = context_->Environment().GetGraphicsContext();
        auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        auto *target = context_->Environment().GetRenderTarget();
        auto *cameras = context_->RenderData().CameraRows();
        const auto *camera = cameras
            ? cameras->GetCameraRow(context_->GetActiveCameraRow() / kCullSubmissionSlots, slot)
            : nullptr;
        if (!registry || !target || !camera
            || !cluster_lod_.ReadStats(slot, late, header) || header.overflow || header.invalid
            || !cluster_lod_.ReadSelection(slot, late, selection))
        {
            MLogErrorF(ECSCull,"[ClusterLOD] Parity snapshot unavailable or rejected");
            return false;
        }
        ::hgl::render::vulkan::Buffer *items = late ? late_meshlet_work_item_buffer_ : meshlet_work_item_buffer_;
        const VkDeviceSize item_base = VkDeviceSize(slot)
            * (late ? kLateMeshletWorkItemCapacity : kMeshletWorkItemCapacity)
            * sizeof(scene::ssbo::MeshletWorkItem);
        const uint32_t item_capacity = header.item_capacity;
        if (header.dispatch_x > item_capacity || item_capacity != ClusterLodSelection::kItemCapacity)
            return false;
        uint32_t total_selected = 0, total_triangles = 0;
        for (uint32_t i = 0; i < header.dispatch_x; ++i)
        {
            const uint32_t row = selection[ClusterLodSelection::kHeaderWords + i];
            scene::ssbo::MeshletWorkItem item;
            if (row >= item_capacity
                || !::hgl::render::vulkan::ReadbackBuffer(items, item_base + VkDeviceSize(row) * sizeof(item),
                                       sizeof(item), &item))
                return false;
            scene::ssbo::ClusterGeometryBaseRow geometry;
            const auto *base = &geometry;
            if (!::hgl::render::vulkan::ReadbackBuffer(registry->GetBuffer(scene::GlobalSSBOType::ClusterGeometryBasePool),
                    VkDeviceSize(item.geometry_id) * sizeof(geometry), sizeof(geometry), &geometry)
                || item.meshlet_first != base->descriptor_first)
            {
                MLogErrorF(ECSCull,"[ClusterLOD] Geometry mapping unavailable: row={} geometry={}", row, item.geometry_id);
                return false;
            }
            uint32_t transform_row = 0;
            math::Matrix4f transform;
            if (!::hgl::render::vulkan::ReadbackBuffer(l2w_out_buffer_, VkDeviceSize(item.instance_row) * sizeof(uint32_t),
                                     sizeof(transform_row), &transform_row)
                || !::hgl::render::vulkan::ReadbackBuffer(l2w_data_buffer_, VkDeviceSize(transform_row) * sizeof(transform),
                                        sizeof(transform), &transform))
                return false;
            scene::ClusterGeometryData clusters;
            if (!clusters.metas.Resize(static_cast<int>(base->cluster_count))
                || !clusters.descriptors.Resize(static_cast<int>(base->cluster_count))
                || !clusters.groups.Resize(static_cast<int>(base->group_count)))
                return false;
            if (!::hgl::render::vulkan::ReadbackBuffer(registry->GetBuffer(scene::GlobalSSBOType::ClusterMetaPool),
                    VkDeviceSize(base->cluster_first) * sizeof(scene::ssbo::ClusterMetaRow),
                    VkDeviceSize(base->cluster_count) * sizeof(scene::ssbo::ClusterMetaRow), clusters.metas.GetData())
                || !::hgl::render::vulkan::ReadbackBuffer(registry->GetBuffer(scene::GlobalSSBOType::ClusterDescriptorPool),
                    VkDeviceSize(base->descriptor_first) * sizeof(scene::ssbo::MeshletDescriptorRow),
                    VkDeviceSize(base->cluster_count) * sizeof(scene::ssbo::MeshletDescriptorRow),
                    clusters.descriptors.GetData())
                || !::hgl::render::vulkan::ReadbackBuffer(registry->GetBuffer(scene::GlobalSSBOType::ClusterGroupPool),
                    VkDeviceSize(base->group_first) * sizeof(scene::ssbo::ClusterGroupRow),
                    VkDeviceSize(base->group_count) * sizeof(scene::ssbo::ClusterGroupRow), clusters.groups.GetData()))
            {
                MLogErrorF(ECSCull,"[ClusterLOD] Geometry DAG snapshot failed: geometry={}", item.geometry_id);
                return false;
            }
            double matrix[16];
            for (uint32_t col = 0; col < 4; ++col)
                for (uint32_t component = 0; component < 4; ++component)
                    matrix[col * 4 + component] = transform[col][component];
            scene::ClusterCameraParams params;
            for (uint32_t component = 0; component < 3; ++component)
            {
                params.eye[component] = camera->pos[component];
                params.forward[component] = camera->view_line[component];
            }
            params.proj11 = camera->projection[1][1];
            params.viewport_height = target->GetViewportInfo()->viewport_resolution.y;
            params.near_plane = camera->znear;
            params.ortho = camera->projection[3][3] != 0.0f;
            params.pixel_threshold = cluster_lod_.PixelThreshold();
            params.l2w = matrix;
            scene::ssbo::ClusterWorkItem work;
            work.instance_row = item.instance_row;
            work.part_row = item.part_row;
            work.cluster_count = base->cluster_count;
            work.descriptor_first = base->descriptor_first;
            ValueArray<scene::ssbo::ClusterSelectedRow> expected;
            ValueArray<uint8_t> seen;
            if (!expected.Resize(static_cast<int>(base->cluster_count))
                || !seen.Resize(static_cast<int>(base->cluster_count)))
                return false;
            mem_fill(seen.GetData(), uint8_t(0), static_cast<size_t>(seen.GetCount()));
            scene::ClusterCutStats stats;
            const auto result = scene::BuildClusterCameraCut(clusters, params, work, base->cluster_count,
                                                              expected.GetData(), stats);
            if (!result.ok || !stats.valid || stats.selected_clusters != item.meshlet_count)
            {
                MLogErrorF(ECSCull,"[ClusterLOD] CPU cut mismatch: row={} cpu={} gpu={} error={}",
                          row, stats.selected_clusters, item.meshlet_count, result.error);
                return false;
            }
            const uint32_t selected_base =
                selection[ClusterLodSelection::kHeaderWords + item_capacity + row];
            const uint32_t selection_words = static_cast<uint32_t>(selection.GetCount());
            if (selected_base >= selection_words || item.meshlet_count > selection_words - selected_base)
                return false;
            for (uint32_t c = 0; c < item.meshlet_count; ++c)
            {
                const uint32_t id = selection[selected_base + c];
                if (id >= base->cluster_count || seen[id])
                {
                    MLogErrorF(ECSCull,"[ClusterLOD] Invalid or duplicate selected ID: row={} cluster={}", row, id);
                    return false;
                }
                seen[id] = 1u;
            }
            for (uint32_t c = 0; c < stats.selected_clusters; ++c)
                if (!seen[expected[c].cluster_index])
                {
                    MLogErrorF(ECSCull,"[ClusterLOD] Selected ID mismatch: row={} cluster={}",
                              row, expected[c].cluster_index);
                    return false;
                }
            total_selected += stats.selected_clusters;
            total_triangles += stats.selected_triangles;
            ++checked;
        }
        if (total_selected != header.selected_clusters || total_triangles != header.selected_triangles)
        {
            MLogErrorF(ECSCull,"[ClusterLOD] Selection statistics mismatch: clusters={}/{} triangles={}/{}",
                      total_selected, header.selected_clusters, total_triangles, header.selected_triangles);
            return false;
        }
        return true;
    }

    bool GPUCullSystem::CreateDispatchResources()
    {
        if (cull_queue_)
        {
            if (static_cast<VkQueue>(*cull_queue_) == device_->GetGraphicsQueue())
                return true;
            MLogErrorF(ECSCull,"[GPUCullSystem] cull queue must be the graphics queue");
            return false;
        }

        // 队列一份：fence 环深度 = 帧槽数；每个命令缓冲单独记住其提交 fence 槽，
        // 重录前等待该槽，而不是假设固定帧数后 GPU 必定完成。
        cull_queue_ = device_->CreateQueue("GPUCullSystem:Queue",
                                           uint32_t(kCullSubmissionSlots), false);
        if (!cull_queue_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] CreateDispatchResources: CreateQueue failed");
            return false;
        }
        if (static_cast<VkQueue>(*cull_queue_) != device_->GetGraphicsQueue())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] cull queue must be the graphics queue");
            return false;
        }

        // 命令缓冲环：一次性分配 kCullSubmissionSlots 个，按帧槽取用；Begin 前的
        // fence wait 保证它不再处于 pending 状态，graphics pool 允许单独 reset。
        for (uint32_t i = 0; i < kCullSubmissionSlots; ++i)
        {
            const AnsiString name = AnsiString("GPUCullSystem.Cmd[") + AnsiString::numberOf(i) + "]";
            cull_cmds_[i] = device_->CreateComputeCommandBuffer(name);
            if (!cull_cmds_[i])
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] CreateDispatchResources: cmd ring[{}] failed", i);
                return false;
            }
        }

        MLogInfoF(ECSCull,"[GPUCullSystem] Dispatch resources created: queue + {}-slot cmd ring",
                 uint32_t(kCullSubmissionSlots));
        return true;
    }

    bool GPUCullSystem::WaitForCullSlot(uint32_t slot)
    {
        if (!cull_cmd_submitted_[slot])
            return true;

        if (!cull_queue_ || !cull_cmds_[slot])
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] cannot reuse cull slot={}: queue or command buffer unavailable",
                      slot);
            return false;
        }

        // 按该命令的确切 token 收敛：在飞提交有限等待，历史记录回收后由统一
        // 完成判定器核验身份与已证明水位，不能仅凭当前 fence 槽状态判断历史提交。
        const ::hgl::render::vulkan::FrameDiag settle = SettleComputeSubmission(cull_cmds_[slot],
                                                               cull_queue_,
                                                               cull_submit_tokens_[slot],
                                                               true);
        if(::hgl::render::vulkan::FrameSubmitStatus::Ok!=settle.status
           && ::hgl::render::vulkan::FrameSubmitStatus::Already!=settle.status)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] cannot settle cull slot={} fence_slot={} submit={}: {}",
                      slot, cull_cmd_fence_slots_[slot],
                      static_cast<unsigned long long>(cull_submit_tokens_[slot].submit_serial),
                      settle.reason);
            return false;
        }

        cull_cmd_submitted_[slot] = false;
        return true;
    }

    bool GPUCullSystem::RecordCullDispatchUses(::hgl::render::vulkan::CommandBuffer *cmd,
                                                const uint32_t pass_index)
    {
        if (!cmd || !buffer_manager_ || pass_index >= kArenaPasses)
            return false;

        const auto req=[&](const BufferHandle &handle,::hgl::render::vulkan::ResourceUsage usage)->bool
        {
            return RequireComputeUse(cmd,buffer_manager_,handle,usage).Ok();
        };
        const auto optional=[&](const BufferHandle &handle,const bool enabled,::hgl::render::vulkan::ResourceUsage usage)->bool
        {
            if(enabled)
                return RequireComputeUse(cmd,buffer_manager_,handle,usage).Ok();
            return RecordComputeUse(cmd,buffer_manager_,handle,usage).Ok();
        };

        // cull 写入的输出表（必需）；Indirect 命令表必须经显式 Indirect 类型入口。
        if(!req(visible_indices_handle_,::hgl::render::vulkan::ResourceUsage::Write)
         || !RequireComputeIndirectUse(cmd,buffer_manager_,indirect_commands_handle_,::hgl::render::vulkan::ResourceUsage::Write).Ok()
         || !req(draw_count_handle_,::hgl::render::vulkan::ResourceUsage::Write)
         || !req(l2w_out_handle_,::hgl::render::vulkan::ResourceUsage::Write)
         || !req(cmds_out_handle_,::hgl::render::vulkan::ResourceUsage::Write)
         || !req(mtl_out_handle_,::hgl::render::vulkan::ResourceUsage::Write)
         || !req(bone_offset_out_handle_,::hgl::render::vulkan::ResourceUsage::Write)
         || !req(batch_counter_handle_,::hgl::render::vulkan::ResourceUsage::Write))
            return false;

        // Model-batch command/counter headers are always written (including a
        // verifiable empty result); full decision/proxy tables are on-demand.
        if (!req(model_batch_command_handle_, ::hgl::render::vulkan::ResourceUsage::Write)
         || !req(model_batch_counter_handle_, ::hgl::render::vulkan::ResourceUsage::Write))
            return false;
        if (model_batch_classify_requests_[0].GetCount() > 0
         && (!req(model_batch_decision_handle_, ::hgl::render::vulkan::ResourceUsage::Write)
          || !req(model_batch_row_handle_, ::hgl::render::vulkan::ResourceUsage::Write)))
            return false;

        // Cluster meshlet 输出仅在对应缓冲启用时必需；未启用时光荣跳过。
        if(!optional(meshlet_work_item_handle_,meshlet_work_item_buffer_!=nullptr,::hgl::render::vulkan::ResourceUsage::Write)
         || !optional(meshlet_work_item_count_handle_,meshlet_work_item_count_buffer_!=nullptr,::hgl::render::vulkan::ResourceUsage::Write)
         || !optional(late_meshlet_work_item_handle_,late_meshlet_work_item_buffer_!=nullptr,::hgl::render::vulkan::ResourceUsage::Write)
         || !optional(late_meshlet_work_item_count_handle_,late_meshlet_work_item_count_buffer_!=nullptr,::hgl::render::vulkan::ResourceUsage::Write))
            return false;

        // cull 读取的输入表（必需）。
        if(!req(batch_tag_handle_,::hgl::render::vulkan::ResourceUsage::Read)
         || !req(batch_info_handle_,::hgl::render::vulkan::ResourceUsage::Read)
         || !req(custom_data_out_handle_,::hgl::render::vulkan::ResourceUsage::Read)
         || !req(expansion_arena_handle_,::hgl::render::vulkan::ResourceUsage::Read))
            return false;

        // 显式受管批次矩阵缓冲由 shader 经 BDA 读取；数组按实体稀疏存放，
        // 未绑定实体的空句柄不构成必需缺失。只登记当前录制 pass 的实际读取，
        // 避免主/阴影命令互相冒领另一 pass 的读证据。
        for (int i = 0; i < model_batch_external_handles_[pass_index].GetCount(); ++i)
        {
            const BufferHandle &external = model_batch_external_handles_[pass_index][i];
            if (external.IsValid() && !req(external, ::hgl::render::vulkan::ResourceUsage::Read))
                return false;
        }

        // 深度遮挡测试按帧读 HZB Mip 链；HZB 缓冲未初始化（功能关闭）时才允许跳过。
        if(!optional(hzb_depth_handle_,hzb_depth_buffer_!=nullptr,::hgl::render::vulkan::ResourceUsage::Read))
            return false;

        return true;
    }

    bool GPUCullSystem::RecordInlineMainCull(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                             const CullPhaseMode phase_mode)
    {
        if(!cmd || !cmd->IsBegin())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] inline cull requires an active RenderCmdBuffer");
            return false;
        }
        if(cull_submission_unknown_ || model_batch_history_frozen_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] refusing main cull recording: previous submission outcome unknown");
            return false;
        }

        if(!EnsureInitialized() || !context_ || !device_ || !compute_pipeline_)
            return false;

        if(phase_mode != CullPhaseMode::SinglePhase
           && phase_mode != CullPhaseMode::TwoPhaseEarly
           && phase_mode != CullPhaseMode::TwoPhaseLate)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] inline cull phase mode is invalid");
            return false;
        }

        const auto &entity_table = context_->EntityRenderState().EntityGPU();
        const uint32_t entity_count = entity_table.GetActiveHighWater();
        if (entity_table.kCapacity == 0u)
            return true;

        const uint32_t frame_slot = context_->Runner().GetFrameIndex();
        const uint32_t batch_slot = frame_slot % kCullSubmissionSlots;
        const uint64_t world_addr =
            context_->GPUResources().GetWorldAddressesAddress();
        auto *gc = context_->Environment().GetGraphicsContext();
        auto *global_registry = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        const uint64_t global_addr =
            global_registry ? global_registry->GetGlobalAddressesAddress() : 0;
        if(world_addr == 0 || global_addr == 0)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] inline cull missing frame address tables world={} global={}",
                      static_cast<unsigned long long>(world_addr),
                      static_cast<unsigned long long>(global_addr));
            return false;
        }

        const CullOutputStream output_stream =
            phase_mode == CullPhaseMode::TwoPhaseLate
                ? CullOutputStream::MainLate
                : CullOutputStream::MainEarly;

        // R1-F：所有写出/读入表在第一条 GPU 命令之前取得持有；必需登记失败即放弃本帧录制。
        if(!RecordCullDispatchUses(cmd, 0u))
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] main cull resource uses rejected; abort recording");
            return false;
        }
        if(!custom_data_out_seeded_ && custom_data_out_buffer_
           && !RequireComputeUse(cmd,buffer_manager_,custom_data_out_handle_,::hgl::render::vulkan::ResourceUsage::Write).Ok())
            return false;
        if(cull_diagnostic_buffer_
           && !RequireComputeUse(cmd,buffer_manager_,cull_diagnostic_handle_,::hgl::render::vulkan::ResourceUsage::Write).Ok())
            return false;

        // 诊断 flags 由 RenderFrameSync 的 `Update()` 每帧先清零并按活动 run 设置；
        // 主 cull 在之后录制 ⇒ 此处保留 flags，让主 dispatch 的 arena 看到诊断/故障位。
        WriteModelExpansionArena(batch_slot, 0u);

        CullPushConstants pc{};
        pc.addr_world_addresses = world_addr;
        pc.addr_global_addresses = global_addr;
        pc.visible_indices_addr = visible_indices_addr_;
        pc.indirect_commands_addr = indirect_commands_addr_;
        pc.l2w_out_addr = l2w_out_addr_;
        pc.cmds_out_addr = cmds_out_addr_;
        pc.mtl_out_addr = mtl_out_addr_;
        pc.bone_offset_out_addr = bone_offset_out_addr_;
        pc.draw_count_addr = draw_count_addr_
                           + static_cast<uint64_t>(output_stream) * sizeof(uint32_t);
        pc.batch_tag_addr = batch_tag_addr_
                          + VkDeviceSize(batch_slot)
                              * VkDeviceSize(kArenaPasses * kMaxVisibleEntities)
                              * sizeof(uint32_t);
        pc.batch_info_addr = batch_info_addr_
                           + VkDeviceSize(batch_slot)
                               * VkDeviceSize(kArenaPasses * kBatchBlockStride)
                               * sizeof(BatchLayoutStaging::Row);
        pc.batch_counter_addr = batch_counter_addr_
                              + VkDeviceSize(batch_slot)
                                  * VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride)
                                  * sizeof(uint32_t);
        pc.entity_count = entity_count;
        pc.max_visible_count = kMaxVisibleEntities;
        pc.camera_row = context_->GetActiveCameraRow();
        pc.batch_count = batch_layout.BatchCount(0);
        pc.batch_block_stride = kBatchBlockStride;
        pc.batch_count_shadow = batch_layout.BatchCount(1);
        pc.cull_phase_mode = (static_cast<uint32_t>(phase_mode) & 0xFFu)
                           | (static_cast<uint32_t>(context_->GetShadowOwnerWorldDomain()) << 8u);
        pc.active_output_stream = static_cast<uint32_t>(output_stream);

        cmd->MemoryBarrier2(
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT
                | VK_ACCESS_2_SHADER_WRITE_BIT);

        if(phase_mode == CullPhaseMode::TwoPhaseEarly
           && !part_history_buffer_.RecordClearWriteBuffer(cmd))
            return false;

        const VkDeviceSize draw_count_offset = CullDrawCountOffset(output_stream);
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(draw_count_handle_), draw_count_offset,
                        sizeof(uint32_t), 0);
        cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(draw_count_handle_),
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                  draw_count_offset, sizeof(uint32_t));

        const CullOutputStream stream = output_stream;
        const VkDeviceSize counter_bytes = CullCounterBytes();
        const VkDeviceSize command_bytes = CullCommandBytes();
        {
            const VkDeviceSize counter_offset = CullCounterOffset(batch_slot,stream);
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(batch_counter_handle_),counter_offset,
                            counter_bytes,0);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(batch_counter_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                      counter_offset,counter_bytes);

            const VkDeviceSize command_offset = CullCommandOffset(stream);
            cmd->FillBuffer(buffer_manager_->GetIndirectVkBuffer(indirect_commands_handle_),
                            command_offset,command_bytes,0);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetIndirectVkBuffer(indirect_commands_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                      command_offset,command_bytes);
        }

        ::hgl::render::vulkan::Buffer *work_item_count_buffer =
            output_stream == CullOutputStream::MainLate
                ? late_meshlet_work_item_count_buffer_
                : meshlet_work_item_count_buffer_;
        const BufferHandle work_item_count_handle =
            output_stream == CullOutputStream::MainLate
                ? late_meshlet_work_item_count_handle_
                : meshlet_work_item_count_handle_;
        if(work_item_count_buffer)
        {
            const VkDeviceSize work_item_count_offset = CullWorkItemOffset(batch_slot);
            const VkBuffer work_item_count_vk = buffer_manager_->GetDeviceVkBuffer(work_item_count_handle);
            cmd->FillBuffer(work_item_count_vk,
                            work_item_count_offset, sizeof(uint32_t) * 2u, 0);
            cmd->BufferMemoryBarrier2(work_item_count_vk,
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                      work_item_count_offset, sizeof(uint32_t) * 2u);
        }

        if(!custom_data_out_seeded_ && !custom_data_out_seed_pending_ && custom_data_out_buffer_)
        {
            const VkDeviceSize custom_rows_bytes = CullCustomRowsBytes();
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(custom_data_out_handle_), 0, custom_rows_bytes,
                            0x3F800000u);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(custom_data_out_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                          | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT,
                                      0, custom_rows_bytes);
            // R1-G：录制期只记 pending；真实提交后才置 seeded，未提交则撤销重做。
            custom_data_out_seed_pending_ = true;
        }

        if(!bone_offset_out_seeded_ && !bone_offset_out_seed_pending_ && bone_offset_out_buffer_)
        {
            const VkDeviceSize bone_rows_bytes = CullBoneOffsetRowsBytes();
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(bone_offset_out_handle_), 0, bone_rows_bytes, 0u);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(bone_offset_out_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                          | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT,
                                      0, bone_rows_bytes);
            bone_offset_out_seed_pending_ = true;
        }

        const uint32_t diagnostic_capacity = GetCullDiagnosticRecordCapacity();
        if (diagnostic_capacity != 0u && cull_diagnostic_buffer_)
        {
            const VkDeviceSize diagnostic_offset =
                VkDeviceSize(batch_slot) * kCullDiagnosticSlotBytes;
            if (hgl::shader::contract::ShouldResetCullDiagnosticHeader(
                    phase_mode, output_stream))
            {
                cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(cull_diagnostic_handle_),
                                diagnostic_offset,
                                sizeof(CullDiagnosticGPUBufferHeader), 0u);
                cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(cull_diagnostic_handle_),
                                diagnostic_offset
                                    + offsetof(CullDiagnosticGPUBufferHeader, capacity),
                                sizeof(uint32_t), diagnostic_capacity);
                cmd->FillBuffer(
                    buffer_manager_->GetDeviceVkBuffer(cull_diagnostic_handle_),
                    diagnostic_offset
                        + offsetof(CullDiagnosticGPUBufferHeader, frame_serial),
                    sizeof(uint32_t),
                    static_cast<uint32_t>(
                        context_->Runner().FrameCache().frame_serial));
                cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(cull_diagnostic_handle_),
                                          VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                          VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_2_SHADER_READ_BIT
                                              | VK_ACCESS_2_SHADER_WRITE_BIT);
            }
            else
            {
                // TwoPhaseLate append：保留 Early 写入的 count/overflow，只发布
                // compute→compute 依赖，确保 Early 的记录与头计数对 Late 可见。
                cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(cull_diagnostic_handle_),
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                          VK_ACCESS_2_SHADER_WRITE_BIT
                                              | VK_ACCESS_2_SHADER_READ_BIT,
                                          VK_ACCESS_2_SHADER_WRITE_BIT
                                              | VK_ACCESS_2_SHADER_READ_BIT);
            }
        }

        const bool late_lod = output_stream == CullOutputStream::MainLate;
        // No meshlet-dispatched bucket means no consumer for the Cluster LOD /
        // Meshlet chain: skip its clear, select dispatch, finalize and stats
        // copy. Indirect command counts and meshlet work-item counts were
        // already cleared above, so the empty chain still publishes zero counts.
        const bool has_meshlet_batches = batch_layout.HasMeshletBatch(0u);
        if (has_meshlet_batches && !cluster_lod_.Prepare(cmd, batch_slot, late_lod))
            return false;

        // D0b：主视图模型展开前运行逐实例分类（同命令缓冲、同队列）。
        const uint32_t classify_pass = 0u;
        if (!RecordModelBatchClassify(cmd, batch_slot, classify_pass))
            return false;

        // C03：登记管线本体 Read 用途，失败即放弃本次派发。
        if (!detail::RecordPipelineReadUse(cmd, compute_pipeline_handle_, "main-cull"))
            return false;

        cmd->BindPipeline(compute_pipeline_);
        cmd->PushConstants(compute_pipeline_->GetPipelineLayout(),
                          VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        const uint32_t group_count =
            EntityGPUTable::ComputeWorkGroupCount(entity_count, kWorkGroupSize);
        if (group_count > 0u)
            cmd->Dispatch(group_count, 1, 1);
        if (has_meshlet_batches)
        {
            ClusterLodPush lod{};
            lod.world = world_addr;
            lod.global = global_addr;
            lod.scratch = cluster_lod_.Address(batch_slot, late_lod);
            lod.work_items = late_lod
                ? late_meshlet_work_item_addr_ + VkDeviceSize(batch_slot)
                    * kLateMeshletWorkItemCapacity * sizeof(scene::ssbo::MeshletWorkItem)
                : meshlet_work_item_addr_ + VkDeviceSize(batch_slot)
                    * kMeshletWorkItemCapacity * sizeof(scene::ssbo::MeshletWorkItem);
            lod.draw_commands = cmds_out_addr_;
            lod.indirect = indirect_commands_addr_;
            lod.batch_info = pc.batch_info_addr;
            lod.l2w_indices = l2w_out_addr_;
            lod.camera_row = pc.camera_row;
            lod.batch_count = pc.batch_count;
            lod.command_base = static_cast<uint32_t>(output_stream) * kBatchBlockStride;
            lod.instance_offset = late_lod ? kLateInstanceSectorOffset : 0u;
            lod.pixel_threshold = cluster_lod_.PixelThreshold();
            if (!cluster_lod_.Record(cmd, lod))
                return false;
        }
        cmd->MemoryBarrier2(
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT
                | VK_ACCESS_2_SHADER_WRITE_BIT);

        if(phase_mode == CullPhaseMode::SinglePhase
           || phase_mode == CullPhaseMode::TwoPhaseEarly)
            ++dispatch_count_;
        if(phase_mode == CullPhaseMode::TwoPhaseLate
           && !part_history_buffer_.MarkWriteContentsProduced())
            return false;

        // P4：主 cmd 仍在录制、尚未提交。只置 pending，待 runner 真实提交后发布。
#if ULRE_ENABLE_DEBUG_BRIDGE
        main_cull_publish_pending_ = true;
#endif

        return true;
    }

    void GPUCullSystem::PublishMainCullDiagnostics(bool submission_succeeded)
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(!main_cull_publish_pending_)
            return;
        main_cull_publish_pending_ = false;
        PublishDiagnosticCaptures(submission_succeeded);
#else
        (void)submission_succeeded;
#endif
    }

    void GPUCullSystem::PublishDiagnosticCaptures(bool submission_succeeded)
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(!device_ || !context_)
            return;

        const uint32_t frame_serial = context_->Runner().FrameCache().frame_serial;
        if(!frame_serial)
            return;     // 0 会被 ProcessBuffer 判成 frame_unavailable 并直接失败挂起请求

        const VkQueue queue = device_->GetGraphicsQueue();
        const uint64_t world_id = context_->Runner().GetRenderDiagnosticWorldID();

        auto publish = [&](const uint64_t capture_id,::hgl::render::vulkan::Buffer *buffer,uint64_t &serial)
        {
            if(capture_id && buffer)
                ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer(
                    capture_id,buffer,++serial,queue,submission_succeeded,world_id,frame_serial);
        };

        publish(draw_count_capture_id_,draw_count_buffer_,draw_count_capture_serial_);
        publish(expansion_arena_capture_id_,expansion_arena_buffer_,expansion_arena_capture_serial_);
        publish(meshlet_work_item_capture_id_,meshlet_work_item_buffer_,
                meshlet_work_item_capture_serial_);
        publish(meshlet_work_item_count_capture_id_,meshlet_work_item_count_buffer_,
                meshlet_work_item_count_capture_serial_);
        publish(late_meshlet_work_item_capture_id_,late_meshlet_work_item_buffer_,
                late_meshlet_work_item_capture_serial_);
        publish(late_meshlet_work_item_count_capture_id_,late_meshlet_work_item_count_buffer_,
                late_meshlet_work_item_count_capture_serial_);
        publish(cmds_out_capture_id_,cmds_out_buffer_,cmds_out_capture_serial_);
        publish(batch_counter_capture_id_,batch_counter_buffer_,batch_counter_capture_serial_);
        publish(batch_info_capture_id_,batch_info_buffer_,batch_info_capture_serial_);
        publish(batch_tag_capture_id_,batch_tag_buffer_,batch_tag_capture_serial_);
        publish(visible_indices_capture_id_,visible_indices_buffer_,visible_indices_capture_serial_);
        publish(l2w_out_capture_id_,l2w_out_buffer_,l2w_out_capture_serial_);
        publish(mtl_out_capture_id_,mtl_out_buffer_,mtl_out_capture_serial_);
        publish(custom_data_out_capture_id_,custom_data_out_buffer_,custom_data_out_capture_serial_);

        // L2W 展开段矩阵表：指针每帧由 WriteModelExpansionArena 取得，注册只做一次。
        if(!l2w_data_capture_id_ && l2w_data_buffer_)
            l2w_data_capture_id_ = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                l2w_data_buffer_, "ECS.LocalToWorld");
        publish(l2w_data_capture_id_,l2w_data_buffer_,l2w_data_capture_serial_);
#else
        (void)submission_succeeded;
#endif
    }

    void GPUCullSystem::Update(float delta_time)
    {
        // 延迟初始化：第一次 Update 时执行
        if (!EnsureInitialized())
            return;

        if (!context_ || !device_ || !compute_pipeline_) return;

        // 本路径的 push constants 固定以 Shadow 流录制阴影剔除，只能在阴影 pass
        // 作用域内运行。主 pass 的剔除由 FramePassScheduler 的 AddScheduledCull
        // 写入主命令缓冲；若在主作用域也执行，会用主批布局 + 尚未发布的 pass-0
        // 竞技场头（bucket_base_addr=0）进入展开分支，导致 BDA 空指针设备丢失。
        if (!context_->Runner().PassScope().IsShadowPass())
            return;

        if (cull_submission_unknown_)
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] refusing shadow cull recording: previous submission outcome unknown");
            return;
        }

        // 获取实体表（返回引用）
        const auto& entity_table = context_->EntityRenderState().EntityGPU();
        const uint32_t entity_count = entity_table.GetActiveHighWater();
        if (entity_table.kCapacity == 0u) return;

        // 获取世界地址和全局地址的设备地址
        uint32_t frame_slot = context_->Runner().GetFrameIndex();
        uint64_t world_addr = context_->GPUResources().GetWorldAddressesAddress();
        if (world_addr == 0) return;

        // 全局地址表从 GlobalSSBOBufferRegistry 获取
        auto* gc = context_->Environment().GetGraphicsContext();
        if (!gc) return;
        auto* global_registry = gc->GetGlobalSSBOBufferRegistry();
        if (!global_registry) return;
        uint64_t global_addr = global_registry->GetGlobalAddressesAddress();
        if (global_addr == 0) return;

        // gpu_dispatch = 派发录制的 CPU 侧成本（T3g 起 = record+submit，不再含 fence 等待与
        // Map 读回——那两项就是旧数据 1.1ms 的元凶）。
        // 附加诊断 tracked_objects：泄漏判据（T3g）—— 稳态派发路径不再产生任何 Vk 对象 ⇒
        // 跟踪表计数应在启动期建完之后**恒定**；随帧上涨 = 又有每帧 new 混进来。
        static PerfTimer s_dispatch_perf("gpu_dispatch");
        const uint64_t t_dispatch0 = s_dispatch_perf.on ? GetUptimeUs() : 0;

        // 命令缓冲按帧槽取用（T3g：环一次建好，这里只重录——旧版每帧 Create 是泄漏）
        const uint32_t batch_slot = frame_slot % kCullSubmissionSlots;
        ::hgl::render::vulkan::ComputeCmdBuffer *cmd = cull_cmds_[batch_slot];
        if (!cmd) return;

        // Frame-slot reuse must wait for the submission that last used this exact cmd.
        // The queue fence ring can drift from frame slots when dispatches are skipped.
        if(!WaitForCullSlot(batch_slot))
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] refusing to re-record pending command buffer frame={} slot={} cmd={:p} fence_slot={}",
                      frame_slot,batch_slot,(void*)(VkCommandBuffer)*cmd,
                      cull_cmd_fence_slots_[batch_slot]);
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(draw_count_capture_id_)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(draw_count_capture_id_,"frame_unavailable");
#endif
            return;
        }

        // 准备 push constants
        CullPushConstants pc{};
        pc.addr_world_addresses = world_addr;
        pc.addr_global_addresses = global_addr;
        pc.visible_indices_addr = visible_indices_addr_;
        pc.indirect_commands_addr = indirect_commands_addr_;
        pc.l2w_out_addr = l2w_out_addr_;
        pc.cmds_out_addr = cmds_out_addr_;
        pc.mtl_out_addr = mtl_out_addr_;
        pc.bone_offset_out_addr = bone_offset_out_addr_;
        pc.entity_count = entity_count;
        pc.max_visible_count = kMaxVisibleEntities;
        pc.camera_row = context_->GetActiveCameraRow();   // 与材质侧 pc_root.camera_row 同式
        // 形态 B：gather 开关恒等于 opt-in（表内容由 CPU guard 决定批是否消费；
        // 未接管帧写出的 gather 表 = 无人读的富余写，代价一次 gather 写）。

        // T3i：批标签 / 分区 / 计数（**当前帧槽**的份；与实体表同槽口径）
        pc.batch_tag_addr     = batch_tag_addr_ + VkDeviceSize(batch_slot)
                                * VkDeviceSize(kArenaPasses * kMaxVisibleEntities) * sizeof(uint32_t);
        pc.batch_info_addr    = batch_info_addr_ + VkDeviceSize(batch_slot)
                                * VkDeviceSize(kArenaPasses * kBatchBlockStride) * sizeof(BatchLayoutStaging::Row);
        pc.batch_counter_addr = batch_counter_addr_ + VkDeviceSize(batch_slot)
                                * VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride) * sizeof(uint32_t);
        pc.batch_count        = batch_layout.BatchCount(0);
        pc.batch_block_stride = kBatchBlockStride;
        pc.batch_count_shadow = batch_layout.BatchCount(1);
        pc.cull_phase_mode = (static_cast<uint32_t>(CullPhaseMode::TwoPhaseEarly) & 0xFFu)
                           | (static_cast<uint32_t>(context_->GetShadowOwnerWorldDomain()) << 8u);
        const CullOutputStream active_output_stream = CullOutputStream::Shadow;
        pc.active_output_stream = static_cast<uint32_t>(active_output_stream);
        pc.draw_count_addr = draw_count_addr_
                           + static_cast<uint64_t>(active_output_stream) * sizeof(uint32_t);

        // 诊断接线（`ULRE_DEBUG.toml` 的 `channels.batch/cull = true`）：派发当帧用的槽 —— 与接管侧（绘制读的槽）对照，
        // 定位"派发写的槽 ≠ 绘制读的槽"（帧内切 RT 时槽会变，而派发每帧只跑一次）。
        if (ULRE_DEBUG_ON(Batch))
            MLogInfoF(ECSCull,"[T3i][TRACE] dispatch frame_slot={}(槽={}) 批=[main:{}, shadow:{}] 相机行={}",
                     context_->Runner().GetFrameIndex(), batch_slot, batch_layout.BatchCount(0), batch_layout.BatchCount(1), context_->GetActiveCameraRow());

        // ── T3.1：写本帧槽的展开竞技场（CPU 侧，Q 之前完成）──
        ClearCullDiagnosticFlags();
#if ULRE_ENABLE_DEBUG_BRIDGE
        CullDiagnosticController &diagnostic = CullDiagnosticController::GetActive();
        const uint64_t diagnostic_run_id = diagnostic.GetActiveRunId();
        if (diagnostic_run_id != 0u)
        {
            const CullDiagnosticRequest *diagnostic_request =
                diagnostic.GetRequest(diagnostic_run_id);
            CullDiagnosticSnapshot diagnostic_snapshot;
            if (diagnostic_request
                && diagnostic.GetSnapshot(diagnostic_run_id, diagnostic_snapshot)
                && (diagnostic_snapshot.status == CullDiagnosticStatus::Waiting
                    || diagnostic_snapshot.status == CullDiagnosticStatus::Running))
            {
                const uint32_t current_frame_serial =
                    static_cast<uint32_t>(
                        context_->Runner().FrameCache().frame_serial);
                const uint64_t current_world_id =
                    context_->Runner().GetRenderDiagnosticWorldID();
                if (diagnostic_request->snapshot_world_id != current_world_id)
                {
                    diagnostic.Fail(
                        diagnostic_run_id,
                        CullDiagnosticError::InvalidSnapshot);
                }
                else if (diagnostic_request->snapshot_frame_serial != 0u
                         && diagnostic_request->snapshot_frame_serial
                             != current_frame_serial)
                {
                    diagnostic.MarkWaiting(diagnostic_run_id);
                }
                else
                {
                uint32_t target_stage = 0u;
                for (uint32_t stage =
                         static_cast<uint32_t>(CullDiagnosticFilterStage::S3EntityFrustum);
                     stage <= static_cast<uint32_t>(CullDiagnosticFilterStage::S8MeshletHiZ);
                     ++stage)
                {
                    if ((diagnostic_request->stage_mask
                         & (1u << stage)) != 0u)
                        target_stage = stage;
                }

                uint32_t diagnostic_flags = 0u;
                if (diagnostic_request->execution == CullDiagnosticExecution::Baseline)
                    diagnostic_flags = scene::kModelExpansionFlagCullBypass;
                else if (target_stage != 0u)
                {
                    diagnostic_flags =
                        (diagnostic_request->execution == CullDiagnosticExecution::Isolated
                         ? scene::kModelExpansionFlagDiagnosticIsolated
                         : scene::kModelExpansionFlagDiagnosticCumulative);
                    diagnostic_flags |= target_stage
                        << scene::kModelExpansionDiagnosticStageShift;
                }

                const uint32_t recorded_diagnostic_stages =
                    CullDiagnosticStageMask(CullDiagnosticFilterStage::S3EntityFrustum)
                    | CullDiagnosticStageMask(CullDiagnosticFilterStage::S4PartFrustum)
                    | CullDiagnosticStageMask(CullDiagnosticFilterStage::S5PartHiZ)
                    | CullDiagnosticStageMask(CullDiagnosticFilterStage::S6MeshletFrustum)
                    | CullDiagnosticStageMask(CullDiagnosticFilterStage::S7MeshletCone)
                    | CullDiagnosticStageMask(CullDiagnosticFilterStage::S8MeshletHiZ);
                if ((diagnostic_request->stage_mask
                     & recorded_diagnostic_stages) != 0u)
                    diagnostic_flags |= scene::kModelExpansionFlagDiagnosticRecords;

                diagnostic_flags |= diagnostic_request->fault_mask
                    & (scene::kModelExpansionFlagFaultWrongZComparison
                        | scene::kModelExpansionFlagFaultShrinkBounds
                        | scene::kModelExpansionFlagFaultReverseCone
                        | scene::kModelExpansionFlagFaultForceHZBMiss
                        | scene::kModelExpansionFlagFaultForceMip0
                        | scene::kModelExpansionFlagFaultWrongIdentity
                        | scene::kModelExpansionFlagFaultWrongWorldTransform);

                if ((diagnostic_flags
                     & scene::kModelExpansionFlagDiagnosticRecords) != 0u
                    && cull_diagnostic_capture_id_ == 0u)
                {
                    diagnostic.Fail(
                        diagnostic_run_id,
                        CullDiagnosticError::UnsupportedFormat);
                    diagnostic_flags = 0u;
                }

                if (diagnostic_flags != 0u)
                    SetCullDiagnosticFlags(diagnostic_flags);
                diagnostic.MarkRunning(diagnostic_run_id);

                const uint32_t record_capacity =
                    GetCullDiagnosticRecordCapacity();
                if (record_capacity != 0u
                    && cull_diagnostic_capture_id_ != 0u)
                {
                    CullDiagnosticCaptureInfo capture;
                    capture.resource_id = cull_diagnostic_capture_id_;
                    capture.buffer_offset =
                        VkDeviceSize(batch_slot) * kCullDiagnosticSlotBytes;
                    capture.byte_count = kCullDiagnosticSlotBytes;
                    capture.frame_serial = static_cast<uint32_t>(
                        context_->Runner().FrameCache().frame_serial);
                    capture.record_capacity = record_capacity;
                    if (!diagnostic.SetCaptureInfo(
                            diagnostic_run_id, capture))
                    {
                        diagnostic.Fail(
                            diagnostic_run_id,
                            CullDiagnosticError::GPUIncomplete);
                    }
                }
                }
            }
        }
#endif
        WriteModelExpansionArena(batch_slot, 1u);

        if(!cmd->Begin())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] command buffer begin failed frame={} slot={} cmd={:p}",
                      frame_slot,batch_slot,(void*)(VkCommandBuffer)*cmd);
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(draw_count_capture_id_)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(draw_count_capture_id_,"submission_failed");
#endif
            return;
        }

        // R1-F：阴影路径同样在第一条 GPU 命令（含全局屏障）之前取得全部必需持有；
        // 登记失败会毒化命令缓冲，后续 End/提交必须拒绝。
        if(!RecordCullDispatchUses(cmd, 1u))
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] shadow path resource uses rejected; recording poisoned");
        }

        // The output arena is shared by frame slots. CreateQueue uses the graphics
        // queue, so this dependency also covers earlier draw and cull submissions.
        cmd->MemoryBarrier2(
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

        // HZB stays disabled until depth history, synchronization and conservative
        // reduction are validated. Frustum culling must not consume stale depth.

        // ── 计数 GPU 侧清零（T3g：旧版 CPU `Write(&zero)` 是同步上传，去掉）──
        // ⚠ 防坑 1：FillBuffer 属 TRANSFER 阶段（`vkCmdFillBuffer` size=4/offset=0
        // 满足 4B 对齐规范）；同一 cmd 内紧随其后的 compute 原子自增是 SHADER 读写
        // ——**批内无隐式序**（跨批才有 submission-order 保证，Vulkan 同步章）⇒
        // 必须显式 TRANSFER→COMPUTE barrier，否则 RAW 冒险 = 计数可能被清零覆盖。
        const VkDeviceSize draw_count_offset =
            VkDeviceSize(active_output_stream) * sizeof(uint32_t);
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(draw_count_handle_),
                        draw_count_offset,
                        sizeof(uint32_t),
                        0);
        cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(draw_count_handle_),
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                  draw_count_offset,
                                  sizeof(uint32_t));

        if (active_output_stream != CullOutputStream::Shadow
            && meshlet_work_item_count_buffer_)
        {
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(meshlet_work_item_count_handle_),
                            VkDeviceSize(batch_slot) * VkDeviceSize(kMeshletWorkItemCountSlotBytes),
                            sizeof(uint32_t) * 2u, 0);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(meshlet_work_item_count_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        }

        if (active_output_stream == CullOutputStream::MainLate
            && late_meshlet_work_item_count_buffer_)
        {
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(late_meshlet_work_item_count_handle_),
                            VkDeviceSize(batch_slot) * VkDeviceSize(kMeshletWorkItemCountSlotBytes),
                            sizeof(uint32_t) * 2u, 0);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(late_meshlet_work_item_count_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        }

        // T3i：每批计数（含 overflow 末位槽）同 cmd 内清零——同一 FillBuffer 纪律
        // （TRANSFER→COMPUTE barrier，批内无隐式序）。只清**本帧槽**那一份。
        // 每个物理输出流各有独立计数块；只清当前 dispatch 的输出流。
        const VkDeviceSize output_stream_slot_base =
            VkDeviceSize(batch_slot)
                * VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride)
            + VkDeviceSize(active_output_stream) * kBatchBlockStride;
        const VkDeviceSize output_stream_counter_bytes =
            VkDeviceSize(kBatchBlockStride) * sizeof(uint32_t);
        cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(batch_counter_handle_),
                        output_stream_slot_base * sizeof(uint32_t),
                        output_stream_counter_bytes, 0);
        cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(batch_counter_handle_),
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

        // ── T5（实例化）：ICB 命令区同 cmd 内清零 ────────────────────────────────
        // 实例化后 gather **不再按实例整条覆写**命令：`groupCountX/Z` 由同桶线程同值
        // 幂等写，`groupCountY`（实例数）走 `atomicAdd` ⇒ 上一帧的 Y 若不清零会被累加
        // 到本帧（多画）。清的是当前输出流的桶区（`kBatchBlockStride` 条），
        // 实例行区不在 ICB 里（那是 l2w/mtl/cmds 的地址空间）。
        // 同一 FillBuffer 纪律：清完必须 TRANSFER→COMPUTE 屏障（批内无隐式序）。
        {
            const VkDeviceSize icb_clear_bytes =
                VkDeviceSize(kBatchBlockStride)
                * sizeof(VkDrawMeshTasksIndirectCommandEXT);
            const VkDeviceSize icb_clear_offset =
                VkDeviceSize(static_cast<uint32_t>(active_output_stream)
                             * kBatchBlockStride)
                * sizeof(VkDrawMeshTasksIndirectCommandEXT);

            if (icb_clear_bytes > 0)
            {
                cmd->FillBuffer(buffer_manager_->GetIndirectVkBuffer(indirect_commands_handle_),
                                icb_clear_offset, icb_clear_bytes, 0);
                cmd->BufferMemoryBarrier2(buffer_manager_->GetIndirectVkBuffer(indirect_commands_handle_),
                                          VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                          VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            }
        }

        // ── 逐实例自定义色输出的**一次性白充填** ─────────────────────────────────
        // 语义：没有逐实例自定义色的实例 = 乘子 1.0（与 `ResolveInstanceCustomColor()` 的
        // 默认值同一口径）。缓冲建成即零，而「零」在着色器里等于「乘子 0 ⇒ 纯黑」——
        // 但着色器的判空只覆盖「地址为 0」，地址一旦发布，未写过该行的实例就读到零。
        // 未写过行的实例是常态：CPU 驱动绘制的管线（线条 / 文字 / 天空盒 / 精灵）
        // 都是 `first_instance = 0` ⇒ `gl_InstanceIndex` 恒 0 ⇒ 一律读第 0 行。
        // 所以只充填一次，之后各行由剔除着色器按实体覆盖，未覆盖的保持中性色。
        if (!custom_data_out_seeded_ && !custom_data_out_seed_pending_ && custom_data_out_buffer_)
        {
            const VkDeviceSize custom_rows_bytes = CullCustomRowsBytes();
            if(!RequireComputeUse(cmd,buffer_manager_,custom_data_out_handle_,::hgl::render::vulkan::ResourceUsage::Write).Ok())
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] shadow custom-data seed use rejected");
            }
            else
            {
                // 0x3F800000 = float 1.0f 的位模式；FillBuffer 按 4B 重复 ⇒ 每行 (1,1,1,1)。
                cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(custom_data_out_handle_), 0, custom_rows_bytes, 0x3F800000u);
                cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(custom_data_out_handle_),
                                          VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                              | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                          VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_2_SHADER_READ_BIT);
                // R1-G：录制期只记 pending；独立 ShadowCull 提交成功后由提交路径置 seeded。
                custom_data_out_seed_pending_ = true;
            }
        }

        if (!bone_offset_out_seeded_ && !bone_offset_out_seed_pending_ && bone_offset_out_buffer_)
        {
            const VkDeviceSize bone_rows_bytes = CullBoneOffsetRowsBytes();
            cmd->FillBuffer(buffer_manager_->GetDeviceVkBuffer(bone_offset_out_handle_), 0, bone_rows_bytes, 0u);
            cmd->BufferMemoryBarrier2(buffer_manager_->GetDeviceVkBuffer(bone_offset_out_handle_),
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                          | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_2_SHADER_READ_BIT);
            bone_offset_out_seed_pending_ = true;
        }

#if ULRE_ENABLE_DEBUG_BRIDGE
        // P3：独立 ShadowCull 边界能力（Independent/Compute，before+after；幂等，owner_world=0）。
        // 能力表是 list_snapshot_points 的权威来源；独立源不经过调度器 AddPass。
        if(ULRE_DEBUG_ON(DebugBridge))
        {
            static bool s_shadowcull_point_registered=false;
            if(!s_shadowcull_point_registered)
            {
                ::hgl::render::vulkan::DebugSnapshotQueue::PointCapability capability{};
                ::snprintf(capability.pass,sizeof(capability.pass),"%s","ShadowCull");
                capability.before_supported=true;
                capability.after_supported=true;
                capability.pass_type=::hgl::render::vulkan::DebugSnapshotQueue::PassType::Compute;
                capability.pass_source=::hgl::render::vulkan::DebugSnapshotQueue::PassSource::Independent;
                capability.owner_world=0;
                ::hgl::render::vulkan::DebugSnapshotQueue::RegisterPoint(capability);
                s_shadowcull_point_registered=true;
            }
        }

        // P3：独立 ShadowCull 嵌套帧作用域——复用 runner 已 PrepareFrame 的 world/epoch/serial。
        // 无活跃请求或 DebugBridge 关闭时返回 0，边界钩子随之空转（零 GPU 工作）。
        const uint64_t snapshot_token = ::hgl::render::vulkan::DebugSnapshotGPU::BeginFrame(
            context_->Runner().GetRenderDiagnosticWorldID(),
            context_->Runner().GetCaptureEpochID(),
            context_->Runner().FrameCache().frame_serial,
            frame_slot, cmd);
#endif

#if ULRE_ENABLE_PROFILING
        ::hgl::render::vulkan::GpuQueryProfiler *query_profiler = ::hgl::render::vulkan::GpuQueryProfiler::GetActive();
        if(query_profiler)
            query_profiler->PassBegin(*cmd,"ShadowCull",0,0);
#endif

        // C03：登记管线本体 Read 用途；失败会毒化录制，后续 End/Queue 拒绝提交。
        if (!detail::RecordPipelineReadUse(cmd, compute_pipeline_handle_, "shadow-cull"))
        {
            cmd->MemoryBarrier2(
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT
                    | VK_ACCESS_2_SHADER_WRITE_BIT);
        }
        else
        {
        cmd->BindPipeline(compute_pipeline_);
        cmd->PushConstants(compute_pipeline_->GetPipelineLayout(), &pc, sizeof(pc));

        const uint32_t group_count =
            EntityGPUTable::ComputeWorkGroupCount(entity_count, kWorkGroupSize);
        // P3：independent before_dispatch 边界——明确标记的 dispatch 前（清零/准备可能已执行）。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::DebugSnapshotGPU::RecordIndependentBefore(cmd,"ShadowCull",0);
#endif
        if (group_count > 0u)
            cmd->Dispatch(group_count, 1, 1);

        // Draw commands consume both indirect commands and BDA tables in mesh shaders.
        cmd->MemoryBarrier2(
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT
                | VK_ACCESS_2_SHADER_READ_BIT
                | VK_ACCESS_2_SHADER_WRITE_BIT);
        }

        // P3：independent after_dispatch 边界——同次 dispatch 及必要写入依赖之后、End/Submit 之前。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::DebugSnapshotGPU::RecordIndependentAfter(cmd,"ShadowCull",0);
#endif

#if ULRE_ENABLE_PROFILING
        if(query_profiler)
            query_profiler->PassEnd(*cmd);
#endif

        // ── HZB 压缩派发 ────────────────
        ::hgl::render::vulkan::IRenderTarget *pass_target = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        const bool is_main_pass = context_
                               && !context_->Runner().PassScope().IsShadowPass()
                               && pass_target && pass_target->IsSwapchain();
#if ULRE_ENABLE_DEBUG_BRIDGE
        bool hzb_diagnostic_dispatch = false;
        const bool has_capture_req = is_main_pass && ULRE_DEBUG_ON(DebugBridge) && hzb_capture_id_ && ::hgl::render::vulkan::DebugCaptureQueue::HasQueued(hzb_capture_id_);
        const bool need_hzb = is_main_pass && has_capture_req;
        if (need_hzb && EnsureHZBResources())
        {
            if (!hzb_compute_pipeline_ && !CreateHZBComputePipeline())
            {
                if (has_capture_req)
                    ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(hzb_capture_id_, "hzb_pipeline_unavailable");
            }
            else
            {
#if ULRE_ENABLE_PROFILING
                if(query_profiler)
                    query_profiler->PassBegin(*cmd,"HZBBuild",0,0);
#endif
                const bool dispatched = DispatchHZB(cmd, frame_slot);
#if ULRE_ENABLE_PROFILING
                if(query_profiler)
                    query_profiler->PassEnd(*cmd);
#endif
                if (has_capture_req)
                {
                    if (dispatched)
                        hzb_diagnostic_dispatch = true;
                    else
                        ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(hzb_capture_id_, "hzb_dispatch_unavailable");
                }
            }
        }
#endif

        if(!cmd->End())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] command buffer end failed frame={} slot={} cmd={:p}",
                      frame_slot,batch_slot,(void*)(VkCommandBuffer)*cmd);
            // 录制失败 ⇒ 这些用途永远不会被提交，必须丢弃，否则本槽位上的用途
            // 永久悬挂，下次 WaitForCullSlot 会拒绝重录（与 GpuUploadQueue 同一口径）。
            cmd->RequestUseDiscard("cull-end-failed");
            cmd->ConfirmUseDiscard("cull-end-failed");
            // 确定未提交/录制失败：撤销本次录制期一次性种子 pending。
            custom_data_out_seed_pending_ = false;
            bone_offset_out_seed_pending_ = false;
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(draw_count_capture_id_)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(draw_count_capture_id_,"submission_failed");
            ::hgl::render::vulkan::DebugSnapshotGPU::OnRecordAborted(snapshot_token);
#endif
            return;
        }

        // 提交即返回（T3g：删 WaitLastSubmitFence——旧版每帧同步等待 = 流水线自杀；
        // 生产路径不需要 CPU 侧知道结果，接管 guard 用 dispatch_count_ 纯 CPU 判据）
        const uint32_t submit_fence_slot=cull_queue_->GetCurrentFenceIndex();
        const ::hgl::render::vulkan::SubmitResult submit_result =
            cull_queue_->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
        if(!submit_result.IsSubmitted())
        {
            MLogErrorF(ECSCull,"[GPUCullSystem] command buffer submit not accepted status={} reason={} frame={} slot={} cmd={:p} dispatch_count={}",
                      ::hgl::render::vulkan::SubmitStatusName(submit_result.status),
                      submit_result.reason ? submit_result.reason : "-",
                      frame_slot,batch_slot,(void*)(VkCommandBuffer)*cmd,
                      static_cast<unsigned long long>(dispatch_count_));
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(draw_count_capture_id_)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(draw_count_capture_id_,"submission_failed");
            ::hgl::render::vulkan::DebugSnapshotGPU::OnSubmit(cmd,cull_queue_,false);
            ::hgl::render::vulkan::DebugSnapshotGPU::EndFrame(snapshot_token);
#endif
            if(submit_result.IsDeterministicNotSubmitted())
            {
                // 驱动调用确定未发生：用途没有对应的在飞提交，丢弃以免阻塞后续重录；
                // 本次一次性种子 pending 撤销，下一帧重做。
                cmd->RequestUseDiscard("cull-submit-failed");
                cmd->ConfirmUseDiscard("cull-submit-failed");
                cull_submit_tokens_[batch_slot] = ::hgl::render::vulkan::GpuSubmissionToken{};
                cull_cmd_submitted_[batch_slot] = false;
                custom_data_out_seed_pending_ = false;
                bone_offset_out_seed_pending_ = false;
            }
            else
            {
                // Failed/Unknown：驱动可能已执行。不丢弃用途、不撤销种子、不猜提交结果；
                // 槽保持占用（无效 token ⇒ WaitForCullSlot 必拒绝复用），并冻结后续录制。
                cull_submission_unknown_ = true;
                cull_cmd_submitted_[batch_slot] = true;
                cull_cmd_fence_slots_[batch_slot] = submit_fence_slot;
                cull_submit_tokens_[batch_slot] = ::hgl::render::vulkan::GpuSubmissionToken{};
            }
            return;
        }
        const ::hgl::render::vulkan::GpuSubmissionToken cull_token = submit_result.token;
        cull_cmd_fence_slots_[batch_slot]=submit_fence_slot;
        cull_cmd_submitted_[batch_slot]=true;
        // rh6-compute：保存提交凭据。槽位复用（WaitForCullSlot）时用它向 use set
        // 回报完成，使被保活的缓冲随轮转自然释放——旧代码把 token 丢在局部变量里，
        // 用途因此永不收敛。
        cull_submit_tokens_[batch_slot]=cull_token;
        // R1-G：只有真实提交成功才提交一次性种子标记。
        if(custom_data_out_seed_pending_)
        {
            custom_data_out_seeded_ = true;
            custom_data_out_seed_pending_ = false;
        }
        if(bone_offset_out_seed_pending_)
        {
            bone_offset_out_seeded_ = true;
            bone_offset_out_seed_pending_ = false;
        }
        // P3：独立 ShadowCull 提交证据绑定 + 嵌套作用域收口（外层帧上下文由 runner 统一收口）。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::DebugSnapshotGPU::OnSubmit(cmd,cull_queue_,true,&cull_token);
        ::hgl::render::vulkan::DebugSnapshotGPU::EndFrame(snapshot_token);
        if (hzb_diagnostic_dispatch)
            ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer(hzb_capture_id_, hzb_depth_buffer_,
                                                    ++hzb_capture_serial_,
                                                    static_cast<VkQueue>(*cull_queue_), true,
                                                    context_->Runner().GetRenderDiagnosticWorldID(),
                                                    context_->Runner().FrameCache().frame_serial);
#endif

        // 缓冲只在**本帧命令缓冲提交之后**创建/注册：此处 `cmd` 已 End/Submit。
        // 创建失败（渲染目标尚未就绪）静默重试下一帧。
        if (is_main_pass && (IsHZBCullingEnabled() || ULRE_DEBUG_ON(DebugBridge)) && !hzb_depth_buffer_)
            EnsureHZBResources();
        // ShadowCull 独立命令已 End/Submit（见上），此处对该提交是合法发布点。
        PublishDiagnosticCaptures(true);

        if (s_dispatch_perf.on)
            s_dispatch_perf.Add(GetUptimeUs() - t_dispatch0, "tracked_objects",
                                device_ ? (size_t)device_->GetTrackedObjectCount() : 0);

        if (ULRE_DEBUG_ON(CullDump))
        {
            if(cull_queue_->WaitLastSubmitFence())
            {
                // §3-④：fence 已等 ⇒ 本帧可安全读回（供 GetGPUVisibleCount 的自守卫判定）
                readback_ready_frame_ = context_ ? context_->Runner().GetFrameIndex() : 0xFFFFFFFFu;
                DumpCullSSBOs("AFTER_DISPATCH");
            }
            else
                MLogErrorF(ECSCull,"[GPUCullSystem] SSBO dump skipped: dispatch fence wait failed");
        }
    }

    bool GPUCullSystem::ApplyGPUCullOverrideHook(MaterialBatch *batch,
                                                 uint32_t bucket_first, uint32_t bucket_count,
                                                 uint32_t inst_base, uint32_t inst_rows,
                                                 uint32_t pass_index)
    {
        // 调用前提（guard 已在 `RenderBatchPipeline::TryApplyGPUCullOverride` 核完）：
        // gather 输出与桶行表**同容量契约** / 全 mesh / … /
        // 本函数的入参全部由 guard 装配时算好（桶区间 + 实例区间），这里只做"指向 + 置标志"。
        if (!batch || !indirect_commands_buffer_ || !l2w_out_buffer_
         || !cmds_out_buffer_ || !mtl_out_buffer_ || !batch_counter_buffer_)
            return false;

        if (pass_index >= kArenaPasses || batch_layout.BatchCount(pass_index) == 0)
            return false;

        // 桶区间必须整段落在本 pass 的批块内（越界 = 守卫装配 bug，不许静默写出）
        if (bucket_count == 0
         || bucket_first + bucket_count > batch_layout.BatchCount(pass_index)
         || bucket_first + bucket_count > kMaxBatches)
            return false;

        // 2026-10-14（批 D）：CPU 侧 per-batch 表构建整族已删 ⇒ 交接帧**没有自有 buffer 要释放**，
        // 原先的队列排空（vkQueueWaitIdle 全排空，为释放自有 ICB/行表而付）与四个
        // `own_*` 置 false 一并删除；下面的指针一律指向剔除输出（批只持**非拥有**指针）。
        batch->gpu_driven_override            = true;

        // T3i / T4c3c：切片信息（绘制侧的 maxDrawCount / 地址偏移全从这里取）——
        // 写进**本 pass 那一份**，不覆盖另一 pass（批对象跨 pass 共享）。
        // T5：命令空间 = 块内绝对桶号（ICB/cmds 共用），实例空间 = arena 绝对行号。
        {
            MaterialBatch::GpuSlice &slice = batch->gpu_slice[pass_index];
            slice.cmd_base  = BatchBlockBase(pass_index) + bucket_first;
            slice.cmd_count = bucket_count;
            slice.inst_base = inst_base;
            slice.inst_rows = inst_rows;
        }

        batch->icb_mesh_tasks                 = indirect_commands_buffer_;
        batch->icb_mesh_tasks_handle          = indirect_commands_handle_;
        // T5：实例化后**不再用 GPU 动态绘制条数** —— 命令条数 = 本批桶数（CPU 已知），
        // 桶内实例数由 ICB 的 `groupCountY` 承载（0 实例的桶命令自动无效）。
        // 计数缓冲仍保留（台架逐桶对拍 + overflow 判据），只是不再当 countBuffer 用。
        batch->icb_count_buffer               = nullptr;
        batch->mesh_draw_params_buffer        = cmds_out_buffer_;
        batch->l2w_index_buffer               = l2w_out_buffer_;
        batch->material_data_index_rows_buffer = mtl_out_buffer_;
        // 容量一律从 `gpu_slice[pass]` 取（上面的切片信息）⇒ 不再单抄一份。

        return true;
    }

    uint32_t GPUCullSystem::GetGPUVisibleCount() const
    {
        if (!draw_count_buffer_) return 0;

        // §3-④（2026-10-11）：前置条件自守卫 —— 本帧必须已"等过 fence"（SSBO dump 路径）
        // 或已 `SyncForParityReadback()`（对拍台架路径）。都不满足 ⇒ 读到的是上一已定帧的残影
        // （Host Coherent ≠ 已执行）⇒ **拒绝返回**（一次性报错 + 返回 0），不把残影当数据。
        {
            const uint32_t frame = context_ ? context_->Runner().GetFrameIndex() : 0xFFFFFFFFu;

            if (counters_sync_frame_ != frame && readback_ready_frame_ != frame)
            {
                if (!readback_guard_warned_)
                {
                    readback_guard_warned_ = true;
                    MLogErrorF(ECSCull,"[GPUCullSystem] GetGPUVisibleCount 前置条件未满足：本帧({})既未WaitLastSubmitFence（已记账帧={}）也未 SyncForParityReadback（已同步帧={}）⇒ 拒绝返回残影（契约 §9 M6 / §3-④）",
                              frame, readback_ready_frame_, counters_sync_frame_);
                }

                return 0;
            }
        }

        uint32_t visible_count = 0;
        void* mapped = buffer_manager_->MapDeviceBuffer(draw_count_handle_, 0, sizeof(uint32_t)).Resolve();
        if (mapped)
        {
            visible_count = *(uint32_t*)mapped;
            buffer_manager_->UnmapDeviceBuffer(draw_count_handle_);
        }
        return visible_count;
    }

    void GPUCullSystem::DumpCullSSBOs(const char *stage_tag)
    {
        if (!context_ || !device_)
            return;

        const uint32_t current_frame = context_->Runner().GetFrameIndex();
        const uint32_t current_slot  = current_frame % kCullSubmissionSlots;

        MLogInfoF(ECSCull,"========== [SSBO DUMP: {}] frame={} (slot={}) ==========",
                 stage_tag ? stage_tag : "INFO", current_frame, current_slot);

        // 1. 全局幸存数 draw_count_buffer_
        const uint32_t global_survivors = GetGPUVisibleCount();
        MLogInfoF(ECSCull,"  [DrawCount] 全局幸存数: {}", global_survivors);

        // 2. 批计数缓冲 batch_counter_buffer_
        if (batch_counter_buffer_)
        {
            const VkDeviceSize slot_bytes =
                VkDeviceSize(kCullOutputStreamCount * kBatchBlockStride) * sizeof(uint32_t);
            const VkDeviceSize total_counter_bytes = slot_bytes * kCullSubmissionSlots;
            ValueArray<uint32_t> counters;
            counters.Resize(static_cast<int>(total_counter_bytes / sizeof(uint32_t)));

            if (::hgl::render::vulkan::ReadbackBuffer(batch_counter_buffer_, 0, total_counter_bytes, counters.GetData()))
            {
                for (uint32_t s = 0; s < kCullSubmissionSlots; ++s)
                {
                    AnsiString main_info = "Main: [";
                    AnsiString shadow_info = "Shadow: [";
                    const uint32_t slot_u32_base = s * (kCullOutputStreamCount * kBatchBlockStride);

                    // 主帧 pass
                    for (uint32_t b = 0; b < batch_layout.BatchCount(0) && b < 10; ++b)
                    {
                        main_info += "b" + AnsiString::numberOf(b) + "=" + AnsiString::numberOf(counters[slot_u32_base + b]) + " ";
                    }
                    const uint32_t main_ovf = counters[slot_u32_base + batch_layout.BatchCount(0)];
                    main_info += "ovf=" + AnsiString::numberOf(main_ovf) + "]";

                    // 阴影 pass
                    const uint32_t shadow_u32_base = slot_u32_base + kBatchBlockStride;
                    for (uint32_t b = 0; b < batch_layout.BatchCount(1) && b < 10; ++b)
                    {
                        shadow_info += "b" + AnsiString::numberOf(b) + "=" + AnsiString::numberOf(counters[shadow_u32_base + b]) + " ";
                    }
                    const uint32_t shadow_ovf = counters[shadow_u32_base + batch_layout.BatchCount(1)];
                    shadow_info += "ovf=" + AnsiString::numberOf(shadow_ovf) + "]";

                    const char *slot_mark = (s == current_slot) ? " <= CURRENT" : "";
                    MLogInfoF(ECSCull,"  [BatchCounters] Slot {} (offset={}): {} {}{}",
                             s, static_cast<uint32_t>(s * slot_bytes),
                             main_info.c_str(), shadow_info.c_str(), slot_mark);
                }
            }
        }

        // 3. 当前槽的批信息 batch_info_buffer_
        if (batch_info_buffer_)
        {
            const VkDeviceSize slot_info_bytes = VkDeviceSize(kArenaPasses * kBatchBlockStride) * sizeof(BatchLayoutStaging::Row);
            const VkDeviceSize slot_info_offset = VkDeviceSize(current_slot) * slot_info_bytes;
            const VkDeviceSize info_buffer_size = batch_info_buffer_->GetSize();

            if (slot_info_offset > info_buffer_size
                || slot_info_bytes > info_buffer_size - slot_info_offset)
            {
                MLogWarningF(ECSCull,
                             "[GPUCullSystem] BatchInfo dump range invalid: offset={} bytes={} buffer={}",
                             slot_info_offset, slot_info_bytes, info_buffer_size);
                return;
            }

            ValueArray<BatchLayoutStaging::Row> infos;
            if (!infos.Resize(static_cast<int>(kArenaPasses * kBatchBlockStride)))
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] BatchInfo dump allocation failed");
                return;
            }

            MLogInfoF(ECSCull,"[GPUCullSystem] BatchInfo readback begin: offset={} bytes={}",
                      slot_info_offset, slot_info_bytes);
            const bool info_readback_ok =
                ::hgl::render::vulkan::ReadbackBuffer(batch_info_buffer_, slot_info_offset, slot_info_bytes, infos.GetData());

            if (info_readback_ok)
            {
                for (uint32_t p = 0; p < kArenaPasses; ++p)
                {
                    const uint32_t blk_base = BatchBlockBase(p);
                    for (uint32_t b = 0; b < batch_layout.BatchCount(p); ++b)
                    {
                        const auto &row = infos[blk_base + b];
                        MLogInfoF(ECSCull,"  [BatchInfo] Slot {} Pass {} Batch {}: row_base={}, capacity={}, topology={}, group_size={}, dispatch_mode={}, dispatch_flags={}",
                                 current_slot, p, b, row.row_base, row.capacity, row.topology,
                                 row.group_size, row.dispatch_mode, row.dispatch_flags);
                    }
                }
            }
            else
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] BatchInfo dump readback failed");
            }
        }

        // 4. 当前槽的批标签 batch_tag_buffer_
        if (batch_tag_buffer_)
        {
            const VkDeviceSize slot_tag_bytes = VkDeviceSize(kArenaPasses * kMaxVisibleEntities) * sizeof(uint32_t);
            ValueArray<uint32_t> tags;
            tags.Resize(kArenaPasses * kMaxVisibleEntities);

            const VkDeviceSize slot_tag_offset = VkDeviceSize(current_slot) * slot_tag_bytes;
            const VkDeviceSize tag_buffer_size = batch_tag_buffer_->GetSize();
            if (slot_tag_offset > tag_buffer_size
                || slot_tag_bytes > tag_buffer_size - slot_tag_offset)
            {
                MLogWarningF(ECSCull,
                             "[GPUCullSystem] BatchTag dump range invalid: offset={} bytes={} buffer={}",
                             slot_tag_offset, slot_tag_bytes, tag_buffer_size);
                return;
            }

            const bool tag_readback_ok =
                ::hgl::render::vulkan::ReadbackBuffer(batch_tag_buffer_, slot_tag_offset, slot_tag_bytes, tags.GetData());

            if (tag_readback_ok)
            {
                for (uint32_t p = 0; p < kArenaPasses; ++p)
                {
                    uint32_t valid_tags = 0;
                    uint32_t batch_histogram[16] = {};
                    const uint32_t blk_off = p * kMaxVisibleEntities;

                    for (uint32_t e = 0; e < kMaxVisibleEntities; ++e)
                    {
                        if (blk_off + e >= static_cast<uint32_t>(tags.GetCount()))
                        {
                            MLogErrorF(ECSCull,"[GPUCullSystem] BatchTag index out of range: index={} count={}",
                                       blk_off + e, tags.GetCount());
                            break;
                        }
                        const uint32_t tag = tags[blk_off + e];
                        if (tag != kInvalidBatchTag)
                        {
                            ++valid_tags;
                            if (tag < 16)
                                ++batch_histogram[tag];
                        }
                    }

                    MLogInfoF(ECSCull,"  [BatchTag] Slot {} Pass {}: 有效标签实体数={}",
                                 current_slot, p, valid_tags);
                    for (uint32_t b = 0; b < 16 && b < batch_layout.BatchCount(p); ++b)
                    {
                        MLogInfoF(ECSCull,"    [BatchTag] batch {} count={}", b, batch_histogram[b]);
                    }
                }
            }
            else
            {
                MLogErrorF(ECSCull,"[GPUCullSystem] BatchTag dump readback failed");
            }
        }

        // 5. 间接命令缓冲 indirect_commands_buffer_（前几个命令）
        if (indirect_commands_buffer_)
        {
            constexpr uint32_t kDumpCmds = 8;
            VkDrawMeshTasksIndirectCommandEXT cmds[kDumpCmds] = {};
            if (::hgl::render::vulkan::ReadbackBuffer(device_, buffer_manager_->GetIndirectVkBuffer(indirect_commands_handle_), 0,
                                      sizeof(cmds), cmds))
            {
                for (uint32_t i = 0; i < kDumpCmds; ++i)
                {
                    if (cmds[i].groupCountX != 0 || cmds[i].groupCountY != 0)
                    {
                        MLogInfoF(ECSCull,"  [IndirectCmd] row {}: groupCount=({}, {}, {})",
                                 i, cmds[i].groupCountX, cmds[i].groupCountY, cmds[i].groupCountZ);
                    }
                }
            }
        }

        // 6. 相机行与视锥平面
        auto *storage = context_->RenderData().CameraRows();
        if (storage && storage->IsReady())
        {
            const uint32_t active_cam_row = context_->GetActiveCameraRow();
            const ::hgl::graph::CameraInfo *ci = storage->GetCameraRow(0, current_slot);
            if (ci)
            {
                MLogInfoF(ECSCull,"  [::hgl::graph::CameraInfo] Slot {} (row={}): pos=({:.2f}, {:.2f}, {:.2f}) z=({:.2f}, {:.2f}) revZ={}",
                         current_slot, active_cam_row, ci->pos.x, ci->pos.y, ci->pos.z,
                         ci->znear, ci->zfar, ci->use_reversed_z);
                for (int p = 0; p < 6; ++p)
                {
                    MLogInfoF(ECSCull,"    plane[{}] = ({:.3f}, {:.3f}, {:.3f}, w={:.3f})",
                             p, ci->frustum_planes[p].x, ci->frustum_planes[p].y,
                             ci->frustum_planes[p].z, ci->frustum_planes[p].w);
                }
            }
            else
            {
                MLogWarningF(ECSCull,"  [::hgl::graph::CameraInfo] Slot {}: GetCameraRow 返回 nullptr!", current_slot);
            }
        }

        // 7. 实体行与 4-ID
        const auto& entity_table = context_->EntityRenderState().EntityGPU();
        const auto& rid_table = context_->EntityRenderState().EntityRenderIDs();
        for (uint32_t e = 0; e < 3; ++e)
        {
            const auto *row = entity_table.Row(e);
            const auto *desc = rid_table.Row(0, e);
            if (row && desc)
            {
                MLogInfoF(ECSCull,"  [EntityDump] Slot {} Entity {}: flags=0x{:08X}, transform_id={}, geom_id={}",
                         current_slot, e, row->flags, row->row[1], desc->geometry_id);
            }
        }

        MLogInfoF(ECSCull,"============================================================");
    }
}



