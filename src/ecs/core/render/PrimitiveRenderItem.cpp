#include<hgl/ecs/core/render/PrimitiveRenderItem.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/pipeline/PrimitiveState.h>
#include<hgl/ecs/support/material/MaterialVariantTable.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/vulkan/GraphicsContext.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    scene::RenderPassManager *PrimitiveRenderItem::GetRenderPassManager() const
    {
        auto *graphics = context ? context->Environment().GetGraphicsContext() : nullptr;
        return graphics ? graphics->GetRenderPassManager() : nullptr;
    }

    // PrimitiveRenderItem implementation
    PrimitiveRenderItem::PrimitiveRenderItem(
        EntityID ent_id,
        const TransformAccessor &trans,
        MaterialRuntimeRowID mat_row,
        ECSContext* ctx)
        : entity_id(ent_id)
        , context(ctx)
        , transform(trans)
        , material_runtime_row(mat_row)
        , worldMatrix(1.0f)
    {
        if (transform.IsValid())
        {
            worldMatrix = transform.GetWorldMatrix();
        }
    }

    Entity* PrimitiveRenderItem::GetEntity() const
    {
        if (!context || !entity_id.IsValid())
            return nullptr;
        return context->GetEntity(entity_id);
    }

    const MaterialRuntimeRow *PrimitiveRenderItem::GetMaterialRuntimeRow() const
    {
        if (!context || material_runtime_row == INVALID_MATERIAL_RUNTIME_ROW_ID)
            return nullptr;

        const MaterialRuntimeTable *runtime_table = context->RenderData().RuntimeMaterials();

        return runtime_table ? runtime_table->Get(material_runtime_row) : nullptr;
    }

    hgl::render::vulkan::ShaderProgram* PrimitiveRenderItem::GetShaderProgram() const
    {
        // A3：program 在世界的材质变体表里（按变体 ID 取）；变体 ID 自 A4 起挂在
        // **材质运行期共享行**上。语义与改前一致——取**前向**变体（ForwardColor purpose）
        // 的 program。A5b：原图元组件 GetShaderProgram 恒返回 nullptr 的回退已删。
        const MaterialRuntimeRow *row = GetMaterialRuntimeRow();

        if (row && context)
        {
            const MaterialVariantTable *variant_table = context->RenderData().Variants();
            const MaterialVariantRecord *record = variant_table
                ? variant_table->Get(row->forward_variant)
                : nullptr;

            if (record && record->program)
                return record->program;
        }

        return nullptr;
    }

    hgl::render::vulkan::Pipeline* PrimitiveRenderItem::GetPipeline(hgl::render::vulkan::RenderPass* render_pass) const
    {
        // A5b：运行期管线归每实例（collect 阶段按当前 pass 解析）；
        // B5-b 起落世界级旁表（键 = 本实体），读时比对 pass —— 语义与旧 slot 字段逐字一致。
        pipeline_borrow = context
            ? context->RenderData().GetMaterialRuntimePipelineTable().Borrow(entity_id, render_pass, GetRenderPassManager())
            : MaterialRuntimePipelineTable::PipelineBorrow();
        return pipeline_borrow.Get();
    }

    hgl::mtl::MaterialPipelineConfig
    PrimitiveRenderItem::GetPipelineConfig(hgl::render::vulkan::RenderPass* render_pass) const
    {
        // EDS 1/2/3：管线对象不带渲染状态 ⇒ 与管线同源解析出的配置必须一并取出，
        // 由批次带到绘制期（`RenderCmdBuffer::ApplyPipelineState`）。
        // 与 `GetPipeline` 同一份旁表、同一套 pass 比对语义（未命中 ⇒ 默认配置）。
        return context
            ? context->RenderData().GetMaterialRuntimePipelineTable().GetConfig(entity_id, render_pass)
            : hgl::mtl::MaterialPipelineConfig{};
    }

    MaterialDepthPrepassRole PrimitiveRenderItem::GetDepthPrepassRole(
        hgl::render::vulkan::RenderPass *render_pass) const
    {
        return context
            ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassRole(
                  entity_id,render_pass)
            : MaterialDepthPrepassRole::None;
    }

    hgl::render::vulkan::Pipeline *PrimitiveRenderItem::GetDepthPrepassPipeline(
        hgl::render::vulkan::RenderPass *render_pass) const
    {
        depth_pipeline_borrow = context
            ? context->RenderData().GetMaterialRuntimePipelineTable().BorrowDepthPrepassPipeline(
                  entity_id,render_pass,GetRenderPassManager())
            : MaterialRuntimePipelineTable::PipelineBorrow();
        return depth_pipeline_borrow.Get();
    }

    RenderPassHandle PrimitiveRenderItem::GetDepthPrepassPassHandle(
        ::hgl::render::vulkan::RenderPass *render_pass) const
    {
        return context
            ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassPassHandle(
                  entity_id, render_pass)
            : RenderPassHandle();
    }

    hgl::render::vulkan::ShaderProgram *PrimitiveRenderItem::GetDepthPrepassProgram(
        hgl::render::vulkan::RenderPass *render_pass) const
    {
        return context
            ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassProgram(
                  entity_id,render_pass)
            : nullptr;
    }

    hgl::mtl::MaterialPipelineConfig PrimitiveRenderItem::GetDepthPrepassConfig(
        hgl::render::vulkan::RenderPass *render_pass) const
    {
        return context
            ? context->RenderData().GetMaterialRuntimePipelineTable().GetDepthPrepassConfig(
                  entity_id,render_pass)
            : hgl::mtl::MaterialPipelineConfig{};
    }

    void PrimitiveRenderItem::UpdateWorldMatrix()
    {
        if (transform.IsValid())
        {
            worldMatrix = transform.GetWorldMatrix();
        }
    }
}//namespace hgl::ecs
