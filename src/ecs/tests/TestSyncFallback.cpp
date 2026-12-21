/**
 * 批次 C6：同步回退与使用声明合同（纯 CPU，无设备）。
 *
 * 覆盖批次 C 的四条不变量，每条都对应「没有它就会被悄悄放宽」的地方：
 *   1. 边台账（C3）：`doc/resource-sync-mrt-edge-ledger.md` §3/§4 的代码实体被逐行锁死，
 *      白名单成员、计划器独占集合、证据缺失集合三者互斥；加边漏配状态会在这里失败。
 *   2. 步骤真实使用（C1）：`ValidateFixedPathStepUses` 的边闭合判定（生产者必须写、
 *      消费者必须声明、被跳过的可选步骤不误伤）。
 *   3. 帧事务（C4）：前置条件失败**不**作废本帧、归因可读、`ResetFrame` 恢复干净起点。
 *   4. 影子零注入（C2）：影子计划存在、而实际帧里一条 automatic 事件都没有 ⇒
 *      `planned_missing == N && actual_automatic == 0`，即「对照不落地」是可断言的事实。
 */

#include<hgl/ecs/core/render/FixedSyncEdgeLedger.h>
#include<hgl/ecs/core/render/FixedPathConfig.h>
#include<hgl/ecs/support/render/FramePassScheduler.h>
#include<hgl/render/vulkan/SyncShadowContrast.h>
#include<hgl/log/Log.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using hgl::ecs::FixedPathStepDesc;
    using hgl::ecs::FixedPathStepRole;
    using hgl::ecs::FixedPathStepUse;
    using hgl::ecs::FixedPathValidation;
    using hgl::ecs::FixedSyncEdge;
    using hgl::ecs::FixedSyncEdgeState;

    using hgl::render::vulkan::SyncBarrierOrigin;
    using hgl::render::vulkan::SyncPlanBarrier;
    using hgl::render::vulkan::SyncPlanFailure;
    using hgl::render::vulkan::SyncPlanStatus;
    using hgl::render::vulkan::SyncTraceFrame;

    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncFallback] %s",message);
        return false;
    }

    bool SameText(const char *lhs,const char *rhs)
    {
        if(!lhs || !rhs)
            return false;

        for(uint32_t i=0u;;++i)
        {
            if(lhs[i]!=rhs[i])
                return false;
            if(lhs[i]=='\0')
                return true;
        }
    }

    // 只作为身份使用：校验器只判空，永不解引用。
    hgl::render::vulkan::Texture2D *FakeTexture(const uintptr_t id)
    {
        return reinterpret_cast<hgl::render::vulkan::Texture2D*>(id);
    }

    FixedPathStepUse MakeUse(hgl::render::vulkan::Texture2D *texture,
                             uint64_t stage,
                             uint64_t access,
                             uint32_t layout,
                             bool write)
    {
        FixedPathStepUse use;
        use.texture = texture;
        use.name    = "declared-use";
        use.stage   = stage;
        use.access  = access;
        use.layout  = layout;
        use.write   = write;
        return use;
    }

    // SyncTraceFrame 约 0.5 MB，不能放栈上。
    SyncTraceFrame &FrameStorage()
    {
        static SyncTraceFrame frame;
        return frame;
    }

    SyncPlanBarrier MakePlanBarrier(const uintptr_t image_id,
                                    const uint32_t pass_index,
                                    const VkImageLayout old_layout,
                                    const VkImageLayout new_layout)
    {
        SyncPlanBarrier barrier;
        barrier.is_image          = true;
        barrier.reason            = hgl::render::vulkan::kSyncPlanReasonRAW|hgl::render::vulkan::kSyncPlanReasonLayout;
        barrier.resource.index    = pass_index;
        barrier.resource.generation = 1u;

        barrier.range.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.range.baseMipLevel   = 0u;
        barrier.range.levelCount     = 1u;
        barrier.range.baseArrayLayer = 0u;
        barrier.range.layerCount     = 1u;

        barrier.image.sType            = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.image.image            = reinterpret_cast<VkImage>(image_id);
        barrier.image.srcStageMask     = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.image.srcAccessMask    = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.image.dstStageMask     = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.image.dstAccessMask    = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        barrier.image.oldLayout        = old_layout;
        barrier.image.newLayout        = new_layout;
        barrier.image.subresourceRange = barrier.range;
        return barrier;
    }
}

int main()
{
    using hgl::ecs::FramePassScheduler;

    // ── 1. 边台账：表完整性（C3）────────────────────────────────────────────
    if(!Check(hgl::ecs::kFixedSyncEdgeCount == 22u,"edge ledger must hold 22 edges (10 main + 5 other + 7 capture)"))
        return 1;

    for(uint32_t i=0u;i<hgl::ecs::kFixedSyncEdgeCount;++i)
    {
        const char *name = hgl::ecs::FixedSyncEdgeName(static_cast<FixedSyncEdge>(i));
        if(!name || name[0]=='\0' || name[0]=='?' || name[1]!='-')
        {
            GLogError("[TestSyncFallback] edge %u has no ledger id (name=%s)",
                      i,name ? name : "(null)");
            return 2;
        }
    }

    if(!Check(SameText(hgl::ecs::FixedSyncEdgeName(FixedSyncEdge::Count),"?"),
              "Count sentinel must stay unnamed"))
        return 3;

    // ── 2. §4 白名单成员逐条锁定（C3）───────────────────────────────────────
    //     白名单是「auto 开启时允许继续 legacy 的唯一集合」，任何新增都必须同步文档。
    static const FixedSyncEdge kWhitelist[] =
    {
        FixedSyncEdge::M01_SwapchainAcquireToFirstWrite,
        FixedSyncEdge::M05_CullBufferWriteToDrawRead,
        FixedSyncEdge::M08_LastPassToPresentSrc,
        FixedSyncEdge::M09_SubmitToNextFrameFence,
        FixedSyncEdge::O01_MainLaneWaitsForSubPass,
        FixedSyncEdge::O02_SubPassCpuFenceWait,
        FixedSyncEdge::O05_CSMCascadeIsolation,
        FixedSyncEdge::C01_AttachmentFinalToReadback,
        FixedSyncEdge::C02_ReadbackSubmitToCpuFetch,
        FixedSyncEdge::C03_CaptureTimingGate,
    };

    uint32_t whitelist_count = 0u;
    uint32_t exclusive_count = 0u;
    uint32_t unknown_count   = 0u;
    uint32_t pending_count   = 0u;
    uint32_t external_count  = 0u;

    for(uint32_t i=0u;i<hgl::ecs::kFixedSyncEdgeCount;++i)
    {
        const FixedSyncEdge edge = static_cast<FixedSyncEdge>(i);
        const bool listed = hgl::ecs::IsFixedSyncEdgeLegacyWhitelisted(edge);

        bool expected = false;
        for(const FixedSyncEdge &w:kWhitelist)
            if(w==edge)
                expected = true;

        if(listed!=expected)
        {
            GLogError("[TestSyncFallback] %s whitelist membership changed (got %d want %d)",
                      hgl::ecs::FixedSyncEdgeName(edge),listed?1:0,expected?1:0);
            return 4;
        }

        if(listed)
            ++whitelist_count;

        switch(hgl::ecs::GetFixedSyncEdgeState(edge))
        {
        case FixedSyncEdgeState::Automatic:          ++exclusive_count; break;
        case FixedSyncEdgeState::LegacyWhitelisted:  break;
        case FixedSyncEdgeState::LegacyPendingProof: ++pending_count;   break;
        case FixedSyncEdgeState::External:           ++external_count;  break;
        case FixedSyncEdgeState::Unknown:            ++unknown_count;   break;
        }

        // 白名单与「必须计划器独占」/「证据缺失」互斥：否则 auto 可以拿豁免绕开自己该做的边。
        if(listed
         && (hgl::ecs::IsFixedSyncEdgePlannerExclusive(edge)
          || hgl::ecs::IsFixedSyncEdgeUnknown(edge)))
        {
            GLogError("[TestSyncFallback] %s is both whitelisted and planner-owned/unknown",
                      hgl::ecs::FixedSyncEdgeName(edge));
            return 5;
        }
    }

    if(!Check(whitelist_count == 10u,"§4 whitelist must stay exactly 10 edges")
     || !Check(exclusive_count == 6u,"planner-exclusive set must stay {M-02,M-03,M-04,M-06,M-07,O-03}")
     || !Check(unknown_count == 3u,"unknown set must stay {M-10,C-04,C-05}")
     || !Check(pending_count == 3u,"pending-proof set must stay {O-04,C-06,C-07}")
     || !Check(external_count == 4u,"external set must stay {M-09,O-01,O-02,C-02}"))
        return 6;

    // 证据缺失的三条边永远不能被当成「已覆盖」——它们正是批次 D/E 要补的缺口。
    if(!Check(hgl::ecs::IsFixedSyncEdgeUnknown(FixedSyncEdge::M10_ShaderImplicitSamplerRead)
           && hgl::ecs::IsFixedSyncEdgeUnknown(FixedSyncEdge::C04_FrameIdentityAttribution)
           && hgl::ecs::IsFixedSyncEdgeUnknown(FixedSyncEdge::C05_MRTAttachmentGrouping)
           && !hgl::ecs::IsFixedSyncEdgeLegacyWhitelisted(FixedSyncEdge::C04_FrameIdentityAttribution)
           && !hgl::ecs::IsFixedSyncEdgeLegacyWhitelisted(FixedSyncEdge::C05_MRTAttachmentGrouping),
              "M-10/C-04/C-05 must stay unknown and outside the whitelist"))
        return 7;

    // 状态名可诊断（回退日志依赖它）。
    if(!Check(SameText(hgl::ecs::FixedSyncEdgeStateName(FixedSyncEdgeState::Automatic),"automatic")
           && SameText(hgl::ecs::FixedSyncEdgeStateName(FixedSyncEdgeState::LegacyWhitelisted),"legacy_whitelisted")
           && SameText(hgl::ecs::FixedSyncEdgeStateName(FixedSyncEdgeState::LegacyPendingProof),"legacy_pending_proof")
           && SameText(hgl::ecs::FixedSyncEdgeStateName(FixedSyncEdgeState::External),"external")
           && SameText(hgl::ecs::FixedSyncEdgeStateName(FixedSyncEdgeState::Unknown),"unknown"),
              "edge state names must stay stable for diagnostics"))
        return 8;

    // ── 3. 步骤真实使用声明（C1）────────────────────────────────────────────
    hgl::render::vulkan::Texture2D *tex_a = FakeTexture(static_cast<uintptr_t>(0x2000u));
    hgl::render::vulkan::Texture2D *tex_b = FakeTexture(static_cast<uintptr_t>(0x2100u));

    const uint64_t stage_write  = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const uint64_t access_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    const uint64_t stage_read   = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    const uint64_t access_read  = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    const uint32_t layout_write = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const uint32_t layout_read  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    FixedPathStepDesc producer_then_consumer[2] =
    {
        FixedPathStepDesc{ "mrt_producer",FixedPathStepRole::Producer },
        FixedPathStepDesc{ "sample_consumer",FixedPathStepRole::Consumer },
    };

    // 3.1 正常闭合：生产者写 A、消费者读 A。
    {
        FixedPathStepUse p_uses[1] = { MakeUse(tex_a,stage_write,access_write,layout_write,true) };
        FixedPathStepUse c_uses[1] = { MakeUse(tex_a,stage_read,access_read,layout_read,false) };
        const FixedPathStepUse *uses[2] = { p_uses,c_uses };
        uint32_t counts[2] = { 1u,1u };

        if(!Check(hgl::ecs::ValidateFixedPathStepUses(producer_then_consumer,uses,counts,2u)
                    == FixedPathValidation::Ok,
                  "producer write + consumer read of the same texture must close the edge"))
            return 9;

        // 3.2 同一批声明重复校验必须得到同一结论（诊断可复现）。
        if(!Check(hgl::ecs::ValidateFixedPathStepUses(producer_then_consumer,uses,counts,2u)
                    == FixedPathValidation::Ok,
                  "step-use validation is not deterministic"))
            return 10;
    }

    // 3.3 消费者早于生产者：顺序非法。
    {
        FixedPathStepDesc reversed[2] =
        {
            FixedPathStepDesc{ "sample_consumer",FixedPathStepRole::Consumer },
            FixedPathStepDesc{ "mrt_producer",FixedPathStepRole::Producer },
        };
        FixedPathStepUse r_uses[1] = { MakeUse(tex_a,stage_read,access_read,layout_read,false) };
        FixedPathStepUse w_uses[1] = { MakeUse(tex_a,stage_write,access_write,layout_write,true) };
        const FixedPathStepUse *uses[2] = { r_uses,w_uses };
        uint32_t counts[2] = { 1u,1u };

        if(!Check(hgl::ecs::ValidateFixedPathStepUses(reversed,uses,counts,2u)
                    == FixedPathValidation::StepOrderInvalid,
                  "consumer before producer must be rejected as StepOrderInvalid"))
            return 11;
    }

    // 3.4 生产者没有声明写：下游读到的是未知来源。
    {
        FixedPathStepUse p_uses[1] = { MakeUse(tex_a,stage_read,access_read,layout_read,false) };
        FixedPathStepUse c_uses[1] = { MakeUse(tex_a,stage_read,access_read,layout_read,false) };
        const FixedPathStepUse *uses[2] = { p_uses,c_uses };
        uint32_t counts[2] = { 1u,1u };

        if(!Check(hgl::ecs::ValidateFixedPathStepUses(producer_then_consumer,uses,counts,2u)
                    == FixedPathValidation::ProducerUseMissing,
                  "producer without a write use must be ProducerUseMissing"))
            return 12;
    }

    // 3.5 消费者完全不声明使用：等于靠隐式副作用同步。
    {
        FixedPathStepUse p_uses[1] = { MakeUse(tex_a,stage_write,access_write,layout_write,true) };
        const FixedPathStepUse *uses[2] = { p_uses,nullptr };
        uint32_t counts[2] = { 1u,0u };

        if(!Check(hgl::ecs::ValidateFixedPathStepUses(producer_then_consumer,uses,counts,2u)
                    == FixedPathValidation::ConsumerUseMissing,
                  "consumer with no declared use must be ConsumerUseMissing"))
            return 13;
    }

    // 3.6 声明存在但不可解析（逐字段）。
    {
        struct BadCase { FixedPathStepUse use; const char *what; };

        FixedPathStepUse null_texture = MakeUse(nullptr,stage_read,access_read,layout_read,false);
        FixedPathStepUse no_stage     = MakeUse(tex_a,0u,access_read,layout_read,false);
        FixedPathStepUse no_access    = MakeUse(tex_a,stage_read,0u,layout_read,false);
        FixedPathStepUse undefined_layout
                                      = MakeUse(tex_a,stage_read,access_read,
                                                static_cast<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED),false);
        FixedPathStepUse zero_levels  = MakeUse(tex_a,stage_read,access_read,layout_read,false);
        zero_levels.level_count       = 0u;
        FixedPathStepUse zero_layers  = MakeUse(tex_a,stage_read,access_read,layout_read,false);
        zero_layers.layer_count       = 0u;

        const BadCase cases[] =
        {
            { null_texture,"null texture" },
            { no_stage,"VK_PIPELINE_STAGE_2_NONE" },
            { no_access,"empty access mask" },
            { undefined_layout,"VK_IMAGE_LAYOUT_UNDEFINED" },
            { zero_levels,"level_count == 0" },
            { zero_layers,"layer_count == 0" },
        };

        for(const BadCase &bad:cases)
        {
            FixedPathStepUse p_uses[1] = { MakeUse(tex_a,stage_write,access_write,layout_write,true) };
            FixedPathStepUse c_uses[1] = { bad.use };
            const FixedPathStepUse *uses[2] = { p_uses,c_uses };
            uint32_t counts[2] = { 1u,1u };

            if(!Check(hgl::ecs::ValidateFixedPathStepUses(producer_then_consumer,uses,counts,2u)
                        == FixedPathValidation::StepUseMissing,
                      bad.what))
            {
                GLogError("[TestSyncFallback] unparsable consumer use (%s) must be StepUseMissing",bad.what);
                return 14;
            }
        }
    }

    // 3.7 声明了指针却给了零条使用：自相矛盾，拒绝。
    {
        FixedPathStepUse p_uses[1] = { MakeUse(tex_a,stage_write,access_write,layout_write,true) };
        FixedPathStepUse c_uses[1] = { MakeUse(tex_a,stage_read,access_read,layout_read,false) };
        const FixedPathStepUse *uses[2] = { p_uses,c_uses };
        uint32_t counts[2] = { 1u,0u };

        if(!Check(hgl::ecs::ValidateFixedPathStepUses(producer_then_consumer,uses,counts,2u)
                    == FixedPathValidation::StepUseMissing,
                  "non-null use array with count 0 must be StepUseMissing"))
            return 15;
    }

    // 3.8 被跳过的可选中间步骤不参与闭合（生产者在、消费者仍引用生产者产物）。
    {
        FixedPathStepDesc with_optional[3] =
        {
            FixedPathStepDesc{ "mrt_producer",FixedPathStepRole::Producer },
            FixedPathStepDesc{ "optional_sample",FixedPathStepRole::OptionalTransform },
            FixedPathStepDesc{ "sample_consumer",FixedPathStepRole::Consumer },
        };
        FixedPathStepUse p_uses[2] =
        {
            MakeUse(tex_a,stage_write,access_write,layout_write,true),
            MakeUse(tex_b,stage_write,access_write,layout_write,true),
        };
        FixedPathStepUse c_uses[1] = { MakeUse(tex_b,stage_read,access_read,layout_read,false) };
        const FixedPathStepUse *uses[3] = { p_uses,nullptr,c_uses };
        uint32_t counts[3] = { 2u,0u,1u };

        if(!Check(hgl::ecs::ValidateFixedPathStepUses(with_optional,uses,counts,3u)
                    == FixedPathValidation::Ok,
                  "skipped optional step must not break edge closure"))
            return 16;
    }

    if(!Check(!SameText(hgl::ecs::FixedPathValidationName(FixedPathValidation::StepUseMissing),"?")
           && !SameText(hgl::ecs::FixedPathValidationName(FixedPathValidation::ProducerUseMissing),"?")
           && !SameText(hgl::ecs::FixedPathValidationName(FixedPathValidation::ConsumerUseMissing),"?")
           && !SameText(hgl::ecs::FixedPathValidationName(FixedPathValidation::StepUseMissing),
                        hgl::ecs::FixedPathValidationName(FixedPathValidation::ProducerUseMissing)),
              "new validation statuses must carry distinct diagnostic names"))
        return 17;

    // ── 4. 帧事务（C4）─────────────────────────────────────────────────────
    {
        FramePassScheduler scheduler;

        if(!Check(scheduler.GetFrameTransactionState()==FramePassScheduler::FrameTransactionState::Idle
               && scheduler.GetFrameTransactionAbortReason()==FramePassScheduler::FrameTransactionAbortReason::None
               && scheduler.GetFrameSyncFallbackReason()==FramePassScheduler::FrameSyncFallbackReason::None
               && scheduler.GetLastAbortReason()==FramePassScheduler::FrameTransactionAbortReason::None
               && !scheduler.IsFrameTransactionAborted()
               && scheduler.GetShadowInjectionRefusalCount()==0u
               && scheduler.GetAttachmentLayoutUnknownCount()==0u,
                  "a fresh scheduler must start with a clean transaction and zero counters"))
            return 18;

        // 前置条件失败：尚未发出命令 ⇒ 不算作废，调用方修好前提后可以直接重试。
        if(!Check(!scheduler.Execute(nullptr)
               && !scheduler.IsFrameTransactionAborted()
               && scheduler.GetFrameTransactionState()==FramePassScheduler::FrameTransactionState::Idle
               && scheduler.GetLastAbortReason()==FramePassScheduler::FrameTransactionAbortReason::NullCommandBuffer
               && scheduler.GetFrameSyncFallbackReason()==FramePassScheduler::FrameSyncFallbackReason::None,
                  "null command buffer must fail as a retryable precondition error, not an abort"))
            return 19;

        // 归因可诊断：三类名字都必须稳定，且不能把不同原因合并成同一个字符串。
        if(!Check(SameText(FramePassScheduler::FrameTransactionAbortReasonName(
                        FramePassScheduler::FrameTransactionAbortReason::NullCommandBuffer),
                        "null_command_buffer")
               && SameText(FramePassScheduler::FrameSyncFallbackReasonName(
                        FramePassScheduler::FrameSyncFallbackReason::ScopeViolation),
                        "scope_violation")
               && SameText(FramePassScheduler::FrameSyncFallbackReasonName(
                        FramePassScheduler::FrameSyncFallbackReason::PlanIncomplete),
                        "plan_incomplete")
               && SameText(FramePassScheduler::FrameTransactionStateName(
                        FramePassScheduler::FrameTransactionState::Aborted),
                        "aborted"),
                  "transaction/fallback reasons must stay machine-readable"))
            return 20;

        for(uint32_t i=0u;i<=static_cast<uint32_t>(
                FramePassScheduler::FrameTransactionAbortReason::ComputeRecordFailed);++i)
        {
            const char *name = FramePassScheduler::FrameTransactionAbortReasonName(
                static_cast<FramePassScheduler::FrameTransactionAbortReason>(i));
            if(!name || name[0]=='\0')
            {
                GLogError("[TestSyncFallback] abort reason %u has no name",i);
                return 21;
            }
        }

        // 回退不等于作废：白名单外的边只说明「这帧不接管」，帧本身仍由 legacy 保持正确。
        if(!Check(SameText(FramePassScheduler::FrameSyncFallbackReasonName(
                        FramePassScheduler::FrameSyncFallbackReason::None),"none")
               && SameText(FramePassScheduler::FrameTransactionStateName(
                        FramePassScheduler::FrameTransactionState::Idle),"idle"),
                  "fallback state must stay distinguishable from abort state"))
            return 22;

        // 帧边界：作废/归因/计数都必须清零，否则上一帧的结论会污染下一帧的判断。
        scheduler.ResetFrame();

        if(!Check(scheduler.GetFrameTransactionState()==FramePassScheduler::FrameTransactionState::Idle
               && scheduler.GetLastAbortReason()==FramePassScheduler::FrameTransactionAbortReason::None
               && scheduler.GetFrameSyncFallbackReason()==FramePassScheduler::FrameSyncFallbackReason::None
               && scheduler.GetShadowInjectionRefusalCount()==0u
               && scheduler.GetAttachmentLayoutUnknownCount()==0u,
                  "ResetFrame must restore a clean transaction baseline"))
            return 23;

        // 无设备路径：附件布局无法证明时不得假装知道（C5 的保守侧）。
        VkImageLayout probe = VK_IMAGE_LAYOUT_UNDEFINED;
        const uint32_t before = scheduler.GetAttachmentLayoutUnknownCount();
        const bool proven = scheduler.GetAttachmentFrameLayout(nullptr,probe);

        if(!Check(!proven && scheduler.GetAttachmentLayoutUnknownCount()==before,
                  "a null attachment can never be proven and must not fabricate a layout"))
            return 24;
    }

    // ── 5. 影子零注入（C2）：计划存在但一条也没落地 ─────────────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        hgl::ValueArray<SyncPlanFailure> failures;

        plan.Add(MakePlanBarrier(static_cast<uintptr_t>(0x1000u),0u,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        plan.Add(MakePlanBarrier(static_cast<uintptr_t>(0x1100u),1u,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
        plan.Add(MakePlanBarrier(static_cast<uintptr_t>(0x1200u),2u,
                                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL));

        SyncTraceFrame &actual = FrameStorage();
        actual.event_count = 0u;
        actual.use_count   = 0u;

        hgl::render::vulkan::SyncContrastOptions options;
        hgl::render::vulkan::SyncContrastReport report;

        const bool built = hgl::render::vulkan::BuildSyncContrast(plan,failures,SyncPlanStatus::Ok,
                                                         &actual,options,report);

        if(!Check(built && report.valid,"contrast must be computable against an empty frame"))
            return 25;

        if(!Check(report.planned_barriers==3u
               && report.matched==0u
               && report.planned_missing==3u
               && report.actual_automatic==0u
               && report.actual_extra==0u
               && report.manual_compute==0u
               && report.manual_graphics==0u
               && report.planner_failures==0u,
                  "shadow plan with no injected events must report planned_missing only (zero injection)"))
            return 26;

        // 明细逐条可追溯：缺失集合必须正好是计划里的三个资源，顺序稳定。
        if(!Check(report.missing_detail_count==3u
               && report.missing[0].resource==static_cast<uint64_t>(static_cast<uintptr_t>(0x1000u))
               && report.missing[1].resource==static_cast<uint64_t>(static_cast<uintptr_t>(0x1100u))
               && report.missing[2].resource==static_cast<uint64_t>(static_cast<uintptr_t>(0x1200u)),
                  "missing detail list must identify every un-injected planned barrier"))
            return 27;

        // 同一输入重复对照得到同一结论（批次 E 的 Bridge 侧要能缓存这个结果）。
        hgl::render::vulkan::SyncContrastReport repeat;
        hgl::render::vulkan::BuildSyncContrast(plan,failures,SyncPlanStatus::Ok,&actual,options,repeat);

        if(!Check(repeat.planned_barriers==report.planned_barriers
               && repeat.planned_missing==report.planned_missing
               && repeat.matched==report.matched
               && repeat.actual_automatic==report.actual_automatic,
                  "shadow contrast must be deterministic"))
            return 28;

        // 计划本身失败 ⇒ 分类为「计划不完整」（对应整帧回退 PlanIncomplete）。
        failures.Add(SyncPlanFailure{ 2u,SyncPlanStatus::UnsupportedAccess,7u });

        hgl::render::vulkan::SyncContrastReport incomplete;
        hgl::render::vulkan::BuildSyncContrast(plan,failures,SyncPlanStatus::UnsupportedAccess,
                                      &actual,options,incomplete);

        if(!Check(incomplete.planner_failures==1u
               && incomplete.plan_status==static_cast<uint32_t>(SyncPlanStatus::UnsupportedAccess)
               && incomplete.failure_detail_count==1u
               && incomplete.failures[0].pass_index==2u
               && incomplete.failures[0].reason==static_cast<uint32_t>(SyncPlanStatus::UnsupportedAccess),
                  "planner failures must be classified separately from missing/injected events"))
            return 29;

        // 无采集帧：必须区分「没采到」与「无缺口」，不能把 valid=false 当成 0 缺口。
        hgl::render::vulkan::SyncContrastReport unavailable;
        if(!Check(!hgl::render::vulkan::BuildSyncContrast(plan,failures,SyncPlanStatus::Ok,
                                                 nullptr,options,unavailable)
               && !unavailable.valid
               && unavailable.planned_barriers==3u,
                  "a missing capture must be reported as unavailable, not as a clean frame"))
            return 30;

        // origin 标注：影子/手工两条通道不得混用同一条事件的归属。
        if(!Check(SyncBarrierOrigin::Automatic!=SyncBarrierOrigin::Manual,
                  "barrier origin must distinguish automatic from manual injection"))
            return 31;
    }

    GLogInfo("[TestSyncFallback] all checks passed");
    return 0;
}
