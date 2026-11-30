#pragma once

#include<hgl/type/ValueArray.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/SyncPlan.h>

namespace hgl::graph { class DeviceBuffer; }

namespace hgl::ecs
{
    struct FramePassResourceState
    {
        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2 access = VK_ACCESS_2_NONE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    struct FramePassTextureHandle
    {
        uint32_t index = 0xFFFFFFFFu;
        bool IsValid() const { return index != 0xFFFFFFFFu; }
    };

    struct FramePassBufferGroupHandle
    {
        uint32_t index = 0xFFFFFFFFu;
        bool IsValid() const { return index != 0xFFFFFFFFu; }
    };

    class FramePassScheduler
    {
    public:
        using PassSetupFn = bool (*)(FramePassScheduler &, void *);
        using ComputeRecordFn = bool (*)(graph::RenderCmdBuffer *, void *);
        using GraphicsRecordFn = bool (*)(graph::RenderCmdBuffer *, void *);

    private:
        enum class PassType : uint8_t
        {
            Compute,
            Graphics
        };

        struct TextureRecord
        {
            graph::Texture2D *texture = nullptr;
            FramePassResourceState state;
        };

        struct BufferGroupRecord
        {
            uint32_t key = 0;
        };

        struct BufferStateRecord
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            FramePassResourceState state;
        };

        struct TextureUse
        {
            uint32_t texture_index = 0;
            FramePassResourceState state;
            graph::SyncImageSubresource range;   ///< 声明的精确范围（S3 起；legacy 为整资源）
            graph::SyncAccessIntent intent = graph::SyncAccessIntent::Read;
            bool discard = false;
        };

        struct BufferUse
        {
            uint32_t group_index = 0;
            VkBuffer buffer = VK_NULL_HANDLE;
            VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2 access = VK_ACCESS_2_NONE;
            uint64_t offset = 0;
            uint64_t size = 0;                   ///< 0 = 到 buffer 末尾（整资源）
            graph::SyncAccessIntent intent = graph::SyncAccessIntent::Read;
        };

        struct ScheduledPass
        {
            const char *name = nullptr;
            PassType type = PassType::Compute;
            graph::IRenderTarget *render_target = nullptr;
            graph::RenderPassOptions render_options;
            PassSetupFn setup = nullptr;
            ComputeRecordFn compute_record = nullptr;
            GraphicsRecordFn graphics_record = nullptr;
            void *user_data = nullptr;
            uint32_t texture_use_begin = 0;
            uint32_t texture_use_count = 0;
            uint32_t buffer_use_begin = 0;
            uint32_t buffer_use_count = 0;
        };

        ValueArray<TextureRecord> textures;
        ValueArray<BufferGroupRecord> buffer_groups;
        ValueArray<BufferStateRecord> buffer_states;
        ValueArray<ScheduledPass> passes;
        ValueArray<TextureUse> texture_uses;
        ValueArray<BufferUse> buffer_uses;

        bool collecting_setup = false;
        uint32_t active_texture_use_begin = 0;
        uint32_t active_buffer_use_begin = 0;

        FramePassResourceState InitialTextureState(VkImageLayout layout) const;
        graph::SyncImageSubresource DefaultImageRange(uint32_t texture_index) const;
        int FindBufferState(VkBuffer buffer) const;
        bool AddPass(ScheduledPass &pass);
        bool ExecutePass(graph::RenderCmdBuffer *cmd,
                         const ScheduledPass &pass,
                         uint32_t pass_index,
                         bool finalize_target);
        bool ApplyPassResources(graph::RenderCmdBuffer *cmd, const ScheduledPass &pass);

    public:
        FramePassScheduler() = default;

        void ResetFrame();
        void ClearTrackedResources();

        FramePassTextureHandle TrackTexture(graph::Texture2D *texture);
        FramePassTextureHandle TrackTexture(graph::Texture2D *texture,
                                            VkImageLayout initial_layout);
        FramePassBufferGroupHandle TrackBufferGroup(uint32_t group_key);

        bool UseTexture(FramePassTextureHandle texture,
                        VkPipelineStageFlags2 stage,
                        VkAccessFlags2 access,
                        VkImageLayout layout);
        /// S3：带精确范围的声明。range 里 aspect/mip/layer 必须属于该纹理。
        bool UseTexture(FramePassTextureHandle texture,
                        VkPipelineStageFlags2 stage,
                        VkAccessFlags2 access,
                        VkImageLayout layout,
                        const graph::SyncImageSubresource &range,
                        bool discard = false);

        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            VkBuffer buffer,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);
        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            VkBuffer buffer,
                            uint64_t offset,
                            uint64_t size,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);
        /// size 由 DeviceBuffer::GetBufferSize() 归一化；offset + size 超界直接失败。
        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            graph::DeviceBuffer *buffer,
                            uint64_t offset,
                            uint64_t size,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);

        bool AddComputePass(const char *name,
                            PassSetupFn setup,
                            ComputeRecordFn record,
                            void *user_data = nullptr);
        bool AddGraphicsPass(const char *name,
                             graph::IRenderTarget *render_target,
                             const graph::RenderPassOptions &options,
                             PassSetupFn setup,
                             GraphicsRecordFn record,
                             void *user_data = nullptr);

        bool Execute(graph::RenderCmdBuffer *cmd);

        static bool BuildTextureBarrier(VkImage image,
                                        const FramePassResourceState &before,
                                        const FramePassResourceState &after,
                                        const VkImageSubresourceRange &range,
                                        VkImageMemoryBarrier2 &barrier);
        static bool BuildBufferBarrier(VkBuffer buffer,
                                       const FramePassResourceState &before,
                                       VkPipelineStageFlags2 dst_stage,
                                       VkAccessFlags2 dst_access,
                                       VkBufferMemoryBarrier2 &barrier);
    };
}
