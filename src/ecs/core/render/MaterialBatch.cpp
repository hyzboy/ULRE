#include<hgl/ecs/core/render/MaterialBatch.h>
#include<hgl/ecs/core/render/RenderItem.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>



namespace hgl::ecs
{
    MaterialBatch::MaterialBatch(const ShaderProgramPipelineKey& k, ::hgl::render::vulkan::Device* dev, scene::BufferManager* bm)
        : key(k)
        , pipeline_config(k.pipeline_config)
        , depth_prepass_role(k.depth_prepass_role)
        , depth_prepass_pipeline(k.depth_prepass_pipeline)
        , depth_prepass_config(MakeDepthPrepassPipelineConfig(k.pipeline_config))
        , device(dev)
        , buffer_manager(bm)
        , renderer(nullptr)
        , depth_prepass_renderer(nullptr)
    {
        if (key.shader_program && key.pipeline)
        {
            // Create ECS renderer
            renderer = new PipelineMaterialRenderer(key.shader_program, key.pipeline,
                                                    key.pipeline_handle);
        }
        if(key.depth_prepass_role!=MaterialDepthPrepassRole::None
            && key.depth_prepass_program
            && key.depth_prepass_pipeline)
            depth_prepass_renderer = new PipelineMaterialRenderer(
                key.depth_prepass_program,key.depth_prepass_pipeline,
                key.depth_prepass_pipeline_handle);
    }

    MaterialBatch::~MaterialBatch()
    {
        // 2026-10-14（批 D）：CPU 侧 per-batch 表构建已整删 ⇒ 本批只持**非拥有**指针（指向剔除输出）
        // ⇒ 析构不再释放任何 per-batch 表（GPU 输出由 GPUCullSystem 拥有）。
        if (renderer)
            delete renderer;
        if (depth_prepass_renderer)
            delete depth_prepass_renderer;
    }

    void MaterialBatch::Clear()
    {
        items.Clear();
        texture_reference_base_addr = 0;
        icb_count_buffer = nullptr;
        // T4c3c：切片**按 pass 存**（下标 = `RenderPassSlot`）

        // 2026-10-14（批 D）：四个 per-batch 表指针一律**非拥有** ⇒ 复位无条件置空（不再有 own_* 分支）。
        icb_mesh_tasks                    = nullptr;
        icb_mesh_tasks_handle             = BufferHandle();
        mesh_draw_params_buffer           = nullptr;
        l2w_index_buffer                  = nullptr;
        material_data_index_rows_buffer   = nullptr;
        gpu_driven_override = false;
        for (uint32_t p = 0; p < RenderPassSlot::Count; ++p)   // T4c3c：切片随 override 作废（两 pass 同清）
        {
            gpu_slice[p].cmd_base   = 0;
            gpu_slice[p].cmd_count  = 0;
            gpu_slice[p].inst_base  = 0;
            gpu_slice[p].inst_rows  = 0;
        }
    }

    void MaterialBatch::AddItem(RenderItem* item)
    {
        if (!item)
            return;

        items.Add(item);
    }

}//namespace hgl::ecs
