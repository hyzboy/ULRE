#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/ecs/support/pipeline/RenderPipelineSystem.h>
#include <hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include <hgl/mtl/RenderLayer.h>

namespace hgl::ecs
{
    enum class PrimitiveBatchRenderMode : uint8_t
    {
        Standard,
        DepthPrepass,
        UnifiedOpaque,
        TransparentAndOverlay
    };

    /**
     * PrimitiveRenderSystem - RenderDrawSubmit phase for primitives
     *
     * Records GPU draw commands for all primitive material batches.
     * Derived from RenderPipelineDrawSystem to provide unified System interface.
     */
    class PrimitiveRenderSystem : public RenderPipelineDrawSystem
    {
    public:
        explicit PrimitiveRenderSystem(const std::string& name = "PrimitiveRenderSystem");
        ~PrimitiveRenderSystem() override = default;

        RenderPipelineBase* GetPipeline(ECSContext* context) override;

        /// 统一批次渲染核心实现（按固定渲染分段过滤）
        static void RenderBatches(ECSContext* context,
                                  hgl::render::vulkan::RenderCmdBuffer* cmd,
                                  hgl::mtl::RenderLayer layer,
                                  CullOutputStreamMask output_stream_mask = CullOutputStreamMask::EarlyOnly,
                                  PrimitiveBatchRenderMode mode = PrimitiveBatchRenderMode::Standard,
                                  bool enable_meshlet_hiz = false);
        static void RenderDepthPrepass(ECSContext *context,
                                       hgl::render::vulkan::RenderCmdBuffer *cmd,
                                       hgl::shader::contract::CullOutputStream stream,
                                       bool enable_meshlet_hiz);
        static void RenderUnifiedOpaque(ECSContext *context,
                                        hgl::render::vulkan::RenderCmdBuffer *cmd);
        static void RenderTransparentAndOverlay(ECSContext *context,
                                                hgl::render::vulkan::RenderCmdBuffer *cmd);

    private:
        void OnRender(RenderPipelineBase* pipeline, hgl::render::vulkan::RenderCmdBuffer* cmd) override;
    };

}  // namespace hgl::ecs
