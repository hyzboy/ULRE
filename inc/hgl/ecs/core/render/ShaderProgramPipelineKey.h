#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/PipelineConfig.h>
#include <hgl/shader/contract/GpuCullContract.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/scene/module/RenderPassManager.h>
#include <hgl/util/hash/FNV1a.h>
#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
}

namespace hgl::ecs
{
    /**
     * ShaderProgram/Pipeline index for batching.
     * All active batches are recipe runtime batches.
     * A6-2b/b3：ssbo_binding_signature 字段已删——BDA 后同 shader 即同批，
     * key 只按 shader+pipeline 区分。
     *
     * ## 为什么还要带 `pipeline_config`（EDS 1/2/3）
     *
     * 管线对象**只由 Shader Stages + FBO 附件格式**决定，渲染状态全部走
     * `VK_DYNAMIC_STATE_*`（见 `inc/hgl/render/vulkan/pipeline/VKPipeline.h`）。
     * ⇒ 同一个 `Pipeline*` 会被**多种渲染形态**复用（如双面 vs 单面、不透明 vs 混合）。
     *
     * 而一个批只下发**一次**动态状态、发**一条** indirect multi-draw ⇒ 形态不同的图元
     * 绝不能进同一批，否则后者会套用前者的 cull/blend/depth 状态（历史 bug）。
     * 因此键必须含 `pipeline_config`：**同 shader + 同管线 + 同渲染形态** 才同批。
     * `overlay` 也在配置里（覆盖层 pass 分流读的就是 `key.pipeline_config.overlay`）。
     */
    struct ShaderProgramPipelineKey
    {
        hgl::render::vulkan::ShaderProgram* shader_program;
        hgl::render::vulkan::Pipeline* pipeline;
        hgl::render::vulkan::Pipeline* depth_prepass_pipeline;
        hgl::render::vulkan::ShaderProgram* depth_prepass_program;
        hgl::mtl::MaterialPipelineConfig pipeline_config;
        hgl::shader::contract::MaterialDepthPrepassRole depth_prepass_role;

        /**
         * 管线的代际身份（rh4-batches-keys）。
         *
         * 裸指针**不是身份**：管线可经 `RenderPass::ReleasePipeline` 单独释放
         * （`rh4-graphics-pipeline` 新增），之后同地址完全可能落一根新管线。
         * 键里的指针若只做字节比较，两次不同的管线会得到**相同的键** ⇒ 批计划
         * 缓存命中旧计划、合批把两种形态并进同一 draw（原地静默错渲染）。
         *
         * 把身份并进键后，「同指针不同代」是**不同的键**；重放前再用
         * `IsCurrent()` 向通道核对一次，两层合起来才堵住 ABA。
         * 非空管线必须具有有效身份。
         */
        PipelineHandle pipeline_handle;
        PipelineHandle depth_prepass_pipeline_handle;
        RenderPassHandle depth_prepass_pass_handle;

        ShaderProgramPipelineKey(hgl::render::vulkan::ShaderProgram* m = nullptr,
                            hgl::render::vulkan::Pipeline* p = nullptr,
                            const hgl::mtl::MaterialPipelineConfig& cfg = {},
                            hgl::render::vulkan::Pipeline* depth_p = nullptr,
                            hgl::render::vulkan::ShaderProgram* depth_m = nullptr,
                            hgl::shader::contract::MaterialDepthPrepassRole depth_role =
                                hgl::shader::contract::MaterialDepthPrepassRole::None)
            : shader_program(m),
              pipeline(p),
              depth_prepass_pipeline(depth_p),
              depth_prepass_program(depth_m),
              pipeline_config(cfg),
              depth_prepass_role(depth_role) {}

        /// 生产路径构造：管线指针与它们的身份**同源取自通道**，不给调用方漏填的机会。
        ShaderProgramPipelineKey(const hgl::render::vulkan::RenderPass* pass,
                            hgl::render::vulkan::ShaderProgram* m,
                            hgl::render::vulkan::Pipeline* p,
                            const hgl::mtl::MaterialPipelineConfig& cfg,
                            hgl::render::vulkan::Pipeline* depth_p = nullptr,
                            hgl::render::vulkan::ShaderProgram* depth_m = nullptr,
                            hgl::shader::contract::MaterialDepthPrepassRole depth_role =
                                hgl::shader::contract::MaterialDepthPrepassRole::None,
                            PipelineHandle depth_handle = {},
                            RenderPassHandle depth_pass_handle = {})
            : shader_program(m),
              pipeline(p),
              depth_prepass_pipeline(depth_p),
              depth_prepass_program(depth_m),
              pipeline_config(cfg),
              depth_prepass_role(depth_role),
              depth_prepass_pipeline_handle(depth_handle),
              depth_prepass_pass_handle(depth_pass_handle)
        {
            if(pass)
            {
                pipeline_handle               = pass->HandleOfPipeline(pipeline);
            }
        }

        /**
         * 本键携带的管线身份是否仍指向**同一根**管线。
         *
         * 深度管线必须通过其所属的深度通道核对。
         * 返回 false ⇒ 键已陈旧，任何基于它的缓存（批计划、拓扑快照）都必须作废。
         */
        bool IsCurrent(const hgl::render::vulkan::RenderPass& pass,
                       hgl::scene::RenderPassManager *manager) const
        {
            if (!pipeline || !pass.IsPipelineCurrent(pipeline_handle, pipeline))
                return false;
            if (!depth_prepass_pipeline)
                return !depth_prepass_pipeline_handle.IsValid() && !depth_prepass_pass_handle.IsValid();
            if (!manager || !depth_prepass_pass_handle.IsValid())
                return false;
            auto depth_pass = manager->BorrowRenderPass(depth_prepass_pass_handle);
            return depth_pass && depth_pass->IsPipelineCurrent(depth_prepass_pipeline_handle,
                                                               depth_prepass_pipeline);
        }

        bool operator<(const ShaderProgramPipelineKey& other) const
        {
            if (shader_program < other.shader_program) return true;
            if (shader_program > other.shader_program) return false;
            if (pipeline < other.pipeline) return true;
            if (pipeline > other.pipeline) return false;
            if (pipeline_handle < other.pipeline_handle) return true;
            if (pipeline_handle != other.pipeline_handle) return false;
            if (depth_prepass_pipeline < other.depth_prepass_pipeline) return true;
            if (depth_prepass_pipeline > other.depth_prepass_pipeline) return false;
            if (depth_prepass_pipeline_handle < other.depth_prepass_pipeline_handle) return true;
            if (depth_prepass_pipeline_handle != other.depth_prepass_pipeline_handle) return false;
            if (depth_prepass_pass_handle < other.depth_prepass_pass_handle) return true;
            if (depth_prepass_pass_handle != other.depth_prepass_pass_handle) return false;
            if (depth_prepass_program < other.depth_prepass_program) return true;
            if (depth_prepass_program > other.depth_prepass_program) return false;
            if (hgl::mtl::LessMaterialPipelineConfig(pipeline_config,
                                                           other.pipeline_config))
                return true;
            if (hgl::mtl::LessMaterialPipelineConfig(other.pipeline_config,
                                                           pipeline_config))
                return false;
            return depth_prepass_role < other.depth_prepass_role;
        }

        bool operator==(const ShaderProgramPipelineKey& other) const
        {
            return shader_program == other.shader_program
                && pipeline == other.pipeline
                && pipeline_handle == other.pipeline_handle
                && depth_prepass_pipeline == other.depth_prepass_pipeline
                && depth_prepass_pipeline_handle == other.depth_prepass_pipeline_handle
                && depth_prepass_pass_handle == other.depth_prepass_pass_handle
                && depth_prepass_program == other.depth_prepass_program
                && pipeline_config == other.pipeline_config
                && depth_prepass_role == other.depth_prepass_role;
        }
    };

    struct ShaderProgramPipelineKeyHash
    {
        size_t operator()(const ShaderProgramPipelineKey &key) const noexcept
        {
            hgl::hash::FNV1aHasher64 h;

            h << reinterpret_cast<uintptr_t>(key.shader_program)
              << reinterpret_cast<uintptr_t>(key.pipeline)
              << key.pipeline_handle.LowWord()
              << key.pipeline_handle.HighWord()
              << reinterpret_cast<uintptr_t>(key.depth_prepass_pipeline)
              << key.depth_prepass_pipeline_handle.LowWord()
              << key.depth_prepass_pipeline_handle.HighWord()
              << key.depth_prepass_pass_handle.LowWord()
              << key.depth_prepass_pass_handle.HighWord()
              << reinterpret_cast<uintptr_t>(key.depth_prepass_program)
              << hgl::mtl::HashMaterialPipelineConfig(key.pipeline_config)
              << static_cast<uint32_t>(key.depth_prepass_role);

            return static_cast<size_t>(h.Result());
        }
    };
}//namespace hgl::ecs
