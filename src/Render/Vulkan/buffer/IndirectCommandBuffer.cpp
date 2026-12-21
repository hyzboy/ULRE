#include<hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/StagedBuffer.h>
#include<hgl/render/vulkan/buffer/ReBarBuffer.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

bool Device::CreateIndirectCommandBuffer(DeviceBufferData *buf,const uint32_t cmd_count,const uint32_t cmd_size,const ObjectNameBuilder &name,SharingMode sharing_mode)
{

    const uint32_t size=cmd_count*cmd_size;

    if(size<=0)return(false);

    return CreateBuffer(buf,VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,size,size,nullptr,sharing_mode,name);
}

bool Device::CreateIndirectCommandBuffer(DeviceBufferData *buf,const uint32_t cmd_count,const uint32_t cmd_size,BufferAllocPolicy policy,GPUBuffer **staged_out,const ObjectNameBuilder &name,BufferUsageFlags extra_usage,SharingMode sharing_mode)
{

    if(staged_out)
        *staged_out=nullptr;

    const uint32_t size=cmd_count*cmd_size;
    if(size<=0)return(false);

    const BufferUsageFlags usage = BufferUsageFlagBits::eIndirectBuffer | extra_usage;

    if(policy==BufferAllocPolicy::Auto)
    {
        if(attr->physical_device->HasReBAR())
            policy=BufferAllocPolicy::CPUVisible;
        else
            policy=BufferAllocPolicy::StagedUpload;
    }

    if(policy==BufferAllocPolicy::StagedUpload||policy==BufferAllocPolicy::GPUOnly)
    {
        StagedBuffer *staged=CreateStagedBuffer(name, usage, size, nullptr, sharing_mode);
        if(!staged)
            return(false);

        buf->buffer=staged->GetVkDeviceBuffer();
        buf->memory=staged->GetDeviceMemory();
        buf->info.buffer=buf->buffer;
        buf->info.offset=0;
        buf->info.range=size;

        if(staged_out)
            *staged_out=staged;

        return(true);
    }

    MemoryUsage mem_usage=MemoryUsage::CPUOnly;
    if(policy==BufferAllocPolicy::CPUVisible)
        mem_usage=MemoryUsage::ReBAR;
    else if(policy==BufferAllocPolicy::Readback)
        mem_usage=MemoryUsage::GPUToCPU;

    if(!CreateBuffer(buf,usage,size,size,nullptr,sharing_mode,mem_usage,name))
        return(false);

    // CPUVisible: install ReBarBuffer so GetGPUBuffer() always yields a valid GPUBuffer*
    if(staged_out)
    {
        const std::string buf_name = name.base_name[0] ? std::string(name.base_name) : std::string("IndirectBuffer");
        *staged_out = new ReBarBuffer(buf_name, attr->device, buf->buffer, buf->memory, size);
    }

    return(true);
}

IndirectMeshTaskBuffer *Device::CreateIndirectMeshTaskBuffer(const uint32_t cmd_count,const ObjectNameBuilder &name,SharingMode sm)
{
    return CreateIndirectMeshTaskBuffer(cmd_count,BufferAllocPolicy::Auto,name,BufferUsageFlags{},sm);
}

IndirectMeshTaskBuffer *Device::CreateIndirectMeshTaskBuffer(const uint32_t cmd_count,BufferAllocPolicy policy,const ObjectNameBuilder &name,BufferUsageFlags extra_usage,SharingMode sm)
{
    DeviceBufferData buf;
    GPUBuffer *staged=nullptr;

    if(!CreateIndirectCommandBuffer(&buf,cmd_count,sizeof(VkDrawMeshTasksIndirectCommandEXT),policy,&staged,name,extra_usage,sm))
        return(nullptr);

    if(staged)
    {
        auto *buf_obj = new IndirectMeshTaskBuffer(attr->device,buf,cmd_count);
        buf_obj->SetStagedSource(staged);
        return buf_obj;
    }

    return(new IndirectMeshTaskBuffer(attr->device,buf,cmd_count));
}

IndirectDispatchBuffer *Device::CreateIndirectDispatchBuffer(const uint32_t cmd_count,const ObjectNameBuilder &name,SharingMode sm)
{
    return CreateIndirectDispatchBuffer(cmd_count,BufferAllocPolicy::Auto,name,sm);
}

IndirectDispatchBuffer *Device::CreateIndirectDispatchBuffer(const uint32_t cmd_count,BufferAllocPolicy policy,const ObjectNameBuilder &name,SharingMode sm)
{
    DeviceBufferData buf;
    GPUBuffer *staged=nullptr;

    if(!CreateIndirectCommandBuffer(&buf,cmd_count,sizeof(VkDispatchIndirectCommand),policy,&staged,name,BufferUsageFlags{},sm))
        return(nullptr);

    if(staged)
    {
        auto *buf_obj = new IndirectDispatchBuffer(attr->device,buf,cmd_count);
        buf_obj->SetStagedSource(staged);
        return buf_obj;
    }

    return(new IndirectDispatchBuffer(attr->device,buf,cmd_count));
}

}//namespace hgl::render::vulkan
