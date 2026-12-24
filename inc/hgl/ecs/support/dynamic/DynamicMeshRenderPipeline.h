#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/ecs/core/ComponentMountObserver.h>
#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/ecs/support/transform/TransformReadBinding.h>
#include<hgl/ecs/render/FamilyPresentationFacts.h>
#include<hgl/math/geometry/Frustum.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkFwd.h>
#include<hgl/render/vulkan/ResourceVersionAuthority.h>
#include<hgl/render/vulkan/buffer/BufferRangePool.h>

#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;
    struct DynamicMeshTestAccess;

    struct DynamicMeshPipelineStats
    {
        uint32_t record_count = 0u;
        uint32_t active_records = 0u;
        uint32_t live_versions = 0u;
        uint32_t pending_retirement = 0u;
        uint32_t owned_rows = 0u;
        uint32_t free_rows = 0u;
        uint32_t pooled_buffers = 0u;
        uint64_t version_buffer_creations = 0u;
        uint64_t version_buffer_reuses = 0u;
    };

    /// 最近一帧 DynamicMesh 的只读观测快照（F7 分项遥测；不改变生命周期或回收条件）。
    struct DynamicMeshFrameTelemetry
    {
        bool enabled = false;
        uint64_t frame_serial = 0u;
        uint32_t build_calls = 0u;
        uint32_t build_succeeded = 0u;
        uint32_t coverage_declarations = 0u;
        uint32_t version_buffer_reuses = 0u;
        uint32_t retire_pumps = 0u;
        uint32_t retire_reclaimed = 0u;
        uint32_t retire_blocked = 0u;
        uint32_t retire_backlog = 0u;
        uint32_t draw_records = 0u;
        uint32_t draw_groups = 0u;
        uint32_t use_active_slots = 0u;
        uint32_t use_requests = 0u;
        uint32_t use_acquired = 0u;
        uint32_t use_reused = 0u;
        uint32_t use_rejected = 0u;
        uint32_t use_blocked = 0u;
        uint32_t use_released = 0u;
        uint32_t use_deps = 0u;
        uint32_t use_peak_active = 0u;
        uint32_t use_submits_live = 0u;
        uint32_t use_submits_bound = 0u;
        uint32_t use_index_calls = 0u;
        uint32_t use_index_failed = 0u;
        uint32_t use_rollbacks = 0u;
        uint32_t tx_refs_active = 0u;
        uint32_t tx_refs_acquired = 0u;
        uint32_t tx_deps_live = 0u;
        uint32_t tx_submits_bound = 0u;
        bool tx_present = false;
        uint32_t shared_resources = 0u;
        uint32_t shared_use_requests = 0u;
        uint32_t shared_draw_count_uses = 0u;
        uint32_t shared_identity_l2w_uses = 0u;
        uint32_t shared_identity_l2w_index_uses = 0u;
    };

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

    enum class DynamicMeshMountFailure : uint8_t
    {
        None = 0,
        InvalidInput,
        ResourceUnavailable,
        NoInitialVersion
    };

    const char *GetDynamicMeshMountFailureName(DynamicMeshMountFailure failure) noexcept;

    /// 挂载记录的完整 64 位观测；不经过旧手工 DynamicMeshStats 的 32 位视图。
    struct DynamicMeshMountStats
    {
        bool exists = false;
        bool mounted = false;
        bool enabled = false;
        bool visible = false;
        bool drawable = false;
        bool culled = false;
        bool pending_build = false;
        bool retry_waiting = false;
        bool transform_bound = false;
        bool last_sync_ok = true;
        scene::DynamicMeshStatus last_status = scene::DynamicMeshStatus::Ok;
        DynamicMeshMountFailure last_failure = DynamicMeshMountFailure::None;
        uint64_t build_attempts = 0u;
        uint64_t requested_revision = 0u;
        uint64_t published_revision = 0u;
        uint64_t last_attempt_revision = 0u;
        uint64_t last_attempt_resource_epoch = 0u;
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
     * CPU 发布只产生新快照；Build 阶段创建独立的完整 GPU 版本（VertexAttribBuffer/IBO、参数/AABB 行、
     * draw command、indirect command），全部准备成功后才切换。旧版本关闭用途准入，按
     * ResourceUseIndex 汇合的录制/在途用途证据退休；证据未收敛时保留并可重试。
     */
    class DynamicMeshRenderPipeline final : public RenderPipelineBase, public ComponentMountObserver
    {
    public:

        static const AnsiString kName;

        static constexpr uint32_t kVertexCapacityGranule = 256u;
        static constexpr uint32_t kIndexCapacityGranule = 384u;
        static constexpr uint32_t kMeshGroupElements = 192u;
        static constexpr uint32_t kMaxDispatchGroups = 65535u;

        enum class FaultInjection : uint8_t
        {
            None = 0,
            AfterBufferAllocation,
            AfterRowAcquisition,
            CoverageDeclaration
        };

        /// 版本用途模式：在版本发布前确定，存续期间不可切换；生产默认逐项。
        enum class VersionUseMode : uint8_t
        {
            PerItem = 0,
            Composite
        };

        explicit DynamicMeshRenderPipeline(ECSContext *context);
        ~DynamicMeshRenderPipeline() override;

        const AnsiString &GetName() const override { return kName; }
        ECSContext *GetWorld() const override { return context_; }

        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunBuild() override;
        void Render(hgl::render::vulkan::RenderCmdBuffer *cmd) override;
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

        /// 挂载记录的独立入口：完整身份与 64 位请求修订，不与旧手工裸 ID 记录互相寻址。
        bool ObserveMountedComponent(const ComponentRow::Identity &identity);
        bool HandleComponentMountInvalidated(const ComponentRow::Identity &identity);
        bool SetMountVisible(const ComponentRow::Identity &identity, bool visible);
        bool OnComponentMountInvalidated(const ComponentRow::Identity &identity) override;
        bool GetMountStats(const ComponentRow::Identity &identity, DynamicMeshMountStats &out) const;
        /// 资源池可用状态改变后允许重试最近一次可重试失败；输入不变时不会自行忙等重试。
        void NotifyGeometryResourceStateChanged();
        bool GetPresentationFacts(uint32_t id, presentation::FamilyPresentationFacts &out) const;
        bool GetPresentationFacts(const ComponentRow::Identity &identity,
                                  presentation::FamilyPresentationFacts &out) const;
        void CollectPresentationFacts(ValueArray<presentation::FamilyPresentationFacts> &out) const;
        void GetPipelineStats(DynamicMeshPipelineStats &out) const;
        DynamicMeshFrameTelemetry GetFrameTelemetry() const { return frame_telemetry_; }
        bool IsShutdownDeferred() const { return shutdown_deferred_; }

        /// 显式开启逐帧诊断遥测；必须在流水线初始化前设置，默认关闭以避免生产热路径加锁遍历。
        bool SetFrameTelemetryEnabled(const bool enabled) noexcept
        {
            if (initialized_ || !versions_.IsEmpty() || !records_.IsEmpty())
                return false;
            frame_telemetry_enabled_ = enabled;
            return true;
        }
        bool IsFrameTelemetryEnabled() const noexcept { return frame_telemetry_enabled_; }

        /// 测试专用：下一次版本准备在指定阶段失败一次，用于验证旧版本保留与重试。
        void InjectNextVersionFaultForTesting(FaultInjection fault) { next_fault_ = fault; }

        /// 模式准入查询：核心返工和完整验证前只允许逐项模式。
        static bool IsVersionUseModeAvailable(VersionUseMode mode) noexcept
        {
            return mode == VersionUseMode::PerItem;
        }

        /// 受控试点入口：仅在尚未初始化、尚未创建任何版本/记录时设置发布前模式。
        bool SetVersionUseMode(VersionUseMode mode)
        {
            if (initialized_ || !versions_.IsEmpty() || !records_.IsEmpty())
                return false;
            if(!IsVersionUseModeAvailable(mode))
                return false;
            version_use_mode_ = mode;
            return true;
        }

        VersionUseMode GetVersionUseMode() const noexcept { return version_use_mode_; }

    private:
        friend struct DynamicMeshTestAccess;
        FaultInjection next_fault_ = FaultInjection::None;

        /// 仅测试友元：公开 SetVersionUseMode 仍只允许 PerItem；测试可受控进入复合分支验收。
        bool SetVersionUseModeForTesting(VersionUseMode mode)
        {
            if(initialized_ || !versions_.IsEmpty() || !records_.IsEmpty())
                return false;
            version_use_mode_ = mode;
            return true;
        }

        struct Version
        {
            uint32_t owner_record_id = 0u;
            uint64_t mount_generation = 0u;
            uint32_t row_id = 0u;
            ::hgl::render::vulkan::VertexAttribBuffer *position_vab = nullptr;
            ::hgl::render::vulkan::VertexAttribBuffer *color_vab = nullptr;
            ::hgl::render::vulkan::IndexBuffer *ibo = nullptr;
            ::hgl::render::vulkan::Buffer *command_buffer = nullptr;
            ::hgl::render::vulkan::Buffer *task_buffer = nullptr;
            scene::BoundingVolumes bounds{};
            uint32_t vertex_capacity = 0u;
            uint32_t index_capacity = 0u;
            uint32_t vertex_count = 0u;
            uint32_t index_count = 0u;
            uint32_t draw_groups = 0u;
            uint64_t revision = 0u;
            bool identity_closed = false;
            bool composite = false;
            ::hgl::render::vulkan::ResourceVersionCredential version_credential;

            Version() = default;
            ~Version() {}
            Version(const Version &) = delete;
            Version &operator=(const Version &) = delete;

            /// 唯一移交：载荷指针从源对象转移到目标，源对象归零，禁止浅复制双回收。
            Version(Version &&other) noexcept
            {
                *this = static_cast<Version &&>(other);
            }

            Version &operator=(Version &&other) noexcept
            {
                if (this == &other)
                    return *this;

                owner_record_id = other.owner_record_id;
                mount_generation = other.mount_generation;
                row_id = other.row_id;
                position_vab = other.position_vab;
                color_vab = other.color_vab;
                ibo = other.ibo;
                command_buffer = other.command_buffer;
                task_buffer = other.task_buffer;
                bounds = other.bounds;
                vertex_capacity = other.vertex_capacity;
                index_capacity = other.index_capacity;
                vertex_count = other.vertex_count;
                index_count = other.index_count;
                draw_groups = other.draw_groups;
                revision = other.revision;
                identity_closed = other.identity_closed;
                composite = other.composite;
                version_credential = other.version_credential;

                other.owner_record_id = 0u;
                other.mount_generation = 0u;
                other.row_id = 0u;
                other.position_vab = nullptr;
                other.color_vab = nullptr;
                other.ibo = nullptr;
                other.command_buffer = nullptr;
                other.task_buffer = nullptr;
                other.identity_closed = false;
                other.composite = false;
                other.version_credential = ::hgl::render::vulkan::ResourceVersionCredential();
                return *this;
            }
        };

        struct MountRecord
        {
            ComponentRow::Identity identity;
            AnsiString name;
            scene::DynamicMeshData input;
            Version *current = nullptr;
            bool mounted = true;
            bool enabled = true;
            bool visible = true;
            bool pending_build = false;
            bool retry_waiting = false;
            bool drawable = false;
            bool culled = false;
            bool last_sync_ok = true;
            scene::DynamicMeshStatus last_status = scene::DynamicMeshStatus::Ok;
            DynamicMeshMountFailure last_failure = DynamicMeshMountFailure::None;
            uint64_t build_attempts = 0u;
            uint64_t requested_revision = 0u;
            uint64_t published_revision = 0u;
            uint64_t last_attempt_revision = 0u;
            uint64_t last_attempt_resource_epoch = 0u;
            uint32_t draw_vertex_count = 0u;
            uint32_t draw_index_count = 0u;
            uint32_t draw_groups = 0u;
            scene::BoundingVolumes published_bounds{};
            TransformReadBinding transform_binding;
            bool transform_bound = false;
        };

        struct MountGeometryCandidate
        {
            Version *version = nullptr;
            ComponentRow::Identity identity;
            uint64_t request_revision = 0u;
            bool prepared = false;
        };

        struct Record
        {
            uint32_t id = 0u;
            AnsiString name;
            scene::DynamicMeshData cpu;
            Version *current = nullptr;
            bool active = true;
            bool retiring = false;
            bool dirty = false;
            bool drawable = false;
            bool culled = false;
            bool last_sync_ok = true;
            scene::DynamicMeshStatus last_status = scene::DynamicMeshStatus::Ok;
            uint64_t revision = 0u;
            uint64_t published_revision = 0u;
            uint32_t draw_vertex_count = 0u;
            uint32_t draw_index_count = 0u;
            uint32_t draw_groups = 0u;
            scene::BoundingVolumes published_bounds{};
        };

        ECSContext *context_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        bool shutdown_requested_ = false;
        VersionUseMode version_use_mode_ = VersionUseMode::PerItem;
        ::hgl::render::vulkan::ResourceVersionAuthority version_authority_;
        ::hgl::render::vulkan::BufferRangePool transform_index_pool_;
        uint32_t prepared_frame_ = UINT32_MAX;
        uint32_t next_id_ = 1u;

        ::hgl::render::vulkan::Device *device_ = nullptr;
        ::hgl::render::vulkan::ShaderProgram *material_ = nullptr;
        ::hgl::render::vulkan::Pipeline *pipeline_ = nullptr;
        ::hgl::render::vulkan::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_handle_{};
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};
        ::hgl::render::vulkan::Buffer *identity_l2w_ = nullptr;
        ::hgl::render::vulkan::Buffer *identity_l2w_index_ = nullptr;
        ::hgl::render::vulkan::Buffer *draw_count_buffer_ = nullptr;

        struct PooledVertexAttribBuffer
        {
            ::hgl::render::vulkan::VertexAttribBuffer *buffer = nullptr;
            uint32_t capacity = 0u;
        };

        struct PooledIBO
        {
            ::hgl::render::vulkan::IndexBuffer *buffer = nullptr;
            uint32_t capacity = 0u;
        };

        static constexpr uint32_t kMaxPooledBuffersPerKind = 8u;

        ManagedArray<Record> records_;
        ManagedArray<MountRecord> mount_records_;
        uint64_t geometry_resource_epoch_ = 1u;
        bool retire_pump_activity_held_ = false;
        using MountBeforePublishHook = void (*)(void *);
        MountBeforePublishHook mount_before_publish_hook_ = nullptr;
        void *mount_before_publish_context_ = nullptr;
        ManagedArray<Version> versions_;
        ValueArray<Version *> retired_;
        ValueArray<uint32_t> owned_rows_;
        ValueArray<uint32_t> free_rows_;
        ValueArray<PooledVertexAttribBuffer> pooled_position_vabs_;
        ValueArray<PooledVertexAttribBuffer> pooled_color_vabs_;
        ValueArray<PooledIBO> pooled_index_buffers_;
        ValueArray<::hgl::render::vulkan::Buffer *> pooled_command_buffers_;
        ValueArray<::hgl::render::vulkan::Buffer *> pooled_task_buffers_;
        uint64_t version_buffer_creations_ = 0u;
        uint64_t version_buffer_reuses_ = 0u;
        bool frame_telemetry_enabled_ = false;
        DynamicMeshFrameTelemetry frame_telemetry_{};

        Record *FindRecord(uint32_t id) const;
        bool Initialize();
        bool AcquireRow(uint32_t &out_row_id);
        void ReturnRowToFreeList(uint32_t row_id);
        bool DeclareVersionUseCoverage(Version &version);
        bool DeclareSharedBufferCoverage();
        bool CloseSharedBufferUseAdmission();
        bool SharedBuffersUseIsRetired();
        bool ForgetSharedBufferIdentities();
        bool CloseVersionUseAdmission(Version &version);
        bool VersionUseIsRetired(Version &version);
        void ForgetVersionIdentities(Version &version);
        void DestroyVersionResources(Version &version, bool forget_identities);
        ::hgl::render::vulkan::VertexAttribBuffer *TakePooledVertexAttribBuffer(ValueArray<PooledVertexAttribBuffer> &pool, uint32_t capacity);
        void ReturnPooledVertexAttribBuffer(ValueArray<PooledVertexAttribBuffer> &pool, ::hgl::render::vulkan::VertexAttribBuffer *buffer, uint32_t capacity);
        ::hgl::render::vulkan::IndexBuffer *TakePooledIBO(uint32_t capacity);
        void ReturnPooledIBO(::hgl::render::vulkan::IndexBuffer *buffer, uint32_t capacity);
        ::hgl::render::vulkan::Buffer *TakePooledBuffer(ValueArray<::hgl::render::vulkan::Buffer *> &pool);
        void ReturnPooledBuffer(ValueArray<::hgl::render::vulkan::Buffer *> &pool, ::hgl::render::vulkan::Buffer *buffer);
        void RecycleVersionResources(Version &version);
        void DestroyPooledResources();
        uint32_t CountPooledResources() const;
        bool CreateVersion(uint32_t record_id, const AnsiString &name,
                           const scene::DynamicMeshData &data, uint64_t revision, Version *&out_version);
        void ScheduleVersionRetirement(Version *version);
        void PumpRetiredVersions();
        void ReapRetiredRecords();
        bool SyncRecord(Record &record);

        MountRecord *FindMountRecord(const ComponentRow::Identity &identity) const;
        int FindMountRecordIndex(const ComponentRow::Identity &identity) const;
        void EnsureMountRetirePumpActivity();
        void ReleaseMountRetirePumpActivity();
        void RevokeMountPresentation(MountRecord &record, bool clear_published_revision);
        void MarkMountFailure(MountRecord &record, scene::DynamicMeshStatus status,
                              DynamicMeshMountFailure failure, bool retryable);
        bool MountRecordNeedsBuild(const MountRecord &record) const;
        bool PrepareMountCandidate(MountRecord &record, MountGeometryCandidate &candidate);
        bool PublishMountCandidate(MountRecord &record, MountGeometryCandidate &candidate);
        void DiscardMountCandidate(MountGeometryCandidate &candidate);
        bool SyncMountRecord(MountRecord &record);
        bool ResolveMountTransformBinding(MountRecord &record);
        void RefreshMountVisibilityAndTransforms();
        bool MountBoundsCulled(const MountRecord &record, const math::Frustum &frustum) const;
    };
}
