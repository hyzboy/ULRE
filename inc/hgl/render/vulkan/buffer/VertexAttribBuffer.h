#pragma once

#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * VertexAttribBuffer 的 VkBuffer usage 唯一口径 —— VertexAttribBuffer 的三条创建路径必须共用本函数。
 *
 * STORAGE：顶点数据既作顶点输入、也作 SSBO 查表；SHADER_DEVICE_ADDRESS：BDA 寻址。
 * GPUDeviceLocal 额外带 TRANSFER_DST（内容只能由 GpuUploadQueue 的 BufferToBuffer DMA 写入）。
 * CreateStagedBuffer 会再或一次 TRANSFER_DST，与本掩码幂等。
 *
 * 收敛成函数而不是各处手写掩码，是因为漂移的代价只在真机上才暴露：staged 分支曾手拼
 * DeviceBufferData 而漏写 `buf.usage`，导致同一块 VertexAttribBuffer 的 usage 随 policy 变成 0。
 */
inline constexpr BufferUsageFlags VertexAttribBufferUsage()
{
    return BufferUsageFlagBits::eStorageBuffer
         | BufferUsageFlagBits::eShaderDeviceAddress;
}

/// GPUDeviceLocal（无 host 影子）需要的额外能力位：只作为 DMA 上传的目标。
inline constexpr BufferUsageFlags VertexAttribBufferDeviceLocalUsage()
{
    return VertexAttribBufferUsage() | BufferUsageFlagBits::eTransferDst;
}

class VertexAttribBuffer:public BufferOwner
{
    VkFormat format;                    ///<数据格式
    uint32_t stride;                    ///<单个数据字节数
    uint32_t count;                     ///<数据数量

private:

    friend class Device;

    VertexAttribBuffer(VkDevice d,const DeviceBufferData &vb,VkFormat fmt,uint32_t _stride,uint32_t _count):BufferOwner(d,vb)
    {
        buffer_kind=BufferKind::VertexAttrib;

        format=fmt;
        stride=_stride;
        count=_count;
    }

protected:

    ~VertexAttribBuffer()=default;

    friend struct BufferLifecycleAccess;

public:

    const VkFormat GetFormat()const { return format; }
    const uint32_t GetStride()const { return stride; }
    const uint32_t GetCount ()const { return count; }

    const VkDeviceSize GetTotalBytes()const { return stride*count; }

    /// 内容范围证明：整条独占分配（偏移 0 且范围恰为 stride*count）。
    BufferContentRange GetContentRange()const noexcept override
    {
        const VkDescriptorBufferInfo *info = GetBufferInfo();

        if (stride == 0 || count == 0 || !info ||
            info->offset != 0 || info->range != VkDeviceSize(stride) * VkDeviceSize(count))
            return BufferContentRange{};

        BufferContentRange range;
        range.offset    = 0;
        range.byte_size = uint64(stride) * uint64(count);
        range.exclusive = true;
        return range;
    }

    /// 顶点属性是只读输入：引擎契约不允许着色器写它 ⇒ 写入全在受管路径上。
    BufferContentWriteAuthority GetContentWriteAuthority()const noexcept override
    {
        return BufferContentWriteAuthority::CpuManaged;
    }

public:

    void *  Map     (VkDeviceSize start,VkDeviceSize size)          {return GetGPUBuffer()->Map(start*stride,size*stride);}
    void    Unmap   ()                                              {GetGPUBuffer()->Unmap();}
    void    Flush   (VkDeviceSize start,VkDeviceSize size)          {GetGPUBuffer()->MarkDirty(start*stride,size*stride);}
    void    Flush   (VkDeviceSize size)                             {GetGPUBuffer()->MarkDirty(0,size*stride);}

    bool    Write   (const void *ptr,uint32_t start,uint32_t size)  {return GetGPUBuffer()->Write(ptr,start*stride,size*stride);}
    bool    Write   (const void *ptr,uint32_t size)                 {return GetGPUBuffer()->Write(ptr,0,size*stride);}

    /**
     * Returns the underlying VkBuffer handle for draw/bind calls.
     * Prefer this over GetBuffer() for VkCmdBindVertexBuffers — does not require Buffer inheritance.
     */
    VkBuffer GetVkBuffer() const { return GetGPUBuffer()->GetVkDeviceBuffer(); }
};//class VertexAttribBuffer:public BufferOwner

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
