#pragma once

#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>

namespace hgl::ecs
{
    /// Internal authorization gateway for systems and the Impostor adapter.
    /// Not installed as a public header and never used by business code.
    class InstanceBatchInternalAccess final
    {
    public:
        static uint32_t CreateBatch(InstanceRenderPipeline *pipeline,
                                    const scene::ssbo::InstanceTransformBatchConfig &config,
                                    uint32_t capacity,
                                    const char *debug_name,
                                    bool enabled,
                                    InstancePrimitiveType primitive)
        {
            return pipeline ? pipeline->CreateBatch(config, capacity, debug_name, enabled, primitive) : UINT32_MAX;
        }

        static bool DestroyBatch(InstanceRenderPipeline *pipeline, uint32_t index)
        {
            return pipeline && pipeline->DestroyBatch(index);
        }

        static void SetBatchEnabled(InstanceRenderPipeline *pipeline, uint32_t index, bool enabled)
        {
            if (pipeline)
                pipeline->SetBatchEnabled(index, enabled);
        }

        static const scene::InstanceBatch *GetBatch(const InstanceRenderPipeline *pipeline, uint32_t index)
        {
            return pipeline ? pipeline->GetBatch(index) : nullptr;
        }

        static bool SetBatchTextureArray(InstanceRenderPipeline *pipeline, uint32_t index, hgl::TextureHandle texture)
        {
            return pipeline && pipeline->SetBatchTextureArray(index, texture);
        }

        static void ClearBatchTextureArray(InstanceRenderPipeline *pipeline, uint32_t index)
        {
            if (pipeline)
                pipeline->ClearBatchTextureArray(index);
        }

        static bool SetBatchCoverage(InstanceRenderPipeline *pipeline, uint32_t index,
                                     InstanceRenderPipeline::InstanceCoverageMode mode)
        {
            return pipeline && pipeline->SetBatchCoverage(index, mode);
        }

        static bool SetBatchShadowReceive(InstanceRenderPipeline *pipeline, uint32_t index, bool enabled)
        {
            return pipeline && pipeline->SetBatchShadowReceive(index, enabled);
        }

        static bool SetBatchCastShadow(InstanceRenderPipeline *pipeline, uint32_t index, bool enabled)
        {
            return pipeline && pipeline->SetBatchCastShadow(index, enabled);
        }

        static bool GetBatchCastShadow(const InstanceRenderPipeline *pipeline, uint32_t index)
        {
            return pipeline && pipeline->GetBatchCastShadow(index);
        }

        static bool SetBatchImpostorShadow(InstanceRenderPipeline *pipeline, uint32_t index, bool enabled)
        {
            return pipeline && pipeline->SetBatchImpostorShadow(index, enabled);
        }

        static bool GetBatchImpostorShadow(const InstanceRenderPipeline *pipeline, uint32_t index)
        {
            return pipeline && pipeline->GetBatchImpostorShadow(index);
        }

        static bool SetBatchShadowProjectionOnly(InstanceRenderPipeline *pipeline, uint32_t index, bool enabled)
        {
            return pipeline && pipeline->SetBatchShadowProjectionOnly(index, enabled);
        }

        static bool GetBatchShadowProjectionOnly(const InstanceRenderPipeline *pipeline, uint32_t index)
        {
            return pipeline && pipeline->GetBatchShadowProjectionOnly(index);
        }

        static bool SetBatchImpostorPBR(InstanceRenderPipeline *pipeline, uint32_t index,
                                        hgl::TextureHandle base_color,
                                        hgl::TextureHandle normal,
                                        hgl::TextureHandle material,
                                        hgl::TextureHandle emissive,
                                        hgl::TextureHandle depth,
                                        uint64_t view_meta_addr)
        {
            return pipeline && pipeline->SetBatchImpostorPBR(index, base_color, normal, material,
                                                             emissive, depth, view_meta_addr);
        }

        static void ClearBatchImpostorPBR(InstanceRenderPipeline *pipeline, uint32_t index)
        {
            if (pipeline)
                pipeline->ClearBatchImpostorPBR(index);
        }

        static bool SetBatchImpostorViewMeta(InstanceRenderPipeline *pipeline, uint32_t index, uint64_t view_meta_addr)
        {
            return pipeline && pipeline->SetBatchImpostorViewMeta(index, view_meta_addr);
        }

        static uint32_t AddBatchInstance(InstanceRenderPipeline *pipeline, uint32_t index,
                                         const scene::ssbo::InstanceTransformRow &row)
        {
            return pipeline ? pipeline->AddBatchInstance(index, row) : scene::InstanceBatch::InvalidInstanceIndex;
        }

        static bool SetBatchInstance(InstanceRenderPipeline *pipeline, uint32_t index, uint32_t instance_index,
                                     const scene::ssbo::InstanceTransformRow &row)
        {
            return pipeline && pipeline->SetBatchInstance(index, instance_index, row);
        }

        static bool BindBatchGpuIndirectSource(InstanceRenderPipeline *pipeline, uint32_t index,
                                               GPUCullSystem *cull, uint32_t cull_pass, uint32_t entity_index)
        {
            return pipeline && pipeline->BindBatchGpuIndirectSource(index, cull, cull_pass, entity_index);
        }

        static void ClearBatchGpuIndirectSource(InstanceRenderPipeline *pipeline, uint32_t index)
        {
            if (pipeline)
                pipeline->ClearBatchGpuIndirectSource(index);
        }

        static bool GetPreparedProxyDraw(const InstanceRenderPipeline *pipeline, uint32_t batch_index,
                                         InstanceRenderPipeline::PreparedProxyDraw &out)
        {
            return pipeline && pipeline->GetPreparedProxyDraw(batch_index, out);
        }

        static void InjectNextGpuIndirectRecordFault(InstanceRenderPipeline *pipeline,
                                                     InstanceRenderPipeline::GpuIndirectRecordFault fault)
        {
            if (pipeline)
                pipeline->InjectNextGpuIndirectRecordFault(fault);
        }
    };
}//namespace hgl::ecs
