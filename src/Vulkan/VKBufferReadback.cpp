#include<hgl/vk/VKBufferReadback.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/BufferMemory.h>
#include<hgl/log/Log.h>
#include "ReadbackRetirement.h"
#include<string.h>

namespace hgl::graph
{
    /// 同步读回的有界等待预算：总预算耗尽仍未证明完成 ⇒ 残局移交共享退休队列。
    constexpr uint64_t kBufferReadbackTimeoutMs = 30000;

    bool ReadbackBuffer(VulkanDevice *device, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data)
    {
        if (!device || buffer == VK_NULL_HANDLE || size == 0 || !out_data)
            return false;

        // 读回前先排空图形队列，避免读到进行中的写入。
        // rh6-readback：排空与提交统一走持久托管 wrapper（同物理队列、同 tracker 同步域），
        // 完成由提交 token 的有界等待证明，不再自持临时 fence / 无界等待。
        DeviceQueue *readback_queue = device->GetReadbackQueue();
        if(!readback_queue)
            return false;

        if(!readback_queue->WaitQueue())
        {
            GLogError("[BufferReadback] queue idle failed");
            return false;
        }

        DeviceBuffer *staging = device->CreateBuffer(
            ObjectNameBuilder(AnsiString("BufferReadback:Staging")),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT, size, size, nullptr,
            BufferAllocPolicy::Readback, SharingMode::Exclusive);
        if (!staging)
            return false;

        TextureCmdBuffer *cmd = device->CreateTextureCommandBuffer(
            ObjectNameBuilder(AnsiString("BufferReadback:Cmd")));
        if (!cmd)
        {
            delete staging;
            return false;
        }

        bool ok = cmd->Begin();

        if (ok)
        {
            VkBufferMemoryBarrier2 barrier{};
            barrier.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            barrier.srcStageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask=VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.dstAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT;
            barrier.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer=buffer;
            barrier.offset=offset;
            barrier.size=size;
            VkDependencyInfo dependency{};
            dependency.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.bufferMemoryBarrierCount=1;
            dependency.pBufferMemoryBarriers=&barrier;
            cmd->PipelineBarrier2(&dependency);

            VkBufferCopy region{};
            region.srcOffset = offset;
            region.dstOffset = 0;
            region.size = size;

            vkCmdCopyBuffer(*cmd, buffer, staging->GetBuffer(), 1, &region);

            ok = cmd->End();
        }

        if (ok)
        {
            // 托管提交：token 进入 tracker 三段式记录；有界等待证明完成后才允许回收。
            const SubmitResult res = readback_queue->SubmitDetailed(
                cmd, nullptr, 0, nullptr, 0);
            if(res.IsSubmitted())
            {
                if(!readback_queue->WaitSubmissionComplete(res.token,
                        kBufferReadbackTimeoutMs * 1000000ull))
                {
                    // 超时或设备丢失：GPU 可能仍引用 cmd/staging，移交共享退休队列
                    GLogWarning("[BufferReadback] readback not complete in %llums, retired (device_lost=%d)",
                                (unsigned long long)kBufferReadbackTimeoutMs,
                                readback_queue->IsDeviceLost() ? 1 : 0);
                    RetireReadbackResources(readback_queue, res.token, cmd, staging);
                    cmd = nullptr;
                    staging = nullptr;
                    ok = false;
                }
            }
            else if(!res.IsDeterministicNotSubmitted())
            {
                // Failed/Unknown：驱动调用可能已发生，禁止按未提交立即回收。
                // 但命令单元从未成功提交 ⇒ 所有者先确认丢弃，避免它把设备关闭
                // 永久挡在 DrainSubmitted（资源仍由退休队列保活到证明完成）。
                cmd->RequestUseDiscard("buffer-readback-not-submitted");
                cmd->ConfirmUseDiscard("buffer-readback-not-submitted");
                GLogError("[BufferReadback] managed submit indeterminate (%s), retired", res.reason);
                RetireReadbackResources(readback_queue, res.token, cmd, staging);
                cmd = nullptr;
                staging = nullptr;
                ok = false;
            }
            else
            {
                // 确定性未提交（含 device lost 前置拦截）：资源无在途引用，走统一回收路径。
                // 同样必须确认丢弃，否则已录制的命令单元会阻塞设备关闭。
                cmd->RequestUseDiscard("buffer-readback-rejected");
                cmd->ConfirmUseDiscard("buffer-readback-rejected");
                GLogError("[BufferReadback] managed submit rejected (%s)", res.reason);
                ok = false;
            }
        }

        if (ok)
        {
            const void *mapped = staging->GetGPUBuffer()->Map(0, size);
            if (mapped)
            {
                DeviceMemory *memory=staging->GetMemory();
                if(memory && memory->InvalidateMapped())
                    memcpy(out_data, mapped, static_cast<size_t>(size));
                else
                {
                    if(!memory)
                        GLogError(u8"[BufferReadback] Staging memory is unavailable");
                    ok=false;
                }
                staging->GetGPUBuffer()->Unmap();
            }
            else
            {
                ok = false;
            }
        }

        delete cmd;
        delete staging;
        return ok;
    }

    bool ReadbackBuffer(DeviceBuffer *buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data)
    {
        if (!buffer || size == 0 || !out_data)
            return false;

        // 如果可直接 Map，先尝试直接映射读取
        void *mapped = buffer->GetGPUBuffer() ? buffer->GetGPUBuffer()->Map(offset, size) : buffer->Map(offset, size);
        if (mapped)
        {
            memcpy(out_data, mapped, static_cast<size_t>(size));
            if (buffer->GetGPUBuffer())
                buffer->GetGPUBuffer()->Unmap();
            else
                buffer->Unmap();
            return true;
        }

        VulkanDevice *device = buffer->GetVkDevice() ? VulkanDevice::FromDevice(buffer->GetVkDevice()) : nullptr;
        if (!device)
            return false;

        return ReadbackBuffer(device, buffer->GetBuffer(), offset, size, out_data);
    }

    bool ReadbackBuffer(DeviceBuffer *buffer, void *out_data)
    {
        if (!buffer)
            return false;
        return ReadbackBuffer(buffer, 0, buffer->GetSize(), out_data);
    }

}
