#include<hgl/ecs/support/instance/ModelBatchSystem.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/buffer/Buffer.h>

namespace hgl::ecs
{
    ModelBatchBuildSystem::ModelBatchBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    RenderPipelineBase *ModelBatchBuildSystem::GetPipeline(ECSContext *ctx)
    {
        return ctx ? ctx->PipelineRegistry().Get(InstanceRenderPipeline::kName) : nullptr;
    }

    void ModelBatchBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        (void)pipeline;
        if (!context)
            return;
        GPUCullSystem *cull = context->GetSystem<GPUCullSystem>().get();
        if (!cull)
            return;
        cull->ResetModelBatches();

        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        vk::Device *device = graphics ? graphics->GetDevice() : nullptr;
        ValueArray<GPUInstancedModelBatchComponent *> batches;
        context->GetComponents<GPUInstancedModelBatchComponent>(batches);
        for (int i = 0; i < batches.GetCount(); ++i)
        {
            GPUInstancedModelBatchComponent *batch = batches[i];
            Entity *entity = batch ? context->GetEntity(batch->GetOwnerID()) : nullptr;
            if (!batch || !entity || batch->template_id == 0u || batch->GetInstanceCount() == 0u)
                continue;
            const uint32_t entity_index = static_cast<uint32_t>(entity->GetEntityID().index);
            if (batch->device_matrices)
            {
                if (!device)
                    continue;
                const uint64_t addr = device->GetBufferDeviceAddressAligned16(
                    batch->device_matrices->GetBuffer());
                if (addr != 0u)
                    cull->SetModelBatchExternalMatrices(
                        entity_index, addr, batch->device_instance_count);
                continue;
            }
            cull->SetModelBatchMatrices(
                entity_index,
                reinterpret_cast<const math::Matrix4f *>(batch->cpu_matrices.GetData()),
                static_cast<uint32_t>(batch->cpu_matrices.GetCount()));
        }
    }
}
