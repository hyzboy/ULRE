/**
 * PipelineMaterialRenderer.cpp - ECS Pipeline材质渲染器实现
 *
 * 参照 PipelineMaterialRenderer 实现，但使用 ECS 版本的 Assignment Buffers
 */

#include<hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include<hgl/ecs/core/render/MaterialBatch.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/render/vulkan/VKBufferReadback.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/time/Time.h>
#include<hgl/render/vulkan/FrameDebugger.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/render/RenderProfileRuntime.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace
    {
        ::hgl::render::vulkan::FrameDiag RecordDrawReadUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                           const ::hgl::render::vulkan::BufferOwner *owner)
        {
            ::hgl::render::vulkan::ResourceUseSet &uses=cmd->GetUseSet();
            if(uses.GetState()!=::hgl::render::vulkan::ResourceUseSetState::Recording)
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Rejected,
                                       ::hgl::render::vulkan::ResourceUseSetStateName(uses.GetState()),0};

            const ::hgl::render::vulkan::ResourceIdentity key=owner->GetResourceIdentity();
            ::hgl::render::vulkan::ResourceUsage usage;
            uint32_t closure=0u;
            // 同命令的 compute 写已保活该代际，后续 draw 读不再申请第二份独占用途。
            if(uses.QueryUse(key,usage,closure) && usage==::hgl::render::vulkan::ResourceUsage::Write)
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Already,
                                       "read-covered-by-write",key.LowWord()};

            ::hgl::render::vulkan::ResourceLease lease;
            return cmd->RecordResourceUse(key,::hgl::render::vulkan::ResourceUsage::Read,lease);
        }
    }

    PipelineMaterialRenderer::PipelineMaterialRenderer(::hgl::render::vulkan::ShaderProgram* m, ::hgl::render::vulkan::Pipeline* p,
                                                       PipelineHandle h)
        : material(m)
        , pipeline(p)
        , pipeline_handle(h)
        , cmd_buf(nullptr)
    {
    }

    ::hgl::render::vulkan::FrameDiag PipelineMaterialRenderer::RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                                     scene::BufferManager *buffer_manager,
                                                                     BufferHandle icb_handle)
    {
        if (nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "indirect-draw-cmd-null", 0 };

        if (nullptr == buffer_manager)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "indirect-draw-buffer-manager-null", 0 };

        const auto borrow = buffer_manager->BorrowIndirectBuffer(icb_handle);
        if (false == borrow.IsValid())
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "indirect-draw-icb-borrow-failed", 0 };

        return RecordIndirectDrawUse(cmd, borrow.Get());
    }

    ::hgl::render::vulkan::FrameDiag PipelineMaterialRenderer::RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                                    const ::hgl::render::vulkan::BufferOwner *icb_owner)
    {
        if (nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "indirect-draw-cmd-null", 0 };

        if (nullptr == icb_owner)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "indirect-draw-icb-owner-null", 0 };

        return RecordDrawReadUse(cmd,icb_owner);
    }

    ::hgl::render::vulkan::FrameDiag PipelineMaterialRenderer::RecordModelIndirectUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                                     const ::hgl::render::vulkan::BufferOwner *data_owner)
    {
        if (nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "model-indirect-cmd-null", 0 };

        if (nullptr == data_owner)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "model-indirect-owner-null", 0 };

        return RecordDrawReadUse(cmd,data_owner);
    }

    ::hgl::render::vulkan::FrameDiag PipelineMaterialRenderer::RecordModelIndirectUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                                      const MaterialBatch *batch,
                                                                      TransformAssignmentBuffer *transform_buffer,
                                                                      uint32_t *refused_count)
    {
        uint32_t refused = 0;
        if (refused_count)
            *refused_count = 0;

        if (nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "model-indirect-cmd-null", 0 };

        if (nullptr == batch)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "model-indirect-batch-null", 0 };

        const ::hgl::render::vulkan::BufferOwner *owners[4] =
        {
            batch->mesh_draw_params_buffer,
            batch->l2w_index_buffer,
            batch->material_data_index_rows_buffer,
            transform_buffer ? transform_buffer->GetTransformDataBuffer() : nullptr
        };

        ::hgl::render::vulkan::FrameDiag first_refusal{ ::hgl::render::vulkan::FrameSubmitStatus::Ok, "model-indirect-uses-registered", 0 };
        for (const ::hgl::render::vulkan::BufferOwner *owner : owners)
        {
            if (nullptr == owner)
                continue;                       // 本批没有这类数据 ⇒ 无读依赖可登记

            const ::hgl::render::vulkan::FrameDiag diag = RecordModelIndirectUse(cmd, owner);
            if (diag.Ok())
                continue;

            ++refused;
            if (1 == refused)
                first_refusal = diag;
        }

        if (refused_count)
            *refused_count = refused;
        return first_refusal;
    }

    void PipelineMaterialRenderer::ProcIndirectRender(
        const hgl::shader::contract::CullOutputStream stream)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementRecord), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementRecord, profile_context);

        // 提交累积的 mesh 间接绘制命令：一条 multi-draw（每命令 {X=组数, Y=实例数, Z=1}）
        //——per-draw 段偏移经 mesh_draw_params 参数表查表（rows[gl_DrawID]）
        if (cur_owner_batch && cur_owner_batch->icb_mesh_tasks_handle.IsValid() && cur_owner_batch->buffer_manager)
        {
            // T5（实例化）：绘制条数 = **本批素材桶数**（CPU 已知，`cmd_count`），
            // 每条命令的实例数（`groupCountY`）由 gather 对本桶幸存实例原子累加。
            // 桶内 0 幸存 ⇒ `groupCountX` 保持 0（ICB 每帧清零）⇒ 命令自动无效，
            // 因此**不再需要 GPU 动态 countBuffer**（旧的 `IndirectCount` 口径退役）。
            // T4c3c：切片**按当前 pass** 取（批对象跨 pass 共享，两 pass 各有自己的块/扇区）。
            const MaterialBatch::GpuSlice &slice = cur_owner_batch->GetGpuSlice(cur_pass_index);
            const uint32_t pass_block_base = GPUCullSystem::BatchBlockBase(cur_pass_index);
            const bool slice_valid = slice.cmd_base >= pass_block_base;
            const uint32_t local_bucket_base = slice_valid ? slice.cmd_base - pass_block_base : 0u;
            const uint32_t first = slice_valid
                                 ? GPUCullSystem::OutputStreamCommandBase(stream,local_bucket_base)
                                 : 0u;
            const uint32_t cmd_count = slice.cmd_count;

            // 派发真值：GPU 侧状态读不到时，这一条记录足以区分
            // "ICB 有命令但 flush 没发/发错偏移" 与 "flush 发了、问题在更下游"。
#if ULRE_ENABLE_DEBUG_BRIDGE
            {
                ::hgl::render::vulkan::FrameDebugger::DispatchTraceEntry trace{};
                trace.timestamp_ms     = hgl::GetUptimeMs();
                trace.stage            = static_cast<uint32_t>(
                                             ::hgl::render::vulkan::FrameDebugger::DispatchStage::IndirectFlush);
                trace.stream           = static_cast<uint32_t>(stream);
                trace.pass_index       = cur_pass_index;
                trace.cmd_base         = first;
                trace.cmd_count        = cmd_count;
                trace.slice_cmd_base   = slice.cmd_base;
                trace.slice_inst_base  = slice.inst_base;
                trace.slice_inst_rows  = slice.inst_rows;
                trace.gpu_driven       = cur_owner_batch->gpu_driven_override ? 1u : 0u;
                trace.has_icb          = 1u;
                trace.slice_valid      = slice_valid ? 1u : 0u;
                trace.issued           = (slice_valid && cmd_count) ? 1u : 0u;
                ::hgl::render::vulkan::FrameDebugger::RecordDispatchTrace(trace);
            }
#endif

            if(!slice_valid)
            {
                MLogErrorF(ECSRender,"[PipelineMaterialRenderer] invalid command slice base={} pass_base={}",
                          slice.cmd_base,pass_block_base);
                return;
            }

            // 诊断接线（`ULRE_DEBUG.toml` 的 `channels.batch/cull = true`）：绘制侧读的槽/切片 —— 与派发侧对照
            if (ULRE_DEBUG_ON(Batch))
                MLogInfoF(ECSRender,"[T5][TRACE] flush stream={} cmd_base={} cmds={} gpu_driven={} inst_base={} inst_rows={} pass={}",
                         static_cast<uint32_t>(stream), first, cmd_count,
                         cur_owner_batch->gpu_driven_override ? 1 : 0,
                         slice.inst_base, slice.inst_rows, cur_pass_index);

            if (!engaged_logged_)                       // 批 1.3 C5：每实例闩（原 static 是进程级）
            {
                engaged_logged_ = true;

                if (ULRE_DEBUG_ON(Batch))
                    MLogInfoF(ECSRender,"[IndirectMeshDraw] mesh indirect flush engaged: stream={} cmd_base={} cmds={}（gpu_driven={} inst_base={} inst_rows={}）",
                             static_cast<uint32_t>(stream), first, cmd_count,
                             cur_owner_batch->gpu_driven_override ? 1 : 0,
                             slice.inst_base, slice.inst_rows);
            }

            if (cmd_count == 0)
                return;     // 本批本 pass 无桶（未接管/被拒）⇒ 不发命令

            const VkBuffer icb_vk = cur_owner_batch->buffer_manager->GetIndirectVkBuffer(
                cur_owner_batch->icb_mesh_tasks_handle);
            if (icb_vk == VK_NULL_HANDLE)
                return;

            // rh6-main-draw：这条 multi-draw 实际读 ICB ⇒ 先把读用途登记进本命令单元的
            // 使用集合，提交时才可能绑定真实 token、退休时才可能拿到完成证据。
            // 一个 ICB 被全批共享 ⇒ 同键 Read 去重（Already），每帧每 CB 只占一个槽位。
            //
            // 登记失败必须**放弃这条命令**：身份已闭入时继续绘制会读到正在受理退休的
            // 缓冲（use-after-free）；其他失败（容量/漏账）虽然不会立即释放资源，但
            // 会让「本帧读过它」这件事无账可查，同样不能假装已覆盖。
            const ::hgl::render::vulkan::FrameDiag use_diag = RecordIndirectDrawUse(cmd_buf,
                                                                    cur_owner_batch->buffer_manager,
                                                                    cur_owner_batch->icb_mesh_tasks_handle);
            if (false == use_diag.Ok())
            {
                if (false == indirect_use_refused_logged_)
                {
                    indirect_use_refused_logged_ = true;
                    MLogWarningF(ECSRender,"[IndirectMeshDraw] ICB use registration refused, draw skipped: status={} reason={}",
                                ::hgl::render::vulkan::FrameSubmitStatusName(use_diag.status), use_diag.reason);
                }

                return;
            }

            cmd_buf->DrawMeshTasksIndirect(
                icb_vk,
                static_cast<VkDeviceSize>(first) * sizeof(VkDrawMeshTasksIndirectCommandEXT),
                cmd_count);
            if (profile_runtime)
                profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                               cmd_count, reinterpret_cast<uint64_t>(this));
        }
        else
        {
            // 批未指向 ICB（未接管 / 被守卫拒）⇒ 本流一条命令都发不出去。
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::FrameDebugger::DispatchTraceEntry trace{};
            trace.timestamp_ms = hgl::GetUptimeMs();
            trace.stage        = static_cast<uint32_t>(
                                     ::hgl::render::vulkan::FrameDebugger::DispatchStage::IndirectFlush);
            trace.stream       = static_cast<uint32_t>(stream);
            trace.pass_index   = cur_pass_index;
            trace.gpu_driven   = (cur_owner_batch && cur_owner_batch->gpu_driven_override) ? 1u : 0u;
            trace.has_icb      = 0u;
            trace.issued       = 0u;
            ::hgl::render::vulkan::FrameDebugger::RecordDispatchTrace(trace);
#endif
        }

        // 重置间接绘制状态（命令序号累计到本批次已提交段）
    }

    void PipelineMaterialRenderer::Render(::hgl::render::vulkan::RenderCmdBuffer* rcb,
                                          TransformAssignmentBuffer* transform_buffer,
                                          const MaterialBatch *owner_batch,
                                          scene::RenderContext *render_context,
                                          uint32_t camera_row,
                                          uint32_t pass_index,
                                          const CullOutputStreamMask output_stream_mask,
                                          const ::hgl::mtl::MaterialPipelineConfig *pipeline_config_override,
                                          const bool enable_meshlet_hiz)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementBind), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementBind, profile_context);

        // 前置条件检查
        if (!rcb)
        {
            MLogErrorF(ECSRender,"[PipelineMaterialRenderer::Render] No render command buffer");
            return;
        }

        if(pass_index != RenderPassSlot::Shadow
           && output_stream_mask != CullOutputStreamMask::EarlyOnly
           && output_stream_mask != CullOutputStreamMask::LateOnly
           && output_stream_mask != CullOutputStreamMask::EarlyAndLate)
        {
            MLogErrorF(ECSRender,"[PipelineMaterialRenderer::Render] Invalid cull output stream mask={}",
                      static_cast<uint32_t>(output_stream_mask));
            return;
        }

        cmd_buf = rcb;

        // ── C03：先登记管线的 Read 用途，再绑定 ────────────────────────────
        // `::hgl::render::vulkan::Pipeline*` 是裸指针，退休侧只认句柄身份。登记失败（身份不可用/集合
        // 不在录制态/容量耗尽）就放弃本次绘制：管线可能在命令仍在飞时被销毁。
        if (!detail::RecordPipelineReadUse(rcb, pipeline_handle, "material-pipeline"))
        {
            cmd_buf = nullptr;
            return;
        }

        // 绑定管线
        cmd_buf->BindPipeline(pipeline);

        // ── EDS 1/2/3：管线只管 shader ──────────────────────────────────────────
        // `::hgl::render::vulkan::Pipeline` 只由 Shader Stages + FBO 附件格式决定（见 `VKPipeline.h`），
        // 渲染状态一律动态下发，且**取自本批次**（`MaterialBatch::pipeline_config`）：
        // 它在合批键里 ⇒ 形态不同的图元已被拆成不同批，本批只需下发一次。
        // ⚠ 不要再回读管线取状态（`pipeline->GetConfig()` 已随架构删除）——
        //   那会让"先创建的材质"决定"后创建的材质"的 cull/blend。
        if (pipeline && owner_batch)
            cmd_buf->ApplyPipelineState(
                pipeline_config_override
                    ? *pipeline_config_override
                    : owner_batch->pipeline_config);

        // 全局集（Scene/Bindless）绑定：共享 pipeline layout 下每 cmd 首绑一次
        //（GraphicsContext::BindGlobalDescriptorSets 守卫），本批重复调用自动跳过。
        if (render_context)
        {
            if (auto *gc = render_context->GetGraphicsContext())
                gc->BindGlobalDescriptorSets(cmd_buf, material->GetPipelineLayout());
        }

        // 重置间接命令状态（每批次从 0 开始；本批所有 DrawBatch 累积后一次 flush）
        cur_owner_batch = owner_batch;
        cur_pass_index = pass_index;   // T4c3c：切片/计数按本 pass 取
        cur_output_stream_mask = output_stream_mask;

        // mesh stage 判定（批级一次——push constant 与间接 flush 分派共用）
        material_is_mesh = false;
        for (const auto &stage : material->GetStageList())
        {
            if (stage.stage == VK_SHADER_STAGE_MESH_BIT_EXT)
            {
                material_is_mesh = true;
                break;
            }
        }

        // 批次级描述符覆盖（batch_descriptor_mp）与材质级绑定（BindDescriptorSets(material)）
        // 已随 desc_manager/MP 机制整体退役删除（2026-09-08）：Scene/Bindless 由设备级
        // 全局绑定（VKBindlessTextureManager，唯一集合），材质侧不再绑任何集。

        hgl::shader::contract::CullOutputStream streams[2] = {};
        uint32_t stream_count = 0;
        if (cur_pass_index == RenderPassSlot::Shadow)
        {
            streams[stream_count++] = hgl::shader::contract::CullOutputStream::Shadow;
        }
        else
        {
            if (cur_output_stream_mask == CullOutputStreamMask::EarlyOnly
                || cur_output_stream_mask == CullOutputStreamMask::EarlyAndLate)
                streams[stream_count++] = hgl::shader::contract::CullOutputStream::MainEarly;
            if (cur_output_stream_mask == CullOutputStreamMask::LateOnly
                || cur_output_stream_mask == CullOutputStreamMask::EarlyAndLate)
                streams[stream_count++] = hgl::shader::contract::CullOutputStream::MainLate;
        }

        if (profile_runtime)
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           stream_count, reinterpret_cast<uint64_t>(this));
        for (uint32_t stream_index = 0; stream_index < stream_count; ++stream_index)
        {
            const hgl::shader::contract::CullOutputStream stream = streams[stream_index];

            // 阶段 1：本 pass 按流掩码展开出的流（无论后续是否 flush 都记录，
            // 用来区分 "pass 根本没跑到这条流" 与 "跑了但 flush 没发"）。
#if ULRE_ENABLE_DEBUG_BRIDGE
            {
                ::hgl::render::vulkan::FrameDebugger::DispatchTraceEntry trace{};
                trace.timestamp_ms = hgl::GetUptimeMs();
                trace.stage        = static_cast<uint32_t>(
                                         ::hgl::render::vulkan::FrameDebugger::DispatchStage::PassStreamExpansion);
                trace.stream       = static_cast<uint32_t>(stream);
                trace.pass_index   = cur_pass_index;
                trace.gpu_driven   = (owner_batch && owner_batch->gpu_driven_override) ? 1u : 0u;
                trace.has_icb      = (owner_batch && owner_batch->icb_mesh_tasks_handle.IsValid()) ? 1u : 0u;
                if (owner_batch)
                {
                    const MaterialBatch::GpuSlice &s =
                        owner_batch->GetGpuSlice(cur_pass_index);
                    trace.slice_cmd_base  = s.cmd_base;
                    trace.slice_inst_base = s.inst_base;
                    trace.slice_inst_rows = s.inst_rows;
                    trace.slice_valid     = s.cmd_base >= GPUCullSystem::BatchBlockBase(cur_pass_index)
                                          ? 1u : 0u;
                }
                ::hgl::render::vulkan::FrameDebugger::RecordDispatchTrace(trace);
            }
#endif

            if (material_is_mesh && owner_batch && owner_batch->device)
            {
                ::hgl::render::vulkan::GPUBuffer *l2w_gpu = nullptr;
                if (transform_buffer)
                {
                    auto *l2w_buf = transform_buffer->GetTransformDataBuffer();
                    if (l2w_buf)
                        l2w_gpu = l2w_buf->GetGPUBuffer();
                }

                scene::GraphicsContext *addr_gc =
                    render_context ? render_context->GetGraphicsContext() : nullptr;
                const uint64_t addr_global_addresses =
                    addr_gc ? addr_gc->GetGlobalAddressesAddress() : 0;

                const MaterialBatch::GpuSlice &slice =
                    owner_batch->GetGpuSlice(cur_pass_index);
                const uint32_t local_bucket_base =
                    slice.cmd_base - GPUCullSystem::BatchBlockBase(cur_pass_index);
                const uint32_t stream_cmd_base =
                    GPUCullSystem::OutputStreamCommandBase(stream,local_bucket_base);
                uint32_t draw_pass_flags = 0;
                if(enable_meshlet_hiz)
                    draw_pass_flags |= static_cast<uint32_t>(
                        hgl::shader::contract::DrawPassFlag::EnableMeshletHiz);
                if(stream == hgl::shader::contract::CullOutputStream::MainLate)
                    draw_pass_flags |= static_cast<uint32_t>(
                        hgl::shader::contract::DrawPassFlag::LateStream);

                // rh6-model-indirect：mesh/task 阶段按下面这些根地址读本批模型数据缓冲，
                // 先把读依赖登记进用途集合，让提交完成证据覆盖它们。
                //
                // 被拒必须跳过本批次的推送与绘制：身份已闭入说明对应缓冲正在受理退休，
                // 继续按地址读取就是 use-after-free；其余失败也不允许「读了却无账」。
                uint32_t model_use_refused = 0;
                const ::hgl::render::vulkan::FrameDiag model_use_diag =
                    RecordModelIndirectUses(cmd_buf, owner_batch, transform_buffer, &model_use_refused);
                if (0 != model_use_refused)
                {
                    if (false == model_indirect_use_refused_logged_)
                    {
                        model_indirect_use_refused_logged_ = true;
                        MLogWarningF(ECSRender,"[IndirectMeshDraw] model data use registration refused, batch skipped: count={} status={} reason={}",
                                    model_use_refused,
                                    ::hgl::render::vulkan::FrameSubmitStatusName(model_use_diag.status),
                                    model_use_diag.reason);
                    }

                    continue;
                }

                scene::PushRootAddresses(
                    cmd_buf,
                    owner_batch->device,
                    material->GetPipelineLayout(),
                    addr_global_addresses,
                    owner_batch->world_addresses_address,
                    owner_batch->mesh_draw_params_buffer
                        ? owner_batch->mesh_draw_params_buffer->GetGPUBuffer() : nullptr,
                    l2w_gpu,
                    owner_batch->l2w_index_buffer
                        ? owner_batch->l2w_index_buffer->GetGPUBuffer() : nullptr,
                    owner_batch->material_data_index_rows_buffer
                        ? owner_batch->material_data_index_rows_buffer->GetGPUBuffer() : nullptr,
                    owner_batch->texture_reference_base_addr,
                    nullptr, nullptr, nullptr,
                    camera_row,
                    VkDeviceSize(stream_cmd_base) * 8u,
                    0,
                    0,
                    draw_pass_flags);
            }

            // T4c4-3: CPU draw batches are retired; each selected output stream is
            // submitted with the same bound pipeline and its own ICB block.
            if (owner_batch && owner_batch->gpu_driven_override)
                ProcIndirectRender(stream);
        }
    }
}//namespace hgl::ecs
