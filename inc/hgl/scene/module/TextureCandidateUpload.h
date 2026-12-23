#pragma once

#include<hgl/scene/SceneIncludes.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VKSubmitResult.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class Texture2DArray;
}//namespace hgl::render::vulkan

namespace hgl::scene
{
    /**
     * 候选纹理整图上传事务的公开状态（sc-texsync）。
     *
     * 候选图与旧图是两次独立分配：录制与提交只在候选图上做 UNDEFINED ->
     * TRANSFER_DST -> SHADER_READ_ONLY 的转换和 staging 拷贝，旧图的 layout、
     * 像素与采样用途不受任何影响。只有拿到真实提交 token 并证明完成后，
     * 才允许进入发布边界。
     */
    enum class TextureCandidateState : uint8_t
    {
        Empty = 0,      ///< 未初始化/找不到事务
        Prepared,       ///< CPU 快照、候选图与 staging 已就绪，尚未提交
        Submitted,      ///< 已提交，持有真实 token/证据；完成未证明
        Complete,       ///< 提交已由证据证明完成，等待原子发布
        Published,      ///< 已在发布边界切换内容修订（候选图归事务保留）
        Discarded,      ///< 确定性未提交或完成后主动丢弃；资源已释放
        Quarantined,    ///< 可能已发出但无法证明完成；候选与 staging 隔离保留
    };

    inline const char *GetTextureCandidateStateName(const TextureCandidateState state)
    {
        switch(state)
        {
            case TextureCandidateState::Empty:       return "Empty";
            case TextureCandidateState::Prepared:    return "Prepared";
            case TextureCandidateState::Submitted:   return "Submitted";
            case TextureCandidateState::Complete:    return "Complete";
            case TextureCandidateState::Published:   return "Published";
            case TextureCandidateState::Discarded:   return "Discarded";
            case TextureCandidateState::Quarantined: return "Quarantined";
        }
        return "Unknown";
    }

    enum class TextureCandidateSubmitOutcome : uint8_t
    {
        Rejected = 0,
        Submitted,
        DeterministicNotSubmitted,
        Quarantined,
    };

    inline const char *GetTextureCandidateSubmitOutcomeName(const TextureCandidateSubmitOutcome outcome)
    {
        switch(outcome)
        {
            case TextureCandidateSubmitOutcome::Rejected:                   return "Rejected";
            case TextureCandidateSubmitOutcome::Submitted:                  return "Submitted";
            case TextureCandidateSubmitOutcome::DeterministicNotSubmitted:  return "DeterministicNotSubmitted";
            case TextureCandidateSubmitOutcome::Quarantined:                return "Quarantined";
        }
        return "Unknown";
    }

    enum class TextureCandidatePublishOutcome : uint8_t
    {
        Published = 0,
        Rejected,
        NotComplete,
        StaleBase,
        TargetInvalid,
        HookRejected,
        NoHook,
        AlreadyPublished,
    };

    inline const char *GetTextureCandidatePublishOutcomeName(const TextureCandidatePublishOutcome outcome)
    {
        switch(outcome)
        {
            case TextureCandidatePublishOutcome::Published:        return "Published";
            case TextureCandidatePublishOutcome::Rejected:         return "Rejected";
            case TextureCandidatePublishOutcome::NotComplete:      return "NotComplete";
            case TextureCandidatePublishOutcome::StaleBase:        return "StaleBase";
            case TextureCandidatePublishOutcome::TargetInvalid:    return "TargetInvalid";
            case TextureCandidatePublishOutcome::HookRejected:     return "HookRejected";
            case TextureCandidatePublishOutcome::NoHook:           return "NoHook";
            case TextureCandidatePublishOutcome::AlreadyPublished: return "AlreadyPublished";
        }
        return "Unknown";
    }

    /// 候选整图规格（与目标图像同规格；不支持改尺寸/格式）。
    struct TextureCandidateImageSpec
    {
        uint32_t width     = 0;
        uint32_t height    = 0;
        uint32_t layers    = 0;
        uint32_t mip_levels= 0;
        VkFormat format    = VK_FORMAT_UNDEFINED;

        bool operator==(const TextureCandidateImageSpec &other) const
        {
            return width == other.width
                && height == other.height
                && layers == other.layers
                && mip_levels == other.mip_levels
                && format == other.format;
        }

        bool operator!=(const TextureCandidateImageSpec &other) const
        {
            return !(*this == other);
        }
    };

    /**
     * 候选整图 CPU 规范快照中的一个子资源块。
     *
     * 快照排布 = 逐层连续，层内按 mip 0..n-1 紧凑排列；offset 是从快照首字节
     * 起的绝对偏移。每项只对应 (layer, mip) 一个子资源，所以单层拷贝与
     * layout 记账可以一一对应。
     */
    struct TextureCandidateSubresource
    {
        uint32_t mip   = 0;
        uint32_t layer = 0;
        VkExtent2D extent{0, 0};
        uint64_t offset = 0;
        uint64_t size   = 0;
    };

    /**
     * 由规格推出完整有效子资源表与快照总字节。
     *
     * 失败一律返回 false 并给出静态 reason：非法尺寸/格式、超额 mip、
     * 块压缩级别不可计算、子资源数量或字节溢出都会在分配前拒绝。
     */
    bool BuildTextureCandidateSubresources(const TextureCandidateImageSpec &spec,
                                           ValueArray<TextureCandidateSubresource> &out_subresources,
                                           uint64_t &out_total_bytes,
                                           const char **out_reason = nullptr);

    /// 候选图逐子资源 layout 记账（仅记候选图，旧图不在表内）。
    class TextureCandidateLayout
    {
        uint32_t mip_levels_ = 0;
        uint32_t layers_     = 0;
        ValueArray<VkImageLayout> layouts_;

    public:
        bool Init(uint32_t mip_levels, uint32_t layers, VkImageLayout initial = VK_IMAGE_LAYOUT_UNDEFINED);
        void Reset();

        bool IsInitialized() const { return mip_levels_ > 0 && layers_ > 0 && layouts_.GetCount() > 0; }
        uint32_t GetMipLevels() const { return mip_levels_; }
        uint32_t GetLayers() const { return layers_; }

        VkImageLayout Get(uint32_t mip, uint32_t layer) const;
        bool Set(uint32_t mip, uint32_t layer, VkImageLayout layout);
        bool AllInLayout(VkImageLayout layout) const;
        bool AllShaderReadable() const { return AllInLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); }
    };

    /**
     * 候选上传事务核心状态机（不含任何 Vulkan 对象与资源分配）。
     *
     * 生产路径（TextureManager + TextureCandidateUpload.cpp）把真实
     * `SubmitResult`、`SubmissionEvidence` 查询结果喂进来；单测直接注入
     * `SubmitResult::Success/NotSubmitted/Failed/Unknown` 与查询结果，覆盖
     * 确定性丢弃、未知隔离与发布前复核。token 只从成功提交结果原样保存，
     * 绝不按水位/序号重建。
     */
    class TextureCandidateTransactionCore
    {
        TextureCandidateState state_ = TextureCandidateState::Empty;
        TextureCandidateImageSpec spec_;
        uint64_t target_unique_id_ = 0;
        uint64_t base_content_revision_ = 0;
        uint64_t total_snapshot_bytes_ = 0;
        TextureCandidateLayout layout_;
        ValueArray<TextureCandidateSubresource> subresources_;
        hgl::render::vulkan::GpuSubmissionToken submission_token_;
        hgl::render::vulkan::SubmissionQueryResult last_query_ = hgl::render::vulkan::SubmissionQueryResult::Pending;
        bool completion_reported_ = false;
        const char *reason_ = "empty";

    public:
        TextureCandidateTransactionCore() = default;

        bool Prepare(const TextureCandidateImageSpec &spec,
                     uint64_t target_unique_id,
                     uint64_t base_content_revision,
                     uint64_t snapshot_bytes,
                     const char **out_reason = nullptr);

        /// 绑定一次真实提交的三态结果；仅 Prepared 状态接受。
        bool BindSubmitResult(const hgl::render::vulkan::SubmitResult &result);

        /// 喂入一次完成查询结论；只有 Complete 才进入 Complete。
        bool ApplyCompletionQuery(hgl::render::vulkan::SubmissionQueryResult query);

        /// 发布前复核：状态、句柄身份、基准修订、规格与候选 layout 必须全部成立。
        bool ValidatePublish(uint64_t current_unique_id,
                             uint64_t current_content_revision,
                             const TextureCandidateImageSpec &current_spec,
                             const char **out_reason = nullptr) const;

        bool MarkPublished(const char **out_reason = nullptr);
        bool MarkDiscarded(const char *reason, const char **out_reason = nullptr);
        bool FinalizeQuarantined(bool device_quiesce_proven, const char **out_reason = nullptr);

        void MarkCompletionReported() { completion_reported_ = true; }

        TextureCandidateState GetState() const { return state_; }
        const TextureCandidateImageSpec &GetSpec() const { return spec_; }
        const TextureCandidateLayout &GetLayout() const { return layout_; }
        const ValueArray<TextureCandidateSubresource> &GetSubresources() const { return subresources_; }
        uint64_t GetTargetUniqueID() const { return target_unique_id_; }
        uint64_t GetBaseContentRevision() const { return base_content_revision_; }
        uint64_t GetTotalSnapshotBytes() const { return total_snapshot_bytes_; }
        const hgl::render::vulkan::GpuSubmissionToken &GetSubmissionToken() const { return submission_token_; }
        bool HasSubmissionToken() const { return submission_token_.IsValid(); }
        hgl::render::vulkan::SubmissionQueryResult GetLastCompletionQuery() const { return last_query_; }
        bool IsCompletionReported() const { return completion_reported_; }
        const char *GetReason() const { return reason_; }
    };

    /// 事务对外查询快照（不暴露 Vulkan 资源所有权）。
    struct TextureCandidateUploadInfo
    {
        uint64_t id = 0;
        TextureCandidateState state = TextureCandidateState::Empty;
        TextureCandidateImageSpec spec;
        uint64_t target_unique_id = 0;
        uint64_t base_content_revision = 0;
        uint64_t total_snapshot_bytes = 0;
        uint64_t accounted_bytes = 0;
        bool has_submission_token = false;
        hgl::render::vulkan::GpuSubmissionToken submission_token;
        bool completion_reported = false;
        const char *reason = "";
    };

    /// 发布钩子（仅在证据证明完成且身份/修订/规格复核全部通过后调用一次）。
    using TextureCandidatePublishFn = bool (*)(void *user,
                                               ::hgl::render::vulkan::Texture2DArray *target,
                                               ::hgl::render::vulkan::Texture2DArray *candidate,
                                               uint64_t next_content_revision,
                                               const char *reason);

    /// TextureManager 内部持有的不透明事务载荷（定义在 TextureCandidateUpload.cpp）。
    struct TextureCandidateUpload;
}//namespace hgl::scene
