#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include <hgl/vk/VkFwd.h>

namespace hgl
{
}

namespace hgl::ecs
{
    class ECSContext;

    /**
     * RenderBufferUploadSystem
     *
     * Iterates the vk::VulkanDevice's vk::IGPUBuffer registry each frame,
     * calls CopyToDevice on dirty buffers, and inserts a memory barrier
     * before the render pass begins.
     *
     * Replaces the old BufferUpdateQueue + BufferCommitQueue two-queue system.
     */
    class RenderBufferUploadSystem : public RenderSystem
    {
    private:

        ECSContext* world = nullptr;
        vk::VulkanDevice* device = nullptr;

    public:

        RenderBufferUploadSystem(const std::string& name = "RenderBufferUploadSystem");
        ~RenderBufferUploadSystem() override = default;

    public:

        void SetWorld(ECSContext* w) { world = w; }
        void SetDevice(vk::VulkanDevice* dev) { device = dev; }

        void Update(float deltaTime) override;
    };
}//namespace hgl::ecs
