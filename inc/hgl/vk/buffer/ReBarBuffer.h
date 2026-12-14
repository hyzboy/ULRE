#pragma once

#include<hgl/vk/buffer/IGPUBuffer.h>
#include<hgl/vk/buffer/BufferMemory.h>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk{

/**
 * ReBarBuffer — IGPUBuffer implementation for ReBAR / CPUVisible memory.
 *
 * Wraps a single VkBuffer backed by HOST_VISIBLE + DEVICE_LOCAL memory
 * (Resizable BAR / CPU-visible VRAM).  Writes are directly visible to the GPU
 * without any staging copy.  CopyToDevice() is therefore a no-op.
 *
 * Ownership: ReBarBuffer owns both the VkBuffer and the DeviceMemory*.
 * DeviceBuffer holds aliases (buf.buffer / buf.memory) that are valid for
 * the lifetime of the owning ReBarBuffer.
 *
 * Lifecycle: created by VulkanDevice factory functions (VKDeviceBuffer.cpp)
 * and installed via DeviceBuffer::SetStagedSource().  DeviceBuffer destructor
 * deletes the staged_source (this object) which in turn frees the VkBuffer
 * and DeviceMemory — the same pattern as StagedBuffer.
 */
class ReBarBuffer : public IGPUBuffer
{
    VkDevice     device;
    VkBuffer     buffer;
    DeviceMemory *memory;
    VkDeviceSize buf_size;

private:
    friend class VulkanDevice;

    ReBarBuffer(const std::string &name,
                VkDevice          dev,
                VkBuffer          buf,
                DeviceMemory     *mem,
                VkDeviceSize      size)
        : IGPUBuffer(name)
        , device(dev)
        , buffer(buf)
        , memory(mem)
        , buf_size(size)
    {}

protected:
    // Defined out-of-line in ReBarBuffer.cpp so it can reach VulkanDevice::FromDevice
    // for object-tracking cleanup without pulling VKDevice.h into this header.
    virtual ~ReBarBuffer() override;

    friend struct BufferLifecycleAccess;

public:

    // ---- IGPUBuffer interface ----

    bool Write(const void *data, VkDeviceSize offset, VkDeviceSize size) override
    {
        const bool ok = memory ? memory->Write(data, offset, size) : false;

        if (ok)
            NotifyContentWritten();     // 真实字节已变：所有者镜像必须失效

        return ok;
    }

    void *Map(VkDeviceSize offset, VkDeviceSize size) override
    {
        void *ptr = memory ? memory->Map(offset, size) : nullptr;

        if (ptr)
            NotifyContentWritten();     // 映射后可能被写

        return ptr;
    }

    void Unmap() override
    {
        if(memory) memory->Unmap();
    }

    // ReBAR memory is HOST_COHERENT: writes are always GPU-visible, so dirty
    // tracking needs no upload. It is **not** a reason to stay silent, though:
    // MarkDirty is how a caller reports bytes written through a previously
    // obtained persistent mapping. Skipping the notification would leave the
    // owner's CPU mirror looking fresh while the bytes actually changed.
    void MarkDirty (VkDeviceSize, VkDeviceSize = VK_WHOLE_SIZE) override { NotifyContentWritten(); }
    void MarkDirtyRanges(const DirtyRange *, size_t count) override
    {
        if (count != 0)
            NotifyContentWritten();
    }
    bool IsDirty   () const override { return false; }
    void ClearDirty() override {}

    /** No-op: CPU-visible memory IS device memory — no copy needed. */
    void CopyToDevice(VkCommandBuffer /*cmd*/) override {}

    VkDeviceSize GetSize()           const override { return buf_size; }
    VkBuffer     GetVkDeviceBuffer() const override { return buffer; }

    /** Returns the DeviceMemory owned by this buffer (alias for DeviceBuffer). */
    DeviceMemory *GetDeviceMemory() const { return memory; }

    VkDescriptorBufferInfo GetDescriptorBufferInfo() const override
    {
        VkDescriptorBufferInfo info{};
        info.buffer = buffer;
        info.offset = 0;
        info.range  = buf_size;
        return info;
    }
};//class ReBarBuffer

}//namespace hgl::vk

#include<hgl/vk/VkCompat.h>
