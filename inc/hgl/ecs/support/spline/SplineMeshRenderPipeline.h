#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include<hgl/ecs/support/spline/SplineCandidateChain.h>
#include<hgl/ecs/support/spline/SplineRenderBatchDraw.h>
#include<hgl/ecs/support/transform/TransformReadBinding.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/String.h>
#include<hgl/render/vulkan/VkFwd.h>
#include<hgl/render/vulkan/buffer/BufferRangePool.h>

#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;

    struct SplineMeshRecordStats
    {
        bool exists = false;
        bool active = false;
        bool instanced = false;
        bool drawable = false;
        bool dirty = false;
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
        ::hgl::render::vulkan::BufferRangePoolStats range_stats{};
    };

    /**
     * Production Spline candidate render pipeline.
     *
     * Components author local curves; SplineMeshBakeSystem publishes immutable
     * world-local cache bindings; SplineCandidateWorld deduplicates them in the
     * device-shared curve/section pools; SplineRenderBatchDraw records the managed
     * batch table and indirect command; the draw sink binds the real material
     * pipeline, world L2W binding and command/root addresses. No world-space
     * section arrays or identity L2W buffers are owned here.
     */
    class SplineMeshRenderPipeline final : public RenderPipelineBase
    {
    public:
        static const AnsiString kName;
        static constexpr uint32_t kMaxMaterialInstanceRows = 1024u;

        explicit SplineMeshRenderPipeline(ECSContext *context);
        ~SplineMeshRenderPipeline() override;

        const AnsiString &GetName() const override { return kName; }
        ECSContext *GetWorld() const override { return context_; }

        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunBuild() override;
        void Render(hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        bool IsShutdownDeferred() const { return shutdown_deferred_; }

        bool GetComponentRecordStats(EntityID entity, SplineMeshRecordStats &out) const;
        void GetPipelineStats(SplineMeshPipelineStats &out) const;

        uint32_t GetComponentRecordId(EntityID entity) const;

        /// World-scoped residency table on the device-shared double pools.
        SplineCurveResidency *GetCurveResidency();

    private:
        struct SourceMesh
        {
            uint32_t id = 0u;
            EntityID entity_id{};
            PreparedPrimitiveRenderSnapshot snapshot{};
            bool instanced = false;
            hgl::PrimitiveHandle source_handle;
        };

    public:
        struct PublishedInstance
        {
            hgl::SharedPtr<SplineCandidateVersion> version;
            uint32_t row_id = 0u;
            uint32_t material_row_base = UINT32_MAX;
            uint32_t material_row_count = 0u;
            uint32_t section_count = 0u;
            uint32_t instance_count = 0u;
            uint64_t revision = 0u;
            uint64_t written_spline_addr = 0u;
            uint32_t owner_record_id = 0u;
            hgl::mtl::MeshDrawParams row_params{};
            SplineBatchDrawSourceContract source_contract{};
            bool retire_requested = false;
        };

    private:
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
            uint32_t section_count = 0u;
            uint64_t revision = 0u;
            uint64_t published_revision = 0u;
            PublishedInstance *current = nullptr;
            EntityID component_entity{};
            uint64_t mount_generation = 0u;
            uint64_t synced_serial = 0u;
        };

        ECSContext *context_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        uint32_t prepared_frame_ = UINT32_MAX;
        uint32_t next_id_ = 1u;

        ::hgl::render::vulkan::Device *device_ = nullptr;
        ::hgl::render::vulkan::Buffer *material_instance_rows_ = nullptr;
        bool material_instance_rows_in_use_[kMaxMaterialInstanceRows] {};
        ::hgl::render::vulkan::BufferRangePool transform_index_pool_;
        SplineCandidateWorld candidate_world_;

        ManagedArray<SourceMesh> sources_;
        ManagedArray<Record> records_;
        ManagedArray<PublishedInstance> instances_;
        hgl::ValueArray<PublishedInstance *> retired_;
        hgl::ValueArray<uint32_t> owned_rows_;
        hgl::ValueArray<uint32_t> free_rows_;

        SourceMesh *FindSource(uint32_t id) const;
        Record *FindRecord(EntityID entity) const;
        bool Initialize();
        bool AcquireRow(uint32_t &out_row_id);
        void ReturnRowToFreeList(uint32_t row_id);
        bool AcquireMaterialInstanceRows(uint32_t row_count, uint32_t &out_base_row);
        void ReturnMaterialInstanceRows(uint32_t base_row, uint32_t row_count);
        bool EnsureSourceSnapshot(SourceMesh &source, ::hgl::render::vulkan::RenderPass *forward_render_pass);
        bool EnsureSourceSnapshotPass(SourceMesh &source, bool shadow_pass,
                                      ::hgl::render::vulkan::RenderPass *render_pass);
        void ReleaseSourceSnapshot(SourceMesh &source);
        void ScheduleInstanceRetirement(PublishedInstance *instance);
        void PumpRetiredInstances();
        void ReapRetiredRecords();
        void SyncComponents();
        bool PublishRecord(Record &record, SourceMesh &source, const SplineLocalCacheSnapshot &local);
        void RevokeRecord(Record &record);
        void DeactivateComponentRecord(Record &record);
        void DestroyMaterialRows();
    };
}
