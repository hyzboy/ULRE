#pragma once

#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

namespace hgl::vk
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
    struct ImpostorSnapshot
    {
        uint64_t snapshot_id = 0u;
        uint64_t job_id = 0u;
        ImpostorGenerateSpec spec;
        ImpostorViewLayout layout;
        ImpostorBounds bounds;
        ValueArray<ImpostorViewFraming> framings;
        AnsiString resolved_model_path;
        vk::Texture2DArray *channels[kImpostorChannelCount] = {};
        scene::TextureManager *owner = nullptr;
        /// 预烘焙资产通过受管 TextureAsset 句柄持有纹理；析构不得按生成快照方式销毁底层纹理。
        bool borrowed_channels = false;

        ImpostorSnapshot() = default;
        ~ImpostorSnapshot();
        ImpostorSnapshot(const ImpostorSnapshot &) = delete;
        ImpostorSnapshot &operator=(const ImpostorSnapshot &) = delete;

        bool IsValid() const;
        bool HasChannel(ImpostorChannel channel) const;
        vk::Texture2DArray *GetChannelTexture(ImpostorChannel channel) const;
        uint64_t GetTextureBytes() const;
    };

    struct ImpostorJobRequest
    {
        ImpostorGenerateSpec spec;
        AnsiString model_uri;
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
        uint64_t estimated_bytes = 0u;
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
        /// 取消全部在途作业、等待 GPU 静默并释放发布表引用；可重复调用。
        /// 调用后管理器仍可继续 Submit 新作业，但旧作业/发布项查询为空。
        void Shutdown();

        uint64_t Submit(const ImpostorJobRequest &request, ImpostorStatusReason *out_reason = nullptr);
        uint32_t Step();
        bool Cancel(uint64_t job_id);
        uint32_t CancelAll();
        bool Retry(uint64_t job_id, uint64_t *out_new_job_id = nullptr, ImpostorStatusReason *out_reason = nullptr);

        bool GetJob(uint64_t job_id, ImpostorJobInfo &out_info) const;
        SharedPtr<ImpostorSnapshot> GetPublishedSnapshot(const AnsiString &name) const;
        bool HasPublishedSnapshot(const AnsiString &name) const;
        uint32_t ActiveJobCount() const;
        uint64_t ActiveEstimatedBytes() const;

    private:
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };
}
