#include<hgl/render/vulkan/SyncShadowContrast.h>
#include<hgl/log/Log.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl::scene;

    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncShadowContrast] %s",message);
        return false;
    }

    SyncPlanBarrier MakeImagePlan(const VkImage image,
                                  const uint32_t base_mip,const uint32_t levels,
                                  const VkPipelineStageFlags2 src_stage,
                                  const VkPipelineStageFlags2 dst_stage,
                                  const VkImageLayout old_layout,
                                  const VkImageLayout new_layout,
                                  const uint32_t reason)
    {
        SyncPlanBarrier plan;
        plan.is_image = true;
        plan.reason   = reason;
        plan.image.image      = image;
        plan.image.srcStageMask = src_stage;
        plan.image.dstStageMask = dst_stage;
        plan.image.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        plan.image.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        plan.image.oldLayout  = old_layout;
        plan.image.newLayout  = new_layout;
        plan.range = {VK_IMAGE_ASPECT_COLOR_BIT,base_mip,levels,0,1};
        return plan;
    }

    SyncTraceEvent MakeImageEvent(const VkImage image,
                                  const uint32_t base_mip,const uint32_t levels,
                                  const VkPipelineStageFlags2 src_stage,
                                  const VkPipelineStageFlags2 dst_stage,
                                  const VkImageLayout old_layout,
                                  const VkImageLayout new_layout,
                                  const SyncBarrierOrigin origin,
                                  const uint32_t pass_index)
    {
        SyncTraceEvent event;
        event.resource_kind = static_cast<uint32_t>(SyncResourceKind::Image);
        event.resource_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(image));
        event.src_stage = src_stage;
        event.dst_stage = dst_stage;
        event.src_access = VK_ACCESS_2_SHADER_WRITE_BIT;
        event.dst_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        event.old_layout = static_cast<uint32_t>(old_layout);
        event.new_layout = static_cast<uint32_t>(new_layout);
        event.aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT;
        event.base_mip = base_mip;
        event.level_count = levels;
        event.base_layer = 0;
        event.layer_count = 1;
        event.origin = static_cast<uint32_t>(origin);
        event.pass_index = pass_index;
        return event;
    }

    // SyncTraceFrame 约 0.5 MB，不能放栈上：所有用例共享一块静态存储，逐例清空。
    SyncTraceFrame &FrameStorage()
    {
        static SyncTraceFrame frame;
        return frame;
    }

    struct Fixture
    {
        SyncTraceFrame &actual = FrameStorage();
        SyncContrastReport report;

        Fixture() { actual.event_count = 0; }

        void Push(const SyncTraceEvent &event)
        {
            actual.events[actual.event_count++] = event;
        }
    };
}//namespace

int main()
{
    using namespace hgl::scene;

    const VkImage image_a = reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x1000));
    const VkImage image_b = reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x2000));

    const SyncContrastOptions no_compute{};

    // ── 1. 无实际帧：valid=false，但计划数与失败数仍要给出 ────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        hgl::ValueArray<SyncPlanFailure> failures;

        SyncPlanFailure failure;
        failure.use_index = 3;
        failure.status = SyncPlanStatus::RangeFragmented;
        failure.detail = 0;
        failures.Add(failure);

        SyncContrastReport report;
        if(!Check(!BuildSyncContrast(plan,failures,SyncPlanStatus::RangeFragmented,
                                     nullptr,no_compute,report),
                  "missing actual frame must report invalid"))
            return 1;
        if(!Check(!report.valid && report.planner_failures==1u
               && report.failure_detail_count==1u,
                  "planner failures must be reported even without an actual frame"))
            return 2;
    }

    // ── 2. 完全匹配：legacy 与计划一致 ───────────────────────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        plan.Add(MakeImagePlan(image_a,0,1,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_IMAGE_LAYOUT_GENERAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               kSyncPlanReasonRAW));

        Fixture fixture;
        fixture.Push(MakeImageEvent(image_a,0,1,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    SyncBarrierOrigin::Automatic,2));

        if(!Check(BuildSyncContrast(plan,hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "matching contrast must succeed"))
            return 3;
        if(!Check(fixture.report.matched==1u && fixture.report.planned_missing==0u
               && fixture.report.actual_extra==0u,
                  "exact match must be reported as matched only"))
            return 4;
    }

    // ── 3. legacy 更宽的范围仍算覆盖（包含关系） ─────────────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        plan.Add(MakeImagePlan(image_a,1,1,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_IMAGE_LAYOUT_GENERAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               kSyncPlanReasonRAW));

        Fixture fixture;
        fixture.Push(MakeImageEvent(image_a,0,4,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    SyncBarrierOrigin::Automatic,1));

        if(!Check(BuildSyncContrast(plan,hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "coarse contrast must succeed"))
            return 5;
        if(!Check(fixture.report.matched==1u && fixture.report.actual_extra==0u,
                  "a coarser legacy barrier still covers the plan range"))
            return 6;
    }

    // ── 4. 计划有、实际无 ⇒ planned_missing ─────────────────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        plan.Add(MakeImagePlan(image_b,0,1,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_IMAGE_LAYOUT_GENERAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               kSyncPlanReasonRAW));

        Fixture fixture;
        fixture.Push(MakeImageEvent(image_a,0,1,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    SyncBarrierOrigin::Automatic,1));

        if(!Check(BuildSyncContrast(plan,hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "missing contrast must succeed"))
            return 7;
        if(!Check(fixture.report.planned_missing==1u && fixture.report.missing_detail_count==1u
               && fixture.report.actual_extra==1u,
                  "a different resource must be missing on both sides"))
            return 8;
    }

    // ── 5. 实际有、计划无 ⇒ actual_extra ────────────────────────────────
    {
        Fixture fixture;
        fixture.Push(MakeImageEvent(image_a,0,1,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    SyncBarrierOrigin::Automatic,1));

        if(!Check(BuildSyncContrast(hgl::ValueArray<SyncPlanBarrier>{},
                                    hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "extra contrast must succeed"))
            return 9;
        if(!Check(fixture.report.actual_extra==1u && fixture.report.extra_detail_count==1u
               && fixture.report.planned_missing==0u,
                  "an unmatched automatic barrier must be extra"))
            return 10;
    }

    // ── 6. 字段不一致不算匹配 ───────────────────────────────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        plan.Add(MakeImagePlan(image_a,0,1,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_IMAGE_LAYOUT_GENERAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               kSyncPlanReasonRAW));

        Fixture fixture;
        // dst stage 不同
        fixture.Push(MakeImageEvent(image_a,0,1,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    SyncBarrierOrigin::Automatic,1));

        if(!Check(BuildSyncContrast(plan,hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "mismatch contrast must succeed"))
            return 11;
        if(!Check(fixture.report.matched==0u && fixture.report.planned_missing==1u,
                  "a different destination stage must not count as matched"))
            return 12;
    }

    // ── 7. Manual 事件按 pass 类型分类 ──────────────────────────────────
    {
        Fixture fixture;
        fixture.Push(MakeImageEvent(image_a,0,1,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    SyncBarrierOrigin::Manual,1));
        fixture.Push(MakeImageEvent(image_a,0,1,
                                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                    VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                    SyncBarrierOrigin::Manual,5));

        const uint32_t compute_passes[] = {1u,2u};
        SyncContrastOptions options;
        options.compute_pass_indices = compute_passes;
        options.compute_pass_count = 2u;

        if(!Check(BuildSyncContrast(hgl::ValueArray<SyncPlanBarrier>{},
                                    hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,options,fixture.report),
                  "manual classification must succeed"))
            return 13;
        if(!Check(fixture.report.manual_compute==1u && fixture.report.manual_graphics==1u,
                  "manual events must be split by compute vs graphics pass"))
            return 14;
        if(!Check(fixture.report.actual_extra==0u && fixture.report.actual_automatic==0u,
                  "manual events must not be counted as automatic extras"))
            return 15;
    }

    // ── 8. buffer 整块事件覆盖部分区间 ─────────────────────────────────
    {
        SyncPlanBarrier plan;
        plan.is_image = false;
        plan.buffer.buffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x3000));
        plan.buffer.offset = 64;
        plan.buffer.size = 64;
        plan.buffer.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        plan.buffer.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        plan.buffer.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        plan.buffer.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;

        SyncTraceEvent event;
        event.resource_kind = static_cast<uint32_t>(SyncResourceKind::Buffer);
        event.resource_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(plan.buffer.buffer));
        event.offset = 0;
        event.size = 0;
        event.flags = kSyncEventWholeSize;
        event.src_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        event.dst_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        event.src_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        event.dst_access = VK_ACCESS_2_SHADER_READ_BIT;
        event.origin = static_cast<uint32_t>(SyncBarrierOrigin::Automatic);

        Fixture fixture;
        fixture.Push(event);

        hgl::ValueArray<SyncPlanBarrier> plan_list;
        plan_list.Add(plan);

        if(!Check(BuildSyncContrast(plan_list,hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "whole-size contrast must succeed"))
            return 16;
        if(!Check(fixture.report.matched==1u,
                  "a whole-size legacy barrier must cover any buffer subrange"))
            return 17;
    }

    // ── 9. 明细有界 ────────────────────────────────────────────────────
    {
        hgl::ValueArray<SyncPlanBarrier> plan;
        for(uint32_t i=0;i<kMaxSyncContrastDetails+8u;++i)
            plan.Add(MakeImagePlan(image_a,0,1,
                                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                   VK_IMAGE_LAYOUT_GENERAL,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   kSyncPlanReasonRAW));

        Fixture fixture;

        if(!Check(BuildSyncContrast(plan,hgl::ValueArray<SyncPlanFailure>{},
                                    SyncPlanStatus::Ok,&fixture.actual,no_compute,fixture.report),
                  "detail bound contrast must succeed"))
            return 18;
        if(!Check(fixture.report.planned_missing==static_cast<uint32_t>(plan.GetCount()),
                  "every plan barrier must be counted as missing"))
            return 19;
        if(!Check(fixture.report.missing_detail_count==kMaxSyncContrastDetails,
                  "detail arrays must clamp without truncating counts"))
            return 20;
    }

    GLogInfo("[TestSyncShadowContrast] PASS");
    return 0;
}
