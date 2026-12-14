#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <stdint.h>
#include <hgl/vk/VkFwd.h>

namespace hgl::scene
{

    class RenderTargetObserver
    {
    public:
        virtual void OnSwapchainTargetChanged(vk::IRenderTarget *target) = 0;
        virtual void OnRenderTargetResized(vk::IRenderTarget *target, uint32_t width, uint32_t height) = 0;

    protected:
        ~RenderTargetObserver() = default;
    };
}
