#include <hgl/ecs/support/cull/ClusterSelectionSlot.h>
#include <hgl/common/RenderOptions.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/render/vulkan/Queue.h>



namespace hgl::ecs
{
namespace
{
    constexpr uint32_t kClusterLocalSize = 64;

    uint32_t CeilDiv(const uint32_t value, const uint32_t divisor)
    {
        return divisor == 0 ? 0 : value / divisor + (value % divisor != 0u ? 1u : 0u);
    }

    void SetError(AnsiString &error, const char *what)
    {
        error = AnsiString(what);
    }
}//namespace

bool ClusterSelectionSlot::ComputeSelectedCapacity(const uint32_t work_item_capacity,
                                                   const uint32_t max_cluster_count,
                                                   uint64_t &out)
{
    out = 0;
    if (work_item_capacity == 0u || max_cluster_count == 0u)
        return true;
    const uint64_t product = uint64_t(work_item_capacity) * uint64_t(max_cluster_count);
    if (product > 0xFFFFFFFFull)
        return false;
    out = product;
    return true;
}

bool ClusterSelectionSlot::ComputeNfWords(const uint32_t work_item_capacity,
                                          const uint32_t max_group_count,
                                          uint64_t &out)
{
    out = 0;
    if (work_item_capacity == 0u || max_group_count == 0u)
        return true;
    const uint64_t product = uint64_t(work_item_capacity) * uint64_t(max_group_count);
    if (product > 0xFFFFFFFFull)
        return false;
    out = product;
    return true;
}

bool ClusterSelectionSlot::IsReusable() const
{
    return state_ == ClusterSelectionSlotState::Idle
        || state_ == ClusterSelectionSlotState::Complete;
}

bool ClusterSelectionSlot::Prepare(const ClusterSelectionPrepareInput &input,
                                   const ClusterSelectionDispatchLimits &limits,
                                   AnsiString &error)
{
    error.Clear();
    if (!IsReusable())
    {
        SetError(error, "选择槽仍在准备/在途/作废状态，禁止重新 Prepare");
        return false;
    }
    if (input.frame_slot >= 1u)
    {
        SetError(error, "帧槽号超出 1u");
        return false;
    }
    if (input.candidate_count > 0u && input.work_item_capacity == 0u)
    {
        SetError(error, "有候选却申请了 0 行发射表");
        return false;
    }
    if (input.candidate_count > 0u
        && (input.max_cluster_count == 0u || input.max_group_count == 0u))
    {
        SetError(error, "有候选却缺少 max_cluster_count/max_group_count");
        return false;
    }

    uint64_t selected_capacity = 0;
    uint64_t nf_words = 0;
    if (!ComputeSelectedCapacity(input.work_item_capacity, input.max_cluster_count, selected_capacity))
    {
        SetError(error, "selected 容量上界超出 u32 行号空间");
        return false;
    }
    if (!ComputeNfWords(input.work_item_capacity, input.max_group_count, nf_words))
    {
        SetError(error, "NF 字数上界超出 u32");
        return false;
    }
    if (selected_capacity > 0xFFFFFFFFull || nf_words > 0xFFFFFFFFull)
    {
        SetError(error, "容量上界超出 u32");
        return false;
    }

    // 派发上限：x 取 cluster/group 两者较大者；y 是发射表容量（提交前只能按上界）。
    const uint32_t dispatch_x = (input.max_cluster_count > input.max_group_count
                                 ? CeilDiv(input.max_cluster_count, kClusterLocalSize)
                                 : CeilDiv(input.max_group_count, kClusterLocalSize));
    if (dispatch_x > limits.max_group_count_x
        || CeilDiv(input.candidate_count, kClusterLocalSize) > limits.max_group_count_x
        || input.work_item_capacity > limits.max_group_count_x)
    {
        SetError(error, "生成/cluster/group/闭包派发 x 超出 maxComputeWorkGroupCount");
        return false;
    }
    if (input.work_item_capacity > limits.max_group_count_y)
    {
        SetError(error, "工作项派发 y 超出 maxComputeWorkGroupCount");
        return false;
    }

    if (input.params.selected_capacity != uint32_t(selected_capacity)
        || input.params.nf_stride != input.max_group_count
        || input.params.work_item_count != input.work_item_capacity)
    {
        SetError(error, "ClusterCutParams 的容量/步长/派发上界与 Prepare 输入不一致");
        return false;
    }

    frame_slot_ = input.frame_slot;
    candidate_count_ = input.candidate_count;
    work_item_capacity_ = input.work_item_capacity;
    max_cluster_count_ = input.max_cluster_count;
    max_group_count_ = input.max_group_count;
    selected_capacity_ = uint32_t(selected_capacity);
    nf_word_count_ = uint32_t(nf_words);
    nf_stride_ = input.max_group_count;
    params_ = input.params;
    token_.Reset();
    ++batch_serial_;
    state_ = ClusterSelectionSlotState::Prepared;
    return true;
}

bool ClusterSelectionSlot::GetDispatchPlan(ClusterSelectionDispatchPlan &plan) const
{
    plan = ClusterSelectionDispatchPlan{};
    if (state_ == ClusterSelectionSlotState::Idle
        || state_ == ClusterSelectionSlotState::Submitted
        || state_ == ClusterSelectionSlotState::Complete
        || state_ == ClusterSelectionSlotState::Invalid)
        return false;

    plan.gen_groups_x = candidate_count_ == 0u ? 0u : CeilDiv(candidate_count_, kClusterLocalSize);
    plan.nf_groups_x = CeilDiv(max_group_count_, kClusterLocalSize);
    plan.closure_groups_x = work_item_capacity_;
    plan.cut_groups_x = CeilDiv(max_cluster_count_, kClusterLocalSize);
    plan.work_item_capacity = work_item_capacity_;
    return true;
}

bool ClusterSelectionSlot::MarkRecording(const VkCommandBuffer cmd, AnsiString &error)
{
    error.Clear();
    if (state_ != ClusterSelectionSlotState::Prepared)
    {
        SetError(error, "只有 Prepared 槽可以开始录制");
        return false;
    }
    if (cmd == VK_NULL_HANDLE)
    {
        SetError(error, "录制目标 command buffer 为空");
        return false;
    }
    state_ = ClusterSelectionSlotState::Recording;
    return true;
}

bool ClusterSelectionSlot::MarkRecorded(AnsiString &error)
{
    error.Clear();
    if (state_ != ClusterSelectionSlotState::Recording)
    {
        SetError(error, "只有 Recording 槽可以结束录制");
        return false;
    }
    state_ = ClusterSelectionSlotState::Recorded;
    return true;
}

bool ClusterSelectionSlot::BindSubmission(const ::hgl::render::vulkan::GpuSubmissionToken &token, AnsiString &error)
{
    error.Clear();
    if (state_ != ClusterSelectionSlotState::Recorded)
    {
        SetError(error, "只有 Recorded 槽可以绑定提交凭据");
        return false;
    }
    if (!token.IsValid())
    {
        SetError(error, "提交凭据无效");
        return false;
    }
    token_ = token;
    state_ = ClusterSelectionSlotState::Submitted;
    return true;
}

bool ClusterSelectionSlot::TryRetire(::hgl::render::vulkan::Queue &queue, AnsiString &error)
{
    error.Clear();
    if ((state_ != ClusterSelectionSlotState::Submitted
         && state_ != ClusterSelectionSlotState::Invalid) || !token_.IsValid())
    {
        SetError(error, "只有 Submitted 槽可以退役");
        return false;
    }
    if (!queue.IsSubmissionComplete(token_))
    {
        SetError(error, "提交尚未证明完成");
        return false;
    }
    token_.Reset();
    if (state_ == ClusterSelectionSlotState::Submitted)
        state_ = ClusterSelectionSlotState::Complete;
    return true;
}

bool ClusterSelectionSlot::Cancel(AnsiString &error)
{
    error.Clear();
    if (state_ == ClusterSelectionSlotState::Submitted)
    {
        SetError(error, "已提交批次不能取消；必须等 token 完成后退役");
        return false;
    }
    if (state_ == ClusterSelectionSlotState::Recording
        || state_ == ClusterSelectionSlotState::Recorded
        || state_ == ClusterSelectionSlotState::Prepared)
    {
        token_.Reset();
        state_ = ClusterSelectionSlotState::Idle;
        return true;
    }
    SetError(error, "当前状态没有可取消的批次");
    return false;
}

void ClusterSelectionSlot::Invalidate(const char *reason)
{
    state_ = ClusterSelectionSlotState::Invalid;
    MLogErrorF(ECSCull,"[ClusterSelectionSlot] 批次 {} 作废：{}",
              static_cast<unsigned long long>(batch_serial_), reason ? reason : "unknown");
}

bool ClusterSelectionSlot::ResetInvalid(AnsiString &error)
{
    error.Clear();
    if (state_ != ClusterSelectionSlotState::Invalid)
    {
        SetError(error, "只有 Invalid 批次可以重置");
        return false;
    }
    if (token_.IsValid())
    {
        SetError(error, "作废批次的提交尚未退役，禁止重置");
        return false;
    }
    state_ = ClusterSelectionSlotState::Idle;
    return true;
}

bool ClusterSelectionSlot::ApplyFinalize(const scene::ssbo::ClusterSelectionHeader &header,
                                         const uint32_t *diag,
                                         AnsiString &error)
{
    error.Clear();
    if (state_ != ClusterSelectionSlotState::Complete)
    {
        SetError(error, "只有 Complete 批次可以发布 finalize");
        return false;
    }
    if (header.overflow_flags != 0u)
    {
        SetError(error, "选择/可见表溢出");
        Invalidate("overflow_flags != 0");
        return false;
    }
    if (header.selected_count > selected_capacity_)
    {
        SetError(error, "selected_count 超出申请容量");
        Invalidate("selected_count > capacity");
        return false;
    }
    if (header.stage != scene::ssbo::kClusterStageReady)
    {
        SetError(error, "选择批次未到达 Ready");
        Invalidate("stage != Ready");
        return false;
    }
    if (header.work_item_count > work_item_capacity_)
    {
        SetError(error, "header.work_item_count 超出申请容量");
        Invalidate("work_item_count > capacity");
        return false;
    }
    if (!diag || diag[1] != 0u || diag[2] != 0u)
    {
        SetError(error, "GPU 诊断非零（非法误差球/越界/未收敛）");
        Invalidate("diag nonzero");
        return false;
    }
    return true;
}
}//namespace hgl::ecs
