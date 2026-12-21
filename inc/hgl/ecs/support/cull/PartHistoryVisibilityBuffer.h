#pragma once

#include <hgl/render/vulkan/VK.h>
#include <hgl/render/vulkan/VKSyncTrace.h>
#include <hgl/core/ResourceHandle.h>
#include <cstddef>
#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class BufferManager;
}


namespace hgl::ecs
{
    struct alignas(16) PartHistoryVisibilityHeader
    {
        uint32_t entity_capacity = 0;
        uint32_t part_row_capacity = 0;
        uint32_t fast_words_offset = 0;
        uint32_t overflow_words_offset = 0;
        uint32_t generation_offset = 0;
        uint32_t total_bytes = 0;
        uint32_t overflow_words_per_entity = 0;
        uint32_t part_epoch_offset = 0;   ///< 模板注册代际（epoch）区起点（rh5-cull-history）
    };

    static_assert(sizeof(PartHistoryVisibilityHeader) == 32u);
    static_assert(offsetof(PartHistoryVisibilityHeader,entity_capacity) == 0u);
    static_assert(offsetof(PartHistoryVisibilityHeader,part_row_capacity) == 4u);
    static_assert(offsetof(PartHistoryVisibilityHeader,fast_words_offset) == 8u);
    static_assert(offsetof(PartHistoryVisibilityHeader,overflow_words_offset) == 12u);
    static_assert(offsetof(PartHistoryVisibilityHeader,generation_offset) == 16u);
    static_assert(offsetof(PartHistoryVisibilityHeader,total_bytes) == 20u);
    static_assert(offsetof(PartHistoryVisibilityHeader,overflow_words_per_entity) == 24u);
    static_assert(offsetof(PartHistoryVisibilityHeader,part_epoch_offset) == 28u);

    struct PartHistoryVisibilityLayout
    {
        static constexpr uint32_t kHeaderBytes = sizeof(PartHistoryVisibilityHeader);
        static constexpr uint32_t kFastPartCount = 64u;
        static constexpr uint32_t kFastWordsPerEntity = 2u;

        uint32_t entity_capacity = 0;
        uint32_t part_row_capacity = 0;
        uint32_t fast_word_count = 0;
        uint32_t overflow_words_per_entity = 0;
        uint32_t overflow_word_count = 0;
        uint32_t fast_words_offset = 0;
        uint32_t overflow_words_offset = 0;
        uint32_t generation_offset = 0;
        uint32_t part_epoch_offset = 0;
        uint32_t total_bytes = 0;

        static bool Calculate(uint32_t entity_capacity,
                              uint32_t part_row_capacity,
                              PartHistoryVisibilityLayout &out);
    };

    struct PartHistoryFrameState
    {
        uint32_t read_index = 0;
        bool valid = false;

        uint32_t GetWriteIndex() const { return read_index ^ 1u; }
        bool Commit(bool submission_succeeded, bool write_contents_produced);
        void Invalidate();
    };

    class PartHistoryVisibilityBuffer
    {
    public:
        bool Initialize(::hgl::render::vulkan::Device *device,
                        scene::BufferManager *buffer_manager,
                        uint32_t entity_capacity,
                        uint32_t part_row_capacity);
        /// Returns false and preserves failed buffer identities so teardown can be retried.
        bool Shutdown();

        bool RecordClearWriteBuffer(::hgl::render::vulkan::RenderCmdBuffer *cmd);
        bool MarkWriteContentsProduced();
        bool CommitFrame(bool submission_succeeded);
        /// 三态提交：Submitted 提交相位；NotSubmitted 撤销本录制；Failed/Unknown 冻结不猜。
        bool CommitFrameStatus(::hgl::render::vulkan::SyncSubmitStatus status);
        bool IsFrozen() const { return frozen_; }
        void Invalidate();

        bool IsInitialized() const { return initialized_; }
        bool IsHistoryValid() const { return frame_state_.valid; }
        uint32_t GetReadIndex() const { return frame_state_.read_index; }
        uint32_t GetWriteIndex() const { return frame_state_.GetWriteIndex(); }
        uint64_t GetReadAddress() const { return addresses_[GetReadIndex()]; }
        uint64_t GetWriteAddress() const { return addresses_[GetWriteIndex()]; }
        const PartHistoryVisibilityLayout &GetLayout() const { return layout_; }
        const PartHistoryFrameState &GetFrameState() const { return frame_state_; }
        /// S3：当前写入缓冲（只读访问，供同步声明使用；不参与清写）。
        ::hgl::render::vulkan::Buffer *GetWriteBuffer() const
        {
            return initialized_ ? buffers_[GetWriteIndex()] : nullptr;
        }

        static constexpr bool IsFastPartIndex(uint32_t part_index)
        {
            return part_index < PartHistoryVisibilityLayout::kFastPartCount;
        }

        static constexpr uint32_t FastWordIndex(uint32_t entity_slot,
                                                uint32_t part_index)
        {
            return entity_slot * PartHistoryVisibilityLayout::kFastWordsPerEntity
                 + part_index / 32u;
        }

        static constexpr uint32_t FastBitMask(uint32_t part_index)
        {
            return 1u << (part_index & 31u);
        }

        static constexpr uint32_t OverflowWordIndex(uint32_t entity_slot,
                                                    uint32_t part_row,
                                                    uint32_t overflow_words_per_entity)
        {
            return entity_slot * overflow_words_per_entity + part_row / 32u;
        }

        static constexpr uint32_t OverflowBitMask(uint32_t part_row)
        {
            return 1u << (part_row & 31u);
        }

        static constexpr bool GenerationMatches(uint32_t recorded,
                                                uint32_t current)
        {
            return current != 0u && recorded == current;
        }

        /// 模板注册代际（epoch）锚定：严格相等（rh5-cull-history）。
        /// 双侧同为 0（legacy 路径 / 无模板代际上下文）自然放行；
        /// 其余任何不等（含行号被新一次注册复用）⇒ 历史失配，保守不可见继承。
        static constexpr bool PartEpochMatches(uint32_t recorded,
                                               uint32_t current)
        {
            return recorded == current;
        }

    private:
        ::hgl::render::vulkan::Device *device_ = nullptr;
        scene::BufferManager *buffer_manager_ = nullptr;
        ::hgl::render::vulkan::Buffer *buffers_[2] = {};
        BufferHandle handles_[2];
        uint64_t addresses_[2] = {};
        PartHistoryVisibilityLayout layout_;
        PartHistoryFrameState frame_state_;
        bool initialized_ = false;
        bool write_buffer_cleared_ = false;
        bool write_contents_produced_ = false;
        bool frozen_ = false;
    };
}
