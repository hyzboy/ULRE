#include <hgl/ecs/support/primitive/PrimitiveRenderSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/render/MaterialBatch.h>
#include <hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/transform/TransformDataStorage.h>
#include <hgl/vk/VKCommandBuffer.h>
#include <hgl/log/Log.h>
#include <algorithm>
#include <vector>

namespace hgl::ecs
{
    namespace
    {
        hgl::graph::mtl::RenderLayer GetBatchRenderLayer(const MaterialBatch* batch)
        {
            if (!batch || !batch->key.pipeline)
                return hgl::graph::mtl::RenderLayer::Scene;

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
                                              hgl::graph::RenderCmdBuffer* cmdBuffer,
                                              hgl::graph::mtl::RenderLayer layer,
                                              CullOutputStreamMask output_stream_mask)
    {
        if (!context || !cmdBuffer)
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

            const hgl::graph::mtl::RenderLayer batch_layer = GetBatchRenderLayer(batch);
            if (layer != batch_layer)
                continue;

            const auto& key = batch->key;
            if (!key.shader_program || !key.pipeline)
                continue;

            auto* renderer = batch->renderer;
            if (!renderer)
                continue;

            renderer->Render(cmdBuffer,
                             batch->transform_buffer,
                             batch,
                             context->Environment().GetRenderContext(),
                             context->GetActiveCameraRow(),
                             context->Runner().PassScope().IsShadowPass() ? RenderPassSlot::Shadow : RenderPassSlot::Main,
                             output_stream_mask);
        }
    }

    void PrimitiveRenderSystem::OnRender(RenderPipelineBase* /*pipeline*/, hgl::graph::RenderCmdBuffer* cmdBuffer)
    {
        RenderBatches(context, cmdBuffer, hgl::graph::mtl::RenderLayer::Scene);
    }
}
