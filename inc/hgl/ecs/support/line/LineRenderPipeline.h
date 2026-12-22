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
        class LinesComponent;
    }
}

namespace hgl::ecs
{
    class TransformAssignmentBuffer;
    // ----------------------------------------------------------------
    // Collect statistics (replaces LineCollectStats in old header)
    // ----------------------------------------------------------------
    struct LineCollectStats
    {
        uint32_t total_components    = 0;
        uint32_t visible_components  = 0;
        uint32_t culled_by_visibility = 0;
        uint32_t culled_by_frustum   = 0;
        /// 批 1.3 C2：`lines` 为空的组件（压根没有线段可收）——它**不是可见性剔除**，
        /// 单列一项，避免污染真视锥/可见性统计（原实现把它计进 `culled_by_visibility`）。
        uint32_t skipped_empty       = 0;
        // 2026-10-10（审计 §1.1）：`culled_by_hzb`（从不自增、恒 0）已删除；求和与三处日志同步去掉该项。

        float GetCullRatio() const
        {
            if (total_components == 0) return 0.0f;
            const uint32_t culled = culled_by_visibility + culled_by_frustum;
            return static_cast<float>(culled) / static_cast<float>(total_components);
        }
    };

    // ----------------------------------------------------------------
    // LineRenderPipeline
    // Replaces LineRenderManager + LineWidthBatch + SharedLineBackup.
    // Implements RenderPipelineBase so it integrates into the unified
    // render-pipeline group architecture.
    // ----------------------------------------------------------------
    class LineRenderPipeline : public RenderPipelineBase
    {
    public:
        static constexpr uint32_t LINES_GRANULE  = 1024; ///< VertexAttribBuffer capacity granularity
        static constexpr uint32_t MESH_GROUP_SIZE = 64;  ///< mesh shader threadgroup（每线程 1 线段）

        static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineQuadMaxInvocations,
                      "LineRenderPipeline::MESH_GROUP_SIZE 必须与 LineQuad mesh 线程数契约一致");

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
        /// 绘制前据此登记 Read 用途：裸 `::hgl::render::vulkan::Pipeline*` 在退休侧不可见。
        PipelineHandle          pipeline_handle_;

        /// EDS 1/2/3：管线不带渲染状态 ⇒ 建管线时的那份配置留在这里，绘制期下发
        ///（见 `inc/hgl/render/vulkan/pipeline/VKPipeline.h`；`MakeLineMeshConfig()`：双面 + 深度 test/write）。
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};

        // ------- Line buffer for one render-target frame slot -------
        struct LineBuffer
        {
            using TransformIDAccessor = hgl::render::vulkan::TypedArrayView<hgl::render::vulkan::RawDataAccess<uint32_t>>;
            using SizeAccessor        = hgl::render::vulkan::TypedArrayView<hgl::render::vulkan::RawDataAccess<hgl::math::Vector2f>>;

            uint32_t line_count   = 0;
            uint32_t gpu_capacity = 0;   ///< current VertexAttribBuffer capacity in line-count
            detail::LineBufferBackoff backoff;  ///< 扩容失败退避（与 SimpleLine 共用同一策略）

            scene::Geometry*  geometry  = nullptr;
            scene::GeometryDataBuffer* data_buffer = nullptr;
            scene::GeometryDrawRange*  draw_range  = nullptr;
            ::hgl::render::vulkan::ShaderProgram* material  = nullptr;   ///<SSBO 绑定用材质（LineRenderPipeline 设置）
            ::hgl::render::vulkan::Buffer* mesh_draw_params = nullptr;  ///<mesh per-draw 参数表（row 0——单 draw 非实例化）

            ::hgl::render::vulkan::TypedArrayView3f  va_pos;       ///< maps to ::hgl::render::vulkan::StagedBuffer for positions
            ::hgl::render::vulkan::TypedArrayView1u8 va_color;     ///< maps to ::hgl::render::vulkan::StagedBuffer for color indices
            TransformIDAccessor      va_transform; ///< per-vertex TransformID stream
            SizeAccessor             va_width;     ///< per-vertex width stream（Size 语义 R32_FLOAT）

            /// L3-line-watermark：扩容替换下来的旧三元组，按「已证明完成」水位线释放。
            /// 此前替换要先 `WaitIdleResult()` 成功（设备级停顿），现在只排期。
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
                            float                       width,
                            float                       min_width,
                            uint32_t                    transform_index);
            void Draw(::hgl::render::vulkan::RenderCmdBuffer* cmd);
        };

        // A slot may be reused only after its render target has waited for its previous submission.
        LineBuffer line_buffers_[1];
        LineBuffer *current_line_buffer_ = nullptr;

        // ------- Per-frame collect state -------
        ValueArray<LinesComponent *> collected_;   ///< 本帧收集（池活跃集视图的裸指针；不跨帧缓存对象）
        LineCollectStats stats_;
        uint32_t total_line_count_ = 0;
        TransformAssignmentBuffer* bound_transform_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer* bound_transform_data_buffer_ = nullptr;

    public:
        static const AnsiString kName;  ///< "Line"

        explicit LineRenderPipeline(ECSContext* context);
        ~LineRenderPipeline() override;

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
        const LineCollectStats& GetCollectStats() const { return stats_; }

        bool GetPresentationFacts(presentation::FamilyPresentationFacts &out) const
        {
            out = presentation::FamilyPresentationFacts{};
            out.family = presentation::PresentationFamily::Line;
            out.stable_id = 1u;
            out.pass_slot = RenderPassSlot::Main;
            out.pass_route = RenderPassRoute::Color;
            out.revision = total_line_count_;
            out.item_count = total_line_count_;
            out.visible = stats_.visible_components > 0u;
            out.drawable = total_line_count_ > 0u;
            return true;
        }

        // ---- L3 acceptance diagnostics ----
        //
        // 扩容与在飞关闭是「不扩容就丢几何 / 不保活就 UAF」的两条边界，只能在真机上
        // 观测。把判据收敛成两个只读访问器，用例不必依赖日志文本。

        /// 指定帧槽的 VertexAttribBuffer 容量（线数）；该槽尚未建立缓冲 ⇒ 0。
        uint32_t GetLineBufferCapacity(uint32_t /*frame_slot*/) const
        {
            return line_buffers_[0].gpu_capacity;
        }

        /// 指定帧槽是否仍持有 GPU 资源（扩容后被替换掉的旧资源必须归零）。
        bool IsLineBufferLive(uint32_t /*frame_slot*/) const
        {
            const LineBuffer &buffer = line_buffers_[0];
            return buffer.geometry != nullptr || buffer.mesh_draw_params != nullptr;
        }

        /// 关闭是否被推迟（GPU 完成未被证明 ⇒ GPU 资源与 owner 全部保留，可重试）。
        bool IsShutdownDeferred() const { return shutdown_deferred_; }

    private:
        bool Initialize();
        void SyncTransformBinding();
    };

}  // namespace hgl::ecs
