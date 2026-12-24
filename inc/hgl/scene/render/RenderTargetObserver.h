#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <stdint.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{

    class RenderTargetObserver
    {
    public:
        virtual void OnSwapchainTargetChanged(::hgl::vulkan::IRenderTarget *target) = 0;
        virtual void OnRenderTargetResized(::hgl::vulkan::IRenderTarget *target, uint32_t width, uint32_t height) = 0;

    protected:
        ~RenderTargetObserver() = default;
    };
}
