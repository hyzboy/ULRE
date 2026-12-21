#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/buffer/StagedBuffer.h>   // complete type for ~StagedBuffer via IGPUBuffer*
#include<hgl/render/vulkan/buffer/ReBarBuffer.h>    // complete type for ~ReBarBuffer via IGPUBuffer*
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Device.h>              // Device::FromDevice / UntrackObject
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

BufferOwner::~BufferOwner()
{
    // 身份先于载荷退场：此后任何残留句柄都必须解析失败，而不是读到已释放槽位。
    ReleaseBufferObjectIdentity(this);

    // 令牌先于任何成员销毁而失效：此后所有视图/长期缓存的存活复核立刻判死，
    // 关掉「载荷已在析构、令牌仍被认成可用」的窗口（弱引用锁不住 ⇒ 门自然拒绝）。
    liveness_ = nullptr;

    if(staged_source)
    {
        // 先摘掉回指通知：staged source 的析构不得回调正在销毁的所有者。
        staged_source->SetContentWrittenHook(nullptr, nullptr);

        // StagedBuffer or ReBarBuffer owns device_buffer and device_memory — it cleans them up.
        // 析构已受保护：经内部访问器销毁（本对象是它的唯一所有者）。
        BufferLifecycleAccess::Destroy(staged_source);
        staged_source = nullptr;
        // buf.memory and buf.buffer are aliases into staged_source — already freed.
    }
    else
    {
        // 与 StagedBuffer / ReBarBuffer 同一口径：销毁前先注销对象台账，
        // 否则纯 device-local 缓冲（无 staged_source，如 GPUDeviceLocal 的索引缓冲）
        // 会在设备析构时留下一条陈旧的 BUFFER 记录，被报成假泄漏。
        Device *owner = Device::FromDevice(device);
        if (owner && buf.buffer)
            owner->UntrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)buf.buffer);

        if(buf.memory) delete buf.memory;
        if(buf.buffer) vkDestroyBuffer(device, buf.buffer, nullptr);
    }
}

}//namespace hgl::render::vulkan
