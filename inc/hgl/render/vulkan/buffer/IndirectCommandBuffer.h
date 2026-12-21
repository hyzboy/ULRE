#pragma once

#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

template<typename T>
class IndirectCommandBuffer:public BufferOwner
{
protected:

    uint32_t max_count;

public:

    const uint32_t      GetMaxCount     ()const{ return max_count; }                ///<取得最大指令数
    const uint32_t      GetCommandLength()const{ return sizeof(T); }                ///<取得单个指令的长度字节数
    const VkDeviceSize  GetTotalBytes   ()const{ return sizeof(T)*max_count; }      ///<取得缓冲区总计字节数

private:

    friend class Device;

    IndirectCommandBuffer(VkDevice d,const DeviceBufferData &vb,const uint32_t mc):BufferOwner(d,vb)
    {
        max_count=mc;
        buffer_kind=BufferKind::Indirect;
    }

protected:

    virtual ~IndirectCommandBuffer()=default;

    friend struct BufferLifecycleAccess;

public:

    void *  Map     (VkDeviceSize start,VkDeviceSize size)                  {return GetGPUBuffer()->Map(start*sizeof(T),size*sizeof(T));}
    void    Unmap   ()                                                      {GetGPUBuffer()->Unmap();}
    T *     MapCmd  (VkDeviceSize start,VkDeviceSize size)                  {return (T *)Map(start,size);}
    T *     MapCmd  ()                                                      {return (T *)Map(0,max_count);}

    void    Flush   (VkDeviceSize start,VkDeviceSize size)                  {GetGPUBuffer()->MarkDirty(start*sizeof(T),size*sizeof(T));}
    void    Flush   (VkDeviceSize size)                                     {GetGPUBuffer()->MarkDirty(0,size*sizeof(T));}

    bool    Write   (const void *ptr,uint32_t start,uint32_t size)          {return GetGPUBuffer()->Write(ptr,start*sizeof(T),size*sizeof(T));}
    bool    Write   (const void *ptr,uint32_t size)                         {return GetGPUBuffer()->Write(ptr,0,size*sizeof(T));}

    bool    WriteCmd(const T *ptr,uint32_t start,uint32_t size)             {return GetGPUBuffer()->Write(ptr,start*sizeof(T),size*sizeof(T));}
    bool    WriteCmd(const T *ptr,uint32_t size)                            {return GetGPUBuffer()->Write(ptr,0,size*sizeof(T));}

    /**
     * Returns the underlying VkBuffer handle for vkCmdDrawIndirect / vkCmdDispatchIndirect.
     * Prefer this over GetBuffer() — does not require Buffer inheritance.
     */
    VkBuffer GetVkBuffer() const { return GetGPUBuffer()->GetVkDeviceBuffer(); }
};//class IndirectCommandBuffer:public BufferOwner

/**
 * mesh shader 间接绘制命令缓冲（VK_EXT_mesh_shader）
 * 每条命令 {groupCountX, groupCountY, groupCountZ}——引擎约定：
 * X=组数（total_vertices/组大小），Y=实例数（实例轴），Z 恒 1。
 * 命令调用经 RenderCmdBuffer::DrawMeshTasksIndirect（PFN 加载 + MDI 退化），
 * 不在本类直接调 vkCmdDrawMeshTasksIndirectEXT（扩展函数无静态原型）。
 */
class IndirectMeshTaskBuffer:public IndirectCommandBuffer<VkDrawMeshTasksIndirectCommandEXT>
{
    friend class Device;

protected:

    ~IndirectMeshTaskBuffer() override = default;

    friend struct BufferLifecycleAccess;

public:

    using IndirectCommandBuffer<VkDrawMeshTasksIndirectCommandEXT>::IndirectCommandBuffer;
};//class IndirectMeshTaskBuffer:public IndirectCommandBuffer<VkDrawMeshTasksIndirectCommandEXT>

class IndirectDispatchBuffer:public IndirectCommandBuffer<VkDispatchIndirectCommand>
{
    friend class Device;

protected:

    ~IndirectDispatchBuffer() override = default;

    friend struct BufferLifecycleAccess;

public:

    using IndirectCommandBuffer<VkDispatchIndirectCommand>::IndirectCommandBuffer;

    void Dispatch(VkCommandBuffer cmd_buf,uint32_t offset) const
    {
        vkCmdDispatchIndirect(cmd_buf,GetVkBuffer(),offset);
    }
};//class IndirectDispatchBuffer:public IndirectCommandBuffer<VkDispatchIndirectCommand>
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
