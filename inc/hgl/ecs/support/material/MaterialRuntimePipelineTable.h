#pragma once

#include<hgl/CoreType.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/vk/VKRenderPass.h>
#include<hgl/shader/contract/GpuCullContract.h>
#include<hgl/type/UnorderedMap.h>

namespace hgl::graph
{
    class Pipeline;
    class RenderPass;
    class ShaderProgram;
}//namespace hgl::graph

namespace hgl::ecs
{
    using MaterialDepthPrepassRole =
        hgl::shader::contract::MaterialDepthPrepassRole;

    inline MaterialDepthPrepassRole ClassifyMaterialDepthPrepassRole(
        const graph::mtl::ResolvedMaterialRenderState &state,
        const bool is_triangle_primitive) noexcept
    {
        const auto &config = state.pipeline_config;
        if(!is_triangle_primitive
            || config.render_layer!=graph::mtl::RenderLayer::Scene
            || !config.depth_test
            || !config.depth_write
            || config.alpha_blend
            || config.overlay
            || config.wireframe)
            return MaterialDepthPrepassRole::None;

        return state.alpha_test || state.dither
            ? MaterialDepthPrepassRole::AlphaTestDepth
            : MaterialDepthPrepassRole::OpaqueDepthOnly;
    }

    inline graph::mtl::MaterialPipelineConfig MakeDepthPrepassPipelineConfig(
        const graph::mtl::MaterialPipelineConfig &source)
    {
        graph::mtl::MaterialPipelineConfig config = source;
        config.depth_test = true;
        config.depth_write = true;
        config.alpha_blend = false;
        config.overlay = false;
        config.wireframe = false;
        config.render_layer = graph::mtl::RenderLayer::Scene;
        return config;
    }

    /**
     * 每实例 × 每 Shading Group 的当前 pass 管线缓存。
     *
     * 为什么存在：collect 阶段按当前 pass 解析出管线，紧随其后的 batch 消费同一 pass 的结果。
     * 这份缓存原先是 `MaterialRuntimeSlot` 上的两个指针（`runtime_pipeline_pass` / `runtime_pipeline`）——
     * 按「**每 pass 解析产物不入行，落世界侧旁表**（键 = 该实例）」的既定规则移到这里，
     * slot 才能变成全 POD、行宽才能冻结（B5 标题里的「行宽定稿」）。
     *
     * 每个 pass 独立保存各组，阴影收集不能覆盖主帧重放所需的管线。
     * 同一实体的不同组互不覆盖，Clear 一次摘除该实体的全部 pass 与组。
     * program 仅为本 pass 的借用产物，不作为持久身份或缓存键。
     *
     * 归属：**世界级**（`ECSContext` 持有）。清理：`InvalidateEntityRuntimePipeline` /
     * `DestroySlot` / 实体销毁路径。
     */
    class MaterialRuntimePipelineTable
    {
    public:

        struct Entry
        {
            graph::RenderPass *pass     = nullptr;
            graph::Pipeline   *pipeline = nullptr;
            graph::ShaderProgram *program = nullptr;

            /// 管线代际身份（P2-5）。本表是**跨帧缓存**，`pipeline` 是缓存值；
            /// 句柄让「缓存是否仍指向同一根管线」可判定 —— 管线被释放/重建后
            /// `Get()` 返回 nullptr，调用方重新解析，不会静默用错管线。
            PipelineHandle pipeline_handle;

            /// EDS 1/2/3：管线对象**不保存**渲染状态（见 `inc/hgl/vk/pipeline/VKPipeline.h`），
            /// 解析时得到的 `MaterialPipelineConfig` 必须与管线一起存下来 —— 它就是
            /// 「本实例在本 pass 下的动态渲染状态」的唯一来源，绘制期由批次带给
            /// `RenderCmdBuffer::ApplyPipelineState`。
            graph::mtl::MaterialPipelineConfig config;

            graph::Pipeline *depth_prepass_pipeline = nullptr;
            PipelineHandle depth_prepass_pipeline_handle;
            graph::ShaderProgram *depth_prepass_program = nullptr;
            graph::mtl::MaterialPipelineConfig depth_prepass_config;
            MaterialDepthPrepassRole depth_prepass_role =
                MaterialDepthPrepassRole::None;
        };

        /// 登记本实例的指定组在 `pass` 下解析出的管线与配套渲染状态
        void Set(EntityID id, graph::RenderPass *pass, graph::Pipeline *pipeline,
                 const graph::mtl::MaterialPipelineConfig &config, uint32_t shading_group = 0,
                 graph::ShaderProgram *program = nullptr)
        {
            Entry &entry = entries[id][pass][shading_group];
            entry.pass = pass;
            entry.pipeline = pipeline;
            entry.pipeline_handle = pass ? pass->HandleOfPipeline(pipeline) : PipelineHandle();
            entry.program = program;
            entry.config = config;
        }

        void SetDepthPrepass(EntityID id, graph::RenderPass *pass,
                             MaterialDepthPrepassRole role,
                             graph::Pipeline *depth_prepass_pipeline,
                             graph::ShaderProgram *depth_prepass_program,
                             const graph::mtl::MaterialPipelineConfig &config,
                             uint32_t shading_group = 0)
        {
            Entry &entry = entries[id][pass][shading_group];
            entry.pass = pass;
            entry.depth_prepass_role = role;
            entry.depth_prepass_pipeline = depth_prepass_pipeline;
            entry.depth_prepass_pipeline_handle =
                pass ? pass->HandleOfPipeline(depth_prepass_pipeline) : PipelineHandle();
            entry.depth_prepass_program = depth_prepass_program;
            entry.depth_prepass_config = config;
        }

        graph::ShaderProgram *GetProgram(EntityID id, graph::RenderPass *pass,
                                          uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->program : nullptr;
        }

        /// 取本实例在 `pass` 下的管线；未登记 / pass 不匹配 / 句柄已失效 ⇒ nullptr
        graph::Pipeline *Get(EntityID id, graph::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? ValidatePipeline(*entry, entry->pipeline_handle) : nullptr;
        }

        /// 取本实例在 `pass` 下的动态渲染状态；未登记 / pass 不匹配 ⇒ 默认配置
        ///（此时 `Get` 也必然返回 nullptr，该图元根本不会进批）。
        graph::mtl::MaterialPipelineConfig GetConfig(EntityID id, graph::RenderPass *pass,
                                                     uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);

            return entry ? entry->config : graph::mtl::MaterialPipelineConfig{};
        }

        MaterialDepthPrepassRole GetDepthPrepassRole(
            EntityID id, graph::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_role
                         : MaterialDepthPrepassRole::None;
        }

        graph::Pipeline *GetDepthPrepassPipeline(
            EntityID id, graph::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? ValidatePipeline(*entry, entry->depth_prepass_pipeline_handle,
                                            entry->depth_prepass_pipeline)
                         : nullptr;
        }

        graph::ShaderProgram *GetDepthPrepassProgram(
            EntityID id, graph::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_program : nullptr;
        }

        graph::mtl::MaterialPipelineConfig GetDepthPrepassConfig(
            EntityID id, graph::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_config
                         : graph::mtl::MaterialPipelineConfig{};
        }

        /// 摘除（实体销毁 / 管线失效时调用；未登记则忽略）
        void Clear(EntityID id) { entries.DeleteByKey(id); }

        /// 诊断/测试用：取缓存条目原始内容（含句柄）；未登记返回 nullptr。
        const Entry *GetEntry(EntityID id, graph::RenderPass *pass, uint32_t shading_group = 0) const
        {
            return FindEntry(id, pass, shading_group);
        }

    private:

        UnorderedMap<EntityID, UnorderedMap<graph::RenderPass *, UnorderedMap<uint32_t, Entry>>> entries;

        /// 缓存值 → 对外结果。句柄有效时必须以通道的解析为准：
        /// 解析为空（管线已释放/通道已析构）或解析到别的管线（行号被复用）⇒ 一律 nullptr，
        /// 让调用方重新解析，而不是把旧指针交给绘制。
        graph::Pipeline *ValidatePipeline(const Entry &entry,
                                          const PipelineHandle handle,
                                          graph::Pipeline *cached = nullptr) const
        {
            graph::Pipeline *value = cached ? cached : entry.pipeline;

            if (!handle.IsValid())
                return value;   // 无句柄（未走通道登记的路径）：沿用改造前的直接读缓存

            if (!entry.pass)
                return nullptr;

            graph::Pipeline *resolved = entry.pass->ResolvePipeline(handle);
            return (resolved == value) ? resolved : nullptr;
        }

        const Entry *FindEntry(EntityID id, graph::RenderPass *pass, uint32_t shading_group) const
        {
            const auto *passes = entries.GetValuePointer(id);
            const auto *groups = passes ? passes->GetValuePointer(pass) : nullptr;
            const Entry *entry = groups ? groups->GetValuePointer(shading_group) : nullptr;
            return entry && entry->pass == pass ? entry : nullptr;
        }
    };
}//namespace hgl::ecs
