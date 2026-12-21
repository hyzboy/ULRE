#pragma once

#include<hgl/common/RenderOptions.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/render/vulkan/VkFwd.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene
{
    class GraphicsContext;
    class BufferManager;
}

namespace hgl::ecs
{
    class FramePassScheduler;

    struct ClusterLodPush
    {
        uint64_t world = 0;
        uint64_t global = 0;
        uint64_t scratch = 0;
        uint64_t work_items = 0;
        uint64_t draw_commands = 0;
        uint64_t indirect = 0;
        uint64_t batch_info = 0;
        uint64_t l2w_indices = 0;
        uint32_t camera_row = 0;
        uint32_t batch_count = 0;
        uint32_t command_base = 0;
        uint32_t instance_offset = 0;
        float pixel_threshold = 1.0f;
        uint32_t reserved = 0;
    };
    static_assert(sizeof(ClusterLodPush) == 88);

    struct ClusterLodStats
    {
        uint32_t dispatch_x = 0, dispatch_y = 0, dispatch_z = 0;
        uint32_t allocated_words = 0;
        uint32_t overflow = 0, invalid = 0, closure_flips = 0;
        uint32_t selected_clusters = 0, selected_triangles = 0;
        uint32_t leaf_clusters = 0, leaf_triangles = 0;
        uint32_t item_capacity = 0, data_capacity = 0;
        uint32_t reserved[3]{};
    };
    static_assert(sizeof(ClusterLodStats) == 64);

    // Per world, phase and frame slot. Shared geometry remains in the global pools.
    class ClusterLodSelection
    {
    public:
        static constexpr uint32_t kHeaderWords = 16;
        static constexpr uint32_t kItemCapacity = ULRE_MAX_VISIBLE_ENTITIES;
        static constexpr uint32_t kDataWords = 1024u * 1024u;
        static constexpr VkDeviceSize kSlotBytes =
            VkDeviceSize(kHeaderWords + 2u * kItemCapacity + kDataWords) * sizeof(uint32_t);
        static constexpr uint32_t kSlots = 2u;

        bool Init(scene::GraphicsContext *graphics);
        bool Shutdown();
        bool Prepare(::hgl::render::vulkan::CommandBuffer *cmd, uint32_t frame_slot, bool late);
        bool Record(::hgl::render::vulkan::CommandBuffer *cmd, const ClusterLodPush &push);
        bool Declare(FramePassScheduler &scheduler, uint32_t frame_slot, bool late);
        /// 用真实队列提交结果收敛录制期标记：Submitted 提交已录制槽；NotSubmitted 撤销；
        /// Failed/Unknown 冻结，不猜成功也不回滚。
        void CommitSubmission(::hgl::render::vulkan::SyncSubmitStatus status);
        bool IsFrozen() const { return frozen_; }
        uint64_t Address(uint32_t frame_slot, bool late) const;
        bool ReadStats(uint32_t frame_slot, bool late, ClusterLodStats &stats) const;
        bool ReadSelection(uint32_t frame_slot, bool late, ValueArray<uint32_t> &words) const;
        float PixelThreshold() const { return pixel_threshold_; }

    private:
        scene::GraphicsContext *graphics_ = nullptr;
        scene::BufferManager *buffers_ = nullptr;
        ::hgl::render::vulkan::Buffer *scratch_[2]{};
        ::hgl::render::vulkan::Buffer *stats_[2]{};
        BufferHandle scratch_handle_[2], stats_handle_[2];
        uint64_t address_[2]{};
        bool recorded_[2][1]{};
        bool recorded_pending_[2][1]{};
        bool unknown_[2][1]{};
        bool frozen_ = false;
        ::hgl::render::vulkan::ComputePipeline *select_ = nullptr, *finalize_ = nullptr;
        PipelineHandle select_handle_, finalize_handle_;
        float pixel_threshold_ = 1.0f;
    };
}
