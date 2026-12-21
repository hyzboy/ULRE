#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class RenderContext;
}

namespace hgl
{

    namespace ecs
    {
        /**
         * RenderTargetSystem
         *
         * Keeps render-target related references in sync for ECS systems.
         */
        class RenderTargetSystem : public RenderSystem
        {
        private:

            scene::RenderContext *render_context = nullptr;
            ::hgl::render::vulkan::IRenderTarget *render_target = nullptr;

        public:

            RenderTargetSystem(const std::string &name = "RenderTargetSystem");
            ~RenderTargetSystem() override = default;

        public:

            void SetRenderContext(scene::RenderContext *ctx);

            /// [框架内部接线] 由 ECSContext::OnResize 等场景调用，用于向子系统同步 RT 引用
            void SetRenderTarget(::hgl::render::vulkan::IRenderTarget *rt);

            /// [系统内缓存] RenderTargetSystem 自身缓存的 RT 引用。
            /// 应用代码请用 ecs::ECSContext::Environment().GetRenderTarget()（唯一权威入口）。
            ::hgl::render::vulkan::IRenderTarget *GetRenderTarget() const { return render_target; }

            void Update(float deltaTime) override;

        private:

            void SyncSubsystems();
        };
    }//namespace ecs
}//namespace hgl

