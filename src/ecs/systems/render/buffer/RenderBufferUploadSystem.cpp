#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/log/LogModules.h>
#include<hgl/ecs/systems/render/buffer/RenderBufferUploadSystem.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/debug/DebugChannel.h>
#include<cstdio>



namespace hgl::ecs
{
    RenderBufferUploadSystem::RenderBufferUploadSystem(const std::string& name)
        : RenderSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderBufferUpload);
    }

    void RenderBufferUploadSystem::Update(float /*deltaTime*/)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementUpload), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementUpload, profile_context);

        ECSContext *ctx = world ? world : context;
        if (!ctx)
        {
            if (ULRE_DEBUG_ON(Upload))
                MLogInfoF(ECSRenderSystems,"[RenderBufferUpload] skip: no ECS context");
            return;
        }

        ::hgl::render::vulkan::RenderCmdBuffer *cmdBuffer = ctx->Runner().GetCurrentRenderCmd();
        if (!cmdBuffer)
        {
            if (ULRE_DEBUG_ON(Upload))
                MLogInfoF(ECSRenderSystems,"[RenderBufferUpload] skip: no current render command buffer");
            return;
        }

        ::hgl::render::vulkan::Device* active_device = device;
        if (!active_device)
            active_device = ctx->Environment().GetGPUDevice();

        if (!active_device)
        {
            if (ULRE_DEBUG_ON(Upload))
                MLogInfoF(ECSRenderSystems,"[RenderBufferUpload] skip: no active GPU device");
            return;
        }

        const auto &registry = active_device->GetGPUBufferRegistry();
        if (registry.empty())
        {
            // 空 registry 是常态：设备上没有存活的 ::hgl::render::vulkan::StagedBuffer（当前上传
            // 路径多为 host-visible 直写 + 上方 SyncToGPU），静默跳过即可，
            // 不打日志（曾每帧两条刷屏）。首个 ::hgl::render::vulkan::StagedBuffer 创建后本循环
            // 自然开始工作。
            return;
        }

        const VkCommandBuffer vk_cmd = static_cast<VkCommandBuffer>(*cmdBuffer);

        // Flush all dirty ::hgl::render::vulkan::GPUBuffer objects
        bool any_uploads = false;
        uint64 upload_buffer_count = 0;
        uint64 upload_bytes = 0;

        for (auto *buf : registry)
        {
            if (buf && buf->IsDirty())
            {
                const VkDeviceSize dirty_bytes = buf->GetSize();
                buf->CopyToDevice(vk_cmd);
                // CopyToDevice calls ClearDirty internally for ::hgl::render::vulkan::StagedBuffer
                any_uploads = true;
                ++upload_buffer_count;
                upload_bytes += static_cast<uint64>(dirty_bytes);
            }
        }

        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           upload_buffer_count, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkBytes,
                                           upload_bytes, reinterpret_cast<uint64_t>(this));
        }

        // Only emit the transfer→vertex barrier when transfers actually happened.
        // Skipping when any_uploads==false prevents an invalid
        // VK_PIPELINE_STAGE_TRANSFER_BIT barrier inside a Vulkan render pass
        // on the second call (PhaseGraph re-runs Update inside BeginRenderPass).
        if (!any_uploads)
        {
            return;
        }

        cmdBuffer->MemoryBarrier2(
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT
          | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT
          | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT
          | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT
          | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
          | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
          | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT
          | VK_ACCESS_2_INDEX_READ_BIT
          | VK_ACCESS_2_UNIFORM_READ_BIT
          | VK_ACCESS_2_SHADER_READ_BIT
          | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    }
}//namespace hgl::ecs
