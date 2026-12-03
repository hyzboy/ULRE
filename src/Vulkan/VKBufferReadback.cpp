#include<hgl/vk/VKBufferReadback.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/BufferMemory.h>
#include<hgl/log/Log.h>
#include<string.h>

namespace hgl::graph
{
    bool ReadbackBuffer(VulkanDevice *device, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data)
    {
        if (!device || buffer == VK_NULL_HANDLE || size == 0 || !out_data)
            return false;

        // 读回前先排空图形队列，避免读到进行中的写入。
        // R1-4：本路径以自持临时 fence 证明完成，不产生可退休证据（显式记为「未追踪」），
        // 但必须与 tracker 管理的提交共用同一物理 VkQueue 同步域。
        SubmissionTracker *tracker=device->GetSubmissionTracker();
        const VkQueue graphics_queue=device->GetGraphicsQueue();

        VkResult queue_wait_result=RunRawQueueOp(tracker,graphics_queue,
            [graphics_queue](){ return vkQueueWaitIdle(graphics_queue); });
        if(queue_wait_result!=VK_SUCCESS)
        {
            GLogError("[BufferReadback] vkQueueWaitIdle failed result=%d",
                      static_cast<int>(queue_wait_result));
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
            const VkCommandBuffer raw_cmd = *cmd;

            VkFenceCreateInfo fi{};
            fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

            VkFence fence = VK_NULL_HANDLE;

            if (vkCreateFence(device->GetDevice(), &fi, nullptr, &fence) != VK_SUCCESS)
            {
                GLogError("[BufferReadback] vkCreateFence failed cmd=%p", (void*)raw_cmd);
                ok = false;
            }
            else
            {
                VkSubmitInfo si{};
                si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.commandBufferCount = 1;
                si.pCommandBuffers = &raw_cmd;

                VkResult submit_result=RunRawQueueOp(tracker,graphics_queue,
                    [graphics_queue,&si,&fence](){ return vkQueueSubmit(graphics_queue,1,&si,fence); });
                if(submit_result!=VK_SUCCESS)
                {
                    GLogError("[BufferReadback] vkQueueSubmit failed result=%d cmd=%p fence=%p",
                              static_cast<int>(submit_result),(void*)raw_cmd,(void*)fence);
                    ok=false;
                }

                if (ok)
                {
                    // 等临时 fence 不属于 VkQueue 操作，故不持域锁（R1-4）
                    VkResult wait_result=vkWaitForFences(device->GetDevice(), 1, &fence, VK_TRUE, UINT64_MAX);
                    if(wait_result!=VK_SUCCESS)
                    {
                        GLogError("[BufferReadback] vkWaitForFences failed result=%d cmd=%p fence=%p",
                                  static_cast<int>(wait_result),(void*)raw_cmd,(void*)fence);
                        ok=false;
                    }
                }

                vkDestroyFence(device->GetDevice(), fence, nullptr);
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
