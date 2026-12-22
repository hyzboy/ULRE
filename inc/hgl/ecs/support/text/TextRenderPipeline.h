#pragma once

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/mtl/ShaderBufferSources.h>

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/ecs/render/FamilyPresentationFacts.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/scene/font/TextLayout.h>
#include<hgl/scene/font/FontSourceRegistry.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/mtl/RenderLayer.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/render/vulkan/buffer/ArrayView.h>
#include<hgl/render/vulkan/buffer/BufferRangePool.h>
#include<cstdint>
#include<unordered_map>
#include<vector>
#include<memory>
#include<limits>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/render/vulkan/ResourceIdentity.h>

namespace hgl::scene
{
    class RenderContext;
    class GraphicsContext;
    class FontSource;
    class TileFont;
    class ShaderProgramManager;
}

namespace hgl
{
    namespace scene
    {
        class DescriptorBindingSet;
    }

    namespace ecs
    {
        class ECSContext;
        class TextComponent;

        /**
         * 文本资源分桶键：(字体源, 渲染分段)。同一字体用于不同层级时，
         * 必须拆分出独立的 RenderResources——其 Generation Range 存的是
         * "本层级的排版输出"，若两层共享一份资源会互相覆盖。
         */
        struct TextLayerKey
        {
            hgl::FontAggregateHandle font_handle;
            ::hgl::mtl::RenderLayer layer = ::hgl::mtl::RenderLayer::UI2D;

            bool operator==(const TextLayerKey& o) const
            {
                return font_handle == o.font_handle && layer == o.layer;
            }
        };

        /// UI2D text (regular and HUD) shares the Text family; final debug/stat
        /// overlay text stays distinct and ordered after UI2D.
        inline presentation::PresentationFamily GetTextPresentationFamily(
            const ::hgl::mtl::RenderLayer layer) noexcept
        {
            return layer == ::hgl::mtl::RenderLayer::Overlay
                ? presentation::PresentationFamily::StatText
                : presentation::PresentationFamily::Text;
        }

        struct TextLayerKeyHash
        {
            size_t operator()(const TextLayerKey& k) const noexcept
            {
                const size_t index = static_cast<size_t>(k.font_handle.Index());
                const size_t gen   = static_cast<size_t>(k.font_handle.Generation());

                return (index * 0x9E3779B97F4A7C15ull)
                     ^ (gen * 0xC2B2AE3D27D4EB4Full)
                     ^ (static_cast<size_t>(k.layer) * 0x165667B19E3779F9ull);
            }
        };

        class TextRenderPipeline : public RenderPipelineBase
        {
        public:
            /**
             * 一个不可变文本发布代际。
             *
             * 四张表（CharInfo/CharStyle/CharInstance/MeshDrawParams）按对齐打包进同一个
             * BufferRangePool Range，共享一个资源身份与一次提交/退休；绘制期只从同一
             * 快照读取计数与 BDA 地址。
             */
            struct TextGPUGeneration
            {
                ::hgl::render::vulkan::BufferRangeHandle range;
                VkDeviceSize info_offset = 0;
                VkDeviceSize style_offset = 0;
                VkDeviceSize instance_offset = 0;
                VkDeviceSize params_offset = 0;
                VkDeviceSize info_bytes = 0;
                VkDeviceSize style_bytes = 0;
                VkDeviceSize instance_bytes = 0;
                VkDeviceSize params_bytes = 0;
                uint32_t info_count = 0;
                uint32_t style_count = 0;
                uint32_t instance_count = 0;
                uint32_t char_count = 0;
            };

        private:
            // W7 统一：类静态成员 kName（Line/Text/Primitive 三管线同模式）
            static const AnsiString kName;

            struct RenderResources
            {
                /// b4b：图集壳体**非拥有**观察指针（所有权在 `FontSourceRegistry`）。
                /// 每次取用时从注册表刷新（`PeekTileFont`），不在这里持有销毁权。
                scene::TileFont* tile_font = nullptr;

                /// 本资源桶对应的字体聚合体身份（teardown 时用来归还壳体）。
                hgl::FontAggregateHandle font_handle;
                ::hgl::render::vulkan::ShaderProgram* material = nullptr;
                ::hgl::render::vulkan::Pipeline* pipeline = nullptr;

                /// 管线的本体身份：绘制前据此登记 Read 用途（裸指针退休侧不可见）。
                PipelineHandle pipeline_handle;

                /// `pipeline` 是**按 ::hgl::render::vulkan::RenderPass 建**的（`VkPipelineRenderingCreateInfo` 里带着该
                /// pass 的颜色附件数量/格式与深度格式，见 `::hgl::render::vulkan::RenderPass::CreatePipelineForProgram`）
                /// ⇒ 换 pass 必须换管线。此处记录建它时的 pass，绘制前判等重建。
                ::hgl::render::vulkan::RenderPass* pipeline_render_pass = nullptr;

                /// EDS 1/2/3：管线不带渲染状态 ⇒ 建管线时的那份配置留在这里，绘制期下发
                ///（见 `inc/hgl/render/vulkan/pipeline/VKPipeline.h`；`MakeAlpha2DConfig()`：2D overlay + alpha blend）。
                ::hgl::mtl::MaterialPipelineConfig pipeline_config{};
                scene::MaterialTextureConfigurationAllocation
                    texture_configuration;
                ::hgl::render::vulkan::Buffer* material_instance_addresses_buffer =
                    nullptr;
                uint64_t texture_pool_base = 0;
                uint32_t bindless_atlas_handle = 0;

                TextGPUGeneration generation;
                uint64_t published_generation = 0;

                std::vector<scene::layout::CharStyle> styles;   ///<收集的所有组件样式（GPU路径用）
                scene::U32CharSet chars_sets;                   ///<当前字体图集中已注册字符合集（供字库图集逐帧淘汰）

                uint32_t last_draw_char_count = 0;
                uint32_t last_string_count = 0;
            };

            struct BatchInput
            {
                hgl::FontAggregateHandle font_handle;
                ::hgl::mtl::RenderLayer render_layer = ::hgl::mtl::RenderLayer::UI2D;
                std::vector<TextComponent*> texts;
                std::vector<scene::layout::CharStyle> styles;   ///<批次内所有组件的样式（去重后）
                std::vector<uint16_t> style_ids;                ///<与 texts 平行的 style_id 表
                uint32_t total_chars = 0;
                bool dirty = false;
                bool processed = false;                         ///<本帧布局已完整消费该批次变更（RunSync 据此清除组件脏位）
            };

            ECSContext* world = nullptr;
            scene::RenderContext* render_context = nullptr;

            std::unordered_map<TextLayerKey, RenderResources, TextLayerKeyHash> resources_by_font;

            uint32_t prepared_frame_index = std::numeric_limits<uint32_t>::max();
            ValueArray<TextComponent *> frame_texts;    ///< T2-c：池活跃集视图（裸指针）
            std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash> frame_inputs;
            scene::GraphicsContext* frame_graphics_context = nullptr;
            scene::ShaderProgramManager* frame_material_manager = nullptr;
            ::hgl::render::vulkan::RenderPass* frame_render_pass = nullptr;

            /// 当前生效的 ::hgl::render::vulkan::RenderPass（取 `world->Environment().GetRenderTarget()`，绘制/建管线期都按它判等）
            ::hgl::render::vulkan::RenderPass* ResolveActiveRenderPass() const;
            ::hgl::render::vulkan::Device* frame_device = nullptr;
            ::hgl::render::vulkan::IRenderTarget* frame_render_target = nullptr;

        public:
            TextRenderPipeline() = default;
            ~TextRenderPipeline() override;

            void SetWorld(ECSContext* w) { world = w; }
            void SetRenderContext(scene::RenderContext* ctx) { render_context = ctx; }

            const AnsiString&   GetName()  const override;
            ECSContext*         GetWorld() const override;

            bool PrepareFrame() override;
            void RunCollect()   override;
            void RunBuild()     override;
            void RunSync()      override;
            void Render(::hgl::render::vulkan::RenderCmdBuffer* cmd) override;

            /// 只提交指定渲染分段的文本（UI2D → TextRenderSystem，
            /// Overlay → TextOverlayRenderSystem）。虚拟 Render 默认提交 UI2D。
            void RenderLayer(::hgl::render::vulkan::RenderCmdBuffer* cmd, ::hgl::mtl::RenderLayer layer);

            /// L3-4c：字体层资源 teardown。只有设备静默已证明或已丢失才真正销毁
            /// GPU 缓冲/材质引用；否则整体保留并记录（leak-and-report，可重试）。
            void Shutdown()     override;

            bool IsTeardownDeferred() const { return teardown_deferred_; }

            /// 测试/诊断：观察某个字体桶当前已发布版本与三表容量，不改变资源状态。
            struct TextResourceStats
            {
                uint32_t draw_char_count = 0u;
                uint32_t char_info_capacity = 0u;
                uint32_t char_style_capacity = 0u;
                uint32_t char_instance_capacity = 0u;
                uint32_t retired_ssbo_count = 0u;
                uint32_t reusable_ssbo_count = 0u;
                uint32_t range_block_count = 0u;
                uint32_t range_retiring_count = 0u;
                uint32_t range_blocked_count = 0u;
                uint64_t range_allocated_bytes = 0u;
                uint64_t range_free_bytes = 0u;
                uint64_t range_block_creations = 0u;
                uint64_t range_allocation_failures = 0u;
                uint64_t published_generation = 0u;
            };
            bool GetResourceStats(hgl::FontAggregateHandle font_handle,
                                  ::hgl::mtl::RenderLayer layer,
                                  TextResourceStats &out) const;
            bool GetPresentationFacts(hgl::FontAggregateHandle font_handle,
                                      ::hgl::mtl::RenderLayer layer,
                                      presentation::FamilyPresentationFacts &out) const;
            void CollectPresentationFacts(
                ValueArray<presentation::FamilyPresentationFacts> &out) const;

            /// 测试接缝：下一次事务中令指定表（0=CharInfo, 1=CharStyle, 2=CharInstance）
            /// 的候选准备失败一次，随后自动复位；用于验证三表原子发布与重试。
            void FailNextTextSSBORebuildForTesting(int table_index) { fail_next_rebuild_table_ = table_index; }

        private:
            /// 拆除一次资源表；`force` 为 false 时在缺少完成证明的情况下拒绝。
            bool TeardownResources(bool force);

            bool teardown_deferred_ = false;
            uint32_t teardown_pending_layers_ = 0;
            int fail_next_rebuild_table_ = -1;
            ::hgl::render::vulkan::BufferRangePool range_pool_;

            RenderResources* GetOrCreateResources(const TextLayerKey& key, uint32_t estimate_chars);
            bool EnsureRangePool(::hgl::render::vulkan::Device *device);

            bool PrepareFrameResources(scene::GraphicsContext*& graphics_context,
                                       scene::ShaderProgramManager*& material_manager,
                                       ::hgl::render::vulkan::RenderPass*& render_pass,
                                       ::hgl::render::vulkan::Device*& device,
                                       ::hgl::render::vulkan::IRenderTarget*& render_target);

            void BuildInputs(ValueArray<TextComponent *> &texts,
                             std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash>& inputs);

            void ProcessInputs(std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash>& inputs,
                               ::hgl::render::vulkan::RenderPass* render_pass,
                               ::hgl::render::vulkan::Device* device);

            void ClearChanges(const ValueArray<TextComponent *> &texts);
        };
    }
}
