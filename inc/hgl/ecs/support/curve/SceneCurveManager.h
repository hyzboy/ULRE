#pragma once

#include <hgl/curve/CurveDocument.h>
#include <hgl/ecs/support/line/LineBufferCommon.h>
#include <hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include <hgl/color/Color.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/mtl/MeshShaderLimits.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>
#include <hgl/math/Matrix.h>
#include <hgl/render/vulkan/buffer/TypedArrayView.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <cstdint>

namespace hgl::ecs
{
    class ECSContext;
    class TransformAssignmentBuffer;

    /// 曲线预览颜色角色 -> 全局调色板索引（0..255）。
    struct CurveColorScheme
    {
        uint8_t palette_index[7]{
            static_cast<uint8_t>(COLOR::GoldenYellow),
            static_cast<uint8_t>(COLOR::LightGray),
            static_cast<uint8_t>(COLOR::White),
            static_cast<uint8_t>(COLOR::Cyan),
            static_cast<uint8_t>(COLOR::BlenderAxisRed),
            static_cast<uint8_t>(COLOR::BlenderAxisGreen),
            static_cast<uint8_t>(COLOR::BlenderAxisBlue)
        };
    };

    enum class CurveLineRole : uint8_t
    {
        Body = 0,
        ControlPolygon,
        Node,
        Handle,
        FrameTangent,
        FrameNormal,
        FrameBinormal,

        Count
    };

    enum CurveRenderLayer : uint32_t
    {
        CurveLayer_None = 0u,
        CurveLayer_Body = 1u << 0,
        CurveLayer_ControlPolygon = 1u << 1,
        CurveLayer_Nodes = 1u << 2,
        CurveLayer_Handles = 1u << 3,
        CurveLayer_Frames = 1u << 4
    };

    inline constexpr uint32_t kSceneCurveDefaultLayers =
        CurveLayer_Body | CurveLayer_ControlPolygon | CurveLayer_Nodes | CurveLayer_Handles;

    struct SceneCurveSamplingSettings
    {
        float bake_tolerance = 0.02f;
        uint32_t max_segments = 2048u;
        uint32_t frame_sample_count = 5u;
        math::Vector3f initial_up{0.0f, 0.0f, 1.0f};
        float marker_size = 0.06f;
        float frame_axis_size = 0.18f;
    };

    struct SceneCurveLineSegment
    {
        math::Vector3f from{0.0f, 0.0f, 0.0f};
        math::Vector3f to{0.0f, 0.0f, 0.0f};
        CurveLineRole role = CurveLineRole::Body;
    };

    /// 场景折线/曲线世界级管理器：持有 CPU CurveDocument、叠加层颜色/采样设置、按 revision 重建的预览缓存，
    /// 复用 VertexPaletteLines + linelist_128.mesh 原生 1px LineList 合并绘制。
    /// 不创建 Entity/Component，不引入新 shader/TaskShader。
    class SceneCurveManager : public RenderPipelineBase
    {
    public:
        static const AnsiString kName;

        static constexpr uint32_t LINES_GRANULE = 1024;
        static constexpr uint32_t MESH_GROUP_SIZE = 64;

        static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineListMaxInvocations,
                      "SceneCurveManager::MESH_GROUP_SIZE 必须与 LineList mesh 线程数契约一致");

    private:
        struct LineBuffer
        {
            using TransformIDAccessor = hgl::render::vulkan::TypedArrayView<hgl::render::vulkan::RawDataAccess<uint32_t>>;

            uint32_t line_count = 0;
            uint32_t gpu_capacity = 0;
            bool draw_ready = false;
            detail::LineBufferBackoff backoff;
            scene::Geometry *geometry = nullptr;
            scene::GeometryDataBuffer *data_buffer = nullptr;
            scene::GeometryDrawRange *draw_range = nullptr;
            ::hgl::render::vulkan::ShaderProgram *material = nullptr;
            ::hgl::render::vulkan::Buffer *mesh_draw_params = nullptr;
            hgl::render::vulkan::TypedArrayView3f va_pos;
            hgl::render::vulkan::TypedArrayView1u8 va_color;
            TransformIDAccessor va_transform;
            ValueArray<detail::RetiredLineBuffer> retired_buffers;

            void Reset();
            void Clear();
            int FlushRetired(uint64_t proven_completed, bool proof_all);
            bool EnsureCapacity(uint32_t needed,
                                ::hgl::render::vulkan::Device *dev,
                                scene::BufferManager *bm,
                                uint32_t frame_serial,
                                uint32_t frame_slot,
                                uint64_t retire_epoch);
            void Draw(::hgl::render::vulkan::RenderCmdBuffer *cmd, uint32_t max_group_count_x);
        };

        struct VisualSlot
        {
            uint32_t generation = 0;
            CurveColorScheme colors;
            uint32_t layers = kSceneCurveDefaultLayers;
            SceneCurveSamplingSettings sampling;
        };

        struct RenderCache
        {
            uint32_t generation = 0;
            uint64_t revision = 0;
            uint32_t layers = 0u;
            SceneCurveSamplingSettings sampling;
            bool has_sampling = false;
            ValueArray<SceneCurveLineSegment> lines;
        };

        ECSContext *context_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;

        ::hgl::render::vulkan::Device *device_ = nullptr;
        ::hgl::render::vulkan::ShaderProgram *material_ = nullptr;
        ::hgl::render::vulkan::Pipeline *pipeline_ = nullptr;
        ::hgl::render::vulkan::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_handle_;
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};

        LineBuffer line_buffer_;
        curve::CurveDocument document_;
        ValueArray<VisualSlot> visuals_;
        ManagedArray<RenderCache> caches_;
        uint32_t total_line_count_ = 0;
        bool buffer_dirty_ = true;
        uint64_t cache_rebuild_count_ = 0;

        TransformAssignmentBuffer *bound_transform_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *bound_transform_data_buffer_ = nullptr;

    private:
        bool Initialize();
        void SyncTransformBinding();
        VisualSlot *EnsureVisual(const curve::CurveHandle handle);
        const VisualSlot *FindVisual(const curve::CurveHandle handle) const;
        RenderCache *EnsureCache(const curve::CurveHandle handle);
        void InvalidateCache(const curve::CurveHandle handle);
        void MarkDirty() { buffer_dirty_ = true; }
        bool RebuildCurveCache(const curve::CurveHandle handle,
                               const curve::CurveData &curve,
                               const math::Matrix4f &world_matrix,
                               const VisualSlot &visual,
                               RenderCache &cache);
        bool WriteSegments(const RenderCache &cache,
                           const VisualSlot &visual,
                           const uint32_t transform_id);

    public:
        explicit SceneCurveManager(ECSContext *context);
        ~SceneCurveManager() override;

        const AnsiString &GetName() const override;
        ECSContext *GetWorld() const override;
        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunBuild() override;
        void Render(::hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        // ---- 曲线与编辑 API ----
        curve::CurveHandle CreateCurve(const curve::CurveData &curve,
                                       const CurveColorScheme &colors = {},
                                       const math::Matrix4f &world_matrix = math::Matrix4f(1.0f));
        bool DestroyCurve(curve::CurveHandle handle);
        void Clear();

        /// 文档编辑入口：所有修改通过 CurveDocument 的事务/revision 传播到缓存。
        curve::CurveDocument &GetDocument() { return document_; }
        const curve::CurveDocument &GetDocument() const { return document_; }

        bool SetColorScheme(curve::CurveHandle handle, const CurveColorScheme &colors);
        bool SetLayerSettings(curve::CurveHandle handle, uint32_t layers, SceneCurveSamplingSettings sampling = {});
        bool SetSampling(curve::CurveHandle handle, const SceneCurveSamplingSettings &sampling);
        bool SetVisible(curve::CurveHandle handle, bool visible);
        bool SetWorldMatrix(curve::CurveHandle handle, const math::Matrix4f &world_matrix);

        uint32_t GetCurveCount() const { return document_.GetCurveCount(); }
        uint32_t GetTotalLineCount() const { return total_line_count_; }
        bool IsDrawReady() const { return line_buffer_.draw_ready; }
        bool IsBufferDirty() const { return buffer_dirty_; }
        uint64_t GetCacheRebuildCount() const { return cache_rebuild_count_; }
    };

    SceneCurveManager *GetSceneCurveManager(ECSContext *context);
}//namespace hgl::ecs
