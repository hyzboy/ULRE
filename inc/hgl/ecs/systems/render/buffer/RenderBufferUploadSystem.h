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
     * Iterates the ::hgl::render::vulkan::Device's ::hgl::render::vulkan::GPUBuffer registry each frame,
     * calls CopyToDevice on dirty buffers, and inserts a memory barrier
     * before the render pass begins.
     *
     * Replaces the old BufferUpdateQueue + BufferCommitQueue two-queue system.
     */
    class RenderBufferUploadSystem : public RenderSystem
    {
    private:

        ECSContext* world = nullptr;
        ::hgl::render::vulkan::Device* device = nullptr;

    public:

        RenderBufferUploadSystem(const std::string& name = "RenderBufferUploadSystem");
        ~RenderBufferUploadSystem() override = default;

    public:

        void SetWorld(ECSContext* w) { world = w; }
        void SetDevice(::hgl::render::vulkan::Device* dev) { device = dev; }

        void Update(float deltaTime) override;
    };
}//namespace hgl::ecs
