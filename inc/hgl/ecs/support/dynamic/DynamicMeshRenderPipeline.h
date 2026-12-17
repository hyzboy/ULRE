#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/vk/VkFwd.h>

#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;

    struct DynamicMeshStats
    {
        bool exists = false;
        bool active = false;
        bool dirty = false;
        bool drawable = false;
        bool culled = false;
        bool last_sync_ok = true;
        scene::DynamicMeshStatus last_status = scene::DynamicMeshStatus::Ok;
        uint32_t revision = 0u;
        uint32_t published_revision = 0u;
        uint32_t cpu_vertex_count = 0u;
        uint32_t cpu_index_count = 0u;
        uint32_t gpu_vertex_capacity = 0u;
        uint32_t gpu_index_capacity = 0u;
        uint32_t draw_vertex_count = 0u;
        uint32_t draw_index_count = 0u;
        uint32_t draw_groups = 0u;
        uint64_t retirement_pending = 0u;
        scene::BoundingVolumes bounds{};
    };

    /**
     * 独立的最小非 Meshlet 动态网格绘制路径。
     *
     * 首版只接受 Position(V3F)+Color(V4F) 的 uint32 索引三角形列表，使用现有
     * tri_192 / VertexPassthrough 网格着色器与 VertexColor 材质域。顶点坐标即世界坐标，
     * 不经过实体 Transform；不参与现有批处理缓存、GPU 剔除和阴影 pass。
     *
     * 每条记录通过单命令 IndirectCount 提交，确保 shader 的 gl_DrawID 恒为 0，
     * 不复用直接 DrawMeshTasks 可能残留的批次序号。
     *
     * CPU 发布只产生新快照；Build 阶段按需整表写入或先建后换 GPU 资源。替换下来的
     * Geometry 按已证明完成水位退休；其 MeshDrawParams/AABB 行以有限阈值进入池的
     * 有界退休队列，水位越过阈值后回收，证明不足时留待关闭静默点。
     */
    class DynamicMeshRenderPipeline final : public RenderPipelineBase
    {
    public:

        static const AnsiString kName;

        static constexpr uint32_t kVertexCapacityGranule = 256u;
        static constexpr uint32_t kIndexCapacityGranule = 384u;
        static constexpr uint32_t kMeshGroupElements = 192u;
        static constexpr uint32_t kMaxDispatchGroups = 65535u;

        explicit DynamicMeshRenderPipeline(ECSContext *context);
        ~DynamicMeshRenderPipeline() override;

        const AnsiString &GetName() const override { return kName; }
        ECSContext *GetWorld() const override { return context_; }

        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunBuild() override;
        void Render(hgl::vk::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        /// 新建一个逻辑动态网格，返回稳定 ID（从 1 开始）。创建本身不分配 GPU 资源。
        uint32_t CreateMesh(const AnsiString &name);

        /// 发布完整 CPU 快照；仅在校验通过时更新 CPU 版本，下一次 Build 同步到 GPU。
        bool Publish(uint32_t id, const scene::DynamicMeshData &data);

        /// 发布一个由多个同材质/同格式常规几何合并出的快照。
        bool PublishMerged(uint32_t id, const scene::DynamicMeshPart *parts, uint32_t part_count);

        /// 逻辑移除：立即停止绘制，GPU 资源按真实完成证据延后退休。
        bool RemoveMesh(uint32_t id);

        bool GetStats(uint32_t id, DynamicMeshStats &out) const;
        bool IsShutdownDeferred() const { return shutdown_deferred_; }

    private:

        struct Record
        {
            uint32_t id = 0u;
            AnsiString name;
            scene::DynamicMeshData cpu;
            bool active = true;
            bool dirty = false;
            bool drawable = false;
            bool culled = false;
            bool last_sync_ok = true;
            scene::DynamicMeshStatus last_status = scene::DynamicMeshStatus::Ok;
            uint64_t revision = 0u;
            uint64_t published_revision = 0u;
            uint32_t gpu_vertex_capacity = 0u;
            uint32_t gpu_index_capacity = 0u;
            uint32_t draw_vertex_count = 0u;
            uint32_t draw_index_count = 0u;
            uint32_t draw_groups = 0u;
            scene::Geometry *geometry = nullptr;
            vk::Buffer *command_buffer = nullptr;
            vk::Buffer *task_buffer = nullptr;

            Record() {}
            ~Record() {}
        };

        struct RetiredGeometry
        {
            scene::Geometry *geometry = nullptr;
            uint64_t ready_epoch = UINT64_MAX;
        };

        ECSContext *context_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        uint32_t prepared_frame_ = UINT32_MAX;
        uint32_t next_id_ = 1u;

        vk::Device *device_ = nullptr;
        vk::ShaderProgram *material_ = nullptr;
        vk::Pipeline *pipeline_ = nullptr;
        vk::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_handle_{};
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};
        vk::Buffer *identity_l2w_ = nullptr;
        vk::Buffer *identity_l2w_index_ = nullptr;
        vk::Buffer *draw_count_buffer_ = nullptr;

        ManagedArray<Record> records_;
        ValueArray<RetiredGeometry> retired_;

        Record *FindRecord(uint32_t id) const;
        bool Initialize();
        bool SyncRecord(Record &record);
        bool WriteGeometryData(scene::Geometry *geometry,
                               const scene::DynamicMeshVertex *vertices, uint32_t vertex_count,
                               const uint32_t *indices, uint32_t index_count);
        bool WriteDrawCounts(scene::Geometry *geometry, uint32_t vertex_count, uint32_t index_count);
        bool EnsureCommandBuffer(Record &record);
        bool WriteDrawGroups(Record &record, uint32_t groups);
        uint64_t MakeRetireEpoch() const;
        void FlushRetired(uint64_t proven_completed, bool proof_all);
        static uint32_t RoundCapacity(uint32_t needed, uint32_t granule, uint32_t current);
    };
}
