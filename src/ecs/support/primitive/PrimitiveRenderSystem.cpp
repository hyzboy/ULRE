#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/render/MaterialBatch.h>
#include <hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/transform/TransformDataStorage.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <algorithm>
#include <vector>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    namespace
    {
        hgl::mtl::RenderLayer GetBatchRenderLayer(const MaterialBatch* batch)
        {
            if (!batch || !batch->key.pipeline)
                return hgl::mtl::RenderLayer::Scene;

            // EDS：渲染分段标记属于**渲染形态**（材质/批次事实），不在 Pipeline 对象上
            //（两个 recipe 只差 render_layer 时会共用同一 Pipeline ⇒ 读 Pipeline 会串味）。
            return batch->key.pipeline_config.render_layer;
        }
    }

    PrimitiveRenderSystem::PrimitiveRenderSystem(const std::string& name)
        : RenderPipelineDrawSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
        SetRenderElementType("Primitive");
    }

    RenderPipelineBase* PrimitiveRenderSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get("Primitive");
    }

    void PrimitiveRenderSystem::RenderBatches(ECSContext* context,
                                              hgl::render::vulkan::RenderCmdBuffer* cmdBuffer,
                                              hgl::mtl::RenderLayer layer,
                                              CullOutputStreamMask output_stream_mask,
                                              const PrimitiveBatchRenderMode mode,
                                              const bool enable_meshlet_hiz)
    {
        if (!context || !cmdBuffer)
            return;
        if (context->Runner().PassScope().IsCardShadowLayerPass())
            return;

        auto& cache = context->Runner().FrameCache();
        if (cache.renderableCount == 0)
            return;

        auto& ordered_batches = cache.ordered_batches;
        ordered_batches.clear();
        ordered_batches.reserve(cache.materialBatches.GetCount());

        for (auto& pair : cache.materialBatches)
        {
            MaterialBatch* batch = pair.second.get();
            if (!batch || batch->items.empty())
                continue;

            ordered_batches.push_back(batch);
        }

        std::sort(ordered_batches.begin(),
                  ordered_batches.end(),
                  [](const MaterialBatch *a, const MaterialBatch *b)
                  {
                      return a->key < b->key;
                  });

        for (MaterialBatch* batch : ordered_batches)
        {
            if (!batch || batch->items.empty())
                continue;

            const hgl::mtl::RenderLayer batch_layer = GetBatchRenderLayer(batch);
            if (mode!=PrimitiveBatchRenderMode::TransparentAndOverlay
                && layer != batch_layer)
                continue;

            const bool depth_role =
                batch->depth_prepass_role!=MaterialDepthPrepassRole::None;
            if((mode==PrimitiveBatchRenderMode::DepthPrepass
                    || mode==PrimitiveBatchRenderMode::UnifiedOpaque)
                && !depth_role)
                continue;
            if(mode==PrimitiveBatchRenderMode::TransparentAndOverlay
                && depth_role)
                continue;

            const auto& key = batch->key;
            if (!key.shader_program || !key.pipeline)
                continue;

            auto *renderer = mode==PrimitiveBatchRenderMode::DepthPrepass
                ? batch->depth_prepass_renderer
                : batch->renderer;
            if (!renderer)
                continue;

            ::hgl::mtl::MaterialPipelineConfig unified_config{};
            const ::hgl::mtl::MaterialPipelineConfig *config_override = nullptr;
            if(mode==PrimitiveBatchRenderMode::DepthPrepass)
                config_override = &batch->depth_prepass_config;
            else if(mode==PrimitiveBatchRenderMode::UnifiedOpaque)
            {
                unified_config = batch->pipeline_config;
                unified_config.depth_test = true;
                unified_config.depth_write = false;
                unified_config.depth_compare_op = ::hgl::mtl::MaterialCompareOp::Equal;
                config_override = &unified_config;
            }

            renderer->Render(cmdBuffer,
                             batch->transform_buffer,
                             batch,
                             context->Environment().GetRenderContext(),
                             context->GetActiveCameraRow(),
                             context->Runner().PassScope().IsShadowPass() ? RenderPassSlot::Shadow : RenderPassSlot::Main,
                             output_stream_mask,
                             config_override,
                             enable_meshlet_hiz);
        }

    }

    void PrimitiveRenderSystem::RenderDepthPrepass(
        ECSContext *context,
        hgl::render::vulkan::RenderCmdBuffer *cmdBuffer,
        const hgl::shader::contract::CullOutputStream stream,
        const bool enable_meshlet_hiz)
    {
        CullOutputStreamMask mask;
        if(stream==hgl::shader::contract::CullOutputStream::MainEarly)
            mask = CullOutputStreamMask::EarlyOnly;
        else if(stream==hgl::shader::contract::CullOutputStream::MainLate)
            mask = CullOutputStreamMask::LateOnly;
        else
        {
            MLogErrorF(ECSSupport,"[PrimitiveRenderSystem] Depth prepass requires a main-view output stream");
            return;
        }

        RenderBatches(context,cmdBuffer,hgl::mtl::RenderLayer::Scene,
                      mask,PrimitiveBatchRenderMode::DepthPrepass,
                      enable_meshlet_hiz);
    }

    void PrimitiveRenderSystem::RenderUnifiedOpaque(
        ECSContext *context,
        hgl::render::vulkan::RenderCmdBuffer *cmdBuffer)
    {
        RenderBatches(context,cmdBuffer,hgl::mtl::RenderLayer::Scene,
                      CullOutputStreamMask::EarlyAndLate,
                      PrimitiveBatchRenderMode::UnifiedOpaque,true);
    }

    void PrimitiveRenderSystem::RenderTransparentAndOverlay(
        ECSContext *context,
        hgl::render::vulkan::RenderCmdBuffer *cmdBuffer)
    {
        RenderBatches(context,cmdBuffer,hgl::mtl::RenderLayer::Scene,
                      CullOutputStreamMask::LateOnly,
                      PrimitiveBatchRenderMode::TransparentAndOverlay,true);
    }

    void PrimitiveRenderSystem::OnRender(RenderPipelineBase* /*pipeline*/, hgl::render::vulkan::RenderCmdBuffer* cmdBuffer)
    {
        RenderBatches(context, cmdBuffer, hgl::mtl::RenderLayer::Scene);
    }
}
