#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/graph/font/TextLayout.h>
#include<hgl/graph/font/FontSourceRegistry.h>
#include<hgl/graph/module/SSBOBufferRegistry.h>
#include<hgl/mtl/RenderLayer.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/vk/buffer/ArrayView.h>
#include<cstdint>
#include<unordered_map>
#include<vector>
#include<memory>
#include<limits>

namespace hgl
{
    namespace graph
    {
        class RenderContext;
        class GraphicsContext;
        class RenderPass;
        class IRenderTarget;
        class VulkanDevice;
        class FontSource;
        class TileFont;
        class ShaderProgram;
        class DescriptorBindingSet;
        class Pipeline;
        class Sampler;
        class DeviceBuffer;
        class ShaderProgramManager;
        class RenderCmdBuffer;
    }

    namespace ecs
    {
        class ECSContext;
        class TextComponent;

        /**
         * 文本资源分桶键：(字体源, 渲染分段)。同一字体用于不同层级时，
         * 必须拆分出独立的 RenderResources——其 SSBO 三表 / mesh_draw_params
         * 存的是"本层级的排版输出"，若两层共享一份资源会互相覆盖。
         */
        struct TextLayerKey
        {
            hgl::FontAggregateHandle font_handle;
            graph::mtl::RenderLayer layer = graph::mtl::RenderLayer::UI2D;

            bool operator==(const TextLayerKey& o) const
            {
                return font_handle == o.font_handle && layer == o.layer;
            }
        };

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
             * L3-text-watermark：被替换下来的 Text SSBO + 它的有界退休阈值。
             *
             * 为什么需要 `ready_epoch`：`FlushRetiredSSBOs` 原先只在「设备静默已证明
             * 或设备已丢失」时销毁。连续渲染循环里静默态几乎等不到 ⇒ 每次高频扩容
             * （字符数/样式数/实例数增长都会重建 SSBO）都把旧 buffer 挂成永久残留，
             * 只有关闭期才真正释放。改为按**已成功提交序号 + 余量**排期，回收只看
             * 「已证明完成」水位线，与 `MaterialTextureConfigurationRetireEpoch` 同口径。
             *
             * 公开只是为了同文件的扩容辅助模板（`RebuildTextSSBO`）能命名它；
             * 它不是对外契约，外部不要据此推断任何生命周期承诺。
             */
            struct RetiredTextSSBO
            {
                graph::DeviceBuffer *buffer = nullptr;

                /// 最早可销毁的「已成功提交」计数（R3-G 口径）。
                /// `UINT64_MAX` = 无凭据 ⇒ 永久挂起，只在静默已证明/设备丢失时释放。
                uint64_t ready_epoch = UINT64_MAX;
            };

        private:
            // W7 统一：类静态成员 kName（Line/Text/Primitive 三管线同模式）
            static const AnsiString kName;

            struct RenderResources
            {
                /// b4b：图集壳体**非拥有**观察指针（所有权在 `FontSourceRegistry`）。
                /// 每次取用时从注册表刷新（`PeekTileFont`），不在这里持有销毁权。
                graph::TileFont* tile_font = nullptr;

                /// 本资源桶对应的字体聚合体身份（teardown 时用来归还壳体）。
                hgl::FontAggregateHandle font_handle;
                graph::ShaderProgram* material = nullptr;
                graph::Pipeline* pipeline = nullptr;

                /// 管线的本体身份：绘制前据此登记 Read 用途（裸指针退休侧不可见）。
                PipelineHandle pipeline_handle;

                /// `pipeline` 是**按 RenderPass 建**的（`VkPipelineRenderingCreateInfo` 里带着该
                /// pass 的颜色附件数量/格式与深度格式，见 `RenderPass::CreatePipelineForProgram`）
                /// ⇒ 换 pass 必须换管线。此处记录建它时的 pass，绘制前判等重建。
                graph::RenderPass* pipeline_render_pass = nullptr;

                /// EDS 1/2/3：管线不带渲染状态 ⇒ 建管线时的那份配置留在这里，绘制期下发
                ///（见 `inc/hgl/vk/pipeline/VKPipeline.h`；`MakeAlpha2DConfig()`：2D overlay + alpha blend）。
                graph::mtl::MaterialPipelineConfig pipeline_config{};
                graph::MaterialTextureConfigurationAllocation
                    texture_configuration;
                graph::DeviceBuffer* material_instance_addresses_buffer =
                    nullptr;
                uint64_t texture_pool_base = 0;
                graph::DeviceBuffer* mesh_draw_params = nullptr;    ///<mesh per-draw 参数表（row 0——每字体单 draw）
                uint32_t bindless_atlas_handle = 0;

                // GPU path SSBOs：L1 DeviceBuffer（本管线拥有）+ L3 数组视图（写/dirty）
                graph::DeviceBuffer* char_info_buffer = nullptr;      // b14
                graph::DeviceBuffer* char_style_buffer = nullptr;     // b15
                graph::DeviceBuffer* char_instance_buffer = nullptr;  // b16
                std::unique_ptr<graph::ArrayView<graph::layout::TextCharInfo>> char_info_view;
                std::unique_ptr<graph::ArrayView<graph::layout::CharStyle>>    char_style_view;
                std::unique_ptr<graph::ArrayView<graph::layout::CharInstance>> char_instance_view;


                std::vector<graph::layout::CharStyle> styles;   ///<收集的所有组件样式（GPU路径用）
                graph::U32CharSet chars_sets;                   ///<当前字体图集中已注册字符合集（供字库图集逐帧淘汰）

                uint32_t last_draw_char_count = 0;
                uint32_t last_string_count = 0;

                /// L3-4b / L3-text-watermark：被替换下来的旧 SSBO。
                ///
                /// 仍可能被在飞命令读取，因此销毁有**两条放行证据**（取并集）：
                ///   · 已证明完成水位越过该条目自己的 `ready_epoch`（运行期主路径）；
                ///   · 设备静默已证明或设备已丢失（关闭期/丢设备时的一次性排空）。
                /// 见 `FlushRetiredSSBOs`。
                ValueArray<RetiredTextSSBO> retired_ssbo;
            };

            struct BatchInput
            {
                hgl::FontAggregateHandle font_handle;
                graph::mtl::RenderLayer render_layer = graph::mtl::RenderLayer::UI2D;
                std::vector<TextComponent*> texts;
                std::vector<graph::layout::CharStyle> styles;   ///<批次内所有组件的样式（去重后）
                std::vector<uint16_t> style_ids;                ///<与 texts 平行的 style_id 表
                uint32_t total_chars = 0;
                bool dirty = false;
                bool processed = false;                         ///<本帧布局已完整消费该批次变更（RunSync 据此清除组件脏位）
            };

            ECSContext* world = nullptr;
            graph::RenderContext* render_context = nullptr;

            std::unordered_map<TextLayerKey, RenderResources, TextLayerKeyHash> resources_by_font;

            uint32_t prepared_frame_index = std::numeric_limits<uint32_t>::max();
            ValueArray<TextComponent *> frame_texts;    ///< T2-c：池活跃集视图（裸指针）
            std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash> frame_inputs;
            graph::GraphicsContext* frame_graphics_context = nullptr;
            graph::ShaderProgramManager* frame_material_manager = nullptr;
            graph::RenderPass* frame_render_pass = nullptr;

            /// 当前生效的 RenderPass（取 `world->Environment().GetRenderTarget()`，绘制/建管线期都按它判等）
            graph::RenderPass* ResolveActiveRenderPass() const;
            graph::VulkanDevice* frame_device = nullptr;
            graph::IRenderTarget* frame_render_target = nullptr;

        public:
            TextRenderPipeline() = default;
            ~TextRenderPipeline() override;

            void SetWorld(ECSContext* w) { world = w; }
            void SetRenderContext(graph::RenderContext* ctx) { render_context = ctx; }

            const AnsiString&   GetName()  const override;
            ECSContext*         GetWorld() const override;

            bool PrepareFrame() override;
            void RunCollect()   override;
            void RunBuild()     override;
            void RunSync()      override;
            void Render(graph::RenderCmdBuffer* cmd) override;

            /// 只提交指定渲染分段的文本（UI2D → TextRenderSystem，
            /// Overlay → TextOverlayRenderSystem）。虚拟 Render 默认提交 UI2D。
            void RenderLayer(graph::RenderCmdBuffer* cmd, graph::mtl::RenderLayer layer);

            /// L3-4c：字体层资源 teardown。只有设备静默已证明或已丢失才真正销毁
            /// GPU 缓冲/材质引用；否则整体保留并记录（leak-and-report，可重试）。
            void Shutdown()     override;

            bool IsTeardownDeferred() const { return teardown_deferred_; }

        private:
            /// 拆除一次资源表；`force` 为 false 时在缺少完成证明的情况下拒绝。
            bool TeardownResources(bool force);

            bool teardown_deferred_ = false;
            uint32_t teardown_pending_layers_ = 0;

            RenderResources* GetOrCreateResources(const TextLayerKey& key, uint32_t estimate_chars);

            bool PrepareFrameResources(graph::GraphicsContext*& graphics_context,
                                       graph::ShaderProgramManager*& material_manager,
                                       graph::RenderPass*& render_pass,
                                       graph::VulkanDevice*& device,
                                       graph::IRenderTarget*& render_target);

            void BuildInputs(ValueArray<TextComponent *> &texts,
                             std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash>& inputs);

            void ProcessInputs(std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash>& inputs,
                               graph::RenderPass* render_pass,
                               graph::VulkanDevice* device);

            void ClearChanges(const ValueArray<TextComponent *> &texts);

            /// L3-4b / L3-text-watermark：销毁所有已确认安全的被替换 SSBO。
            ///
            /// 两条放行证据取并集：条目自己的 `ready_epoch` 已被**已证明完成**水位线
            /// 越过（运行期主路径），或设备静默已证明/已丢失（关闭期一次性排空）。
            /// 无凭据时一条都不放行（fail-closed：宁可留着，也不释放仍被读取的内存）。
            void FlushRetiredSSBOs(graph::VulkanDevice* device);
        };
    }
}
