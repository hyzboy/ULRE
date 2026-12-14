#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/ecs/core/render/PrimitiveRenderItem.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/vk/VkFwd.h>

namespace hgl::ecs
{
    /**
     * ModelTemplateRenderItem
     *
     * 承载 GPU 模型模板中特定 Shading Group，包括归一化后的单图元模板。
     * 部件几何与材质由模板池提供，实体可以保留 GeometryData 用于资产和包围盒查询。
     * 本项持有模板 ID、组索引；管线与配置通过世界侧缓存按当前 pass 查询。
     */
    class ModelTemplateRenderItem : public PrimitiveRenderItem
    {
    private:
        uint32_t shading_group = 0;
        uint32_t template_id = 0;
        vk::RenderPass *cached_pass = nullptr;

    public:
        ModelTemplateRenderItem(
            EntityID ent_id,
            const TransformAccessor &trans,
            MaterialRuntimeRowID mat_row,
            uint32_t group_idx,
            uint32_t t_id,
            vk::RenderPass *pass,
            ECSContext *ctx)
            : PrimitiveRenderItem(ent_id, trans, mat_row, ctx)
            , shading_group(group_idx)
            , template_id(t_id)
            , cached_pass(pass)
        {
        }

        ~ModelTemplateRenderItem() override = default;

        uint32_t GetShadingGroup() const { return shading_group; }
        uint32_t GetTemplateID() const { return template_id; }

        vk::ShaderProgram *GetShaderProgram() const override
        {
            auto *program = context ? context->RenderData().GetMaterialRuntimePipelineTable().GetProgram(
                entity_id, cached_pass, shading_group) : nullptr;
            return program ? program : PrimitiveRenderItem::GetShaderProgram();
        }

        vk::Pipeline *GetPipeline(vk::RenderPass *render_pass) const override
        {
            pipeline_borrow = context
                ? context->RenderData().GetMaterialRuntimePipelineTable().Borrow(entity_id, render_pass, GetRenderPassManager(), shading_group)
                : MaterialRuntimePipelineTable::PipelineBorrow();
            return pipeline_borrow.Get();
        }

        ::hgl::mtl::MaterialPipelineConfig GetPipelineConfig(
            vk::RenderPass *render_pass) const override
        {
            return context
                ? context->RenderData().GetMaterialRuntimePipelineTable().GetConfig(entity_id, render_pass, shading_group)
                : ::hgl::mtl::MaterialPipelineConfig{};
        }

        MaterialDepthPrepassRole GetDepthPrepassRole(
            vk::RenderPass *render_pass) const override
        {
            return context
                ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassRole(
                      entity_id,render_pass,shading_group)
                : MaterialDepthPrepassRole::None;
        }

        vk::Pipeline *GetDepthPrepassPipeline(
            vk::RenderPass *render_pass) const override
        {
            depth_pipeline_borrow = context
                ? context->RenderData().GetMaterialRuntimePipelineTable().BorrowDepthPrepassPipeline(
                      entity_id,render_pass,GetRenderPassManager(),shading_group)
                : MaterialRuntimePipelineTable::PipelineBorrow();
            return depth_pipeline_borrow.Get();
        }

        RenderPassHandle GetDepthPrepassPassHandle(vk::RenderPass *render_pass) const override
        {
            return context
                ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassPassHandle(
                      entity_id, render_pass, shading_group)
                : RenderPassHandle();
        }

        vk::ShaderProgram *GetDepthPrepassProgram(
            vk::RenderPass *render_pass) const override
        {
            return context
                ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassProgram(
                      entity_id,render_pass,shading_group)
                : nullptr;
        }

        ::hgl::mtl::MaterialPipelineConfig GetDepthPrepassConfig(
            vk::RenderPass *render_pass) const override
        {
            return context
                ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassConfig(
                      entity_id,render_pass,shading_group)
                : ::hgl::mtl::MaterialPipelineConfig{};
        }
    };
}
