#pragma once
#include<hgl/render/vulkan/VKBindlessSlotAllocator.h>
#include<hgl/render/vulkan/VKBindlessHandleOwnership.h>

#include <vulkan/vulkan.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class Texture;
    class Sampler;
    class Device;
    struct DeviceRuntimeState;

    /**
     * 全局 Bindless 纹理管理器（对应 Descriptor Set 1）。
     *
     * 纹理与 sampler 彻底分离：
     *   binding=0 : texture2DArray[]（SAMPLED_IMAGE，非均匀索引）
     *   binding=1 : sampler[]        （SAMPLER，统一预设，按索引引用）
     *   binding=2 : textureCubeArray[]（SAMPLED_IMAGE，Cubemap 纹理统一注册为
     *              单张=6 层的 CUBE_ARRAY companion view；与 binding=0 共享
     *              1-based handle 空间，按纹理类型分流）
     *
     * 基于 VK_EXT_descriptor_buffer：通过 Host-visible GPU 内存
     * 直接由 CPU 写入描述符，零 Pool 开销与驱动验证消耗。
     *
     * RegisterTexture 返回纯 tex_handle（1-based，0=无效）；
     * RegisterSamplers 按 ShaderLibrary/contract/sampler.toml 的顺序一次性创建全部 sampler，
     * GLSL 侧以编译期 "#define <name>Sampler <idx>u" 引用，SSBO 只存纯 tex_handle。
     */
    class BindlessTextureManager
    {
        OBJECT_LOGGER

    public:
        // 一次最多支持的纹理数量（可按需调大，受 maxDescriptorSetSampledImages 约束）
        static constexpr uint32_t kMax = 8192;

        // 采样器池上限（可按需调大，受 maxDescriptorSetSamplers 约束）
        static constexpr uint32_t kMaxSampler = 64;

    private:
        VkDevice       device_ = VK_NULL_HANDLE;
        DeviceRuntimeState *attr_   = nullptr;
        bool           use_descriptor_buffer_ = false;

        // ── Descriptor Pool 资源（传统回退路径） ──
#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
        VkDescriptorPool pool_ = VK_NULL_HANDLE;
        VkDescriptorSet  set_  = VK_NULL_HANDLE;
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

        // ── Descriptor Buffer 资源 ──
        VkBuffer        desc_buffer_             = VK_NULL_HANDLE;
        VkDeviceMemory  desc_memory_             = VK_NULL_HANDLE;
        VkDeviceAddress desc_buffer_address_     = 0;
        uint8_t *       mapped_ptr_              = nullptr;
        VkDeviceSize    layout_size_             = 0;
        VkDeviceSize    binding_offset_0_        = 0; // texture2DArray[]
        VkDeviceSize    binding_offset_1_        = 0; // sampler[]
        VkDeviceSize    binding_offset_2_        = 0; // textureCubeArray[]
        size_t          sampled_image_desc_size_ = 0;
        size_t          sampler_desc_size_       = 0;

        // 描述符集布局
        VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;

        // 1-based 纹理 handle 池；0=无效
        uint32_t next_handle_ = 1;

        // 纹理 → tex_handle（1-based）去重映射
        hgl::UnorderedMap<uint64_t, uint32_t> tex_cache_;

        BindlessSlotAllocator slot_allocator_{kMax};        // 句柄归属唯一化（rh5-material-runtime）：重注册顶替旧主人后，旧主人销毁
        // 不得再退休这个在飞句柄（防占位纹理销毁引发 ABA 采错图）。
        BindlessHandleOwnership handle_ownership_{kMax};

        // 统一注册机制：samplers_[i] = 预设 i 的 VkSampler 句柄。
        // `samplers_owned_` 决定本管理器是否负责销毁它们（见 RegisterSamplers /
        // RegisterSamplerHandles）：生产路径由 SamplerManager 拥有。
        hgl::ValueArray<VkSampler> samplers_;
        bool                       samplers_owned_ = false;

        /**
         * 关闭准入（c23-descriptors）。
         *
         * `Destroy()` 置位后，`RegisterTexture` / `AllocateHandle` / `UpdateTextureHandle`
         * 一律失败：销毁过程中的「新槽位铸造」只会得到一个指向即将拆掉的描述符缓冲的
         * handle，让调用方在关闭期拿到一个立刻失效的身份。这是 fail-closed 的显式契约，
         * 而不是依赖 `device_` 何时被清空这种隐式时序。
         */
        bool admission_closed_ = false;

        struct RetiredDescriptorBuffer
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            uint64_t safe_after_serial = UINT64_MAX;
        };
        ValueArray<RetiredDescriptorBuffer> retired_desc_buffers_;

    private:
        bool CreateDescriptorBufferStorage(VkBuffer &buffer,VkDeviceMemory &memory,uint8_t *&mapped,VkDeviceAddress &address);
        bool PrepareDescriptorBufferVersion(uint64_t retire_after_serial);
        bool InitDescriptorBuffer();
        /// 写 binding=1 的第 index 个 sampler 描述符（不触碰句柄所有权）。
        bool WriteSamplerDescriptor(uint32_t index, VkSampler samp);
#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
        bool InitDescriptorPool();
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    public:
        BindlessTextureManager() = default;
        ~BindlessTextureManager() { Destroy(); }

        /**
         * 创建描述符布局与缓冲区。
         * 基于 VK_EXT_descriptor_buffer。
         */
        bool Init(Device *device);
        bool Init(VkDevice device, DeviceRuntimeState *attr = nullptr);

        /** 释放所有 Vulkan 资源 */
        void Destroy();

        /**
         * 关闭准入（幂等）：此后不再铸造新槽位/新身份。
         *
         * 由 `Destroy()` 在拆任何资源之前调用；也可在上层关闭序列里提前调用，
         * 让「停生产者」早于「拆描述符基础设施」。
         */
        void CloseAdmission() { admission_closed_ = true; }
        bool IsAdmissionClosed() const { return admission_closed_; }

        /**
         * 关闭期诊断：仍在退休表里等完成证明的槽数。
         *
         * `Destroy()` 会整体拆除描述符缓冲，这些槽随之失效；但「有多少槽是在
         * 没有完成证明的情况下被一次性清掉的」必须可观测，否则关闭报告会把
         * 「静默丢弃」伪装成「已收敛」。
         */
        uint32_t GetRetiringSlotCount() const { return slot_allocator_.GetRetiringCount(); }

        bool IsValid() const
        {
            if (admission_closed_)
                return false;
#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
            if (!use_descriptor_buffer_)
                return set_ != VK_NULL_HANDLE;
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK
            return desc_buffer_ != VK_NULL_HANDLE && mapped_ptr_ != nullptr;
        }

        bool IsDescriptorBufferMode() const { return use_descriptor_buffer_; }

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
        VkDescriptorSet GetDescriptorSet() const { return set_; }
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

        VkDescriptorSetLayout GetLayout() const { return layout_; }

        VkBuffer GetDescriptorBuffer() const { return desc_buffer_; }
        VkDeviceAddress GetDescriptorBufferAddress() const { return desc_buffer_address_; }

        // ── 统一 Sampler 注册 ─────────────────────────────────────────────
        //
        // RegisterTexture 只写 binding=0 返回纯 tex_handle；RegisterSamplers 按
        // 预设数组顺序一次性创建并写入 binding=1；GLSL 侧以编译期
        // "#define <name>Sampler <idx>u" 引用，SSBO 只存纯 tex_handle。

        /**
         * 注册一张纹理，返回纯 tex_handle（1-based，0=无效）。
         */
        uint32_t RegisterTexture(Texture *tex);

        /**
         * 摘掉 unique_id → tex_handle 映射，并把句柄送入退休表。
         *
         * @param ready_epoch 最早可回收的「已成功提交」计数（R3-G，见 TextureRetireClock.h）。
         *        由调用方经 `TextureRetireEpochFromSubmit(Queue::GetSubmitCount())`
         *        推出；默认 `UINT64_MAX` = 无凭据 ⇒ 永久 pin。**不是帧号。**
         */
        void UnregisterTexture(uint64_t unique_id,uint64_t ready_epoch=UINT64_MAX);

        /**
         * 按「已证明完成」水位有界回收退休槽。
         *
         * @param proven_completed_epoch 同一 `Queue` 的 `GetProvenCompletedSerial()`；
         *        0 = 没有水位 ⇒ 一个都不收。无凭据的记录本函数永不放行，
         *        由 `Destroy()` 在关闭序列整体清理。
         */
        void ReclaimRetiredSlots(uint64_t proven_completed_epoch);

        /**
         * 预分配一个 1-based 纹理 handle（可选关联一个占位纹理写入描述符）。
         * @param placeholder_tex 占位纹理（可为 nullptr）
         * @return 1-based handle
         */
        uint32_t AllocateHandle(Texture *placeholder_tex = nullptr);

        /**
         * 动态更新指定 handle 槽位的描述符内容（原子写入 Host-visible Descriptor Buffer）。
         * 用于异步纹理就绪后无缝替换占位符。
         * @param tex_handle 目标 handle
         * @param tex 目标纹理
         * @return 是否更新成功
         */
        bool UpdateTextureHandle(uint32_t tex_handle, Texture *tex);

        bool RefreshRegisteredTexture(Texture *tex,uint64_t retire_after_serial=UINT64_MAX);
        void ReclaimRetiredDescriptorBuffers(uint64_t proven_completed_epoch);

        /**
         * 按纹理本体（`unique_id`）取它**当前占用**的 bindless 句柄（c24d）。
         *
         * 材质纹理引用行只保存 bindless 句柄（`descriptor_index`），退休侧要回答
         * 「这张纹理还有没有被某一行引用」就必须先拿到它的句柄；正向表
         * `tex_cache_` 正是唯一权威。
         *
         * @return 0 = 该纹理没有句柄（未注册），或已被别的纹理顶替（不再是主人）。
         *         句柄复用（`ReclaimRetiredSlots`）后本表已摘除旧主人，故不会串号。
         */
        uint32_t GetTextureHandle(uint64_t unique_id) const
        {
            const uint32_t *found = tex_cache_.GetValuePointer(unique_id);
            return found ? *found : 0u;
        }

        void NotifyTextureDestroyed(uint64_t unique_id);

        /**
         * 按预设顺序创建并注册所有 sampler（写 binding=1，index=数组顺序）。
         * 若之前已注册过 sampler，会先销毁旧句柄再重建。
         * 需在描述符集绑定前调用（binding=1 无 UPDATE_AFTER_BIND）。
         *
         * @note 本入口**拥有**这些 `VkSampler`（销毁时负责 `vkDestroySampler`）。
         *       生产路径请改用 `RegisterSamplerHandles`，由 `SamplerManager` 持有。
         */
        bool RegisterSamplers(const VkSamplerCreateInfo *infos, uint32_t count);

        /**
         * 只登记**已存在**的 sampler 句柄（非拥有）：仅写 binding=1 的描述符。
         *
         * 采样器由 `SamplerManager` 创建并持有 ⇒ 重建/重注册时**不会**销毁旧句柄，
         * 在飞帧或描述符里引用它们的窗口自然消失；销毁由持有者在设备静默后进行。
         */
        bool RegisterSamplerHandles(const VkSampler *handles, uint32_t count);

        /// 已注册的 sampler 数量。
        uint32_t GetSamplerCount() const { return static_cast<uint32_t>(samplers_.GetCount()); }

        /**
         * 放弃对已登记 sampler 句柄的引用（不销毁任何 `VkSampler`）。
         *
         * 用途：关闭序列中**先**摘掉描述符侧的引用，**再**让持有的
         * `SamplerManager` 销毁句柄。反过来的顺序（先销毁采样器、后拆描述符基础设施）
         * 会违反「描述符可能仍引用该采样器期间不得销毁」的约束。
         *
         * @note 只清登记值与拥有权标记；自行创建的句柄若仍由本管理器拥有，
         *       调用方必须在此之前先按 `OwnsSamplers()` 决定是否自行销毁。
         */
        void ClearSamplerHandles();

        /// 本管理器是否拥有已登记的 sampler 句柄（true 才负责销毁）。
        bool OwnsSamplers() const { return samplers_owned_; }

        /**
         * 仅设置描述符缓冲区偏移（在描述符缓冲区已统一通过 vkCmdBindDescriptorBuffersEXT 绑定后使用）。
         * @param cmd            目标命令缓冲
         * @param pipeline_layout 当前管线布局
         * @param set_index      绑定到第几个 descriptor set（通常 = 1）
         * @param buffer_index   对应 vkCmdBindDescriptorBuffersEXT 中该缓冲区所在的 binding index
         * @param bind_point     绑定点：图形管线用 GRAPHICS（默认），ComputeCmdBuffer 用 COMPUTE
         */
        void BindOffsetToCmd(VkCommandBuffer cmd,
                             VkPipelineLayout pipeline_layout,
                             uint32_t set_index,
                             uint32_t buffer_index = 0,
                             VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS) const;

        /**
         * 绑定到命令缓冲区（独立绑定描述符缓冲区并设置偏移）。
         * @param cmd            目标命令缓冲
         * @param pipeline_layout 当前管线布局
         * @param set_index      绑定到第几个 descriptor set（通常 = 1）
         * @param bind_point     绑定点：图形管线用 GRAPHICS（默认），ComputeCmdBuffer 用 COMPUTE
         */
        void BindToCmd(VkCommandBuffer cmd, VkPipelineLayout pipeline_layout, uint32_t set_index,
                       VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS) const;
    };

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
