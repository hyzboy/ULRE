#include<hgl/render/vulkan/SyncResourceRegistry.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    uint32_t SyncResourceRegistry::AllocateSlot()
    {
        if(free_indices.GetCount() > 0)
        {
            const uint32_t index = free_indices[free_indices.GetCount()-1];
            free_indices.Resize(free_indices.GetCount()-1);
            return index;
        }

        Slot slot;
        return static_cast<uint32_t>(slots.Add(slot));
    }

    void SyncResourceRegistry::SetDeviceGeneration(const uint64_t generation)
    {
        if(generation == device_generation)
            return;

        // 只提升代际：旧 handle 由 device_generation 比较失效，不回收槽位。
        device_generation = generation;
    }

    SyncResourceHandle SyncResourceRegistry::RegisterImage(const uint64_t native,
                                                           const VkFormat format,
                                                           const VkImageAspectFlags full_aspect,
                                                           const uint32_t mip_count,
                                                           const uint32_t layer_count)
    {
        if(mip_count == 0 || layer_count == 0)
            return {};

        const uint32_t index = AllocateSlot();
        Slot &slot = slots[index];

        SyncResourceDesc desc;
        desc.id                = ++next_id;
        desc.generation        = ++slot.generation_counter;
        desc.device_generation = device_generation;
        desc.kind              = SyncResourceKind::Image;
        desc.native            = native;
        desc.format            = format;
        desc.full_aspect       = full_aspect;
        desc.mip_count         = mip_count;
        desc.layer_count       = layer_count;
        desc.identity          = MakeIdentity(index,desc.generation);
        desc.alive             = true;
        slot.desc = desc;

        SyncResourceHandle handle;
        handle.index             = index;
        handle.generation        = desc.generation;
        handle.device_generation = desc.device_generation;
        return handle;
    }

    SyncResourceHandle SyncResourceRegistry::RegisterBuffer(const uint64_t native,
                                                            const uint64_t byte_size,
                                                            const ResourceIdentity &authority_identity)
    {
        const uint32_t index = AllocateSlot();
        Slot &slot = slots[index];

        SyncResourceDesc desc;
        desc.id                = ++next_id;
        desc.generation        = ++slot.generation_counter;
        desc.device_generation = device_generation;
        desc.kind              = SyncResourceKind::Buffer;
        desc.native            = native;
        desc.byte_size         = byte_size;
        desc.identity          = MakeIdentity(index,desc.generation);
        // 本体身份只接受生产者给出的、结构可用的值；其余一律留空（未知），
        // 不用同步规划身份顶替 —— 两者是不同权威。
        desc.authority_identity = IsUsableResourceIdentity(authority_identity)
                                ? authority_identity
                                : ResourceIdentity();
        desc.alive             = true;
        slot.desc = desc;

        SyncResourceHandle handle;
        handle.index             = index;
        handle.generation        = desc.generation;
        handle.device_generation = desc.device_generation;
        return handle;
    }

    bool SyncResourceRegistry::Destroy(const SyncResourceHandle handle)
    {
        if(!IsValid(handle))
            return false;

        Slot &slot = slots[handle.index];
        slot.desc.alive = false;

        // 立即让旧 handle 失效；下次分配 generation 必然更大。
        ++slot.generation_counter;
        ++slot.desc.generation;

        free_indices.Add(handle.index);
        return true;
    }

    bool SyncResourceRegistry::IsValid(const SyncResourceHandle handle) const
    {
        if(!handle.IsValid() || handle.index >= static_cast<uint32_t>(slots.GetCount()))
            return false;

        if(handle.device_generation != device_generation)
            return false;

        const SyncResourceDesc &desc = slots[handle.index].desc;

        return desc.alive
            && desc.generation == handle.generation
            && desc.device_generation == handle.device_generation;
    }

    const SyncResourceDesc *SyncResourceRegistry::Get(const SyncResourceHandle handle) const
    {
        if(!IsValid(handle))
            return nullptr;

        return &slots[handle.index].desc;
    }

    const SyncResourceDesc *SyncResourceRegistry::FindByNative(const uint64_t native,
                                                               const SyncResourceKind kind) const
    {
        if(native == 0)
            return nullptr;

        for(int i=0;i<slots.GetCount();++i)
        {
            const SyncResourceDesc &desc = slots[i].desc;
            if(desc.alive && desc.native == native && desc.kind == kind)
                return &desc;
        }

        return nullptr;
    }

    void SyncResourceRegistry::Reset()
    {
        free_indices.Clear();

        for(int i=0;i<slots.GetCount();++i)
        {
            slots[i].desc.alive = false;
            ++slots[i].generation_counter;
            ++slots[i].desc.generation;

            free_indices.Add(static_cast<uint32_t>(i));
        }
    }

    uint32_t SyncResourceRegistry::LiveCount() const
    {
        uint32_t count = 0;

        for(int i=0;i<slots.GetCount();++i)
            if(slots[i].desc.alive)
                ++count;

        return count;
    }
}//namespace hgl::render::vulkan
