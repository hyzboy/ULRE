#pragma once

#include <hgl/ecs/support/line/LineShapeTypes.h>
#include <hgl/ecs/support/line/LineBufferCommon.h>
#include <hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include <hgl/ecs/render/FamilyPresentationFacts.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/mtl/MeshShaderLimits.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>
#include <hgl/math/Matrix.h>
#include <hgl/render/vulkan/buffer/TypedArrayView.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <cstdint>

namespace hgl::scene
{
    class Geometry;
    struct GeometryDataBuffer;
    struct GeometryDrawRange;
}

namespace hgl::render::vulkan
{
    class Device;
    class RenderCmdBuffer;
    class RenderPass;
    class ShaderProgram;
    class Pipeline;
    class Buffer;
}

namespace hgl::ecs
{
    class ECSContext;
    class TransformAssignmentBuffer;

    /// 调试线框形状句柄（index + generation，防止删除后槽位复用误命中）。
    struct LineShapeHandle
    {
        uint32_t index = UINT32_MAX;
        uint32_t generation = 0;

        bool IsValid() const { return index != UINT32_MAX && generation != 0; }
    };

    /**
     * DebugLineShapeManager —— Debug/Editor 专用世界级线框形状管理器。
     *
     * · 不创建任何 Entity / Component：形状集中寄存于 manager 的形状表；
     * · 所有形状的线段合并进一个 LineBuffer，复用 VertexPaletteLines + linelist_128.mesh
     *   （原生 LineList，恒 1px 实线，调色板颜色），单次 DrawMeshTasks 绘制；
     * · 形状局部线段仅在参数变化时重新生成；世界矩阵烘焙进顶点（TransformID 恒 0，
     *   依赖 L2W[0] 单位阵）；无变化时不重写顶点缓冲，仅提交 draw；
     * · 未注册形状时不初始化任何 GPU 资源（空集零成本）。
     */
    class DebugLineShapeManager : public RenderPipelineBase
    {
    public:
        static const AnsiString kName;

        static constexpr uint32_t LINES_GRANULE = 1024;
        static constexpr uint32_t MESH_GROUP_SIZE = 64;

        static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineListMaxInvocations,
                      "DebugLineShapeManager::MESH_GROUP_SIZE 必须与 LineList mesh 线程数契约一致");

    private:
        struct ShapeEntry
        {
            bool active = false;
            uint32_t generation = 0;
            LineShapeDesc desc;
            LineColorScheme colors;
            math::Matrix4f world_matrix = math::Matrix4f(1.0f);
            LineShapeGeometry local_geometry;
            bool visible = true;
        };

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
            bool EnsureCapacity(uint32_t needed_lines,
                                ::hgl::render::vulkan::Device *dev,
                                scene::BufferManager *bm,
                                uint32_t frame_serial,
                                uint32_t frame_slot,
                                uint64_t retire_epoch);
            void Draw(::hgl::render::vulkan::RenderCmdBuffer *cmd, uint32_t max_group_count_x);
        };

        ECSContext *context_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        uint32_t prepared_frame_ = UINT32_MAX;

        ::hgl::render::vulkan::Device *device_ = nullptr;
        ::hgl::render::vulkan::ShaderProgram *material_ = nullptr;
        ::hgl::render::vulkan::Pipeline *pipeline_ = nullptr;
        ::hgl::render::vulkan::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_handle_;
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};

        LineBuffer line_buffer_;
        hgl::ManagedArray<ShapeEntry> entries_;
        uint32_t next_generation_ = 1;
        uint32_t total_line_count_ = 0;
        bool buffer_dirty_ = true;

        TransformAssignmentBuffer *bound_transform_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *bound_transform_data_buffer_ = nullptr;

    private:
        bool Initialize();
        void SyncTransformBinding();
        bool ValidateHandle(const LineShapeHandle handle, ShapeEntry *&out_entry) const;
        bool WriteSegments(ShapeEntry &entry, const uint32_t transform_id);
        void MarkDirty() { buffer_dirty_ = true; }

    public:
        explicit DebugLineShapeManager(ECSContext *context);
        ~DebugLineShapeManager() override;

        // ---- RenderPipelineBase ----
        const AnsiString &GetName() const override;
        ECSContext *GetWorld() const override;
        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunBuild() override;
        void Render(::hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        // ---- Shape API ----
        LineShapeHandle CreateShape(const LineShapeDesc &desc,
                                    const LineColorScheme &colors = {},
                                    const math::Matrix4f &world_matrix = math::Matrix4f(1.0f));
        bool UpdateShape(const LineShapeHandle handle, const LineShapeDesc &desc);
        bool SetWorldMatrix(const LineShapeHandle handle, const math::Matrix4f &world_matrix);
        bool SetColorScheme(const LineShapeHandle handle, const LineColorScheme &colors);
        bool SetVisible(const LineShapeHandle handle, bool visible);
        void DestroyShape(const LineShapeHandle handle);
        void Clear();

        uint32_t GetShapeCount() const;
        uint32_t GetTotalLineCount() const { return total_line_count_; }
        bool IsDrawReady() const { return line_buffer_.draw_ready; }
        bool IsBufferDirty() const { return buffer_dirty_; }
        bool GetPresentationFacts(presentation::FamilyPresentationFacts &out) const
        {
            out = presentation::FamilyPresentationFacts{};
            out.family = presentation::PresentationFamily::DebugLine;
            out.stable_id = 1u;
            out.pass_slot = RenderPassSlot::Main;
            out.pass_route = RenderPassRoute::Color;
            out.revision = next_generation_;
            out.item_count = total_line_count_;
            out.visible = GetShapeCount() > 0u;
            out.drawable = line_buffer_.draw_ready && total_line_count_ > 0u;
            return true;
        }
    };

    /// 从世界管线注册表取 DebugLineShapeManager（未注册或世界为空返回 nullptr）。
    DebugLineShapeManager *GetDebugLineShapeManager(ECSContext *context);
}//namespace hgl::ecs
