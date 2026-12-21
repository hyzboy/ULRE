#pragma once

#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 索引缓冲的 VkBuffer usage 唯一口径 —— 三条创建路径必须共用本函数。
 *
 * INDEX：索引绘制。STORAGE + SHADER_DEVICE_ADDRESS：SSBO 顶点输入查表与 BDA 寻址。
 * TRANSFER_DST：被 DMA 上传写入。TRANSFER_SRC：作为真实 copy 命令的**源**。
 *
 * TRANSFER_SRC 是 rhp-buffer-transfer-cap 补上的能力位。此前 GPUDeviceLocal /
 * StagedUpload / GPUOnly / ReBar 四条 policy 全都不带它，索引缓冲只能当 copy 的目标、
 * 不能当源，于是 GPU 侧搬迁与读回只能绕道 VKBufferReadback 这类自带 fence +
 * vkQueueWaitIdle 的旁路，拿不到可交接的提交凭据。
 *
 * 之所以收敛成一个函数而不是各处手写掩码：漂移的代价是「某条 policy 少一个能力位」，
 * 而它只在真机 copy 时才暴露。CreateStagedBuffer 会再或一次 TRANSFER_DST，与本掩码幂等。
 */
inline constexpr BufferUsageFlags IndexBufferUsage()
{
    return BufferUsageFlagBits::eIndexBuffer
         | BufferUsageFlagBits::eStorageBuffer
         | BufferUsageFlagBits::eShaderDeviceAddress
         | BufferUsageFlagBits::eTransferSrc
         | BufferUsageFlagBits::eTransferDst;
}

class IndexBuffer:public BufferOwner
{
    IndexType   index_type;
    uint        stride;
    uint32_t    count;

private:

    friend class Device;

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

protected:

    ~IndexBuffer()=default;

    friend struct BufferLifecycleAccess;

public:

    const IndexType     GetType     ()const{return index_type;}
    const uint          GetStride   ()const{return stride;}
    const uint32        GetCount    ()const{return count;}

    /**
     * 这条缓冲是否就是整条分配：偏移 0，且范围恰好等于 count*stride。
     *
     * 只有满足它，`CaptureContent` 的字节才可能代表「整条缓冲的最新内容」。
     * 共享池段/子分配（偏移非 0 或范围更大）里捕获局部字节会被误当成全量，
     * 恢复时静默丢掉其余区段 —— 那正是不可接受的“无损”假象。
     */
    bool                IsWholeAllocation()const
    {
        const VkDescriptorBufferInfo *info = GetBufferInfo();

        return stride != 0 && count != 0 && info &&
               info->offset == 0 &&
               info->range == VkDeviceSize(stride) * VkDeviceSize(count);
    }

    /// 内容范围证明：只有整条独占分配才能声称「捕获的字节就是全量内容」。
    BufferContentRange  GetContentRange()const noexcept override
    {
        if (!IsWholeAllocation())
            return BufferContentRange{};

        BufferContentRange range;
        range.offset    = 0;
        range.byte_size = uint64(stride) * uint64(count);
        range.exclusive = true;
        return range;
    }

    /**
     * 索引缓冲是**只读输入**：绘制管线按索引取顶点，引擎契约不允许着色器写它。
     * 因此本载荷的写入全部经受管入口（Write/Map/Flush/上传完成），
     * CPU 镜像可以代表最新内容。
     */
    BufferContentWriteAuthority GetContentWriteAuthority()const noexcept override
    {
        return BufferContentWriteAuthority::CpuManaged;
    }

    /// 实际建缓冲时用的 usage。三条创建路径都必须填准，否则能力位无法被核对。
    BufferUsageFlags  GetUsage    ()const{return buf.usage;}

public:

    /// 映射成功才作废镜像：映射失败时缓冲内容没有被这次调用改变，保守作废只会
    /// 无谓地丢掉本来仍可证明的镜像。
    void *  Map     (VkDeviceSize start,VkDeviceSize size)
    {
        void *ptr = GetGPUBuffer()->Map(start*stride,size*stride);
        if (ptr)
            InvalidateContent();
        return ptr;
    }
    void    Unmap   ()                                              {GetGPUBuffer()->Unmap();}
    /// MarkDirty 之后指针可能已被写过，因此在调用**之后**作废（调用本身不写数据，
    /// 但把它之前的写入视为已发生）。
    void    Flush   (VkDeviceSize start,VkDeviceSize size)          {GetGPUBuffer()->MarkDirty(start*stride,size*stride); InvalidateContent();}
    void    Flush   (VkDeviceSize size)                             {GetGPUBuffer()->MarkDirty(0,size*stride); InvalidateContent();}

    /**
     * CPU 写入索引。
     *
     * 写入让已保存的 CPU 镜像变成**陈旧内容**：镜像代表的是上一次捕获时的字节，
     * 不是现在缓冲区里的字节。因此成功写入后立即作废镜像，使「无损卸载」必须
     * 等到调用方按新内容重新捕获（用 `GetContentSource().NextVersion()` 取版本）。
     * 宁可拒绝一次无损声明，也不能把旧镜像当成最新内容恢复。
     *
     * `Map`/`Flush` 同样作废：映射出来的指针可能被写，读多写少无法证明，保守处理。
     * 注意 `Map` 也可能是只读用途（例如取回索引做校验），那时同样会丢失镜像 ——
     * 这是「不可证明则不宣称可恢复」的代价，调用方需要时重新捕获即可。
     */
    bool    Write   (const void *ptr,uint32_t start,uint32_t size)
    {
        if(!GetGPUBuffer()->Write(ptr,start*stride,size*stride))
            return(false);

        InvalidateContent();
        return(true);
    }

    bool    Write   (const void *ptr,uint32_t size)                 {return Write(ptr,0,size);}

    /**
     * Returns the underlying VkBuffer handle for SSBO 顶点索引绑定（sbo_index 查表路径）。
     * Prefer this over GetBuffer() — does not require Buffer inheritance.
     */
    VkBuffer GetVkBuffer() const { return GetGPUBuffer()->GetVkDeviceBuffer(); }
};//class IndexBuffer:public BufferOwner

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
