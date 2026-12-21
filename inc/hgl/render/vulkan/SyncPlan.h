#pragma once

/**
 * 纯 CPU 同步规划器（S2）。
 *
 * 输入：资源登记 + 有序的访问声明 + 每个资源的已知初始状态。
 * 输出：保守但可解释的 barrier 计划，以及明确的失败状态。
 *
 * 本类**不**提交任何 Vulkan 命令、不访问设备、不推断 shader 访问；
 * 没有声明依据的内容一律失败（拒绝接管），而不是给默认值。
 *
 * 关键规则（对应迁移计划 §3.2）：
 *  - RAR 不发 barrier，但读者 stage/access 必须累积到"被写消费"为止；
 *  - 写者要等**所有**尚需约束的读者（WAR 的 src 是并集）；
 *  - 同一个写者的可见性不会自动覆盖后续不同 stage 的读者，每个读者各取所需；
 *  - 只处理真正重叠的范围（image: aspect+mip+layer；buffer: 字节区间）。
 */

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/render/vulkan/SyncResourceRegistry.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    constexpr uint32_t kMaxSyncPlanUses            = 4096;
    constexpr uint32_t kMaxSyncPlanBarriers        = 8192;
    constexpr uint32_t kMaxRangeSegmentsPerResource = 64;

    enum class SyncAccessIntent : uint8_t
    {
        Read = 0,
        Write,
        ReadWrite,
    };

    struct SyncImageSubresource
    {
        VkImageAspectFlags aspect      = VK_IMAGE_ASPECT_COLOR_BIT;
        uint32_t           base_mip    = 0;
        uint32_t           level_count = 1;
        uint32_t           base_layer  = 0;
        uint32_t           layer_count = 1;
    };

    struct SyncResourceUse
    {
        SyncResourceHandle resource;

        uint32_t           pass_index = 0;
        uint32_t           order      = 0;

        SyncAccessIntent   intent     = SyncAccessIntent::Read;
        VkPipelineStageFlags2 stage   = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2        access  = VK_ACCESS_2_NONE;
        VkImageLayout         layout  = VK_IMAGE_LAYOUT_UNDEFINED;

        SyncImageSubresource  image_range;

        uint64_t              buffer_offset = 0;
        uint64_t              buffer_size   = 0;   ///< 0 表示到 buffer 末尾

        /// 允许丢弃旧内容：此时 GAP / layout=UNDEFINED 才合法。
        bool                  discard       = false;

        SyncBarrierOrigin     origin        = SyncBarrierOrigin::Automatic;
    };

    enum SyncPlanReason : uint32_t
    {
        kSyncPlanReasonNone         = 0,
        kSyncPlanReasonRAW          = 1u << 0,
        kSyncPlanReasonWAR          = 1u << 1,
        kSyncPlanReasonWAW          = 1u << 2,
        kSyncPlanReasonLayout       = 1u << 3,
        kSyncPlanReasonExternal     = 1u << 4,
        kSyncPlanReasonConservative = 1u << 5,
    };

    struct SyncPlanBarrier
    {
        uint32_t            producer_use = 0xFFFFFFFFu;
        uint32_t            consumer_use = 0xFFFFFFFFu;
        uint32_t            reason       = kSyncPlanReasonNone;
        SyncResourceHandle  resource;
        bool                is_image     = false;

        VkImageSubresourceRange  range{};      ///< image：精确分段后的范围
        VkImageMemoryBarrier2    image{};
        VkBufferMemoryBarrier2   buffer{};
    };

    enum class SyncPlanStatus : uint8_t
    {
        Ok = 0,
        UnknownInitialState,
        StaleHandle,
        InvalidRange,
        InvalidStage,
        InvisibleLayoutTransition,
        IncompatibleLayoutInPass,
        RangeFragmented,
        TooManyBarriers,
        UnsupportedAccess,
    };

    struct SyncPlanFailure
    {
        uint32_t       use_index = 0xFFFFFFFFu;
        SyncPlanStatus status    = SyncPlanStatus::Ok;
        uint32_t       detail    = 0;
    };

    class SyncPlanBuilder
    {
        struct InitialState
        {
            bool                  provided = false;
            VkImageLayout         layout   = VK_IMAGE_LAYOUT_UNDEFINED;
            VkPipelineStageFlags2 stage    = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2        access   = VK_ACCESS_2_NONE;
        };

        struct Segment
        {
            // image
            VkImageAspectFlags   aspect      = 0;
            uint32_t             base_mip    = 0;
            uint32_t             level_count = 0;
            uint32_t             base_layer  = 0;
            uint32_t             layer_count = 0;

            // buffer
            uint64_t             offset      = 0;
            uint64_t             size        = 0;

            VkImageLayout        layout      = VK_IMAGE_LAYOUT_UNDEFINED;
            VkPipelineStageFlags2 writer_stage  = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2        writer_access = VK_ACCESS_2_NONE;
            uint32_t              writer_use    = 0xFFFFFFFFu;
            VkPipelineStageFlags2 reader_stage  = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2        reader_access = VK_ACCESS_2_NONE;

            uint32_t              last_pass     = 0xFFFFFFFFu;
        };

        struct ResourceState
        {
            SyncResourceHandle    handle;
            InitialState          initial;
            uint32_t              seg_begin = 0;
            uint32_t              seg_count = 0;
            bool                  external  = false;
            bool                  disabled  = false;
        };

        const SyncResourceRegistry *registry = nullptr;

        ValueArray<SyncResourceUse>    uses;
        ValueArray<ResourceState>      states;
        ValueArray<Segment>            segments;      ///< 扁平段表，按 [seg_begin, +seg_count) 切片
        ValueArray<SyncPlanBarrier>    barriers;
        ValueArray<SyncPlanFailure>    failures;

        ResourceState &EnsureState(const SyncResourceHandle handle);
        void ReplaceSegments(ResourceState &state,const ValueArray<Segment> &list);
        uint32_t LiveSegmentCount() const;
        void CompactSegments();

        SyncPlanStatus ValidateUse(uint32_t use_index,
                                   const SyncResourceUse &use,
                                   const SyncResourceDesc &desc,
                                   uint32_t &detail) const;

        SyncPlanStatus ApplyUse(uint32_t use_index,
                                const SyncResourceUse &use,
                                const SyncResourceDesc &desc);

        SyncPlanStatus ApplyImageUse(uint32_t use_index,
                                     const SyncResourceUse &use,
                                     const SyncResourceDesc &desc,
                                     ResourceState &state);

        SyncPlanStatus ApplyBufferUse(uint32_t use_index,
                                      const SyncResourceUse &use,
                                      const SyncResourceDesc &desc,
                                      ResourceState &state);

        void EmitImageBarrier(uint32_t use_index,
                              const SyncResourceUse &use,
                              const SyncResourceDesc &desc,
                              Segment &segment,
                              uint32_t reason);

        void EmitBufferBarrier(uint32_t use_index,
                               const SyncResourceUse &use,
                               const SyncResourceDesc &desc,
                               Segment &segment,
                               uint32_t reason);

        void DropBarriersFor(const SyncResourceHandle handle);

    public:
        SyncPlanBuilder() = default;

        void SetRegistry(const SyncResourceRegistry *resource_registry) { registry = resource_registry; }

        bool SetInitialImageState(SyncResourceHandle handle,
                                  VkImageLayout layout,
                                  VkPipelineStageFlags2 stage,
                                  VkAccessFlags2 access);

        bool SetInitialBufferState(SyncResourceHandle handle,
                                   VkPipelineStageFlags2 stage,
                                   VkAccessFlags2 access);

        /// 明确声明"该资源由外部管理 / 状态未知"：任何 use 都会失败而不是自动接管。
        bool MarkExternal(SyncResourceHandle handle);

        bool AddUse(const SyncResourceUse &use);

        /// 幂等：每次都从初始状态重算。
        SyncPlanStatus Build();

        uint32_t GetUseCount() const { return static_cast<uint32_t>(uses.GetCount()); }
        const ValueArray<SyncPlanBarrier> &GetBarriers() const { return barriers; }
        const ValueArray<SyncPlanFailure> &GetFailures() const { return failures; }

        uint32_t GetSegmentCount(SyncResourceHandle handle) const;

        void Reset();
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
