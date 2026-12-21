#pragma once

#include<hgl/render/vulkan/VK.h>

namespace hgl::render::vulkan
{
    /**
     * 生成 mip 链（逐层 blit），完成后把各级转换到 SHADER_READ_ONLY。
     *
     * A 阶段从 SceneGraph 的局部声明收拢到这里：实现位于 src/Render/Vulkan/Texture/GenMipmaps.cpp。
     */
    void GenerateMipmaps(TextureCmdBuffer *texture_cmd_buf,
                         VkImage image,
                         VkImageAspectFlags aspect_mask,
                         VkExtent3D extent,
                         const uint32_t mip_levels,
                         const uint32_t base_array_layer,
                         const uint32_t layer_count);

    /// 便捷重载：base_array_layer = 0。
    void GenerateMipmaps(TextureCmdBuffer *texture_cmd_buf,
                         VkImage image,
                         VkImageAspectFlags aspect_mask,
                         VkExtent3D extent,
                         const uint32_t mip_levels,
                         const uint32_t layer_count);
}

#include<hgl/render/vulkan/VkFwd.h>
