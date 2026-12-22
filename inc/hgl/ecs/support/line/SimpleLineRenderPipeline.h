#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include <hgl/ecs/render/FamilyPresentationFacts.h>
#include <hgl/ecs/support/line/LineBufferCommon.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/render/vulkan/buffer/TypedArrayView.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/mtl/MeshShaderLimits.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class Geometry;
    struct GeometryDataBuffer;
    struct GeometryDrawRange;
}

namespace hgl
{
    namespace ecs
    {
        class SimpleLinesComponent;
    }
}

namespace hgl::ecs
{
    class TransformAssignmentBuffer;

    namespace detail
    {
        /// 线段缓冲单帧上限：`MeshDrawParams.vertex_count = line_count * 2` 不得溢出 uint32。
        inline constexpr uint32_t kSimpleLineMaxLines = 0x7FFFFFFFu;

        struct SimpleLineDispatchPlan
        {
            uint32_t vertex_count = 0;   ///< 本帧实际写入的顶点数（每条线段 2 个）
            uint32_t group_count  = 0;   ///< `vkCmdDrawMeshTasksEXT` 的 X 组数
        };

        /**
         * @brief 计算 SimpleLine 的派发参数并校验上限。
         *
         * 失败（返回 false）的三种情况都必须由调用方放弃本次派发：
         *  · 线段数超出 `vertex_count` 的 uint32 表示范围；
         *  · 组大小为 0 或设备 `maxComputeWorkGroupCount[0]` 不可用；
         *  · 计算出的组数超过设备单次 `vkCmdDrawMeshTasksEXT` 的 X 维上限。
         */
        inline bool ComputeSimpleLineDispatchPlan(const uint32_t line_count,
                                                  const uint32_t group_size,
                                                  const uint32_t max_group_count_x,
                                                  SimpleLineDispatchPlan &out_plan)
        {
            out_plan = SimpleLineDispatchPlan{};

            if (line_count == 0 || group_size == 0 || max_group_count_x == 0)
                return false;
            if (line_count > kSimpleLineMaxLines)
                return false;

            const uint64_t vertex_count = uint64_t(line_count) * 2ull;
            if (vertex_count > 0xFFFFFFFFull)
                return false;

            const uint64_t group_count = (uint64_t(line_count) + uint64_t(group_size) - 1ull)
                                       / uint64_t(group_size);
            if (group_count == 0 || group_count > uint64_t(max_group_count_x))
                return false;

            out_plan.vertex_count = static_cast<uint32_t>(vertex_count);
            out_plan.group_count  = static_cast<uint32_t>(group_count);
            return true;
        }
    }

    // ----------------------------------------------------------------
    // Collect statistics（与 LineCollectStats 同形：线段收集/剔除账目）
    // ----------------------------------------------------------------
    struct SimpleLineCollectStats
    {
        uint32_t total_components    = 0;
        uint32_t visible_components  = 0;
        uint32_t culled_by_visibility = 0;
        uint32_t culled_by_frustum   = 0;
        /// `lines` 为空的组件（压根没有线段可收）——不是可见性剔除，单列一项。
        uint32_t skipped_empty       = 0;

        float GetCullRatio() const
        {
            if (total_components == 0) return 0.0f;
            const uint32_t culled = culled_by_visibility + culled_by_frustum;
            return static_cast<float>(culled) / static_cast<float>(total_components);
        }
    };

    // ----------------------------------------------------------------
    // SimpleLineRenderPipeline
    // 标准 Vulkan Line 绘制栈：LineList mesh 发射（layout(lines) 原生线图元，
    // 恒 1px，无宽度）。与 LineRenderPipeline（LineQuad 屏幕空间加粗）平行共存：
    // 组件为 SimpleLinesComponent，领域为 VertexPaletteLines，顶点流无 Size。
    // ----------------------------------------------------------------
    class SimpleLineRenderPipeline : public RenderPipelineBase
    {
    public:
        static constexpr uint32_t LINES_GRANULE  = 1024; ///< VertexAttribBuffer capacity granularity
        static constexpr uint32_t MESH_GROUP_SIZE = 64;  ///< mesh shader threadgroup（每线程 1 线段）

        static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineListMaxInvocations,
                      "SimpleLineRenderPipeline::MESH_GROUP_SIZE 必须与 LineList mesh 线程数契约一致");

    private:
        // ------- Core state -------
        ECSContext*  context_           = nullptr;
        bool         initialized_       = false;
        /// L3-2c：关闭被推迟（GPU 未静默且设备未丢失）⇒ GPU 资源仍持有，等待重试。
        /// 析构路径必须显式报告，不能悄悄把 owner 带走。
        bool         shutdown_deferred_ = false;
        uint32_t     prepared_frame_    = UINT32_MAX;

        // ------- GPU resources (created in Initialize()) -------
        ::hgl::render::vulkan::Device*    device_         = nullptr;
        ::hgl::render::vulkan::ShaderProgram*        material_       = nullptr;
        ::hgl::render::vulkan::Pipeline*        pipeline_       = nullptr;
        ::hgl::render::vulkan::RenderPass*      pipeline_render_pass_ = nullptr;

        /// 管线的本体身份（由 `pipeline_render_pass_->HandleOfPipeline()` 取得）。
        PipelineHandle          pipeline_handle_;

        /// 建管线时的那份配置留在这里，绘制期下发（同 Line：双面 + 深度 test/write）。
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};

        // ------- Line buffer for one render-target frame slot -------
        struct LineBuffer
        {
            using TransformIDAccessor = hgl::render::vulkan::TypedArrayView<hgl::render::vulkan::RawDataAccess<uint32_t>>;

            uint32_t line_count   = 0;
            uint32_t gpu_capacity = 0;   ///< current VertexAttribBuffer capacity in line-count
            bool     draw_ready   = false; ///< RunBuild 是否已完整写入顶点、参数行与命令；false 时 Draw 不得派发
            detail::LineBufferBackoff backoff;  ///< 扩容失败退避（与 Line 共用同一策略）

            scene::Geometry*  geometry  = nullptr;
            scene::GeometryDataBuffer* data_buffer = nullptr;
            scene::GeometryDrawRange*  draw_range  = nullptr;
            ::hgl::render::vulkan::ShaderProgram* material  = nullptr;   ///<SSBO 绑定用材质（SimpleLineRenderPipeline 设置）
            ::hgl::render::vulkan::Buffer* mesh_draw_params = nullptr;  ///<mesh per-draw 参数表（row 0——单 draw 非实例化）

            ::hgl::render::vulkan::TypedArrayView3f  va_pos;       ///< maps to ::hgl::render::vulkan::StagedBuffer for positions
            ::hgl::render::vulkan::TypedArrayView1u8 va_color;     ///< maps to ::hgl::render::vulkan::StagedBuffer for color indices
            TransformIDAccessor      va_transform; ///< per-vertex TransformID stream
            /// 注意：**没有宽度流**——LineList 恒 1px，顶点 ABI 无 Size 语义。

            /// L3-line-watermark：扩容替换下来的旧三元组，按「已证明完成」水位线释放。
            /// 与 `LineRenderPipeline::LineBuffer` 同一策略（共用 `detail::FlushRetiredLineBuffers`）。
            ValueArray<detail::RetiredLineBuffer> retired_buffers;

            void Reset();
            void Clear();

            /// 尝试释放已到期的旧三元组。`proof_all` = 设备已静默或已丢失。
            int FlushRetired(uint64_t proven_completed, bool proof_all);

            bool EnsureCapacity(uint32_t needed,
                                ::hgl::render::vulkan::Device*     dev,
                                scene::BufferManager*    bm,
                                uint32_t                 frame_serial,
                                uint32_t                 frame_slot,
                                uint64_t                 retire_epoch);
            bool AddSegment(const hgl::math::Vector3f& from,
                            const hgl::math::Vector3f& to,
                            uint8_t                     color_index,
                            uint32_t                    transform_index);
            void Draw(::hgl::render::vulkan::RenderCmdBuffer* cmd, uint32_t max_group_count_x);
        };

        // A slot may be reused only after its render target has waited for its previous submission.
        LineBuffer line_buffers_[1];
        LineBuffer *current_line_buffer_ = nullptr;

        // ------- Per-frame collect state -------
        ValueArray<SimpleLinesComponent *> collected_;   ///< 本帧收集（池活跃集视图的裸指针；不跨帧缓存对象）
        SimpleLineCollectStats stats_;
        uint32_t total_line_count_ = 0;
        TransformAssignmentBuffer* bound_transform_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer* bound_transform_data_buffer_ = nullptr;

    public:
        static const AnsiString kName;  ///< "SimpleLine"

        explicit SimpleLineRenderPipeline(ECSContext* context);
        ~SimpleLineRenderPipeline() override;

        // ---- RenderPipelineBase interface ----
        const AnsiString&   GetName()  const override;
        ECSContext*         GetWorld() const override;

        bool PrepareFrame()   override;
        void RunCollect()     override;
        void RunCull()        override {}   // Folded into RunCollect
        void RunSort()        override {}   // Not used for lines
        void RunBuild()       override;
        void RunSync()        override {}   // Not used for lines
        void Render(hgl::render::vulkan::RenderCmdBuffer* cmd) override;
        void Shutdown()       override;

        // ---- Line-specific API ----
        /// Total lines written this frame (after RunBuild)
        uint32_t GetTotalLineCount() const { return total_line_count_; }

        /// Collect phase statistics (after RunCollect)
        const SimpleLineCollectStats& GetCollectStats() const { return stats_; }

        bool GetPresentationFacts(presentation::FamilyPresentationFacts &out) const
        {
            out = presentation::FamilyPresentationFacts{};
            out.family = presentation::PresentationFamily::SimpleLine;
            out.stable_id = 1u;
            out.pass_slot = RenderPassSlot::Main;
            out.pass_route = RenderPassRoute::Color;
            out.revision = total_line_count_;
            out.item_count = total_line_count_;
            out.visible = stats_.visible_components > 0u;
            out.drawable = total_line_count_ > 0u;
            return true;
        }

    private:
        bool Initialize();
        void SyncTransformBinding();
    };

}  // namespace hgl::ecs
