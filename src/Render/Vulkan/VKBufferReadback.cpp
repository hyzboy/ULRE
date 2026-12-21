#include<hgl/render/vulkan/VKBufferReadback.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include "ReadbackRetirement.h"
#include<string.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /// 同步读回的有界等待预算：总预算耗尽仍未证明完成 ⇒ 残局移交共享退休队列。
    constexpr uint64_t kBufferReadbackTimeoutMs = 30000;

    /**
     * 读回命令登记源资源 Read 用途见 `ReadbackRetirement.h`
     * （`RecordReadbackSourceReadUse`）：授权来源与裸句柄的差别都在那里说明。
     */

    static bool ReadbackBufferImpl(Device *device, const ResourceIdentity &src_identity,
                                   bool identity_required, VkBuffer buffer,
                                   VkDeviceSize offset, VkDeviceSize size, void *out_data)
    {
        if (!device || buffer == VK_NULL_HANDLE || size == 0 || !out_data)
            return false;

        if (identity_required && !IsUsableResourceIdentity(src_identity))
        {
            MLogErrorF(Vulkan,"[BufferReadback] managed source has no usable identity: refused");
            return false;
        }

        // 提交路径必须串行：命令缓冲来自共享 cmd_pool（见 GetReadbackSubmitMutex）。
        hgl::MutexLock submit_guard(&GetReadbackSubmitMutex());

        ReadbackRetirementReservation reservation;
        if(!reservation.TryAcquire(device->GetReadbackRetirementBook()))
        {
            MLogWarningF(Vulkan,"[BufferReadback] retirement queue is full");
            return false;
        }

        // 读回前先排空图形队列，避免读到进行中的写入。
        // rh6-readback：排空与提交统一走持久托管 wrapper（同物理队列、同 tracker 同步域），
        // 完成由提交 token 的有界等待证明，不再自持临时 fence / 无界等待。
        Queue *readback_queue = device->GetReadbackQueue();
        if(!readback_queue)
            return false;

        // L3-1c：预排空必须有界——用本 wrapper 的提交证据等待，不用无界队列空闲等待。
        if(!readback_queue->WaitQueueBounded(kBufferReadbackTimeoutMs * 1000000ull))
        {
            MLogErrorF(Vulkan,"[BufferReadback] bounded pre-drain failed");
            return false;
        }

        Buffer *staging = device->CreateBuffer(
            ObjectNameBuilder(AnsiString("BufferReadback:Staging")),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT, size, size, nullptr,
            BufferAllocPolicy::Readback, SharingMode::Exclusive);
        if (!staging)
            return false;

        TextureCmdBuffer *cmd = device->CreateTextureCommandBuffer(
            ObjectNameBuilder(AnsiString("BufferReadback:Cmd")));
        if (!cmd)
        {
            BufferLifecycleAccess::Destroy(staging);
            return false;
        }

        bool ok = cmd->Begin();

        if (ok)
        {
            // L3-1b：先登记源 Read 用途，登记不成立就不发命令。
            ok = RecordReadbackSourceReadUse(cmd, src_identity, identity_required, "BufferReadback");
        }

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
                    MLogWarningF(Vulkan,"[BufferReadback] readback not complete in {}ms, retired (device_lost={})",
                                (unsigned long long)kBufferReadbackTimeoutMs,
                                readback_queue->IsDeviceLost() ? 1 : 0);
                    RetireReadbackResources(reservation, readback_queue, res.token, cmd, staging);
                    cmd = nullptr;
                    staging = nullptr;
                    ok = false;
                }
            }
            else if(!res.IsDeterministicNotSubmitted())
            {
                // 空用途集合不会参加队列提交组，仍需显式隔离：未知提交不是未提交。
                // 命令与 staging 一起退休，不能保留外部 Recorded 占用或确认丢弃。
                cmd->GetUseSet().MarkSubmitUnknown(res.reason);
                MLogErrorF(Vulkan,"[BufferReadback] managed submit indeterminate ({}), retired", res.reason);
                RetireReadbackResources(reservation, readback_queue, res.token, cmd, staging);
                cmd = nullptr;
                staging = nullptr;
                ok = false;
            }
            else
            {
                // 确定性未提交（含 device lost 前置拦截）：资源无在途引用，走统一回收路径。
                // 下方命令所有者析构会释放录制用途，不留下延迟退休的 Recorded 占用。
                MLogErrorF(Vulkan,"[BufferReadback] managed submit rejected ({})", res.reason);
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
                        MLogErrorF(Vulkan,"[BufferReadback] Staging memory is unavailable");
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
        BufferLifecycleAccess::Destroy(staging);
        return ok;
    }

    bool ReadbackBuffer(Device *device, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data)
    {
        // 裸句柄没有可登记的身份：按头文件契约由调用方保证源存活，见 RecordSourceReadUse。
        return ReadbackBufferImpl(device, ResourceIdentity(), false,
                                  buffer, offset, size, out_data);
    }

    bool ReadbackBuffer(Buffer *buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data)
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

        Device *device = buffer->GetVkDevice() ? Device::FromDevice(buffer->GetVkDevice()) : nullptr;
        if (!device)
            return false;

        // 托管来源必须登记 Read 用途：拿不到身份就拒绝，绝不让源在在飞期间被退休。
        return ReadbackBufferImpl(device, buffer->GetResourceIdentity(), true,
                                  buffer->GetBuffer(), offset, size, out_data);
    }

    bool ReadbackBuffer(Buffer *buffer, void *out_data)
    {
        if (!buffer)
            return false;
        return ReadbackBuffer(buffer, 0, buffer->GetSize(), out_data);
    }

}
