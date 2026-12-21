#pragma once

#include <hgl/scene/ssbo/ClusterCutParams.h>
#include <hgl/scene/ssbo/ClusterSelectionRows.h>
#include <hgl/render/vulkan/VK.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/type/String.h>

#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::ecs
{
    /// C4-B：生产选择槽的状态。单调推进，任何失败都进 Invalid（整批作废）。
    enum class ClusterSelectionSlotState : uint8_t
    {
        Idle = 0,        ///< 可 Prepare
        Prepared = 1,    ///< 参数/容量已校验，等待录制
        Recording = 2,   ///< 正在向外部 command buffer 录制
        Recorded = 3,    ///< 录制完成，等待 RenderTarget 提交
        Submitted = 4,   ///< 已绑定真实 queue token，等待完成
        Complete = 5,    ///< token 证明完成，可回读/复用
        Invalid = 6,     ///< 本批作废；不得发布部分结果
    };

    /// 设备派发上限（来自 VkPhysicalDeviceLimits::maxComputeWorkGroupCount）。
    struct ClusterSelectionDispatchLimits
    {
        uint32_t max_group_count_x = 0;
        uint32_t max_group_count_y = 0;
    };

    /// 录制方按此派发三核 + 生成核；所有数值已在 Prepare 时与设备上限核对。
    struct ClusterSelectionDispatchPlan
    {
        uint32_t gen_groups_x = 0;      ///< ceil(candidate_count / 64)，y/z = 1
        uint32_t nf_groups_x = 0;       ///< ceil(max_group_count / 64)
        uint32_t closure_groups_x = 0;  ///< = work_item_capacity
        uint32_t cut_groups_x = 0;      ///< ceil(max_cluster_count / 64)
        uint32_t work_item_capacity = 0;///< y 维（按容量上界）
    };

    /// Prepare 的输入：身份、容量与只读参数块。
    /// 不包含任何 GPU 句柄所有权；缓冲由生产调用方（世界/视图/帧槽）持有。
    struct ClusterSelectionPrepareInput
    {
        uint32_t frame_slot = 0;
        uint32_t candidate_count = 0;
        uint32_t work_item_capacity = 0;   ///< 发射表容量 = 派发 y 维上界
        uint32_t max_cluster_count = 0;    ///< 本批单行最大 cluster 数
        uint32_t max_group_count = 0;      ///< 本批单行最大 group 数
        scene::ssbo::ClusterCutParams params{};
    };

    /**
    * C4-B 的生产选择槽**契约层**：只管理状态、容量与参数发布，不拥有 queue/cmd/context/
    * registry/Geometry。真正的录制由生产调用方在既有 `RenderCmdBuffer` 上完成，然后：
    *
    *   Prepare → MarkRecording(cmd) → [调用方录制 gen→NF→闭包→cut] → MarkRecorded()
    *   → RenderTarget 提交整帧 → BindSubmission(token) → TryRetire(queue) → Complete
    *
    * 约束（contract §0.1b）：
    * - Submitted 未完成时拒绝 Prepare / 扩容 / 释放；
    * - token 只能由本槽原样保存并用于 TryRetire，禁止重新采样 queue 状态；
    * - overflow / candidate rejected / capacity mismatch / diag 非零 ⇒ 整批 Invalid；
    * - 空候选是合法空结果。
    */
    class ClusterSelectionSlot
    {
    public:
        ClusterSelectionSlot() = default;
        ClusterSelectionSlot(const ClusterSelectionSlot &) = delete;
        ClusterSelectionSlot &operator=(const ClusterSelectionSlot &) = delete;

        /// 校验容量/派发/帧槽并进入 Prepared。失败返回 false + error，状态不变。
        bool Prepare(const ClusterSelectionPrepareInput &input,
                     const ClusterSelectionDispatchLimits &limits,
                     AnsiString &error);

        /// 进入 Recording；`cmd` 只是外部命令缓冲的身份，不取得所有权、不 reset。
        bool MarkRecording(VkCommandBuffer cmd, AnsiString &error);

        /// 录制完成；仍等待外部提交。
        bool MarkRecorded(AnsiString &error);

        /// 绑定真实提交凭据（Recorded → Submitted）。token 必须有效且队列身份非 0。
        bool BindSubmission(const ::hgl::render::vulkan::GpuSubmissionToken &token, AnsiString &error);

        /// 只有原 token 被证明完成才允许退役；Invalid 批次退役后仍保持 Invalid。
        bool TryRetire(::hgl::render::vulkan::Queue &queue, AnsiString &error);

        /// 取消未提交批次（Prepared/Recording/Recorded → Idle）。
        bool Cancel(AnsiString &error);

        /// 整批作废；在途 token 保留至 TryRetire 证明完成。
        void Invalidate(const char *reason);

        /// 确认作废批次并回到 Idle。未提交的录制命令必须由其所有者先丢弃。
        /// 在途提交未退役时拒绝重置。
        bool ResetInvalid(AnsiString &error);

        /// GPU 完成后的唯一发布入口：header/diag 不合法 ⇒ Invalid 且返回 false。
        /// `diag` 指向 4 个 host 镜像字（[0]=closure_flips, [1]=invalid_balls, [2]=越界/未收敛）。
        bool ApplyFinalize(const scene::ssbo::ClusterSelectionHeader &header,
                           const uint32_t *diag,
                           AnsiString &error);

        /// 允许再次 Prepare（Idle/Complete）。
        bool IsReusable() const;

        ClusterSelectionSlotState GetState() const { return state_; }
        bool IsInvalid() const { return state_ == ClusterSelectionSlotState::Invalid; }
        bool HasInFlightSubmission() const { return token_.IsValid(); }

        uint32_t GetFrameSlot() const { return frame_slot_; }
        uint32_t GetWorkItemCapacity() const { return work_item_capacity_; }
        uint32_t GetSelectedCapacity() const { return selected_capacity_; }
        uint32_t GetNfWordCount() const { return nf_word_count_; }
        uint32_t GetNfStride() const { return nf_stride_; }
        uint64_t GetBatchSerial() const { return batch_serial_; }

        /// 三核/生成核的派发网格。只在 Prepared/Recording/Recorded 有效。
        bool GetDispatchPlan(ClusterSelectionDispatchPlan &plan) const;

        /// 只读参数块（宿主镜像）。录制方按它填 GPU 参数缓冲；本槽不释放其地址。
        const scene::ssbo::ClusterCutParams &GetParams() const { return params_; }

        const ::hgl::render::vulkan::GpuSubmissionToken &GetSubmissionToken() const { return token_; }

        /// 容量上界的纯函数封装（u32 语义；回绕或 > 0xFFFFFFFF 返回 false）。
        static bool ComputeSelectedCapacity(uint32_t work_item_capacity,
                                            uint32_t max_cluster_count,
                                            uint64_t &out);
        static bool ComputeNfWords(uint32_t work_item_capacity,
                                   uint32_t max_group_count,
                                   uint64_t &out);

    private:
        ClusterSelectionSlotState state_ = ClusterSelectionSlotState::Idle;
        uint32_t frame_slot_ = 0;
        uint32_t candidate_count_ = 0;
        uint32_t work_item_capacity_ = 0;
        uint32_t max_cluster_count_ = 0;
        uint32_t max_group_count_ = 0;
        uint32_t selected_capacity_ = 0;
        uint32_t nf_word_count_ = 0;
        uint32_t nf_stride_ = 0;
        uint64_t batch_serial_ = 0;
        scene::ssbo::ClusterCutParams params_{};
        ::hgl::render::vulkan::GpuSubmissionToken token_{};
    };
}//namespace hgl::ecs
