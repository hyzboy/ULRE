// BufferCaptureFixture —— DebugCaptureQueue 缓冲捕获契约的独立诊断夹具。
//
// 原先是 RenderToTextureColorDepth 中由 RTTCD_BUFFER_TEST 门控的内嵌夹具；
// 为让普通示例不再出现原始 Vulkan 提交，这里保留同一套契约与故障注入开关。
//
// env：
//   RTTCD_BUFFER_DESTROY_TEST=1  模拟缓冲在捕获过程中被销毁
//   RTTCD_BUFFER_FAIL_TEST=1     模拟提交失败
//   RTTCD_BUFFER_QUEUE_TEST=1    模拟提交队列不可用
//
// 未设置故障注入时，每当 DebugCaptureQueue 请求读取 fixture_ssbo，夹具用
// vkCmdFillBuffer 写入递增帧号并提交，再把真实 VkQueue/提交结果交给 ProcessBuffer。

#include<hgl/app/WorkManager.h>
#include<hgl/app/WorkObject.h>
#include<hgl/log/Log.h>
#include<hgl/type/Smart.h>

#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/scene/module/BufferManager.h>
#include<cstdlib>
using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;

namespace
{
    class BufferCaptureFixtureApp final : public hgl::app::WorkObject
    {
        ::hgl::render::vulkan::Buffer *capture_buffer = nullptr;
        ::hgl::render::vulkan::Buffer *unavailable_capture_buffer = nullptr;
        ::hgl::BufferHandle capture_buffer_handle;
        ::hgl::BufferHandle unavailable_capture_buffer_handle;
        uint64_t capture_buffer_id = 0;
        uint64_t unavailable_capture_buffer_id = 0;
        uint64_t capture_buffer_frame = 0;

        void ProcessCaptureBufferFixture()
        {
            if (!capture_buffer_id || !::hgl::render::vulkan::DebugCaptureQueue::HasQueued(capture_buffer_id))
                return;
            auto *device = GetDevice();
            if (!device)
                return;
            if (getenv("RTTCD_BUFFER_DESTROY_TEST"))
            {
                capture_buffer_id = 0;
                capture_buffer = nullptr;
                return;
            }
            if (getenv("RTTCD_BUFFER_FAIL_TEST"))
            {
                ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer(capture_buffer_id, capture_buffer,
                                             0, device->GetGraphicsQueue(), false);
                return;
            }
            if (getenv("RTTCD_BUFFER_QUEUE_TEST"))
            {
                ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer(capture_buffer_id, capture_buffer,
                                             1, VK_NULL_HANDLE, true);
                return;
            }
            const VkQueue graphics_queue = device->GetGraphicsQueue();
            ::hgl::render::vulkan::SubmissionTracker *tracker = device->GetSubmissionTracker();
            hgl::AutoDelete<::hgl::render::vulkan::TextureCmdBuffer> cmd(
                device->CreateTextureCommandBuffer(::hgl::render::vulkan::ObjectNameBuilder("CaptureFixtureWrite")));
            bool submitted = false;
            if (cmd && cmd->Begin())
            {
                ++capture_buffer_frame;
                vkCmdFillBuffer(*cmd, capture_buffer->GetBuffer(), 0, VK_WHOLE_SIZE,
                                0x12340000u + static_cast<uint32_t>(capture_buffer_frame));
                if (cmd->End())
                {
                    const VkCommandBuffer raw = *cmd;
                    VkSubmitInfo submit{};
                    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    submit.commandBufferCount = 1;
                    submit.pCommandBuffers = &raw;
                    // R1-4：示例侧的裸提交/排空不进 tracker 记录，但共用同一 VkQueue 同步域
                    submitted = ::hgl::render::vulkan::RunRawQueueOp(tracker, graphics_queue,
                        [graphics_queue, &submit]() { return vkQueueSubmit(graphics_queue, 1, &submit, VK_NULL_HANDLE); }) == VK_SUCCESS;
                }
            }
            ::hgl::render::vulkan::DebugCaptureQueue::ProcessBuffer(capture_buffer_id, capture_buffer,
                                             capture_buffer_frame, graphics_queue, submitted);
            if (submitted && ::hgl::render::vulkan::RunRawQueueOp(tracker, graphics_queue,
                    [graphics_queue]() { return vkQueueWaitIdle(graphics_queue); }) != VK_SUCCESS)
                GLogError(u8"[CaptureFixture] queue wait failed");
        }

    public:
        bool Init() override
        {
            auto *device = GetDevice();
            auto *buffers = GetManager<scene::BufferManager>();
            if (!device || !buffers)
                return false;

            uint32_t upload[16];
            for (uint32_t &value : upload) value = 0xa5a5a5a5u;
            capture_buffer = device->CreateBuffer(
                ::hgl::render::vulkan::ObjectNameBuilder("CaptureFixtureSSBO"),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                sizeof(upload), sizeof(upload), upload,
                ::hgl::render::vulkan::BufferAllocPolicy::GPUOnly,
                ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!capture_buffer)
                return false;

            capture_buffer_handle = buffers->RegisterDeviceBuffer(capture_buffer);
            if (!capture_buffer_handle.IsValid())
                return false;

            capture_buffer_id = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(capture_buffer, "fixture_ssbo");
            unavailable_capture_buffer = device->CreateBuffer(
                ::hgl::render::vulkan::ObjectNameBuilder("UnavailableFixtureSSBO"),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                sizeof(upload), sizeof(upload), nullptr,
                ::hgl::render::vulkan::BufferAllocPolicy::GPUOnly,
                ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!unavailable_capture_buffer)
                return false;

            unavailable_capture_buffer_handle = buffers->RegisterDeviceBuffer(unavailable_capture_buffer);
            if (!unavailable_capture_buffer_handle.IsValid())
                return false;

            unavailable_capture_buffer_id = ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(
                unavailable_capture_buffer, "fixture_no_transfer_src");
            if (!capture_buffer_id || !unavailable_capture_buffer_id)
                return false;

            GLogInfo(u8"[BufferCaptureFixture] ready capture=%llu unavailable=%llu",
                     static_cast<unsigned long long>(capture_buffer_id),
                     static_cast<unsigned long long>(unavailable_capture_buffer_id));
            return true;
        }

        void Tick(double /*delta_time*/) override
        {
            ProcessCaptureBufferFixture();
        }

        bool ReleaseOwnedTrees(hgl::AnsiString &io_reason) override
        {
            if (capture_buffer_handle.IsValid() || unavailable_capture_buffer_handle.IsValid())
            {
                // 先注销捕获登记，再把缓冲交回管理器。
                if (capture_buffer_id)
                {
                    ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(capture_buffer_id);
                    capture_buffer_id = 0;
                }
                if (unavailable_capture_buffer_id)
                {
                    ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(unavailable_capture_buffer_id);
                    unavailable_capture_buffer_id = 0;
                }

                scene::BufferManager *buffers = GetManager<scene::BufferManager>();
                if (!buffers)
                {
                    io_reason = "BufferManager unavailable";
                    return false;
                }

                if (capture_buffer_handle.IsValid())
                {
                    if (buffers->ReleaseDeviceBuffer(capture_buffer_handle) == scene::BufferReleaseStatus::Failed)
                    {
                        io_reason = "capture buffer release rejected";
                        return false;
                    }
                    capture_buffer_handle = ::hgl::BufferHandle();
                }

                if (unavailable_capture_buffer_handle.IsValid())
                {
                    if (buffers->ReleaseDeviceBuffer(unavailable_capture_buffer_handle) == scene::BufferReleaseStatus::Failed)
                    {
                        io_reason = "unavailable capture buffer release rejected";
                        return false;
                    }
                    unavailable_capture_buffer_handle = ::hgl::BufferHandle();
                }

                capture_buffer = nullptr;
                unavailable_capture_buffer = nullptr;
            }
            io_reason.Clear();
            return true;
        }

        ~BufferCaptureFixtureApp() override
        {
            if (capture_buffer_id)
                ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(capture_buffer_id);
            if (unavailable_capture_buffer_id)
                ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(unavailable_capture_buffer_id);
            capture_buffer = nullptr;
            unavailable_capture_buffer = nullptr;
        }
    };
}

int os_main(int argc, os_char **argv)
{
    return hgl::app::RunFramework<BufferCaptureFixtureApp>(OS_TEXT("Buffer Capture Fixture"), argc, argv, 320, 240);
}
#else
int os_main(int /*argc*/, os_char ** /*argv*/)
{
    return 1;
}
#endif
