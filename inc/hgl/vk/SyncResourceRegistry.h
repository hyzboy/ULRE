#pragma once

/**
 * 同步规划用的资源身份登记（S2，纯 CPU，无设备依赖）。
 *
 * 目标：把"资源是谁"从"原生句柄是多少"里分离出来。
 * Vulkan 的 VkImage / VkBuffer 句柄会被驱动复用，因此**不能**作为身份；
 * 每个登记返回 (id, generation, device_generation) 三元组：
 *  - id                进程内单调递增，回收后**不复用**；
 *  - generation        同一槽位重新分配时 +1，销毁时也 +1；
 *  - device_generation 设备重建后整体失效。
 *
 * 本类不持有任何 GPU 对象，只保存描述。所有查询在销毁后返回失败。
 */

#include<hgl/vk/VK.h>
#include<hgl/vk/VKSyncTrace.h>
#include<hgl/type/ValueArray.h>

namespace hgl::graph
{
    struct SyncResourceHandle
    {
        uint32_t index             = 0xFFFFFFFFu;
        uint32_t generation        = 0;
        uint64_t device_generation = 0;

        bool IsValid() const { return index != 0xFFFFFFFFu; }

        bool operator==(const SyncResourceHandle &other) const
        {
            return index == other.index
                && generation == other.generation
                && device_generation == other.device_generation;
        }

        bool operator!=(const SyncResourceHandle &other) const { return !(*this == other); }
    };

    struct SyncResourceDesc
    {
        uint64_t           id                = 0;
        uint32_t           generation        = 0;
        uint64_t           device_generation = 0;
        SyncResourceKind   kind              = SyncResourceKind::Image;
        uint64_t           native            = 0;    ///< VkImage/VkBuffer 数值，仅供展示

        // image
        VkFormat           format            = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags full_aspect       = 0;
        uint32_t           mip_count         = 1;
        uint32_t           layer_count       = 1;

        // buffer
        uint64_t           byte_size         = 0;

        bool               alive             = false;
    };

    class SyncResourceRegistry
    {
        struct Slot
        {
            SyncResourceDesc desc;
            uint32_t generation_counter = 0;
        };

        ValueArray<Slot>    slots;
        ValueArray<uint32_t> free_indices;
        uint64_t            next_id            = 0;
        uint64_t            device_generation  = 0;

        uint32_t AllocateSlot();

    public:
        SyncResourceRegistry() = default;

        /// 设备重建：所有既有 handle 立即失效，id 继续单调。
        void SetDeviceGeneration(uint64_t generation);
        uint64_t GetDeviceGeneration() const { return device_generation; }

        SyncResourceHandle RegisterImage(uint64_t native,
                                         VkFormat format,
                                         VkImageAspectFlags full_aspect,
                                         uint32_t mip_count,
                                         uint32_t layer_count);

        SyncResourceHandle RegisterBuffer(uint64_t native,uint64_t byte_size);

        /// 失效该次分配；后续 IsValid/Get 都返回失败。重复销毁返回 false。
        bool Destroy(SyncResourceHandle handle);

        bool IsValid(SyncResourceHandle handle) const;

        /// 仅在 IsValid 为真时返回非空；指针内容可能被后续登记改写。
        const SyncResourceDesc *Get(SyncResourceHandle handle) const;

        /**
         * 原生句柄反查（仅供同步 trace 的身份关联使用，R7）。
         *
         * 线性扫描：只在采集开启、录制 barrier 时调用，且句柄本身可能被驱动复用，
         * 因此命中仅代表"当前登记着的这个句柄"，审计端仍需结合代际判断，查不到保持
         * IdentityUnknown。不作为一般用途 API 使用。
         */
        const SyncResourceDesc *FindByNative(uint64_t native, SyncResourceKind kind) const;

        /// 设备重建 / 全部失效；id 继续单调。
        void Reset();

        uint32_t LiveCount() const;

        uint32_t Capacity() const { return static_cast<uint32_t>(slots.GetCount()); }
    };
}//namespace hgl::graph
