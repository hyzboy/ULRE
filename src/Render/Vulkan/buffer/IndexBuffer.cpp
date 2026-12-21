#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/BufferView.h>
#include<hgl/render/vulkan/buffer/StagedBuffer.h>
#include<hgl/render/vulkan/buffer/ReBarBuffer.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include"BufferPolicyResolve.h"
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

const bool Device::IsSupport(const IndexType &type)const
{
    // 引擎统一 uint32 索引（废弃 U8/U16）
    return(type==IndexType::U32);
}

const IndexType Device::ChooseIndexType(const VkDeviceSize &vertex_count)const
{
    // 引擎统一 uint32 索引——恒 U32（废弃 U8/U16 自动选型）
    if(vertex_count<=0)return(IndexType::ERR);

    return IndexType::U32;
}

const bool Device::CheckIndexType(const IndexType it,const VkDeviceSize &vertex_count)const
{
    if(vertex_count<=0)return(false);

    // U8/U16 已废弃——引擎统一 uint32 索引
    if(it==IndexType::U32&&                     attr->uint32_index_type)return(true);

    return(false);
}

IndexBuffer *Device::CreateIndexBuffer(const ObjectNameBuilder &name, IndexType index_type, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, BufferUpdateClass update_class, const std::source_location &loc)
{
    if(count==0)return(nullptr);

    // 引擎统一 uint32 索引（U8/U16 已废弃）
    const uint32_t stride=4;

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
        if(!CreateBuffer(&buf,IndexBufferUsage(),size,size,nullptr,sharing_mode,MemoryUsage::GPUOnly,memory_name,loc))
            return(nullptr);

        IndexBuffer *ibo = new IndexBuffer(attr->device,buf,index_type,count);
        ibo->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
        return AdmitBufferPayload(ibo, name, loc);
    }

    if(policy==BufferAllocPolicy::StagedUpload||policy==BufferAllocPolicy::GPUOnly)
    {
        StagedBuffer *staged=CreateStagedBuffer(name, IndexBufferUsage(), size, data, sharing_mode, loc);
        if(!staged)
            return(nullptr);

        DeviceBufferData buf;
        buf.buffer=staged->GetVkDeviceBuffer();
        buf.memory=staged->GetDeviceMemory();
        buf.info.buffer=buf.buffer;
        buf.info.offset=0;
        buf.info.range=size;
        // 手工组装的 DeviceBufferData 不经私有 CreateBuffer，usage/size 必须自己填准，
        // 否则 GetUsage() 会报 0，能力位无从核对。CreateStagedBuffer 已或过 TRANSFER_DST，
        // 与这里的掩码幂等，记录的就是设备侧 VkBuffer 的真实 usage。
        buf.usage=IndexBufferUsage();
        buf.size=size;

        IndexBuffer *ibo = new IndexBuffer(attr->device,buf,index_type,count);
        ibo->SetStagedSource(staged);
        ibo->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
        return AdmitBufferPayload(ibo, name, loc);
    }

    MemoryUsage mem_usage=MemoryUsage::CPUOnly;
    if(policy==BufferAllocPolicy::CPUVisible)
        mem_usage=MemoryUsage::ReBAR;
    else if(policy==BufferAllocPolicy::Readback)
        mem_usage=MemoryUsage::GPUToCPU;

    ObjectNameBuilder memory_name = name.base_name[0] == '\0'
        ? ObjectNameBuilder("Memory")
        : ObjectNameBuilder(AnsiString(name.base_name) + ".Memory");

    DeviceBufferData buf;
    // 索引 buffer 同时作顶点索引 SSBO（SSBO 顶点输入——非索引绘制查表），并可作 copy 源
    if(!CreateBuffer(&buf,IndexBufferUsage(),size,size,data,sharing_mode,mem_usage,memory_name,loc))
        return(nullptr);

    // CPUVisible: install ReBarBuffer so GetGPUBuffer() always yields a valid GPUBuffer*
    ReBarBuffer *rebar = new ReBarBuffer(
        name.base_name[0] ? std::string(name.base_name) : std::string("IBO"),
        attr->device, buf.buffer, buf.memory, size);
    IndexBuffer *ibo = new IndexBuffer(attr->device,buf,index_type,count);
    ibo->SetStagedSource(rebar);
    ibo->SetUpdateClass(update_class == BufferUpdateClass::Default ? BufferUpdateClass::MeshStatic : update_class);
    return AdmitBufferPayload(ibo, name, loc);
}

IndexBuffer *Device::CreateIndexBuffer(IndexType index_type,uint32_t count,const void *data,BufferAllocPolicy policy,SharingMode sharing_mode,BufferUpdateClass update_class, const std::source_location &loc)
{
    return CreateIndexBuffer(ObjectNameBuilder("IBO"), index_type, count, data, policy, sharing_mode, update_class, loc);
}

}//namespace hgl::render::vulkan
