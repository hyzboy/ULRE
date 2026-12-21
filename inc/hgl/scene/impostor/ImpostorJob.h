#pragma once

#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

namespace hgl::render::vulkan
{
    class Texture2DArray;
    class TextureOwner;
}

namespace hgl::scene
{
    class GraphicsContext;
    class TextureManager;
}

namespace hgl::scene::impostor
{
    struct ImpostorBillboardCamera;

    struct ImpostorSnapshotStorage;

    struct ImpostorSnapshot
    {
        /// 生成通道的共享所有权；同一源的多个已发布版本共享它，旧版本继续保活纹理。
        SharedPtr<ImpostorSnapshotStorage> storage;
        uint64_t snapshot_id = 0u;
        uint64_t job_id = 0u;
        ImpostorGenerateSpec spec;
        ImpostorViewLayout layout;
        ImpostorBounds bounds;
        AnsiString unit = "model_unit";
        glm::vec3 anchor{ 0.0f };
        ValueArray<ImpostorViewFraming> framings;
        ValueArray<ImpostorViewState> view_states;
        AnsiString resolved_model_path;
        ::hgl::render::vulkan::Texture2DArray *channels[kImpostorChannelCount] = {};
        ResourceHolderShare<TextureAssetTag> channel_shares[kImpostorChannelCount];
        scene::TextureManager *owner = nullptr;
        /// 预烘焙资产通过受管 TextureAsset 句柄持有纹理；析构不得按生成快照方式销毁底层纹理。
        bool borrowed_channels = false;
        /// 图集加载时由 TextureManager 创建并转置为纹理数组的通道，由快照负责归还管理器。
        bool owned_channels[kImpostorChannelCount] = {};

        ImpostorSnapshot() = default;
        ~ImpostorSnapshot();
        ImpostorSnapshot(const ImpostorSnapshot &) = delete;
        ImpostorSnapshot &operator=(const ImpostorSnapshot &) = delete;

        bool IsValid() const;
        bool HasChannel(ImpostorChannel channel) const;
        bool IsViewReady(uint32_t layer) const;
        uint32_t GetReadyViewCount() const;
        ::hgl::render::vulkan::Texture2DArray *GetChannelTexture(ImpostorChannel channel) const;
        uint64_t GetTextureBytes() const;
    };

    struct ImpostorJobRequest
    {
        ImpostorGenerateSpec spec;
        AnsiString model_uri;
        /// 可选的代理列表捕获源（非空且非零时优先于 model_uri，支持多实体 Prefab 与静态姿态）。
        SharedPtr<ManagedArray<ImpostorCaptureProxy>> proxies;
        uint32_t views_per_step = 1u;
        uint64_t max_bytes = 128ull * 1024ull * 1024ull;
    };

    struct ImpostorJobInfo
    {
        uint64_t job_id = 0u;
        ImpostorStatus status = ImpostorStatus::Idle;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        uint32_t total_views = 0u;
        uint32_t completed_views = 0u;
        uint32_t requested_views = 0u;
        uint32_t ready_views = 0u;
        uint64_t capture_invocations = 0u;
        uint64_t capture_attempts = 0u;
        uint64_t source_key = 0u;
        uint64_t estimated_bytes = 0u;
        uint64_t sync_conversion_fallbacks = 0u;
        bool has_snapshot = false;
    };

    class ImpostorJobManager
    {
    public:
        explicit ImpostorJobManager(GraphicsContext *gc);
        ~ImpostorJobManager();

        ImpostorJobManager(const ImpostorJobManager &) = delete;
        ImpostorJobManager &operator=(const ImpostorJobManager &) = delete;

        void SetBudget(uint64_t max_total_bytes, uint32_t max_active_jobs);
        /// 限制每次 Step() 全局最多执行的捕获视角数（0 表示不额外限制）。
        void SetMaxCapturesPerStep(uint32_t max_captures);
        /// 计算用于按需共享去重的兼容源键（包含模型、材质模式、深度、分布、尺寸、格式、光照与版本）。
        uint64_t ComputeSourceKey(const ImpostorGenerateSpec &spec, const AnsiString &model_uri) const;
        /// 完整请求（含受管捕获代理身份与变换）的索引键；命中后仍须比较完整源身份。
        uint64_t ComputeRequestSourceKey(const ImpostorJobRequest &request) const;
        /// 与实例/上下文无关的规范请求索引键；发布别名 spec.name 不参与身份。
        static uint64_t ComputeRequestSourceIndexKey(const ImpostorJobRequest &request);
        /// 比较完整请求源身份（不含发布别名）；哈希索引命中后必须调用。
        static bool IsSameSourceRequest(const ImpostorJobRequest &a, const ImpostorJobRequest &b);
        /// 查找或提交一个按需生成作业：若已有同 source_key 且未取消/未失败的 OnDemand 作业则直接复用。
        uint64_t FindOrSubmitOnDemand(const ImpostorJobRequest &request, ImpostorStatusReason *out_reason = nullptr);
        /// 为按需作业请求指定逻辑视角（去重；就绪或已在队中不重捕，仅提升优先级）。
        bool RequestView(uint64_t job_id, uint32_t layer, float priority = 1.0f);
        /// 从多相机与多个实例世界变换收集所需方向（取并集、去重并按屏幕/距离权重设优先级）。
        uint32_t RequestViewsForScene(uint64_t job_id,
                                      const ImpostorBillboardCamera *cameras,
                                      uint32_t camera_count,
                                      const glm::mat4 *instance_transforms,
                                      const float *instance_weights,
                                      uint32_t instance_count,
                                      ImpostorOutsidePolicy policy = ImpostorOutsidePolicy::FallbackToModel);
        /// 取消尚未开始捕获的排队视角请求（仅保留 keep_layers 中的方向）；返回取消数量。
        uint32_t CancelQueuedViews(uint64_t job_id, const uint32_t *keep_layers, uint32_t keep_count);
        ImpostorViewState GetViewState(uint64_t job_id, uint32_t layer) const;
        uint32_t GetJobCaptureCount(uint64_t job_id) const;
        /// 取消全部在途作业、等待 GPU 静默并释放发布表引用；可重复调用。
        /// 调用后管理器仍可继续 Submit 新作业，但旧作业/发布项查询为空。
        void Shutdown();
        /// 非阻塞停止：拒绝新作业、取消排队/在途作业，但保留 GPU 资源直到
        /// ReleaseAfterGpuQuiesce()。关闭的 StopProducers 阶段只调用本接口。
        void StopProducers();
        /// 在设备静默已被证明后释放渲染器、scratch 与发布表引用；不等待 GPU。
        /// 调用后管理器保持停止状态。
        void ReleaseAfterGpuQuiesce();
        bool IsProducerStopped() const;

        uint64_t Submit(const ImpostorJobRequest &request, ImpostorStatusReason *out_reason = nullptr);
        uint32_t Step();
        /// Non-blocking capture step: submits per-view render work without waiting
        /// for its queue fence, then polls ready submissions and publishes them.
        /// On-demand views advance through this path; full-bake jobs keep the
        /// synchronous fallback. Texture conversion/publication is still fenced
        /// by TextureManager when a ready view is completed.
        uint32_t StepIncremental();
        /// Maximum concurrently submitted render captures across jobs (0 resets default 4).
        void SetMaxInFlightCaptures(uint32_t max_in_flight);
        uint32_t GetInFlightCaptureCount() const;
        /// Diagnostic: number of view completions whose GPU convert/texture
        /// publish fell back to the synchronous fence/texture-queue wait.
        uint64_t GetSyncConversionFallbackCount() const;
        bool Cancel(uint64_t job_id);
        uint32_t CancelAll();
        bool Retry(uint64_t job_id, uint64_t *out_new_job_id = nullptr, ImpostorStatusReason *out_reason = nullptr);
        /// 释放已结束（Ready / Failed / Cancelled）的作业记录及其内部快照引用。
        /// 进行中的作业（Queued / Capturing）返回 false；发布表中的最新快照不受影响。
        bool ReleaseJob(uint64_t job_id);
        /// 清理所有已结束的作业记录及其内部快照引用；返回清理的作业数。
        uint32_t PruneFinishedJobs();
        /// 从发布表中移除指定名称的快照引用（不直接销毁仍在被外部持有的 SharedPtr）。
        bool UnpublishSnapshot(const AnsiString &name);

        bool GetJob(uint64_t job_id, ImpostorJobInfo &out_info) const;
        SharedPtr<ImpostorSnapshot> GetPublishedSnapshot(const AnsiString &name) const;
        /// Context-internal identity lookup: returns the currently published job
        /// snapshot without reverse lookup by display/publication alias.
        SharedPtr<ImpostorSnapshot> AcquireJobSnapshot(uint64_t job_id) const;
        bool HasPublishedSnapshot(const AnsiString &name) const;
        uint32_t ActiveJobCount() const;
        uint64_t ActiveEstimatedBytes() const;
        /// 当前由生成/发布快照实际保活的纹理字节数（同一存储的多版本只计一次）。
        uint64_t ResidentEstimatedBytes() const;

    private:
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };
}
