#include<hgl/render/vulkan/VKSwapchain.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKFramebuffer.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
SwapchainImage::~SwapchainImage()
{
    /* color/depth 的物理销毁归 `TextureOwner`（`TextureManager`），已由 `~Swapchain`
     * 在其之前完成。这里若仍非空，说明所有者拒绝受理（纹理不在册）——那是缺陷，
     * 不是可以在这里补一刀的情形：直接 `delete` 会跳过身份释放与 bindless 注销，
     * 于是「纹理消失、槽位仍在」的悬空身份会一路带进关闭报告。 */
    if(color||depth)
        MLogErrorF(Vulkan,"[WSI] 交换链包装纹理未被所有者销毁（color={:p} depth={:p}）——身份将残留",
                  (void *)color,(void *)depth);

    SAFE_CLEAR(fbo);

    // cmd_buf is shared with RenderTargetData, but SwapchainImage owns it
    // RenderTargetData::cmd_buf should be set to nullptr before SwapchainImage destruction
    SAFE_CLEAR(cmd_buf);
}

Swapchain::~Swapchain()
{
    // color/depth 包装纹理由 `texture_owner`（`TextureManager`）创建并登记身份，
    // 必须经所有者销毁；在两处 `delete` 会跳过身份释放，留下悬空槽位与开环
    // bindless 登记。无所有者（离线工具）⇒ 退回 `~SwapchainImage` 的直接析构。
    if(sc_image&&texture_owner)
    {
        for(uint32_t i=0;i<image_count;++i)
        {
            SwapchainImage &img=sc_image[i];

            // 不归所有者 ⇒ 保持指针，交给 `~SwapchainImage` 如实报错。
            if(img.color&&texture_owner->DestroyOwnedTexture(img.color))
                img.color=nullptr;

            if(img.depth&&texture_owner->DestroyOwnedTexture(img.depth))
                img.depth=nullptr;
        }
    }

    // Delete SwapchainImage array
    // Note: SwapchainImage destructor does NOT delete cmd_buf (owned by queue)
    delete[] sc_image;
    sc_image = nullptr;

    if(swap_chain)
    {
        Device *owner = Device::FromDevice(device);
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_SWAPCHAIN_KHR, (uint64_t)(uintptr_t)swap_chain);

        vkDestroySwapchainKHR(device,swap_chain,VK_NULL_HANDLE);
        swap_chain=VK_NULL_HANDLE;
    }

    image_count=0;
}
}//namespace hgl::render::vulkan
