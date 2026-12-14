#pragma once

#include<hgl/graph/SceneCompat.h>

#include <stdint.h>
#include <hgl/vk/VkFwd.h>

namespace hgl::scene
{

    class RenderTargetObserver
    {
    public:
        virtual void OnSwapchainTargetChanged(IRenderTarget *target) = 0;
        virtual void OnRenderTargetResized(IRenderTarget *target, uint32_t width, uint32_t height) = 0;

    protected:
        ~RenderTargetObserver() = default;
    };
}
