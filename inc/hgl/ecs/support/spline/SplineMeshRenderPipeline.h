#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/curve/CurvePath.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/vk/VkFwd.h>
#include<hgl/vk/buffer/BufferRangePool.h>

#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;

    enum class SplineSourceShape : uint8_t
    {
        Cube = 0,
        Tube,
        Plane,
        /// 2D 中心线道路带状源：局部 +Y 前进、+X 横向路宽、+Z 朝上。
        Ribbon2D
    };

    struct SplineMeshSourceDesc
    {
        SplineSourceShape shape = SplineSourceShape::Cube;
        uint32_t length_segments = 16u;
        uint32_t width_segments = 1u;
        uint32_t radial_segments = 16u;
        float length = 2.0f;
        float width = 1.0f;
        float thickness = 0.25f;
        float radius = 0.25f;
    };

    struct SplineMeshRecordStats
    {
        bool exists = false;
        bool active = false;
        bool instanced = false;
        bool drawable = false;
        bool dirty = false;
        uint32_t source_id = 0u;
        uint32_t instance_count = 0u;
        uint32_t section_count = 0u;
        uint64_t revision = 0u;
        uint64_t published_revision = 0u;
        uint64_t retirement_pending = 0u;
    };

    struct SplineMeshPipelineStats
    {
        uint32_t source_meshes = 0u;
        uint32_t record_count = 0u;
        uint32_t active_records = 0u;
        uint32_t live_versions = 0u;
        uint32_t pending_retirement = 0u;
        uint32_t owned_rows = 0u;
        uint32_t free_rows = 0u;
        uint32_t pooled_command_buffers = 0u;
        uint32_t pooled_task_buffers = 0u;
        vk::BufferRangePoolStats range_stats{};
    };

    /**
     * 实时变形 SplineMesh / InstancedSplineMesh 渲染管线。
     *
     * 源几何（内置 Cube/Tube/Plane）的静态顶点属性缓冲与索引缓冲每源只上传一次；
     * CPU 仅维护每实例的曲线分段帧（SplineMeshSection），打包写入 BufferRangePool
     * 的不可变 Range；旧 Range 必须经 ResourceUseIndex 用途证据收敛后才回收。
     * GPU 在顶点变换阶段按源几何主轴查表变形，不重建源顶点/索引。
     */
    class SplineMeshRenderPipeline final : public RenderPipelineBase
    {
    public:
        static const AnsiString kName;

        explicit SplineMeshRenderPipeline(ECSContext *context);
        ~SplineMeshRenderPipeline() override;

        const AnsiString &GetName() const override { return kName; }
        ECSContext *GetWorld() const override { return context_; }

        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunBuild() override;
        void Render(hgl::vk::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        bool IsShutdownDeferred() const { return shutdown_deferred_; }

        /// 创建静态源几何：Cube/Tube/Plane 使用 InlineGeometry 生成；Ribbon2D 程序化生成道路带状网格。
        uint32_t CreateSourceMesh(const SplineMeshSourceDesc &desc);

        /// 创建单条 SplineMesh（instanced=false）或实例化批次（instanced=true）。
        uint32_t CreateMesh(const AnsiString &name, uint32_t source_id, bool instanced = false, uint32_t instance_count = 1u);
        bool RemoveMesh(uint32_t id);

        /// 单条 SplineMesh：发布最新的曲线分段帧与变形参数，下一次 Build 生效。
        bool PublishSections(uint32_t id,
                             const hgl::curve::CurveArray<hgl::curve::SplineMeshSection> &sections,
                             const hgl::curve::SplineDeformParams &params);

        /// Ribbon2D：由 XY 平面 2D 曲线生成道路分段帧并发布；要求记录源为 Ribbon2D 且 curve.space == CurveSpace::Curve2D。
        bool PublishRibbon2D(uint32_t id,
                             const hgl::curve::CurveData &curve_2d,
                             uint32_t section_count,
                             const math::Vector3f &up,
                             const hgl::curve::CurveBakeOptions *bake_options = nullptr);

        /// InstancedSplineMesh：写入指定实例的分段帧（所有实例需在 CommitInstances 前填好）。
        bool SetInstanceSections(uint32_t id,
                                 uint32_t instance_index,
                                 const hgl::curve::CurveArray<hgl::curve::SplineMeshSection> &sections);

        /// InstancedSplineMesh：提交整批实例分段帧与批级变形参数。
        bool CommitInstances(uint32_t id, const hgl::curve::SplineDeformParams &params);

        bool GetRecordStats(uint32_t id, SplineMeshRecordStats &out) const;
        void GetPipelineStats(SplineMeshPipelineStats &out) const;

        /// 提供最新已提交 CPU 分段帧给物理代理/调试使用。
        bool GetLatestSections(uint32_t id,
                               hgl::ValueArray<hgl::curve::SplineMeshSection> &out_sections,
                               hgl::curve::SplineDeformParams &out_params,
                               uint32_t &out_section_count,
                               uint32_t &out_instance_count) const;

        bool GetSourceDesc(uint32_t source_id, SplineMeshSourceDesc &out) const;
        bool GetSourceBounds(uint32_t source_id, math::Vector3f &out_min, math::Vector3f &out_max) const;

    private:
        struct SourceMesh
        {
            uint32_t id = 0u;
            SplineMeshSourceDesc desc{};
            vk::VertexAttribBuffer *position_vab = nullptr;
            vk::VertexAttribBuffer *color_vab = nullptr;
            vk::IndexBuffer *ibo = nullptr;
            uint32_t vertex_count = 0u;
            uint32_t index_count = 0u;
            uint32_t draw_groups = 0u;
            math::Vector3f bounds_min{0.0f, 0.0f, 0.0f};
            math::Vector3f bounds_max{0.0f, 0.0f, 0.0f};
            SourceMesh() {}
            ~SourceMesh() {}
        };

        struct Version
        {
            uint32_t owner_record_id = 0u;
            vk::BufferRangeHandle range;
            VkDeviceSize range_bytes = 0u;
            uint32_t row_id = 0u;
            vk::Buffer *command_buffer = nullptr;
            vk::Buffer *task_buffer = nullptr;
            uint32_t section_count = 0u;
            uint32_t instance_count = 0u;
            uint32_t draw_groups = 0u;
            uint64_t written_spline_addr = 0u;
            ::hgl::mtl::MeshDrawParams row_params{};
            bool retire_requested = false;
            Version() {}
            ~Version() {}
        };

        struct InstanceSlice
        {
            hgl::curve::CurveArray<hgl::curve::SplineMeshSection> sections;
            InstanceSlice() {}
            ~InstanceSlice() {}
        };

        struct Record
        {
            uint32_t id = 0u;
            AnsiString name;
            uint32_t source_id = 0u;
            bool active = true;
            bool instanced = false;
            bool dirty = false;
            bool drawable = false;
            bool last_sync_ok = true;
            uint32_t instance_count = 0u;
            uint64_t revision = 0u;
            uint64_t published_revision = 0u;
            hgl::curve::CurveArray<hgl::curve::SplineMeshSection> pending_sections;
            hgl::curve::SplineDeformParams pending_params{};
            ManagedArray<InstanceSlice> instance_slices;
            Version *current = nullptr;

            hgl::ValueArray<hgl::curve::SplineMeshSection> latest_sections;
            hgl::curve::SplineDeformParams latest_params{};
            uint32_t latest_section_count = 0u;
            uint32_t latest_instance_count = 0u;
        };

        ECSContext *context_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        uint32_t prepared_frame_ = UINT32_MAX;
        uint32_t next_id_ = 1u;

        vk::Device *device_ = nullptr;
        vk::ShaderProgram *material_single_ = nullptr;
        vk::ShaderProgram *material_instanced_ = nullptr;
        vk::Pipeline *pipeline_single_ = nullptr;
        vk::Pipeline *pipeline_instanced_ = nullptr;
        vk::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_single_handle_{};
        PipelineHandle pipeline_instanced_handle_{};
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};
        vk::Buffer *identity_l2w_ = nullptr;
        vk::Buffer *identity_l2w_index_ = nullptr;
        vk::Buffer *draw_count_buffer_ = nullptr;
        hgl::ValueArray<vk::Buffer *> free_command_buffers_;
        hgl::ValueArray<vk::Buffer *> free_task_buffers_;
        vk::BufferRangePool range_pool_;

        ManagedArray<SourceMesh> sources_;
        ManagedArray<Record> records_;
        ManagedArray<Version> versions_;
        hgl::ValueArray<Version *> retired_;
        hgl::ValueArray<uint32_t> owned_rows_;
        hgl::ValueArray<uint32_t> free_rows_;

        Record *FindRecord(uint32_t id) const;
        SourceMesh *FindSource(uint32_t id) const;
        bool Initialize();
        vk::ShaderProgram *CreateMaterialProgram(hgl::mtl::OrientationMode orientation);
        bool AcquireRow(uint32_t &out_row_id);
        void ReturnRowToFreeList(uint32_t row_id);
        vk::Buffer *TakeCommandBuffer();
        vk::Buffer *TakeTaskBuffer();
        void ReturnCommandBuffer(vk::Buffer *b);
        void ReturnTaskBuffer(vk::Buffer *b);
        bool BuildSourceCPUData(const SplineMeshSourceDesc &desc,
                                hgl::ValueArray<float> &out_positions,
                                hgl::ValueArray<uint32_t> &out_indices,
                                math::Vector3f &out_min,
                                math::Vector3f &out_max);
        bool EnsureSourceGPU(SourceMesh &source);
        bool CreateVersion(Record &record,
                           hgl::ValueArray<hgl::curve::SplineMeshSection> &flat_sections,
                           const hgl::curve::SplineDeformParams &params,
                           Version *&out_version,
                           uint32_t &out_section_count,
                           uint32_t &out_instance_count);
        void ScheduleVersionRetirement(Version *version);
        void PumpRetiredVersions();
        void ReapRetiredRecords();
        bool SyncRecord(Record &record);
        bool UseIsRetired(const vk::ResourceIdentity &identity) const;
        bool RangeUseIsRetired(const vk::BufferRangeHandle &range) const;
        bool DeclareIdentityCoverage(const vk::ResourceIdentity &identity);
        void ForgetIdentity(const vk::ResourceIdentity &identity);
        void DestroySourceMesh(SourceMesh &source);
        void DestroyPooledBuffers();
    };
}
