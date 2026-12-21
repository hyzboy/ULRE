#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/BufferView.h>
#include<hgl/render/vulkan/buffer/StagedBuffer.h>
#include<hgl/render/vulkan/buffer/ReBarBuffer.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include"BufferPolicyResolve.h"
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

VertexAttribBuffer *Device::CreateVertexAttribBuffer(VkFormat format,uint32_t count,const void *data,BufferAllocPolicy policy,SharingMode sharing_mode,BufferUpdateClass update_class, const std::source_location &loc)
{
    if(count==0)return(nullptr);

    const uint32_t stride=GetStrideByFormat(format);

    if(stride==0)
    {
        LogErrorF("format[{}] stride length is 0, please use CreateBuffer(VkBufferUsageFlags,VkDeviceSize,VkSharingMode) function",
                  static_cast<int>(format));
        return(nullptr);
    }

    const VkDeviceSize size=stride*count;

    policy = ResolveBufferPolicy(this, policy);

    if(policy==BufferAllocPolicy::GPUDeviceLocal)
    {
        // 纯 device-local（无 host 影子）：内容由 GpuUploadQueue BufferToBuffer DMA 写入，禁止 Map/Write
        if(data)
            LogWarningF("GPUDeviceLocal policy ignores inline data; contents must be uploaded via GpuUploadQueue DMA");

        DeviceBufferData buf;
        if(!CreateBuffer(&buf,VertexAttribBufferDeviceLocalUsage(),size,size,nullptr,sharing_mode,MemoryUsage::GPUOnly,ObjectNameBuilder("VAB:Memory"),loc))
            return(nullptr);

        VertexAttribBuffer *vab = new VertexAttribBuffer(attr->device,buf,format,stride,count);
        vab->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
        return AdmitBufferPayload(vab, ObjectNameBuilder("VAB"), loc);
    }

    if(policy==BufferAllocPolicy::StagedUpload||policy==BufferAllocPolicy::GPUOnly)
    {
        StagedBuffer *staged=CreateStagedBuffer(ObjectNameBuilder("VAB"), VertexAttribBufferUsage(), size, data, sharing_mode, loc);
        if(!staged)
            return(nullptr);

        DeviceBufferData buf;
        buf.buffer=staged->GetVkDeviceBuffer();
        buf.memory=staged->GetDeviceMemory();
        buf.info.buffer=buf.buffer;
        buf.info.offset=0;
        buf.info.range=size;
        // usage 必须与其它分支同口径：staged 分支手拼 DeviceBufferData，漏写会让
        // 同一块 VertexAttribBuffer 的 usage 变成 0（下游按 usage 判能力位时就地失去 BDA/存储语义）。
        buf.usage=VertexAttribBufferUsage()|BufferUsageFlagBits::eTransferDst;
        buf.size=size;

        VertexAttribBuffer *vab = new VertexAttribBuffer(attr->device,buf,format,stride,count);
        vab->SetStagedSource(staged);
        vab->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
        return AdmitBufferPayload(vab, ObjectNameBuilder("VAB"), loc);
    }

    MemoryUsage mem_usage=MemoryUsage::CPUOnly;
    if(policy==BufferAllocPolicy::CPUVisible)
        mem_usage=MemoryUsage::ReBAR;
    else if(policy==BufferAllocPolicy::Readback)
        mem_usage=MemoryUsage::GPUToCPU;

    DeviceBufferData buf;
    if(!CreateBuffer(&buf,VertexAttribBufferUsage(),size,size,data,sharing_mode,mem_usage,ObjectNameBuilder("VAB:Memory"),loc))
        return(nullptr);

    // CPUVisible: install ReBarBuffer so GetGPUBuffer() always yields a valid GPUBuffer*
    ReBarBuffer *rebar = new ReBarBuffer("VAB", attr->device, buf.buffer, buf.memory, size);
    VertexAttribBuffer *vab = new VertexAttribBuffer(attr->device,buf,format,stride,count);
    vab->SetStagedSource(rebar);
    vab->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
    return AdmitBufferPayload(vab, ObjectNameBuilder("VAB"), loc);
}
VertexAttribBuffer *Device::CreateVertexAttribBuffer(const ObjectNameBuilder &name,
                             VkFormat format,
                             uint32_t count,
                             const void *data,
                             BufferAllocPolicy policy,
                             SharingMode sharing_mode,
                             BufferUpdateClass update_class,
                             const std::source_location &loc)
{
    if(count==0)return(nullptr);

    const uint32_t stride=GetStrideByFormat(format);

    if(stride==0)
    {
        LogErrorF("format[{}] stride length is 0, please use CreateBuffer(VkBufferUsageFlags,VkDeviceSize,VkSharingMode) function",
                  static_cast<int>(format));
        return(nullptr);
    }

    const VkDeviceSize size=stride*count;

    policy = ResolveBufferPolicy(this, policy);

    if(policy==BufferAllocPolicy::GPUDeviceLocal)
    {
        // 纯 device-local（无 host 影子）：内容由 GpuUploadQueue BufferToBuffer DMA 写入，禁止 Map/Write
        if(data)
            LogWarningF("GPUDeviceLocal policy ignores inline data; contents must be uploaded via GpuUploadQueue DMA");

        ObjectNameBuilder memory_name = name.base_name[0] == '\0'
            ? ObjectNameBuilder("Memory")
            : ObjectNameBuilder(AnsiString(name.base_name) + ".Memory");

        DeviceBufferData buf;
        if(!CreateBuffer(&buf,VertexAttribBufferDeviceLocalUsage(),size,size,nullptr,sharing_mode,MemoryUsage::GPUOnly,memory_name,loc))
            return(nullptr);

        VertexAttribBuffer *vab = new VertexAttribBuffer(attr->device,buf,format,stride,count);
        vab->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
        return AdmitBufferPayload(vab, name, loc);
    }

    if(policy==BufferAllocPolicy::StagedUpload||policy==BufferAllocPolicy::GPUOnly)
    {
        StagedBuffer *staged=CreateStagedBuffer(name, VertexAttribBufferUsage(), size, data, sharing_mode, loc);
        if(!staged)
            return(nullptr);

        DeviceBufferData buf;
        buf.buffer=staged->GetVkDeviceBuffer();
        buf.memory=staged->GetDeviceMemory();
        buf.info.buffer=buf.buffer;
        buf.info.offset=0;
        buf.info.range=size;
        // 与无名重载同口径：手拼 DeviceBufferData 时必须显式补 usage。
        buf.usage=VertexAttribBufferUsage()|BufferUsageFlagBits::eTransferDst;
        buf.size=size;

        VertexAttribBuffer *vab = new VertexAttribBuffer(attr->device,buf,format,stride,count);
        vab->SetStagedSource(staged);
        vab->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
        return AdmitBufferPayload(vab, name, loc);
    }

    MemoryUsage mem_usage=MemoryUsage::CPUOnly;
    if(policy==BufferAllocPolicy::CPUVisible)
        mem_usage=MemoryUsage::ReBAR;
    else if(policy==BufferAllocPolicy::Readback)
        mem_usage=MemoryUsage::GPUToCPU;

    DeviceBufferData buf;
    ObjectNameBuilder memory_name = name.base_name[0] == '\0'
        ? ObjectNameBuilder("Memory")
        : ObjectNameBuilder(AnsiString(name.base_name) + ".Memory");

    if(!CreateBuffer(&buf,VertexAttribBufferUsage(),size,size,data,sharing_mode,mem_usage,memory_name,loc))
        return(nullptr);

    // CPUVisible: install ReBarBuffer so GetGPUBuffer() always yields a valid GPUBuffer*
    ReBarBuffer *rebar = new ReBarBuffer(
        name.base_name[0] ? std::string(name.base_name) : std::string("VAB"),
        attr->device, buf.buffer, buf.memory, size);
    VertexAttribBuffer *vab = new VertexAttribBuffer(attr->device,buf,format,stride,count);
    vab->SetStagedSource(rebar);
    vab->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
    return AdmitBufferPayload(vab, name, loc);
}

}//namespace hgl::render::vulkan
