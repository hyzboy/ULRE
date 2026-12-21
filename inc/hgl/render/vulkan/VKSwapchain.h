#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{

class TextureOwner;

struct SwapchainImage
{
    Texture2D *                    color            =nullptr;
    Texture2D *                    depth            =nullptr;

    Framebuffer *                  fbo              =nullptr;

    RenderCmdBuffer *              cmd_buf          =nullptr;

public:

    ~SwapchainImage();
};//struct SwapchainImage

struct Swapchain
{
public:

    VkDevice                        device          =VK_NULL_HANDLE;

    VkExtent2D                      extent;
    VkSurfaceTransformFlagBitsKHR   transform;

    VkSwapchainKHR                  swap_chain      =VK_NULL_HANDLE;
    VkSurfaceFormatKHR              surface_format {};
    VkFormat                        depth_format    =VK_FORMAT_UNDEFINED;

    uint32_t                        image_count     =0;

    SwapchainImage *                sc_image        =nullptr;

    /**
     * @brief `sc_image[].color/depth` 的创建者（**非拥有**）。
     *
     * 这两个包装纹理由 `TextureManager::CreateTexture2D` 创建并登记了身份，
     * 因此只能由所有者按退休规则销毁。为空 ⇒ 离线工具自建交换链，退回
     * `Texture2D` 直接析构的旧行为。
     */
    TextureOwner *                  texture_owner   =nullptr;

public:

    virtual ~Swapchain();
};//struct Swapchain
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
