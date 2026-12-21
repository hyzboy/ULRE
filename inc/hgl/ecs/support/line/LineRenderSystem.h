#pragma once
#include <hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    /**
     * Issues draw calls for all visible line slots.
     * Depends on LineBuildSystem (and indirectly RenderBufferUploadSystem)
     * having run first in the same frame.
     */
    class LineRenderSystem : public RenderPipelineDrawSystem
    {
    public:
        explicit LineRenderSystem(const AnsiString& name = "LineRenderSystem");
        ~LineRenderSystem() override = default;

        RenderPipelineBase* GetPipeline(ECSContext* context) override;

    private:
        void OnRender(RenderPipelineBase* pipeline,
                      hgl::render::vulkan::RenderCmdBuffer* cmd) override;
    };

}  // namespace hgl::ecs
