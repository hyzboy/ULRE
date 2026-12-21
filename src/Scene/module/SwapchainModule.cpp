#include<hgl/log/LogModules.h>
#include<vulkan/vulkan.h>
#include<hgl/scene/module/SwapchainModule.h>
#include<hgl/scene/render/RenderTargetObserver.h>
#include<hgl/scene/module/RenderPassManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>   // R3-D: RunRawQueueOp（未追踪队列操作统一入口）
#include<hgl/render/vulkan/VKSwapchain.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKRenderAttachmentInfo.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKTextureCreateInfo.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKSemaphore.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKFence.h>
#include<hgl/render/vulkan/Surface.h>
#include<hgl/Macro.h>
#include<hgl/type/String.h>
#include<hgl/debug/DebugChannel.h>



namespace hgl::scene{

namespace
{
    VkSwapchainKHR CreateVulkanSwapChain(const ::hgl::render::vulkan::DeviceRuntimeState *dev_attr, const VkExtent2D &extent, VkSwapchainKHR old_swapchain = VK_NULL_HANDLE)
    {
        uint32_t image_count;

        const auto &surface_caps=dev_attr->surface->GetCapabilities();

        image_count=surface_caps.minImageCount;
        if(image_count<3)
            image_count=3;

        // maxImageCount == 0 means "no maximum" per Vulkan.
        if(surface_caps.maxImageCount>0 && image_count>surface_caps.maxImageCount)
            image_count=surface_caps.maxImageCount;

        VkExtent2D actual_extent;
        if(surface_caps.currentExtent.width != 0xFFFFFFFF && surface_caps.currentExtent.height != 0xFFFFFFFF
           && surface_caps.currentExtent.width > 0 && surface_caps.currentExtent.height > 0)
        {
            actual_extent = surface_caps.currentExtent;
        }
        else
        {
            actual_extent = extent;
        }

        if(actual_extent.width < surface_caps.minImageExtent.width)
            actual_extent.width = surface_caps.minImageExtent.width;
        if(actual_extent.width > surface_caps.maxImageExtent.width)
            actual_extent.width = surface_caps.maxImageExtent.width;
        if(actual_extent.height < surface_caps.minImageExtent.height)
            actual_extent.height = surface_caps.minImageExtent.height;
        if(actual_extent.height > surface_caps.maxImageExtent.height)
            actual_extent.height = surface_caps.maxImageExtent.height;

        VkSwapchainCreateInfoKHR swapchain_ci{};
        swapchain_ci.sType=VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        swapchain_ci.pNext=nullptr;
        swapchain_ci.flags=0;
        swapchain_ci.surface=dev_attr->surface->GetSurface();
        swapchain_ci.minImageCount=image_count;
        swapchain_ci.imageFormat=dev_attr->surface_format.format;
        swapchain_ci.imageColorSpace=dev_attr->surface_format.colorSpace;
        swapchain_ci.imageExtent=actual_extent;
        swapchain_ci.imageArrayLayers=1;
        swapchain_ci.imageUsage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        swapchain_ci.queueFamilyIndexCount=0;
        swapchain_ci.pQueueFamilyIndices=nullptr;
        swapchain_ci.preTransform=dev_attr->surface->GetPreTransform();
        swapchain_ci.compositeAlpha=dev_attr->surface->GetCompositeAlpha();
        swapchain_ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;
        swapchain_ci.clipped=VK_TRUE;
        swapchain_ci.oldSwapchain=old_swapchain;

        if(surface_caps.supportedUsageFlags&VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
            swapchain_ci.imageUsage|=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        if(surface_caps.supportedUsageFlags&VK_IMAGE_USAGE_TRANSFER_DST_BIT)
            swapchain_ci.imageUsage|=VK_IMAGE_USAGE_TRANSFER_DST_BIT;

        swapchain_ci.imageSharingMode=VkSharingMode(::hgl::render::vulkan::SharingMode::Exclusive);

        VkSwapchainKHR swap_chain;
        VkResult result=vkCreateSwapchainKHR(dev_attr->device,&swapchain_ci,nullptr,&swap_chain);

        if(result!=VK_SUCCESS && old_swapchain!=VK_NULL_HANDLE)
        {
            MLogWarningF(SceneModule,"vkCreateSwapchainKHR with oldSwapchain failed (result={}), retrying with VK_NULL_HANDLE", (int)result);
            swapchain_ci.oldSwapchain=VK_NULL_HANDLE;
            result=vkCreateSwapchainKHR(dev_attr->device,&swapchain_ci,nullptr,&swap_chain);
        }

        if(result!=VK_SUCCESS)
        {
            MLogErrorF(SceneModule,"vkCreateSwapchainKHR failed, result={}",(int)result);
            return(VK_NULL_HANDLE);
        }

    #ifdef _DEBUG
        if(dev_attr->debug_utils)
            dev_attr->debug_utils->SetSwapchainKHR(swap_chain,"SwapChain");
    #endif//_DEBUG

        return(swap_chain);
    }
}//namespace

bool SwapchainModule::CreateSwapchainFBO(::hgl::render::vulkan::Swapchain *swapchain)
{

    VkResult sc_result=vkGetSwapchainImagesKHR(swapchain->device,swapchain->swap_chain,&(swapchain->image_count),nullptr);
    if(sc_result!=VK_SUCCESS)
    {
        LogErrorF("vkGetSwapchainImagesKHR(count) failed, result={}",(int)sc_result);
        return(false);
    }

    AutoDeleteArray<VkImage> sc_images(swapchain->image_count);

    sc_result=vkGetSwapchainImagesKHR(swapchain->device,swapchain->swap_chain,&(swapchain->image_count),sc_images);
    if(sc_result!=VK_SUCCESS)
    {
        LogErrorF("vkGetSwapchainImagesKHR(list) failed, result={}",(int)sc_result);
        return(false);
    }

    swapchain->sc_image=new ::hgl::render::vulkan::SwapchainImage[swapchain->image_count]();

    AnsiString num_string;
    ::hgl::render::vulkan::Device *device=GetDevice();
    auto *dev_attr=GetDevAttr();
    const ::hgl::render::vulkan::ImageUsageFlags supported_transfer_usage =
        ::hgl::render::vulkan::ImageUsageFlags(dev_attr->surface->GetCapabilities().supportedUsageFlags)
        & (::hgl::render::vulkan::ImageUsageFlagBits::eTransferSrc | ::hgl::render::vulkan::ImageUsageFlagBits::eTransferDst);
    const ::hgl::render::vulkan::ImageUsageFlags color_usage =
        ::hgl::render::vulkan::ImageUsageFlagBits::eColorAttachment | supported_transfer_usage;
    VkFormatProperties depth_properties{};
    vkGetPhysicalDeviceFormatProperties(dev_attr->physical_device->GetVulkanDevice(),
                                        swapchain->depth_format,&depth_properties);
    const bool depth_readback=ULRE_DEBUG_ON(DebugBridge)
        && (depth_properties.optimalTilingFeatures&VK_FORMAT_FEATURE_TRANSFER_SRC_BIT);

    for(uint32_t i=0;i<swapchain->image_count;i++)
    {
        num_string=AnsiString("SwapchainColor[")+AnsiString::numberOf(i)+"]";
        U8String color_name=ToU8String(num_string);
        swapchain->sc_image[i].color=tex_manager->CreateTexture2D(new ::hgl::render::vulkan::SwapchainColorTextureCreateInfo(swapchain->surface_format.format,swapchain->extent,sc_images[i],color_name,color_usage));

        if(!swapchain->sc_image[i].color)
            return(false);

        num_string=AnsiString("SwapchainDepth[")+AnsiString::numberOf(i)+"]";
        U8String depth_name=ToU8String(num_string);
        swapchain->sc_image[i].depth=tex_manager->CreateTexture2D(new ::hgl::render::vulkan::SwapchainDepthTextureCreateInfo(swapchain->depth_format,swapchain->extent,depth_name,depth_readback));

        if(!swapchain->sc_image[i].depth)
            return(false);

        swapchain->sc_image[i].fbo=rt_manager->CreateFBO(sc_render_pass,
                                                         swapchain->sc_image[i].color->GetImageView(),
                                                         swapchain->sc_image[i].depth->GetImageView());

        AnsiString idx=AnsiString::numberOf(i);
        swapchain->sc_image[i].cmd_buf=device->CreateRenderCommandBuffer(AnsiString("Swapchain_RenderCmdBuffer_")+idx);

    #ifdef _DEBUG
        if(dev_attr->debug_utils)
        {
            dev_attr->debug_utils->SetTexture(swapchain->sc_image[i].color,"SwapchainColor_"+idx);
            dev_attr->debug_utils->SetTexture(swapchain->sc_image[i].depth,"SwapchainDepth_"+idx);
            dev_attr->debug_utils->SetFramebuffer(swapchain->sc_image[i].fbo->GetFramebuffer(),"SwapchainFBO_"+idx);
        }
    #endif//_DEBUG
    }

    return(true);
}

::hgl::render::vulkan::Swapchain *SwapchainModule::CreateSwapchain(const VkExtent2D &extent, VkSwapchainKHR old_swapchain)
{
    auto *dev_attr=GetDevAttr();

    if(!dev_attr)
    {
        LogErrorF("dev_attr is null");
        return(nullptr);
    }

    ::hgl::render::vulkan::Swapchain *swapchain=new ::hgl::render::vulkan::Swapchain;

    // color/depth 包装纹理由本模块经 `tex_manager` 创建，销毁也必须回到它。
    swapchain->texture_owner=tex_manager;

    const auto &surface_caps=dev_attr->surface->GetCapabilities();

    VkExtent2D actual_extent;
    if(surface_caps.currentExtent.width != 0xFFFFFFFF && surface_caps.currentExtent.height != 0xFFFFFFFF
       && surface_caps.currentExtent.width > 0 && surface_caps.currentExtent.height > 0)
    {
        actual_extent = surface_caps.currentExtent;
    }
    else
    {
        actual_extent = extent;
    }

    if(actual_extent.width < surface_caps.minImageExtent.width)
        actual_extent.width = surface_caps.minImageExtent.width;
    if(actual_extent.width > surface_caps.maxImageExtent.width)
        actual_extent.width = surface_caps.maxImageExtent.width;
    if(actual_extent.height < surface_caps.minImageExtent.height)
        actual_extent.height = surface_caps.minImageExtent.height;
    if(actual_extent.height > surface_caps.maxImageExtent.height)
        actual_extent.height = surface_caps.maxImageExtent.height;

    swapchain->device=dev_attr->device;
    swapchain->extent=actual_extent;
    swapchain->transform=surface_caps.currentTransform;
    swapchain->surface_format=dev_attr->surface_format;
    swapchain->depth_format=dev_attr->physical_device->GetDepthFormat();

    swapchain->swap_chain=CreateVulkanSwapChain(dev_attr, actual_extent, old_swapchain);

    if(swapchain->swap_chain)
    {
        if(CreateSwapchainFBO(swapchain))
            return swapchain;

        LogErrorF("CreateSwapchainFBO failed");
    }
    else
    {
        LogErrorF("CreateVulkanSwapChain returned null");
    }

    delete swapchain;
    return(nullptr);
}

bool SwapchainModule::CreateSwapchainRenderTarget(const VkExtent2D &extent, ::hgl::render::vulkan::SwapchainRenderTarget *inherit_from)
{
    if(!target_observer)
        return(false);

    VkSwapchainKHR old_sc = (inherit_from && inherit_from->GetSwapchain()) ? inherit_from->GetSwapchain()->swap_chain : VK_NULL_HANDLE;

    ::hgl::render::vulkan::Swapchain *swapchain=CreateSwapchain(extent, old_sc);
    if(!swapchain)
        return(false);

    ::hgl::render::vulkan::Device *device=GetDevice();
    const uint32_t count=swapchain->image_count;   // slot_count == image_count

    ::hgl::render::vulkan::SwapchainFrameSync *sync_slots=new ::hgl::render::vulkan::SwapchainFrameSync[count];

    for(uint32_t i=0;i<count;i++)
    {
        AnsiString idx=AnsiString::numberOf(i);
        sync_slots[i].image_available=device->CreateGPUSemaphore("Swapchain:ImageAvailable["+idx+"]");
        sync_slots[i].render_finished=device->CreateGPUSemaphore("Swapchain:RenderFinished["+idx+"]");
        sync_slots[i].queue=device->CreateQueue("Swapchain:Queue["+idx+"]",
                                                1,      // 1 fence per slot
                                                false);
    }

    sc_render_target=new ::hgl::render::vulkan::SwapchainRenderTarget(device,swapchain,sync_slots,count);
    if(sc_render_target)
        sc_render_target->SetUploadLaneProvider(tex_manager);

    // resize 重建时从旧 RT 继承用户声明（clear_color / env_profile 唯一权威在 RT 上，
    // 不继承的话窗口一缩放清屏色就会回到默认黑）
    if(sc_render_target && inherit_from)
    {
        sc_render_target->SetClearColor(inherit_from->GetClearColor());
        sc_render_target->SetEnvironmentProfile(inherit_from->GetEnvironmentProfile());
    }

    if(target_observer)
        target_observer->OnSwapchainTargetChanged(sc_render_target);

    return true;
}

SwapchainModule::SwapchainModule(GraphicsContext *gc,RenderTargetObserver *observer,TextureManager *tm,RenderTargetManager *rtm,RenderPassManager *rpm)
    :GraphModuleInherit<SwapchainModule,GraphModule>(gc,"SwapchainModule")
{
    tex_manager=tm;
    rt_manager=rtm;
    rp_manager=rpm;
    target_observer=observer;

    auto *dev_attr=GetDevAttr();

    ::hgl::render::vulkan::SwapchainRenderAttachmentInfo rbi(dev_attr->surface_format.format,dev_attr->physical_device->GetDepthFormat());
    sc_render_pass=rp_manager->AcquireRenderPass(&rbi);

#ifdef _DEBUG
    if(dev_attr->debug_utils)
        dev_attr->debug_utils->SetRenderPass(sc_render_pass->GetVkRenderPass(),"SwapchainRenderPass");
#endif//_DEBUG

    VkExtent2D init_extent = dev_attr->surface->GetCapabilities().currentExtent;
    if(init_extent.width == 0xFFFFFFFF || init_extent.height == 0xFFFFFFFF || init_extent.width == 0 || init_extent.height == 0)
    {
        init_extent.width = 1280;
        init_extent.height = 720;
    }

    if(!CreateSwapchainRenderTarget(init_extent))
        LogErrorF("SwapchainModule: CreateSwapchainRenderTarget failed");
}

SwapchainModule::~SwapchainModule()
{
    DestroySwapchainTextures();
    SAFE_CLEAR(sc_render_target);
}

void SwapchainModule::Release()
{
    DestroySwapchainTextures();

    if(sc_render_target)
    {
        SAFE_CLEAR(sc_render_target);
    }
    // sc_render_pass is managed by RenderPassManager, not deleted here
}

void SwapchainModule::DestroySwapchainTextures()
{
    if(!sc_render_target||!tex_manager)
        return;

    ::hgl::render::vulkan::Swapchain *swapchain=sc_render_target->GetSwapchain();

    if(!swapchain||!swapchain->sc_image)
        return;

    /* 交换链的 color/depth 包装纹理由 `tex_manager->CreateTexture2D` 创建并登记了
     * 身份，必须回到所有者销毁。直接在 `~SwapchainImage` 里 `delete` 会跳过身份
     * 释放与 bindless 注销（旧实现的缺陷）。
     *
     * 这里是**关闭期**语义：设备静默已由关闭协议证明，且提交凭据时钟（对世界渲染
     * 目标队列的裸借用）此刻已经悬垂，因此走不解引用时钟、不逐个注销 bindless 的
     * `DestroyOwnedTextureOnShutdown`。运行期的换链重创走 `~Swapchain` 的正常路径。 */
    for(uint32_t i=0;i<swapchain->image_count;++i)
    {
        ::hgl::render::vulkan::SwapchainImage &img=swapchain->sc_image[i];

        if(img.color&&tex_manager->DestroyOwnedTextureOnShutdown(img.color))
            img.color=nullptr;

        if(img.depth&&tex_manager->DestroyOwnedTextureOnShutdown(img.depth))
            img.depth=nullptr;
    }

    // 已交出：后续 `~Swapchain` 不再经所有者重复销毁。
    swapchain->texture_owner=nullptr;
}

void SwapchainModule::OnResize(const VkExtent2D &extent)
{
    LogInfoF("SwapchainModule::OnResize: requested extent={}x{}", extent.width, extent.height);

    if(extent.width == 0 || extent.height == 0)
        return;

    if(target_observer)
        target_observer->OnSwapchainTargetChanged(nullptr);

    /* R3-D（§4.6）：设备级静默统一走 RunRawQueueOp —— 让这次「未经 tracker 的队列级等待」
     * 出现在关闭报告的 untracked_ops 里（可审计），而不是藏在裸调用中。归因到图形队列
     * 只是记账口径：vkDeviceWaitIdle 静默的是整个设备。
     * 换链前必须静默：旧 RT 的事务要在其析构（TxRetireAll）里拿到完成/丢弃证明，
     * 而命令可能仍在多个队列上在飞。 */
    if(auto *device=GetDevice())
    {
        const VkResult idle = ::hgl::render::vulkan::RunRawQueueOp(device->GetSubmissionTracker(),
                                           device->GetGraphicsQueue(),
                                           [device](){ return device->WaitIdleResult(); });
        if(idle!=VK_SUCCESS && idle!=VK_ERROR_DEVICE_LOST)
            LogWarningF("[SwapchainModule] OnResize WaitIdle 未成功 result={},旧帧事务可能无法收敛",
                       (int)idle);
    }

    // 暂存旧 RT 供新 RT 继承声明值，新 RT 接好后再销毁
    ::hgl::render::vulkan::SwapchainRenderTarget *old_rt=sc_render_target;
    sc_render_target=nullptr;

    ::hgl::render::vulkan::Surface *surface=GetSurface();
    if(!surface)
    {
        sc_render_target=old_rt;
        if(target_observer)
            target_observer->OnSwapchainTargetChanged(sc_render_target);
        LogErrorF("SwapchainModule::OnResize: surface is null");
        return;
    }

    surface->RefreshCaps();

    const VkExtent2D &surface_extent=surface->GetCapabilities().currentExtent;
    VkExtent2D target_extent = extent;
    if(surface_extent.width != 0xFFFFFFFF && surface_extent.height != 0xFFFFFFFF
       && surface_extent.width > 0 && surface_extent.height > 0)
    {
        target_extent = surface_extent;
    }

    if(target_extent.width == 0 || target_extent.height == 0)
    {
        sc_render_target=old_rt;
        if(target_observer)
            target_observer->OnSwapchainTargetChanged(sc_render_target);
        LogWarningF("SwapchainModule::OnResize: target extent is 0, skipping recreation");
        return;
    }

    if(!CreateSwapchainRenderTarget(target_extent, old_rt))
    {
        // Keep the previous render target usable if the transient resize
        // state does not allow a new Vulkan swapchain to be created yet.
        sc_render_target=old_rt;
        if(target_observer)
            target_observer->OnSwapchainTargetChanged(sc_render_target);
        LogErrorF("SwapchainModule::OnResize: CreateSwapchainRenderTarget failed");
        return;
    }

    LogInfoF("SwapchainModule::OnResize: successfully recreated swapchain with extent={}x{}", target_extent.width, target_extent.height);
    SAFE_CLEAR(old_rt);
}

bool SwapchainModule::GetSwapchainSize(VkExtent2D *ext)const
{
    if(!ext||!sc_render_target)
        return(false);

    *ext=sc_render_target->GetExtent();
    return(true);
}

bool SwapchainModule::AcquireNextImage()const
{
    if(!sc_render_target)
        return(false);

    return sc_render_target->NextFrame();
}

}//namespace hgl::scene
