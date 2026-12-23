#pragma once

#include<hgl/log/LogModules.h>
#include<hgl/mtl/MtlIncludes.h>

#include<hgl/CoreType.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/scene/module/RenderPassManager.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/shader/contract/GpuCullContract.h>
#include<hgl/type/UnorderedMap.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::ecs
{
    using MaterialDepthPrepassRole =
        hgl::shader::contract::MaterialDepthPrepassRole;

    inline MaterialDepthPrepassRole ClassifyMaterialDepthPrepassRole(
        const ::hgl::mtl::ResolvedMaterialRenderState &state,
        const bool is_triangle_primitive) noexcept
    {
        const auto &config = state.pipeline_config;
        if(!is_triangle_primitive
            || config.render_layer!=::hgl::mtl::RenderLayer::Scene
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

    inline ::hgl::mtl::MaterialPipelineConfig MakeDepthPrepassPipelineConfig(
        const ::hgl::mtl::MaterialPipelineConfig &source)
    {
        ::hgl::mtl::MaterialPipelineConfig config = source;
        config.depth_test = true;
        config.depth_write = true;
        config.alpha_blend = false;
        config.overlay = false;
        config.wireframe = false;
        config.render_layer = ::hgl::mtl::RenderLayer::Scene;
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
     * `program` 仅为本 pass 的非拥有别名；深度预通道若独立获取 program，则由本表
     * 持有该次管理器借用，并在条目替换或清理时归还。
     *
     * 归属：**世界级**（`ECSContext` 持有）。清理：`InvalidateEntityRuntimePipeline` /
     * `DestroySlot` / 实体销毁路径。
     */
    class MaterialRuntimePipelineTable
    {
    public:

        using PipelineStore = hgl::ResourceControlStore<PipelineTag, ::hgl::render::vulkan::Pipeline>;

        struct PipelineBorrow
        {
            scene::RenderPassBorrow pass;
            ::hgl::render::vulkan::RenderPass::PipelineBorrow pipeline;

            PipelineBorrow() = default;
            PipelineBorrow(const PipelineBorrow &) = delete;
            PipelineBorrow &operator=(const PipelineBorrow &) = delete;
            PipelineBorrow(PipelineBorrow &&other) noexcept
                : pass(static_cast<scene::RenderPassBorrow &&>(other.pass)),
                  pipeline(static_cast<::hgl::render::vulkan::RenderPass::PipelineBorrow &&>(other.pipeline)) {}
            PipelineBorrow &operator=(PipelineBorrow &&other) noexcept
            {
                if (this != &other)
                {
                    pipeline.Reset();
                    pass.Reset();
                    pass = static_cast<scene::RenderPassBorrow &&>(other.pass);
                    pipeline = static_cast<::hgl::render::vulkan::RenderPass::PipelineBorrow &&>(other.pipeline);
                }
                return *this;
            }
            explicit operator bool() const { return bool(pass) && bool(pipeline); }
            ::hgl::render::vulkan::Pipeline *Get() const { return pipeline.Get(); }
            PipelineHandle GetHandle() const { return pipeline.GetHandle(); }
        };

        struct Entry
        {
            ::hgl::render::vulkan::ShaderProgram *program = nullptr;
            RenderPassHandle pass_handle;
            PipelineHandle pipeline_handle;
            SharedPtr<PipelineStore> pipeline_store;

            /// EDS 1/2/3：管线对象**不保存**渲染状态（见 `inc/hgl/render/vulkan/pipeline/VKPipeline.h`），
            /// 解析时得到的 `MaterialPipelineConfig` 必须与管线一起存下来 —— 它就是
            /// 「本实例在本 pass 下的动态渲染状态」的唯一来源，绘制期由批次带给
            /// `RenderCmdBuffer::ApplyPipelineState`。
            ::hgl::mtl::MaterialPipelineConfig config;

            PipelineHandle depth_prepass_pipeline_handle;
            RenderPassHandle depth_prepass_pass_handle;
            SharedPtr<PipelineStore> depth_prepass_pipeline_store;
            ::hgl::render::vulkan::ShaderProgram *depth_prepass_program = nullptr;
            // 非空仅表示本条目拥有一次独立管理器借用。
            scene::ShaderProgramManager *depth_prepass_program_manager = nullptr;
            ::hgl::mtl::MaterialPipelineConfig depth_prepass_config;
            MaterialDepthPrepassRole depth_prepass_role =
                MaterialDepthPrepassRole::None;
        };

        /// 登记本实例的指定组在 `pass` 下解析出的管线与配套渲染状态
        void Set(EntityID id, ::hgl::render::vulkan::RenderPass *pass, scene::RenderPassManager *manager,
                 ::hgl::render::vulkan::Pipeline *pipeline,
                 const ::hgl::mtl::MaterialPipelineConfig &config, uint32_t shading_group = 0,
                 ::hgl::render::vulkan::ShaderProgram *program = nullptr)
        {
            Entry &entry = entries[id][pass][shading_group];
            entry.pass_handle = manager ? manager->HandleOf(pass) : RenderPassHandle();
            auto pass_borrow = manager ? manager->BorrowRenderPass(entry.pass_handle)
                                       : scene::RenderPassBorrow();
            entry.pipeline_handle = pass_borrow && pass_borrow.Get() == pass
                ? pass_borrow->HandleOfPipeline(pipeline) : PipelineHandle();
            entry.pipeline_store = entry.pipeline_handle.IsValid()
                ? pass_borrow->pipeline_slots.ShareControlStore() : SharedPtr<PipelineStore>();
            if (pipeline && (!entry.pipeline_handle.IsValid() || !entry.pass_handle.IsValid()))
                MLogWarningF(ECSCore,"[MaterialRuntimePipelineTable] Unregistered forward pipeline or pass");
            entry.program = program;
            entry.config = config;
        }

        void SetDepthPrepass(EntityID id, ::hgl::render::vulkan::RenderPass *pass,
                             scene::RenderPassManager *manager,
                             MaterialDepthPrepassRole role, ::hgl::render::vulkan::RenderPass *depth_pass,
                             RenderPassHandle depth_pass_handle,
                             ::hgl::render::vulkan::Pipeline *depth_prepass_pipeline,
                             ::hgl::render::vulkan::ShaderProgram *depth_prepass_program,
                             const ::hgl::mtl::MaterialPipelineConfig &config,
                             uint32_t shading_group = 0,
                             scene::ShaderProgramManager *owned_program_manager = nullptr)
        {
            Entry &entry = entries[id][pass][shading_group];
            ReleaseDepthPrepassProgram(entry);
            entry.depth_prepass_role = role;
            auto depth_pass_borrow = manager ? manager->BorrowRenderPass(depth_pass_handle)
                                             : scene::RenderPassBorrow();
            entry.depth_prepass_pipeline_handle =
                depth_pass_borrow && depth_pass_borrow.Get() == depth_pass
                    ? depth_pass_borrow->HandleOfPipeline(depth_prepass_pipeline) : PipelineHandle();
            entry.depth_prepass_pass_handle = entry.depth_prepass_pipeline_handle.IsValid()
                ? depth_pass_handle : RenderPassHandle();
            entry.depth_prepass_pipeline_store = entry.depth_prepass_pipeline_handle.IsValid()
                ? depth_pass_borrow->pipeline_slots.ShareControlStore() : SharedPtr<PipelineStore>();
            if (depth_prepass_pipeline && (!entry.depth_prepass_pipeline_handle.IsValid()
                                           || !depth_pass_handle.IsValid()))
                MLogWarningF(ECSCore,"[MaterialRuntimePipelineTable] Unregistered depth pipeline or pass");
            entry.depth_prepass_program = depth_prepass_program;
            entry.depth_prepass_program_manager =
                depth_prepass_program ? owned_program_manager : nullptr;
            entry.depth_prepass_config = config;
        }

        ::hgl::render::vulkan::ShaderProgram *GetProgram(EntityID id, ::hgl::render::vulkan::RenderPass *pass,
                                          uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->program : nullptr;
        }

        /// 取本实例在 `pass` 下的管线；未登记 / pass 不匹配 / 句柄已失效 ⇒ nullptr
        PipelineBorrow Borrow(EntityID id, ::hgl::render::vulkan::RenderPass *pass,
                              scene::RenderPassManager *manager, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            PipelineBorrow result;
            if (!entry || !manager)
                return result;
            result.pass = manager->BorrowRenderPass(entry->pass_handle);
            if (!result.pass || result.pass.Get() != pass)
                return PipelineBorrow();
            result.pipeline = ::hgl::render::vulkan::RenderPass::PipelineBorrow::Borrow(entry->pipeline_store,
                                                                        entry->pipeline_handle);
            if (!result.pipeline)
                return PipelineBorrow();
            return result;
        }

        /// 取本实例在 `pass` 下的动态渲染状态；未登记 / pass 不匹配 ⇒ 默认配置
        ///（此时 `Get` 也必然返回 nullptr，该图元根本不会进批）。
        ::hgl::mtl::MaterialPipelineConfig GetConfig(EntityID id, ::hgl::render::vulkan::RenderPass *pass,
                                                     uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);

            return entry ? entry->config : ::hgl::mtl::MaterialPipelineConfig{};
        }

        MaterialDepthPrepassRole GetDepthPrepassRole(
            EntityID id, ::hgl::render::vulkan::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_role
                         : MaterialDepthPrepassRole::None;
        }

        PipelineBorrow BorrowDepthPrepassPipeline(
            EntityID id, ::hgl::render::vulkan::RenderPass *pass, scene::RenderPassManager *manager,
            uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            PipelineBorrow result;
            if (!entry || !manager)
                return result;
            auto source_pass = manager->BorrowRenderPass(entry->pass_handle);
            if (!source_pass || source_pass.Get() != pass)
                return result;
            result.pass = manager->BorrowRenderPass(entry->depth_prepass_pass_handle);
            if (!result.pass)
                return PipelineBorrow();
            result.pipeline = ::hgl::render::vulkan::RenderPass::PipelineBorrow::Borrow(
                entry->depth_prepass_pipeline_store, entry->depth_prepass_pipeline_handle);
            if (!result.pipeline)
                return PipelineBorrow();
            return result;
        }

        RenderPassHandle GetDepthPrepassPassHandle(
            EntityID id, ::hgl::render::vulkan::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_pass_handle : RenderPassHandle();
        }

        ::hgl::render::vulkan::ShaderProgram *GetDepthPrepassProgram(
            EntityID id, ::hgl::render::vulkan::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_program : nullptr;
        }

        ::hgl::mtl::MaterialPipelineConfig GetDepthPrepassConfig(
            EntityID id, ::hgl::render::vulkan::RenderPass *pass, uint32_t shading_group = 0) const
        {
            const Entry *entry = FindEntry(id, pass, shading_group);
            return entry ? entry->depth_prepass_config
                         : ::hgl::mtl::MaterialPipelineConfig{};
        }

        /// 摘除（实体销毁 / 管线失效时调用；未登记则忽略）
        void Clear(EntityID id)
        {
            auto *passes = entries.GetValuePointer(id);
            if (passes)
                for (auto &pass_entry : *passes)
                    for (auto &group_entry : pass_entry.second)
                        ReleaseDepthPrepassProgram(group_entry.second);

            entries.DeleteByKey(id);
        }

        void ClearAll()
        {
            for (auto &entity_entry : entries)
                for (auto &pass_entry : entity_entry.second)
                    for (auto &group_entry : pass_entry.second)
                        ReleaseDepthPrepassProgram(group_entry.second);

            entries.Clear();
        }

        /// 诊断/测试用：取缓存条目原始内容（含句柄）；未登记返回 nullptr。
        const Entry *GetEntry(EntityID id, ::hgl::render::vulkan::RenderPass *pass, uint32_t shading_group = 0) const
        {
            return FindEntry(id, pass, shading_group);
        }

    private:

        UnorderedMap<EntityID, UnorderedMap<::hgl::render::vulkan::RenderPass *, UnorderedMap<uint32_t, Entry>>> entries;

        static void ReleaseDepthPrepassProgram(Entry &entry)
        {
            if (entry.depth_prepass_program
             && entry.depth_prepass_program_manager)
                entry.depth_prepass_program_manager->Release(entry.depth_prepass_program);

            entry.depth_prepass_program = nullptr;
            entry.depth_prepass_program_manager = nullptr;
        }

        const Entry *FindEntry(EntityID id, ::hgl::render::vulkan::RenderPass *pass, uint32_t shading_group) const
        {
            const auto *passes = entries.GetValuePointer(id);
            const auto *groups = passes ? passes->GetValuePointer(pass) : nullptr;
            const Entry *entry = groups ? groups->GetValuePointer(shading_group) : nullptr;
            return entry;
        }
    };
}//namespace hgl::ecs
