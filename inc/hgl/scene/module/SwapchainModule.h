#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/log/Log.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{

class RenderTargetObserver;

GRAPH_MODULE_CLASS(SwapchainModule)
{
    OBJECT_LOGGER

    TextureManager *        tex_manager         =nullptr;
    RenderTargetManager *   rt_manager          =nullptr;
    RenderPassManager *     rp_manager          =nullptr;
    RenderTargetObserver * target_observer      =nullptr;

    ::hgl::render::vulkan::RenderPass *            sc_render_pass      =nullptr;
    ::hgl::render::vulkan::SwapchainRenderTarget * sc_render_target    =nullptr;

protected:

    bool        CreateSwapchainFBO(::hgl::render::vulkan::Swapchain *);
    ::hgl::render::vulkan::Swapchain * CreateSwapchain(const VkExtent2D &extent, VkSwapchainKHR old_swapchain = VK_NULL_HANDLE);
    bool        CreateSwapchainRenderTarget(const VkExtent2D &extent, ::hgl::render::vulkan::SwapchainRenderTarget *inherit_from=nullptr);

    /// 关闭期把交换链的 color/depth 包装纹理交回 `TextureManager`（见实现处注释）。
    void        DestroySwapchainTextures();

public:

    virtual void OnResize(const VkExtent2D &)override;

public:

    SwapchainModule(GraphicsContext *gc,RenderTargetObserver *observer,TextureManager *tm,RenderTargetManager *rtm,RenderPassManager *rpm);
    virtual ~SwapchainModule();

    void Release() override;

public:

    ::hgl::render::vulkan::RenderPass *            GetRenderPass   ()const{return sc_render_pass;}

    /// [框架内部接线] SwapchainModule 自有 RT。
    /// 应用代码请用 ecs::ECSContext::Environment().GetRenderTarget()（唯一权威入口）。
    ::hgl::render::vulkan::SwapchainRenderTarget * GetRenderTarget ()const{return sc_render_target;}
    bool                    GetSwapchainSize(VkExtent2D *)const;
    bool                    AcquireNextImage()const;

};//class SwapchainModule:public GraphModule

}//namespace hgl::scene
