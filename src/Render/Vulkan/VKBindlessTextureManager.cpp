#include<hgl/common/RenderOptions.h>   // 编译期开关台帐（§2：HGL_VK_DESCRIPTOR_POOL_FALLBACK）
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKSampler.h>
#include <hgl/log/Log.h>
#include <cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::vulkan
{

bool BindlessTextureManager::InitDescriptorBuffer()
{
    if (!attr_ || !attr_->physical_device)
        return false;

    if (!attr_->physical_device->SupportDescriptorBuffer())
    {
        LogErrorF("[BindlessTextureManager] 硬件或驱动不支持 VK_EXT_descriptor_buffer");
        return false;
    }

    if (!attr_->get_descriptor_set_layout_size ||
        !attr_->get_descriptor_set_layout_binding_offset ||
        !attr_->get_descriptor ||
        !attr_->cmd_bind_descriptor_buffers ||
        !attr_->cmd_set_descriptor_buffer_offsets)
    {
        LogErrorF("[BindlessTextureManager] Descriptor Buffer 扩展函数指针未正确加载");
        return false;
    }

    const auto &props = attr_->physical_device->GetDescriptorBufferProperties();

    // ── 描述符集布局（带 DESCRIPTOR_BUFFER 标志） ───────────────────────
    {
        VkDescriptorSetLayoutBinding bindings[3]{};

        // binding=0 : texture2DArray[]（SAMPLED_IMAGE，非均匀索引）
        bindings[0].binding         = 0;
        bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = kMax;
        bindings[0].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        // binding=1 : sampler[]（SAMPLER，非均匀索引）
        bindings[1].binding         = 1;
        bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = kMaxSampler;
        bindings[1].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        // binding=2 : textureCubeArray[]
        bindings[2].binding         = 2;
        bindings[2].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[2].descriptorCount = kMax;
        bindings[2].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorBindingFlags flags[3] = {
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
        };

        VkDescriptorSetLayoutBindingFlagsCreateInfo flags_ci{};
        flags_ci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
        flags_ci.bindingCount  = 3;
        flags_ci.pBindingFlags = flags;

        VkDescriptorSetLayoutCreateInfo layout_ci{};
        layout_ci.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layout_ci.pNext        = &flags_ci;
        layout_ci.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        layout_ci.bindingCount = 3;
        layout_ci.pBindings    = bindings;

        if (vkCreateDescriptorSetLayout(device_, &layout_ci, nullptr, &layout_) != VK_SUCCESS)
        {
            LogErrorF("[BindlessTextureManager] 创建 Descriptor Buffer 布局失败");
            return false;
        }

        if (Device *owner = Device::FromDevice(device_))
            owner->TrackObject(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, (uint64_t)(uintptr_t)layout_,
                               "BindlessDescriptorLayout");
    }

    // ── 查询布局大小与 Binding 偏移 ────────────────────────────────────
    attr_->get_descriptor_set_layout_size(device_, layout_, &layout_size_);

    const VkDeviceSize alignment = props.descriptorBufferOffsetAlignment;
    if (alignment > 0)
    {
        layout_size_ = (layout_size_ + alignment - 1) & ~(alignment - 1);
    }

    attr_->get_descriptor_set_layout_binding_offset(device_, layout_, 0, &binding_offset_0_);
    attr_->get_descriptor_set_layout_binding_offset(device_, layout_, 1, &binding_offset_1_);
    attr_->get_descriptor_set_layout_binding_offset(device_, layout_, 2, &binding_offset_2_);
    sampled_image_desc_size_ = props.sampledImageDescriptorSize;
    sampler_desc_size_       = props.samplerDescriptorSize;

    // ── 创建描述符缓冲区 ───────────────────────────────────────────────
    VkBufferCreateInfo buf_ci{};
    buf_ci.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_ci.size        = layout_size_;
    buf_ci.usage       = VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT
                       | VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT
                       | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(device_, &buf_ci, nullptr, &desc_buffer_) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] vkCreateBuffer 失败");
        Destroy();
        return false;
    }

    // 泄漏台账：描述符缓冲是本管理器拥有的真实 VkBuffer，必须在创建处登记
    //（c23-descriptors）。此前它完全不在台账里，关闭报告看不见它。
    if (Device *owner = Device::FromDevice(device_))
        owner->TrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)desc_buffer_,
                           "BindlessDescriptorBuffer");

    VkMemoryRequirements mem_reqs{};
    vkGetBufferMemoryRequirements(device_, desc_buffer_, &mem_reqs);

    uint32_t mem_props = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                       | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                       | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    int mem_type = attr_->physical_device->GetMemoryType(mem_reqs.memoryTypeBits, mem_props);
    if (mem_type < 0)
    {
        mem_props = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        mem_type = attr_->physical_device->GetMemoryType(mem_reqs.memoryTypeBits, mem_props);
    }
    if (mem_type < 0)
    {
        LogErrorF("[BindlessTextureManager] 无法为 Descriptor Buffer 找到合适的 host-visible 内存类型");
        Destroy();
        return false;
    }

    VkMemoryAllocateFlagsInfo flags_info{};
    flags_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    flags_info.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo alloc_info{};
    alloc_info.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.pNext           = &flags_info;
    alloc_info.allocationSize  = mem_reqs.size;
    alloc_info.memoryTypeIndex = static_cast<uint32_t>(mem_type);

    if (vkAllocateMemory(device_, &alloc_info, nullptr, &desc_memory_) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] vkAllocateMemory 失败");
        Destroy();
        return false;
    }

    if (Device *owner = Device::FromDevice(device_))
        owner->TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)(uintptr_t)desc_memory_,
                           "BindlessDescriptorMemory");

    if (vkBindBufferMemory(device_, desc_buffer_, desc_memory_, 0) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] vkBindBufferMemory 失败");
        Destroy();
        return false;
    }

    if (vkMapMemory(device_, desc_memory_, 0, layout_size_, 0, reinterpret_cast<void**>(&mapped_ptr_)) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] vkMapMemory 失败");
        Destroy();
        return false;
    }

    memset(mapped_ptr_, 0, static_cast<size_t>(layout_size_));

    VkBufferDeviceAddressInfo addr_info{};
    addr_info.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    addr_info.buffer = desc_buffer_;
    desc_buffer_address_ = vkGetBufferDeviceAddress(device_, &addr_info);

    if (desc_buffer_address_ == 0)
    {
        LogErrorF("[BindlessTextureManager] vkGetBufferDeviceAddress 获取地址失败");
        Destroy();
        return false;
    }

    attr_->use_descriptor_buffer = true;
    use_descriptor_buffer_       = true;

    LogInfoF("[BindlessTextureManager] 初始化 Descriptor Buffer 模式成功 (layout_size={}, offsets=[{}, {}, {}], sampledImageSize={}, samplerSize={}, addr=0x{:x})",
            static_cast<unsigned long long>(layout_size_),
            static_cast<unsigned long long>(binding_offset_0_),
            static_cast<unsigned long long>(binding_offset_1_),
            static_cast<unsigned long long>(binding_offset_2_),
            sampled_image_desc_size_,
            sampler_desc_size_,
            static_cast<unsigned long long>(desc_buffer_address_));
    return true;
}

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
bool BindlessTextureManager::InitDescriptorPool()
{
    // ── 描述符池（UPDATE_AFTER_BIND） ──────────────────────────────────
    VkDescriptorPoolSize pool_sizes[3] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMax },        // binding=0 texture2DArray
        { VK_DESCRIPTOR_TYPE_SAMPLER,       kMaxSampler }, // binding=1 sampler
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMax },        // binding=2 textureCube
    };

    VkDescriptorPoolCreateInfo pool_ci{};
    pool_ci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_ci.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pool_ci.maxSets       = 1;
    pool_ci.poolSizeCount = 3;
    pool_ci.pPoolSizes    = pool_sizes;

    if (vkCreateDescriptorPool(device_, &pool_ci, nullptr, &pool_) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] Failed to create descriptor pool");
        return false;
    }

    // ── 描述符集布局 ──────────────────────────────────────────────────
    VkDescriptorSetLayoutBinding bindings[3]{};

    // binding=0 : texture2DArray[]（SAMPLED_IMAGE，非均匀索引）
    bindings[0].binding         = 0;
    bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[0].descriptorCount = kMax;
    bindings[0].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

    // binding=1 : sampler[]（SAMPLER，非均匀索引）
    bindings[1].binding         = 1;
    bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[1].descriptorCount = kMaxSampler;
    bindings[1].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

    // binding=2 : textureCubeArray[]
    bindings[2].binding         = 2;
    bindings[2].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[2].descriptorCount = kMax;
    bindings[2].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorBindingFlags flags[3] = {
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
    };

    VkDescriptorSetLayoutBindingFlagsCreateInfo flags_ci{};
    flags_ci.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
    flags_ci.bindingCount  = 3;
    flags_ci.pBindingFlags = flags;

    VkDescriptorSetLayoutCreateInfo layout_ci{};
    layout_ci.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layout_ci.pNext        = &flags_ci;
    layout_ci.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    layout_ci.bindingCount = 3;
    layout_ci.pBindings    = bindings;

    if (vkCreateDescriptorSetLayout(device_, &layout_ci, nullptr, &layout_) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] Failed to create descriptor set layout");
        return false;
    }

    if (Device *owner = Device::FromDevice(device_))
        owner->TrackObject(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, (uint64_t)(uintptr_t)layout_,
                           "BindlessDescriptorLayout");

    // ── 描述符集分配 ──────────────────────────────────────────────────
    VkDescriptorSetAllocateInfo alloc_info{};
    alloc_info.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc_info.descriptorPool     = pool_;
    alloc_info.descriptorSetCount = 1;
    alloc_info.pSetLayouts        = &layout_;

    if (vkAllocateDescriptorSets(device_, &alloc_info, &set_) != VK_SUCCESS)
    {
        LogErrorF("[BindlessTextureManager] Failed to allocate descriptor set");
        return false;
    }

    use_descriptor_buffer_ = false;

    LogInfoF("[BindlessTextureManager] 初始化 DescriptorPool 模式成功 (max_tex={}, max_sampler={})", kMax, kMaxSampler);
    return true;
}
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

bool BindlessTextureManager::Init(Device *device)
{
    if (!device)
        return false;
    return Init(device->GetDevice(), device->GetDevAttr());
}

bool BindlessTextureManager::Init(VkDevice device, DeviceRuntimeState *attr)
{
    device_ = device;
    attr_   = attr;

    // 每次 Init 都是一次新的生命周期：撤销上一次 Destroy 留下的关闭准入，
    // 否则「初始化失败 → Destroy → 重试」会让重试后的槽位铸造永远 fail-closed。
    admission_closed_ = false;

    if (!attr_ && device_)
    {
        if (auto *vk_dev = Device::FromDevice(device_))
            attr_ = vk_dev->GetDevAttr();
    }

    if (attr_ && attr_->use_descriptor_buffer && attr_->physical_device && attr_->physical_device->SupportDescriptorBuffer())
    {
        if (InitDescriptorBuffer())
            return true;

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
        LogWarningF("[BindlessTextureManager] 初始化 Descriptor Buffer 模式失败，回退到 DescriptorPool 模式");
        Destroy();
        device_ = device;
        attr_   = attr;
#else
        LogErrorF("[BindlessTextureManager] 初始化 Descriptor Buffer 模式失败");
        return false;
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK
    }

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    return InitDescriptorPool();
#else
    LogErrorF("[BindlessTextureManager] 设备未启用 Descriptor Buffer，无可用回退路径");
    return false;
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK
}

void BindlessTextureManager::Destroy()
{
    if (device_ == VK_NULL_HANDLE)
        return;

    /* c23-descriptors：关闭准入必须早于任何资源拆除。
     *
     * 此后 `IsValid()` 恒假 ⇒ `RegisterTexture`/`AllocateHandle`/`UpdateTextureHandle`
     * 全部 fail-closed，不会有人在描述符缓冲即将被拆掉时铸造出一个立刻失效的 handle。
     * 同时也让重复 `Destroy()` 幂等。 */
    admission_closed_ = true;

    /* 仍在退休表里等完成证明的槽：本次销毁会把它们连同描述符缓冲一起拆掉。
     * 没有完成证明就丢弃是**允许**的（整块缓冲不再被任何命令引用），但必须如实
     * 报出条数，否则关闭报告会把「一次性清掉」伪装成「已收敛」。 */
    const uint32_t retiring = slot_allocator_.GetRetiringCount();

    if (retiring != 0)
        LogWarningF("[BindlessTextureManager] 关闭时 {} 个纹理槽仍在等完成证明，随描述符缓冲一并失效（无完成证明，故不计为已收敛）", retiring);

    Device *owner = Device::FromDevice(device_);

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if (pool_ != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(device_, pool_, nullptr);
        pool_ = VK_NULL_HANDLE;
        set_  = VK_NULL_HANDLE;
    }
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    if (mapped_ptr_)
    {
        vkUnmapMemory(device_, desc_memory_);
        mapped_ptr_ = nullptr;
    }

    for(int i=0;i<retired_desc_buffers_.GetCount();++i)
    {
        const RetiredDescriptorBuffer &r=retired_desc_buffers_[i];
        Device *owner=Device::FromDevice(device_);
        if(r.buffer)
        {
            vkDestroyBuffer(device_,r.buffer,nullptr);
            if(owner) owner->UntrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)r.buffer);
        }
        if(r.memory)
        {
            vkFreeMemory(device_,r.memory,nullptr);
            if(owner) owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)r.memory);
        }
    }
    retired_desc_buffers_.Clear();

    if (desc_buffer_ != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device_, desc_buffer_, nullptr);

        // 泄漏台账对称：创建处登记、销毁处注销（c23-descriptors）。
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)desc_buffer_);

        desc_buffer_ = VK_NULL_HANDLE;
    }

    if (desc_memory_ != VK_NULL_HANDLE)
    {
        vkFreeMemory(device_, desc_memory_, nullptr);

        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)(uintptr_t)desc_memory_);

        desc_memory_ = VK_NULL_HANDLE;
    }

    desc_buffer_address_ = 0;
    layout_size_         = 0;
    binding_offset_0_    = 0;
    binding_offset_1_    = 0;
    binding_offset_2_    = 0;
    sampled_image_desc_size_ = 0;
    sampler_desc_size_       = 0;

    if (layout_ != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorSetLayout(device_, layout_, nullptr);

        // 泄漏台账对称：布局同样由本管理器拥有（c23-descriptors）。
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, (uint64_t)(uintptr_t)layout_);

        layout_ = VK_NULL_HANDLE;
    }

    if (samplers_owned_)
    {
        for (int i = 0; i < samplers_.GetCount(); ++i)
        {
            if (samplers_[i] != VK_NULL_HANDLE)
                vkDestroySampler(device_, samplers_[i], nullptr);
        }
    }
    samplers_.Clear();
    samplers_owned_ = false;

    device_                = VK_NULL_HANDLE;
    attr_                  = nullptr;
    use_descriptor_buffer_ = false;
    tex_cache_.Clear();
    handle_ownership_.Clear();
}

uint32_t BindlessTextureManager::AllocateHandle(Texture *placeholder_tex)
{
    if (!IsValid())
        return 0;

    const uint32_t tex_handle = slot_allocator_.Allocate();
    if(tex_handle==0)
    {
        LogErrorF("[BindlessTextureManager] texture slot pool exhausted (max={})", kMax);
        return 0;
    }
    if (placeholder_tex)
    {
        UpdateTextureHandle(tex_handle, placeholder_tex);
    }
    slot_allocator_.MarkLive(tex_handle);
    return tex_handle;
}

bool BindlessTextureManager::CreateDescriptorBufferStorage(VkBuffer &buffer,VkDeviceMemory &memory,
                                                           uint8_t *&mapped,VkDeviceAddress &address)
{
    buffer=VK_NULL_HANDLE; memory=VK_NULL_HANDLE; mapped=nullptr; address=0;
    if(!device_||!attr_||!attr_->physical_device||!layout_size_)
        return false;
    const auto &props=attr_->physical_device->GetDescriptorBufferProperties();
    VkBufferCreateInfo buf_ci{};
    buf_ci.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_ci.size=layout_size_;
    buf_ci.usage=VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT
               |VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT
               |VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    buf_ci.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    if(vkCreateBuffer(device_,&buf_ci,nullptr,&buffer)!=VK_SUCCESS)
        return false;
    Device *owner=Device::FromDevice(device_);
    if(owner) owner->TrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)buffer,"BindlessDescriptorBuffer");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device_,buffer,&req);
    uint32_t props_mask=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                       |VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    int types=attr_->physical_device->GetMemoryType(req.memoryTypeBits,props_mask);
    if(types<0)
    {
        props_mask=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        types=attr_->physical_device->GetMemoryType(req.memoryTypeBits,props_mask);
    }
    if(types<0) { vkDestroyBuffer(device_,buffer,nullptr); if(owner) owner->UntrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)buffer); buffer=VK_NULL_HANDLE; return false; }
    VkMemoryAllocateFlagsInfo flags{};
    flags.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    flags.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo alloc{};
    alloc.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.pNext=&flags;
    alloc.allocationSize=req.size;
    alloc.memoryTypeIndex=(uint32_t)types;
    if(vkAllocateMemory(device_,&alloc,nullptr,&memory)!=VK_SUCCESS)
    {
        vkDestroyBuffer(device_,buffer,nullptr);
        if(owner) owner->UntrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)buffer);
        buffer=VK_NULL_HANDLE; return false;
    }
    if(owner) owner->TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)memory,"BindlessDescriptorMemory");
    if(vkBindBufferMemory(device_,buffer,memory,0)!=VK_SUCCESS||
       vkMapMemory(device_,memory,0,layout_size_,0,reinterpret_cast<void**>(&mapped))!=VK_SUCCESS)
    {
        if(memory!=VK_NULL_HANDLE) vkFreeMemory(device_,memory,nullptr);
        if(owner) owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)memory);
        vkDestroyBuffer(device_,buffer,nullptr);
        if(owner) owner->UntrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)buffer);
        memory=VK_NULL_HANDLE; buffer=VK_NULL_HANDLE; mapped=nullptr; return false;
    }
    memset(mapped,0,(size_t)layout_size_);
    VkBufferDeviceAddressInfo addr{};
    addr.sType=VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    addr.buffer=buffer;
    address=vkGetBufferDeviceAddress(device_,&addr);
    if(!address)
    {
        vkUnmapMemory(device_,memory);
        vkFreeMemory(device_,memory,nullptr);
        if(owner) owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)memory);
        vkDestroyBuffer(device_,buffer,nullptr);
        if(owner) owner->UntrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)buffer);
        memory=VK_NULL_HANDLE; buffer=VK_NULL_HANDLE; mapped=nullptr; return false;
    }
    (void)props;
    return true;
}

bool BindlessTextureManager::PrepareDescriptorBufferVersion(uint64_t retire_after_serial)
{
    if(!use_descriptor_buffer_)
        return true;
    if(!desc_buffer_||!mapped_ptr_||!layout_size_)
        return false;
    VkBuffer buffer=VK_NULL_HANDLE;
    VkDeviceMemory memory=VK_NULL_HANDLE;
    uint8_t *mapped=nullptr;
    VkDeviceAddress address=0;
    if(!CreateDescriptorBufferStorage(buffer,memory,mapped,address))
        return false;
    memcpy(mapped,mapped_ptr_,(size_t)layout_size_);
    RetiredDescriptorBuffer retired{};
    retired.buffer=desc_buffer_;
    retired.memory=desc_memory_;
    retired.safe_after_serial=retire_after_serial?retire_after_serial:UINT64_MAX;
    retired_desc_buffers_.Add(retired);
    desc_buffer_=buffer;
    desc_memory_=memory;
    mapped_ptr_=mapped;
    desc_buffer_address_=address;
    return true;
}

void BindlessTextureManager::ReclaimRetiredDescriptorBuffers(uint64_t proven_completed_epoch)
{
    if(!proven_completed_epoch)
        return;
    Device *owner=Device::FromDevice(device_);
    for(int i=retired_desc_buffers_.GetCount()-1;i>=0;--i)
    {
        const RetiredDescriptorBuffer &r=retired_desc_buffers_[i];
        if(r.safe_after_serial==UINT64_MAX||proven_completed_epoch<r.safe_after_serial)
            continue;
        if(r.buffer)
        {
            vkDestroyBuffer(device_,r.buffer,nullptr);
            if(owner) owner->UntrackObject(VK_OBJECT_TYPE_BUFFER,(uint64_t)(uintptr_t)r.buffer);
        }
        if(r.memory)
        {
            vkFreeMemory(device_,r.memory,nullptr);
            if(owner) owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)r.memory);
        }
        retired_desc_buffers_.Delete(i,1);
    }
}

bool BindlessTextureManager::RefreshRegisteredTexture(Texture *tex,uint64_t retire_after_serial)
{
    if (!tex || !IsValid())
        return false;
    const uint32_t *cached = tex_cache_.GetValuePointerByKey(tex->GetUniqueID());
    if(!cached)
        return false;
    if(use_descriptor_buffer_&&!PrepareDescriptorBufferVersion(retire_after_serial))
        return false;
    return UpdateTextureHandle(*cached, tex);
}

bool BindlessTextureManager::UpdateTextureHandle(uint32_t tex_handle, Texture *tex)
{
    if (!tex || !IsValid() || tex_handle == 0 || tex_handle > slot_allocator_.GetHighWaterMark())
        return false;

    // 只允许向「在分配或使用中」的槽写描述符：已退休（Retiring）或已回收（Empty）
    // 的句柄不得被上传完成路径静默回写（fail-closed，防向复用中的槽重绑）。
    const BindlessSlotAllocator::State slot_state = slot_allocator_.GetState(tex_handle);
    if (slot_state != BindlessSlotAllocator::State::Reserved
     && slot_state != BindlessSlotAllocator::State::Live)
    {
        return false;
    }

    // Cubemap 纹理写 binding=2(textureCube[])，其余写 binding=0(texture2DArray[])
    const VkImageView cube_view = tex->GetBindlessCubeView();

    // 采样描述符只接受"可采样布局"。纹理跟踪布局可能是 PRESENT_SRC_KHR 或附件布局
    // （渲染刚写过），此时按采样前的目标布局注册为 SHADER_READ_ONLY_OPTIMAL。
    const VkImageLayout tex_layout = tex->GetImageLayout();

    if (tex_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
     && tex_layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
     && tex_layout != VK_IMAGE_LAYOUT_GENERAL)
    {
        LogWarningF("[BindlessTextureManager] 纹理 {:p} 当前布局 {} 不可采样，按 SHADER_READ_ONLY_OPTIMAL 注册",
                   (const void *)tex, static_cast<int>(tex_layout));
    }

    VkDescriptorImageInfo img_info{};
    img_info.imageLayout = (tex_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                         || tex_layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                         || tex_layout == VK_IMAGE_LAYOUT_GENERAL)
                         ? tex_layout
                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    img_info.imageView   = cube_view ? cube_view
                                     : tex->GetBindlessArrayView();

    if (img_info.imageView == VK_NULL_HANDLE)
    {
        LogErrorF("[BindlessTextureManager] Failed to get valid image view for texture {:p}", (const void *)tex);
        return false;
    }

    // 句柄归属唯一化：重注册顶替旧主人时摘掉旧主人的正向映射，
    // 使旧纹理（如占位纹理）销毁时查不到该句柄、无法退休在飞句柄（ABA 根因）。
    const uint64_t displaced = handle_ownership_.SetOwner(tex_handle, tex->GetUniqueID());
    if (displaced != 0)
        tex_cache_.DeleteByKey(displaced);
    tex_cache_.Add(tex->GetUniqueID(), tex_handle);

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if (!use_descriptor_buffer_)
    {
        VkWriteDescriptorSet write{};
        write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet          = set_;
        write.dstBinding      = cube_view ? 2 : 0;
        write.dstArrayElement = tex_handle - 1;   // 0-based array index
        write.descriptorCount = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        write.pImageInfo      = &img_info;

        vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
    }
    else
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK
    {
        VkDescriptorGetInfoEXT get_info{};
        get_info.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
        get_info.type               = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        get_info.data.pSampledImage = &img_info;

        const VkDeviceSize base_offset = cube_view ? binding_offset_2_ : binding_offset_0_;
        const VkDeviceSize item_offset = base_offset + (tex_handle - 1) * sampled_image_desc_size_;

        attr_->get_descriptor(device_, &get_info, sampled_image_desc_size_, mapped_ptr_ + item_offset);
    }

    LogInfoF("[BindlessTextureManager] Update handle={} tex={:p} ({}) view={:p}",
            tex_handle,
            (const void *)tex,
            cube_view ? "cubearray" : "2darray",
            (const void *)img_info.imageView);
    return true;
}

uint32_t BindlessTextureManager::RegisterTexture(Texture *tex)
{
    if (!tex || !IsValid())
        return 0;

    const uint32_t *cached = tex_cache_.GetValuePointerByKey(tex->GetUniqueID());
    if (cached)
        return *cached;

    const uint32_t tex_handle=AllocateHandle(tex);
    if(tex_handle==0)
        return 0;

    return tex_handle;
}

void BindlessTextureManager::NotifyTextureDestroyed(uint64_t unique_id)
{
    const uint32_t *handle = tex_cache_.GetValuePointerByKey(unique_id);
    if (handle && handle_ownership_.IsOwner(*handle, unique_id))
        handle_ownership_.SetOwner(*handle, 0);
    tex_cache_.DeleteByKey(unique_id);
}

void BindlessTextureManager::UnregisterTexture(uint64_t unique_id,uint64_t ready_epoch)
{
    const uint32_t *handle=tex_cache_.GetValuePointerByKey(unique_id);
    if(!handle)
        return;

    const uint32_t tex_handle=*handle;
    tex_cache_.DeleteByKey(unique_id);
    if(tex_handle==0)
        return;

    // 非当前主人 ⇒ 该句柄已被重注册顶替给别的纹理：只清自己的映射，不退休。
    if(!handle_ownership_.IsOwner(tex_handle,unique_id))
        return;

    handle_ownership_.SetOwner(tex_handle,0);
    slot_allocator_.Retire(tex_handle,ready_epoch);
}

void BindlessTextureManager::ReclaimRetiredSlots(uint64_t proven_completed_epoch)
{
    slot_allocator_.Reclaim(proven_completed_epoch);
}

bool BindlessTextureManager::WriteSamplerDescriptor(uint32_t index, VkSampler samp)
{
    if (samp == VK_NULL_HANDLE || index >= kMaxSampler)
        return false;

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if (!use_descriptor_buffer_)
    {
        VkDescriptorImageInfo samp_info{};
        samp_info.sampler = samp;

        VkWriteDescriptorSet write{};
        write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet          = set_;
        write.dstBinding      = 1;
        write.dstArrayElement = index;          // index = 预设索引
        write.descriptorCount = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
        write.pImageInfo      = &samp_info;

        vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
        return true;
    }
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    VkDescriptorGetInfoEXT get_info{};
    get_info.sType          = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    get_info.type           = VK_DESCRIPTOR_TYPE_SAMPLER;
    get_info.data.pSampler  = &samp;

    const VkDeviceSize item_offset = binding_offset_1_ + index * sampler_desc_size_;
    attr_->get_descriptor(device_, &get_info, sampler_desc_size_, mapped_ptr_ + item_offset);

    return true;
}

bool BindlessTextureManager::RegisterSamplerHandles(const VkSampler *handles, uint32_t count)
{
    if (!handles || count == 0)
        return false;
    if (!IsValid())
        return false;
    if (count > kMaxSampler)
    {
        LogErrorF("[BindlessTextureManager] sampler count {} exceeds max {}", count, kMaxSampler);
        return false;
    }

    // 非拥有：句柄由 SamplerManager 创建并持有。这里只登记 + 写描述符，
    // **绝不**销毁旧句柄 —— 在飞帧/描述符可能仍引用它们。
    samplers_.Clear();
    samplers_owned_ = false;

    for (uint32_t i = 0; i < count; ++i)
    {
        if (handles[i] == VK_NULL_HANDLE)
        {
            LogErrorF("[BindlessTextureManager] null sampler handle idx={}", i);
            return false;
        }

        samplers_.Add(handles[i]);

        if (!WriteSamplerDescriptor(i, handles[i]))
            return false;
    }

    LogInfoF("[BindlessTextureManager] Registered {} sampler handles (non-owning)", count);
    return true;
}

void BindlessTextureManager::ClearSamplerHandles()
{
    // 只放弃登记，绝不销毁：句柄归 SamplerManager。关闭序列必须先走这里，
    // 再让模块管理器销毁采样器，否则「先销毁采样器、后拆描述符基础设施」会
    // 违反「描述符仍可能引用该采样器期间不得销毁」的约束。
    if (samplers_owned_)
    {
        LogWarningF("[BindlessTextureManager] ClearSamplerHandles 时仍有自建句柄（{} 个）：调用方应先按 OwnsSamplers() 自行销毁", samplers_.GetCount());
    }

    samplers_.Clear();
    samplers_owned_ = false;
}

bool BindlessTextureManager::RegisterSamplers(const VkSamplerCreateInfo *infos, uint32_t count){
    if (!infos || count == 0)
        return false;
    if (!IsValid())
        return false;
    if (count > kMaxSampler)
    {
        LogErrorF("[BindlessTextureManager] sampler count {} exceeds max {}", count, kMaxSampler);
        return false;
    }

    // 只销毁自己拥有的旧句柄；若上一轮是非拥有登记（句柄归 SamplerManager），
    // 直接丢弃登记值即可，不得越权销毁。
    if (samplers_owned_)
    {
        for (int i = 0; i < samplers_.GetCount(); ++i)
        {
            if (samplers_[i] != VK_NULL_HANDLE)
                vkDestroySampler(device_, samplers_[i], nullptr);
        }
    }
    samplers_.Clear();
    samplers_owned_ = true;

    for (uint32_t i = 0; i < count; ++i)
    {
        VkSampler samp = VK_NULL_HANDLE;
        if (vkCreateSampler(device_, &infos[i], nullptr, &samp) != VK_SUCCESS)
        {
            LogErrorF("[BindlessTextureManager] vkCreateSampler failed idx={}", i);
            return false;
        }
        samplers_.Add(samp);

        if (!WriteSamplerDescriptor(i, samp))
            return false;
    }

    LogInfoF("[BindlessTextureManager] Registered {} samplers (owning)", count);
    return true;
}

void BindlessTextureManager::BindOffsetToCmd(VkCommandBuffer cmd,
                                             VkPipelineLayout pipeline_layout,
                                             uint32_t set_index,
                                             uint32_t buffer_index,
                                             VkPipelineBindPoint bind_point) const
{
    if (!IsValid())
        return;

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if (!use_descriptor_buffer_)
    {
        BindToCmd(cmd, pipeline_layout, set_index, bind_point);
        return;
    }
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    if (!attr_ || !attr_->cmd_set_descriptor_buffer_offsets)
        return;

    const VkDeviceSize buffer_offset = 0;
    attr_->cmd_set_descriptor_buffer_offsets(cmd,
                                            bind_point,
                                            pipeline_layout,
                                            set_index,
                                            1,
                                            &buffer_index,
                                            &buffer_offset);
}

void BindlessTextureManager::BindToCmd(VkCommandBuffer cmd,
                                       VkPipelineLayout pipeline_layout,
                                       uint32_t set_index,
                                       VkPipelineBindPoint bind_point) const
{
    if (!IsValid())
        return;

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if (!use_descriptor_buffer_)
    {
        if (set_ != VK_NULL_HANDLE)
        {
            vkCmdBindDescriptorSets(cmd,
                                    bind_point,
                                    pipeline_layout,
                                    set_index,
                                    1, &set_,
                                    0, nullptr);
        }
        return;
    }
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    if (!attr_ || !attr_->cmd_bind_descriptor_buffers)
        return;

    VkDescriptorBufferBindingInfoEXT binding_info{};
    binding_info.sType   = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;
    binding_info.pNext   = nullptr;
    binding_info.address = desc_buffer_address_;
    binding_info.usage   = VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT
                         | VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;

    attr_->cmd_bind_descriptor_buffers(cmd, 1, &binding_info);

    BindOffsetToCmd(cmd, pipeline_layout, set_index, 0, bind_point);
}

}//namespace hgl::vulkan
