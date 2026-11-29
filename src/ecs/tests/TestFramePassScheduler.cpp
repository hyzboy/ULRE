#include<hgl/ecs/support/render/FramePassScheduler.h>
#include<hgl/log/Log.h>

namespace
{
    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestFramePassScheduler] %s",message);
        return false;
    }

    hgl::ecs::FramePassResourceState State(const VkPipelineStageFlags2 stage,
                                           const VkAccessFlags2 access,
                                           const VkImageLayout layout)
    {
        hgl::ecs::FramePassResourceState state;
        state.stage = stage;
        state.access = access;
        state.layout = layout;
        return state;
    }
}

int main()
{
    using hgl::ecs::FramePassResourceState;
    using hgl::ecs::FramePassScheduler;

    const VkImageSubresourceRange depth_range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1};
    const VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VkImageMemoryBarrier2 image_barrier{};

    const FramePassResourceState early_depth_write =
        State(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
             |VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    const FramePassResourceState early_depth_sample =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);

    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,early_depth_write,early_depth_sample,depth_range,image_barrier),
              "EarlyDepth write to HZBearly sampled-read must produce a layout barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && image_barrier.srcStageMask==early_depth_write.stage
            && image_barrier.dstStageMask==early_depth_sample.stage,
               "EarlyDepth to HZBearly barrier fields were not preserved"))
        return 1;

    const FramePassResourceState late_depth_access =
        State(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
             |VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
             |VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,early_depth_sample,late_depth_access,depth_range,image_barrier),
              "HZBearly sampled-read to LateDepth read/write must emit the WAR barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
               "HZBearly to LateDepth layout transition is incorrect"))
        return 2;

    const FramePassResourceState hzb_write =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
              VK_IMAGE_LAYOUT_GENERAL);
    const FramePassResourceState hzb_sample =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)2,hzb_write,hzb_sample,color_range,image_barrier),
              "HZB storage-write to sampled-read must produce a layout barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_GENERAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               "HZB storage-to-sampled layout transition is incorrect"))
        return 3;

    const FramePassResourceState sampled_read_again =
        State(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if(!Check(!FramePassScheduler::BuildTextureBarrier(
                   (VkImage)(uintptr_t)2,hzb_sample,sampled_read_again,color_range,image_barrier),
              "Read-after-read in an unchanged image layout must not emit a barrier"))
        return 4;

    VkBufferMemoryBarrier2 buffer_barrier{};
    const FramePassResourceState cull_storage_write =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED);
    if(!Check(FramePassScheduler::BuildBufferBarrier(
                  (VkBuffer)(uintptr_t)3,cull_storage_write,
                  VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                  VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,buffer_barrier),
              "Cull storage-write to indirect-command read must produce a RAW barrier")
     || !Check(buffer_barrier.srcAccessMask==VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
            && buffer_barrier.dstAccessMask==VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
               "Cull-to-indirect buffer barrier access masks are incorrect"))
        return 5;

    const FramePassResourceState buffer_read =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED);
    if(!Check(FramePassScheduler::BuildBufferBarrier(
                  (VkBuffer)(uintptr_t)4,buffer_read,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,buffer_barrier),
              "Buffer read-to-write must produce a WAR barrier"))
        return 6;

    if(!Check(FramePassScheduler::BuildBufferBarrier(
                  (VkBuffer)(uintptr_t)5,cull_storage_write,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,buffer_barrier),
              "Buffer write-to-write must produce a WAW barrier")
     || !Check(!FramePassScheduler::BuildBufferBarrier(
                    (VkBuffer)(uintptr_t)5,buffer_read,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT,buffer_barrier),
                "Buffer read-after-read must not emit a barrier"))
        return 7;

    GLogInfo("[TestFramePassScheduler] Texture layout and RAW/WAR/WAW barrier contracts passed");
    return 0;
}
