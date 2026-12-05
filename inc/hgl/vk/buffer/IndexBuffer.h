#pragma once

#include<hgl/vk/buffer/BufferOwner.h>

namespace hgl::graph{

/**
 * IBO 的 VkBuffer usage 唯一口径 —— 三条创建路径必须共用本函数。
 *
 * INDEX：索引绘制。STORAGE + SHADER_DEVICE_ADDRESS：SSBO 顶点输入查表与 BDA 寻址。
 * TRANSFER_DST：被 DMA 上传写入。TRANSFER_SRC：作为真实 copy 命令的**源**。
 *
 * TRANSFER_SRC 是 rhp-buffer-transfer-cap 补上的能力位。此前 GPUDeviceLocal /
 * StagedUpload / GPUOnly / ReBar 四条 policy 全都不带它，IBO 只能当 copy 的目标、
 * 不能当源，于是 GPU 侧搬迁与读回只能绕道 VKBufferReadback 这类自带 fence +
 * vkQueueWaitIdle 的旁路，拿不到可交接的提交凭据。
 *
 * 之所以收敛成一个函数而不是各处手写掩码：漂移的代价是「某条 policy 少一个能力位」，
 * 而它只在真机 copy 时才暴露。CreateStagedBuffer 会再或一次 TRANSFER_DST，与本掩码幂等。
 */
inline constexpr VkBufferUsageFlags IndexBufferUsage()
{
    return VK_BUFFER_USAGE_INDEX_BUFFER_BIT
         | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
         | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
         | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
         | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
}

class IndexBuffer:public BufferOwner
{
    IndexType   index_type;
    uint        stride;
    uint32_t    count;

private:

    friend class VulkanDevice;

    IndexBuffer(VkDevice d,const DeviceBufferData &vb,IndexType it,uint32_t _count):BufferOwner(d,vb)
    {
        buffer_kind=BufferKind::Index;

        index_type=it;
        count=_count;

        if(index_type==IndexType::U16)stride=2;else
        if(index_type==IndexType::U32)stride=4;else
        if(index_type==IndexType::U8)stride=1;else
            stride=0;
    }

public:

    ~IndexBuffer()=default;

    const IndexType     GetType     ()const{return index_type;}
    const uint          GetStride   ()const{return stride;}
    const uint32        GetCount    ()const{return count;}

    /// 实际建缓冲时用的 usage。三条创建路径都必须填准，否则能力位无法被核对。
    VkBufferUsageFlags  GetUsage    ()const{return buf.usage;}

public:

    void *  Map     (VkDeviceSize start,VkDeviceSize size)          {return GetGPUBuffer()->Map(start*stride,size*stride);}
    void    Unmap   ()                                              {GetGPUBuffer()->Unmap();}
    void    Flush   (VkDeviceSize start,VkDeviceSize size)          {GetGPUBuffer()->MarkDirty(start*stride,size*stride);}
    void    Flush   (VkDeviceSize size)                             {GetGPUBuffer()->MarkDirty(0,size*stride);}

    bool    Write   (const void *ptr,uint32_t start,uint32_t size)  {return GetGPUBuffer()->Write(ptr,start*stride,size*stride);}
    bool    Write   (const void *ptr,uint32_t size)                 {return GetGPUBuffer()->Write(ptr,0,size*stride);}

    /**
     * Returns the underlying VkBuffer handle for SSBO 顶点索引绑定（sbo_index 查表路径）。
     * Prefer this over GetBuffer() — does not require DeviceBuffer inheritance.
     */
    VkBuffer GetVkBuffer() const { return GetGPUBuffer()->GetVkDeviceBuffer(); }
};//class IndexBuffer:public BufferOwner

}//namespace hgl::graph
