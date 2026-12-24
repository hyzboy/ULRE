#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
}

namespace hgl::ecs
{
    class ECSContext;

    /**
     * RenderBufferUploadSystem
     *
     * Iterates the ::hgl::vulkan::Device's ::hgl::vulkan::GPUBuffer registry each frame,
     * calls CopyToDevice on dirty buffers, and inserts a memory barrier
     * before the render pass begins.
     *
     * Replaces the old BufferUpdateQueue + BufferCommitQueue two-queue system.
     */
    class RenderBufferUploadSystem : public RenderSystem
    {
    private:

        ECSContext* world = nullptr;
        ::hgl::vulkan::Device* device = nullptr;

    public:

        RenderBufferUploadSystem(const std::string& name = "RenderBufferUploadSystem");
        ~RenderBufferUploadSystem() override = default;

    public:

        void SetWorld(ECSContext* w) { world = w; }
        void SetDevice(::hgl::vulkan::Device* dev) { device = dev; }

        void Update(float deltaTime) override;
    };
}//namespace hgl::ecs
