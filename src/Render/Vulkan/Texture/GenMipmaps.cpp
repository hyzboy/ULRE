#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Texture/GenMipmaps.h>

namespace hgl::render::vulkan{
void GenerateMipmaps(TextureCmdBuffer *texture_cmd_buf,
                     VkImage image,
                     VkImageAspectFlags aspect_mask,
                     VkExtent3D extent,
                     const uint32_t mipLevels,
                     const uint32_t base_array_layer,
                     const uint32_t layer_count)
{
    ImageSubresourceRange subresourceRange(aspect_mask,1,layer_count);
    subresourceRange.baseArrayLayer = base_array_layer;

    VkImageBlit blit;

    blit.srcOffsets[0] = {0, 0, 0};
    blit.srcSubresource.aspectMask = aspect_mask;
    blit.srcSubresource.baseArrayLayer = base_array_layer;
    blit.srcSubresource.layerCount = layer_count;

    blit.dstOffsets[0] = {0, 0, 0};
    blit.dstSubresource=blit.srcSubresource;

    int32_t width   =extent.width;
    int32_t height  =extent.height;

    for (uint32_t i = 1; i < mipLevels; i++)
    {
        subresourceRange.baseMipLevel = i - 1;

        blit.srcOffsets[1] = {width,height,1};
        blit.srcSubresource.mipLevel = i - 1;

        if(width >1)width >>=1;
        if(height>1)height>>=1;

        blit.dstOffsets[1] = {width,height,1};
        blit.dstSubresource.mipLevel = i;

        texture_cmd_buf->ImageMemoryBarrier2(image,
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_PIPELINE_STAGE_2_BLIT_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            subresourceRange);

        texture_cmd_buf->BlitImage(
            image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1, &blit,
            VK_FILTER_LINEAR);

        texture_cmd_buf->ImageMemoryBarrier2(image,
            VK_PIPELINE_STAGE_2_BLIT_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_ACCESS_2_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            subresourceRange);
    }

    subresourceRange.baseMipLevel = mipLevels - 1;

    texture_cmd_buf->ImageMemoryBarrier2(image,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_ACCESS_2_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        subresourceRange);
}

void GenerateMipmaps(TextureCmdBuffer *texture_cmd_buf,
                     VkImage image,
                     VkImageAspectFlags aspect_mask,
                     VkExtent3D extent,
                     const uint32_t mipLevels,
                     const uint32 layer_count)
{
    GenerateMipmaps(texture_cmd_buf, image, aspect_mask, extent, mipLevels, 0, layer_count);
}
}//namespace hgl::render::vulkan
