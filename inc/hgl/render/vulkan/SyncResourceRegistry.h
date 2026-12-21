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

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/ResourceIdentity.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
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

        /**
         * 统一资源身份（`hgl::ResourceRef`）。
         *
         * `id/generation/device_generation` 仍是**同步规划自己的**语义（trace 关联、
         * 设备代际失效），不是资源身份：它们来自注册表实例内计数器，跨实例必撞。
         * 身份必须在 `BindIdentityDomain()` 之后、按 `SyncResourceTag` 域构造；
         * 未绑定身份域时保持空身份，上层据此 fail-closed，不得退回 `id`。
         */
        ResourceIdentity   identity;

        /**
         * 本资源**在用途账本里的本体身份**（生产者给出，例如 `BufferOwner` 的
         * `BufferObjectTag` 句柄）。只有生产者能给出时才有值；仅拿到原生
         * `VkBuffer` 的声明保持空身份。
         *
         * 与上面的 `identity`（同步规划自己的域内身份）并存但语义不同：
         * 规划身份用于 barrier/trace，本体身份用于把同一资源在不同子系统里认成
         * 同一个东西。**不得**用规划身份冒充本体身份，也不得反过来。
         */
        ResourceIdentity   authority_identity;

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

        /// 本注册表实例的身份域（`ResourceKind::SyncResource`）。0 = 未绑定 ⇒ 无身份。
        uint64_t            identity_domain    = 0;

        uint32_t AllocateSlot();

        /// 由槽位索引+代际构造统一身份；未绑定域或参数无效 ⇒ 空身份。
        ResourceIdentity MakeIdentity(const uint32_t index,const uint32_t generation) const noexcept
        {
            if(identity_domain==0||generation==0)
                return ResourceIdentity();

            typename ResourceHandle<SyncResourceTag>::SlotRef slot;
            slot.index      = index;
            slot.generation = generation;

            const ResourceHandle<SyncResourceTag> handle =
                ResourceHandle<SyncResourceTag>::Make(identity_domain,slot);

            return handle.IsValid() ? ResourceIdentity::Of(handle) : ResourceIdentity();
        }

    public:
        SyncResourceRegistry() = default;

        /**
         * 不复制：复制会得到「同一批身份、两套槽位与两套代际」的第二权威，
         * 且两个实例各自 `ReleaseIdentityDomain()` 会互相关掉对方的域。
         */
        SyncResourceRegistry(const SyncResourceRegistry &)=delete;
        SyncResourceRegistry &operator=(const SyncResourceRegistry &)=delete;

        /**
         * 绑定本实例的身份域（一次性，由拥有者分配，例如
         * `ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)`）。
         *
         * 只有绑定之后登记的资源才带统一身份；重复绑定不同域直接拒绝。
         */
        bool BindIdentityDomain(const uint64_t domain) noexcept
        {
            if(domain==0)
                return false;

            if(identity_domain!=0)
                return identity_domain==domain;

            identity_domain=domain;
            return true;
        }

        uint64_t GetIdentityDomain() const noexcept { return identity_domain; }

        /**
         * 释放本实例的身份域（幂等）。
         *
         * 本类是**纯 CPU 规划表**，不向活目录登记解析后端；因此关闭只需让域名录
         * 条目进入 Closed（可被回收），并把本实例恢复成「未绑定」。之后旧身份
         * 不再被本表铸造，重新绑定会拿到**新域**（id 永不复用），旧身份不会复活。
         *
         * 调用时机：所有者销毁登记表之前（例如调度器析构）。不调用会让域名录
         * 随每次创建/销毁稳定增长，最终耗尽 4096 条目录项。
         */
        void ReleaseIdentityDomain() noexcept
        {
            if(identity_domain==0)
                return;

            ResourceDomainRegistry &domains=GetResourceDomainRegistry();

            domains.BeginClose(identity_domain);
            domains.MarkClosed(identity_domain);
            identity_domain=0;
        }

        /// 设备重建：所有既有 handle 立即失效，id 继续单调。
        void SetDeviceGeneration(uint64_t generation);
        uint64_t GetDeviceGeneration() const { return device_generation; }

        SyncResourceHandle RegisterImage(uint64_t native,
                                         VkFormat format,
                                         VkImageAspectFlags full_aspect,
                                         uint32_t mip_count,
                                         uint32_t layer_count);

        /**
         * 登记一条 buffer。
         *
         * `authority_identity`：生产者能给出的本体身份（用途账本口径）。为空表示
         * 「只有原生句柄，身份未知」——调用方据此 fail-closed，不得拿规划身份顶替。
         */
        SyncResourceHandle RegisterBuffer(uint64_t native,uint64_t byte_size,
                                          const ResourceIdentity &authority_identity=ResourceIdentity());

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
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
