#include<hgl/render/vulkan/SyncPlan.h>
#include<hgl/log/Log.h>
using namespace hgl::render;

namespace
{
    using namespace hgl::scene;
using namespace hgl::render::vulkan;

    constexpr VkPipelineStageFlags2 kCompute  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr VkPipelineStageFlags2 kFragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr VkPipelineStageFlags2 kColorOut = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr VkPipelineStageFlags2 kEarlyDepth = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT;
    constexpr VkPipelineStageFlags2 kLateDepth  = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;

    constexpr VkAccessFlags2 kColorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags2 kColorRead  = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
    constexpr VkAccessFlags2 kDepthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags2 kSampledRead = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

    constexpr VkImageLayout kColorAttach  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    constexpr VkImageLayout kDepthAttach  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    constexpr VkImageLayout kSampled      = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncAutomatic] %s",message);
        return false;
    }

    SyncResourceUse ImageUse(const SyncResourceHandle resource,
                             const uint32_t pass,
                             const SyncAccessIntent intent,
                             const VkImageLayout layout,
                             const VkPipelineStageFlags2 stage,
                             const VkAccessFlags2 access)
    {
        SyncResourceUse use;
        use.resource = resource;
        use.pass_index = pass;
        use.intent = intent;
        use.layout = layout;
        use.stage = stage;
        use.access = access;
        use.image_range.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        use.image_range.base_mip = 0;
        use.image_range.level_count = 1;
        use.image_range.base_layer = 0;
        use.image_range.layer_count = 1;
        return use;
    }

    struct Rig
    {
        SyncResourceRegistry registry;
        SyncPlanBuilder      planner;

        Rig() { planner.SetRegistry(&registry); }

        Rig(const Rig &) = delete;
        Rig &operator=(const Rig &) = delete;

        SyncResourceHandle Image(const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
        {
            return registry.RegisterImage(0x4000,VK_FORMAT_R8G8B8A8_UNORM,aspect,1,1);
        }
    };
}//namespace

int main()
{
    using namespace hgl::scene;
using namespace hgl::render::vulkan;

    // ── 1. swapchain 首帧：UNDEFINED 初态 → 仅 layout 依赖，src 为 NONE ──
    //    对应 SetupScheduledTarget 对 swapchain 传 initial_layout=UNDEFINED。
    {
        Rig r;
        const SyncResourceHandle color = r.Image();

        r.planner.SetInitialImageState(color,VK_IMAGE_LAYOUT_UNDEFINED,
                                       VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);
        r.planner.AddUse(ImageUse(color,1,SyncAccessIntent::Write,
                                  kColorAttach,kColorOut,kColorWrite));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"first swapchain frame must plan"))
            return 1;
        if(!Check(r.planner.GetBarriers().GetCount()==1,"exactly one layout barrier expected"))
            return 2;

        const SyncPlanBarrier &b = r.planner.GetBarriers()[0];
        if(!Check(b.image.oldLayout==VK_IMAGE_LAYOUT_UNDEFINED
               && b.image.newLayout==kColorAttach,
                  "first frame must transition from UNDEFINED"))
            return 3;
        if(!Check(b.image.srcStageMask==VK_PIPELINE_STAGE_2_NONE
               && b.image.srcAccessMask==VK_ACCESS_2_NONE,
                  "discarded content must not wait on any stage"))
            return 4;
        if(!Check((b.reason&kSyncPlanReasonLayout)!=0
               && (b.reason&kSyncPlanReasonWAW)==0,
                  "only the layout reason applies on a discard frame"))
            return 5;
    }

    // ── 2. 附件写入 → 下一 pass 采样读：RAW，src 是附件写 ────────────────
    //    这是 legacy BuildTextureBarrier 在同一对 uses 上产出的同一条边。
    {
        Rig r;
        const SyncResourceHandle color = r.Image();
        r.planner.SetInitialImageState(color,kColorAttach,kColorOut,kColorWrite);

        r.planner.AddUse(ImageUse(color,1,SyncAccessIntent::Write,kColorAttach,kColorOut,kColorWrite));
        r.planner.AddUse(ImageUse(color,2,SyncAccessIntent::Read,kSampled,kFragment,kSampledRead));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"write then sampled read must plan"))
            return 6;

        // 与 legacy 一致：初态即 color attachment 且带写 ⇒ pass1 也有 WAW 屏障；
        // pass2 是 RAW。两条边 legacy 都会发，自动模式必须同数。
        const hgl::ValueArray<SyncPlanBarrier> &barriers = r.planner.GetBarriers();
        if(!Check(barriers.GetCount()==2,"legacy emits WAW then RAW for this pair"))
            return 7;

        if(!Check((barriers[0].reason&kSyncPlanReasonWAW)!=0,
                  "first edge must be WAW from the initial writer"))
            return 70;

        const SyncPlanBarrier &b = barriers[1];
        if(!Check((b.reason&kSyncPlanReasonRAW)!=0,"RAW reason missing"))
            return 8;
        if(!Check(b.image.srcStageMask==kColorOut
               && b.image.srcAccessMask==kColorWrite,
                  "RAW must source from the attachment write"))
            return 9;
        if(!Check(b.image.dstStageMask==kFragment
               && b.image.dstAccessMask==kSampledRead,
                  "RAW must target the sampled read"))
            return 10;
        if(!Check(b.image.oldLayout==kColorAttach && b.image.newLayout==kSampled,
                  "RAW must also carry the layout change"))
            return 11;
    }

    // ── 3. offscreen 跨帧：上帧以采样读结束 ⇒ 本帧首次写必须是 WAR ────────
    //    legacy 在同一情形下用 before.stage/access 作 src，两边一致。
    {
        Rig r;
        const SyncResourceHandle color = r.Image();

        // 帧末收尾布局通过显式初态注入：sample read 角色
        r.planner.SetInitialImageState(color,kSampled,kFragment,kSampledRead);
        r.planner.AddUse(ImageUse(color,1,SyncAccessIntent::Write,kColorAttach,kColorOut,kColorWrite));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"cross-frame write must plan"))
            return 12;
        if(!Check(r.planner.GetBarriers().GetCount()==1,"cross-frame expects one barrier"))
            return 13;

        const SyncPlanBarrier &b = r.planner.GetBarriers()[0];
        if(!Check((b.reason&kSyncPlanReasonWAR)!=0,
                  "previous sampled read must produce WAR, not WAW"))
            return 14;
        if(!Check(b.image.srcStageMask==kFragment
               && b.image.srcAccessMask==kSampledRead,
                  "WAR must wait on the previous reader"))
            return 15;
    }

    // ── 4. 上帧以附件写结束 ⇒ 本帧首次写是 WAW ──────────────────────────
    {
        Rig r;
        const SyncResourceHandle color = r.Image();

        r.planner.SetInitialImageState(color,kColorAttach,kColorOut,kColorWrite);
        r.planner.AddUse(ImageUse(color,1,SyncAccessIntent::Write,kColorAttach,kColorOut,kColorWrite));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"writer-carrying initial must plan"))
            return 16;
        if(!Check(r.planner.GetBarriers().GetCount()==1,"writer initial expects one barrier"))
            return 17;
        if(!Check((r.planner.GetBarriers()[0].reason&kSyncPlanReasonWAW)!=0,
                  "writer initial must produce WAW"))
            return 18;
    }

    // ── 5. 深度：附件写 → 采样读（aspect 用真实 depth） ─────────────────
    {
        Rig r;
        const SyncResourceHandle depth =
            r.registry.RegisterImage(0x5000,VK_FORMAT_D32_SFLOAT,VK_IMAGE_ASPECT_DEPTH_BIT,1,1);

        r.planner.SetInitialImageState(depth,kDepthAttach,
                                       kEarlyDepth|kLateDepth,kDepthWrite);

        SyncResourceUse write;
        write.resource = depth;
        write.pass_index = 1;
        write.intent = SyncAccessIntent::Write;
        write.layout = kDepthAttach;
        write.stage = kEarlyDepth|kLateDepth;
        write.access = kDepthWrite;
        write.image_range.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        write.image_range.level_count = 1;
        write.image_range.layer_count = 1;

        SyncResourceUse read = write;
        read.pass_index = 2;
        read.intent = SyncAccessIntent::Read;
        read.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        read.stage = kCompute;
        read.access = kSampledRead;

        r.planner.AddUse(write);
        r.planner.AddUse(read);

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"depth read-after-write must plan"))
            return 19;
        // 与 case 2 同理：初态带写 ⇒ WAW + RAW 两条边。
        if(!Check(r.planner.GetBarriers().GetCount()==2,"depth expects WAW then RAW"))
            return 20;

        const SyncPlanBarrier &b = r.planner.GetBarriers()[1];
        if(!Check((b.reason&kSyncPlanReasonRAW)!=0,"depth second edge must be RAW"))
            return 200;
        if(!Check(b.image.subresourceRange.aspectMask==VK_IMAGE_ASPECT_DEPTH_BIT,
                  "depth barrier must keep the depth aspect"))
            return 21;
        if(!Check(b.image.srcStageMask==(kEarlyDepth|kLateDepth)
               && b.image.srcAccessMask==kDepthWrite,
                  "depth RAW must source from early|late fragment tests"))
            return 22;
    }

    // ── 6. aspect 冲突：intersect 但不等 ⇒ 显式失败，不给错误 PASS ────────
    {
        Rig r;
        const SyncResourceHandle depth =
            r.registry.RegisterImage(0x6000,VK_FORMAT_D32_SFLOAT_S8_UINT,
                                     static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT
                                                                    |VK_IMAGE_ASPECT_STENCIL_BIT),1,1);

        r.planner.SetInitialImageState(depth,kDepthAttach,
                                       kEarlyDepth|kLateDepth,kDepthWrite);

        SyncResourceUse full;
        full.resource = depth;
        full.pass_index = 1;
        full.intent = SyncAccessIntent::Write;
        full.layout = kDepthAttach;
        full.stage = kEarlyDepth|kLateDepth;
        full.access = kDepthWrite;
        full.image_range.aspect = static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT
                                                                 |VK_IMAGE_ASPECT_STENCIL_BIT);
        full.image_range.level_count = 1;
        full.image_range.layer_count = 1;

        SyncResourceUse depth_only = full;
        depth_only.pass_index = 2;
        depth_only.intent = SyncAccessIntent::Read;
        depth_only.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        depth_only.stage = kCompute;
        depth_only.access = kSampledRead;
        depth_only.image_range.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;

        r.planner.AddUse(full);
        r.planner.AddUse(depth_only);

        if(!Check(r.planner.Build()==SyncPlanStatus::UnsupportedAccess,
                  "intersecting but different aspect must fail instead of losing the edge"))
            return 23;
    }

    // ── 7. 自动计划只含 image（buffer 不接管） ──────────────────────────
    {
        Rig r;
        const SyncResourceHandle color = r.Image();
        const SyncResourceHandle buffer = r.registry.RegisterBuffer(0x7000,1024);

        r.planner.SetInitialImageState(color,kColorAttach,kColorOut,kColorWrite);
        r.planner.SetInitialBufferState(buffer,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                        VK_ACCESS_2_SHADER_WRITE_BIT);

        r.planner.AddUse(ImageUse(color,1,SyncAccessIntent::Write,kColorAttach,kColorOut,kColorWrite));
        r.planner.AddUse(ImageUse(color,2,SyncAccessIntent::Read,kSampled,kFragment,kSampledRead));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"image-only plan must build"))
            return 24;

        for(int i=0;i<r.planner.GetBarriers().GetCount();++i)
            if(!Check(r.planner.GetBarriers()[i].is_image,
                      "attachment takeover plans must not contain buffer barriers"))
                return 25;
    }

    // ── 8. 确定性：同一序列重复构建逐字段一致 ──────────────────────────
    {
        Rig r;
        const SyncResourceHandle color = r.Image();
        r.planner.SetInitialImageState(color,kSampled,kFragment,kSampledRead);

        r.planner.AddUse(ImageUse(color,1,SyncAccessIntent::Write,kColorAttach,kColorOut,kColorWrite));
        r.planner.AddUse(ImageUse(color,2,SyncAccessIntent::Read,kSampled,kFragment,kSampledRead));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"determinism build must succeed"))
            return 26;

        const uint32_t first_count = static_cast<uint32_t>(r.planner.GetBarriers().GetCount());
        const VkPipelineStageFlags2 first_src = r.planner.GetBarriers()[0].image.srcStageMask;

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"repeat build must succeed"))
            return 27;
        if(!Check(static_cast<uint32_t>(r.planner.GetBarriers().GetCount())==first_count
               && r.planner.GetBarriers()[0].image.srcStageMask==first_src,
                  "repeat build must be identical"))
            return 28;
    }

    GLogInfo("[TestSyncAutomatic] PASS");
    return 0;
}
