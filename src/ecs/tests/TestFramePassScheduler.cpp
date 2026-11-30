#include<hgl/ecs/support/render/FramePassScheduler.h>
#include<hgl/log/Log.h>

namespace
{
    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestFramePassScheduler] %s",message);
        return false;
    }

    hgl::ecs::FramePassResourceState State(const VkPipelineStageFlags2 stage,
                                           const VkAccessFlags2 access,
                                           const VkImageLayout layout)
    {
        hgl::ecs::FramePassResourceState state;
        state.stage = stage;
        state.access = access;
        state.layout = layout;
        return state;
    }
}

int main()
{
    using hgl::ecs::FramePassResourceState;
    using hgl::ecs::FramePassScheduler;

    const VkImageSubresourceRange depth_range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1};
    const VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VkImageMemoryBarrier2 image_barrier{};

    const FramePassResourceState early_depth_write =
        State(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
             |VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    const FramePassResourceState early_depth_sample =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);

    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,early_depth_write,early_depth_sample,depth_range,image_barrier),
              "EarlyDepth write to HZBearly sampled-read must produce a layout barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && image_barrier.srcStageMask==early_depth_write.stage
            && image_barrier.dstStageMask==early_depth_sample.stage,
               "EarlyDepth to HZBearly barrier fields were not preserved"))
        return 1;

    const FramePassResourceState late_depth_access =
        State(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
             |VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
             |VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,early_depth_sample,late_depth_access,depth_range,image_barrier),
              "HZBearly sampled-read to LateDepth read/write must emit the WAR barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
               "HZBearly to LateDepth layout transition is incorrect"))
        return 2;

    const FramePassResourceState hzb_write =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
              VK_IMAGE_LAYOUT_GENERAL);
    const FramePassResourceState hzb_sample =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)2,hzb_write,hzb_sample,color_range,image_barrier),
              "HZB storage-write to sampled-read must produce a layout barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_GENERAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               "HZB storage-to-sampled layout transition is incorrect"))
        return 3;

    const FramePassResourceState sampled_read_again =
        State(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if(!Check(!FramePassScheduler::BuildTextureBarrier(
                   (VkImage)(uintptr_t)2,hzb_sample,sampled_read_again,color_range,image_barrier),
              "Read-after-read in an unchanged image layout must not emit a barrier"))
        return 4;

    VkBufferMemoryBarrier2 buffer_barrier{};
    const FramePassResourceState cull_storage_write =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED);
    if(!Check(FramePassScheduler::BuildBufferBarrier(
                  (VkBuffer)(uintptr_t)3,cull_storage_write,
                  VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                  VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,buffer_barrier),
              "Cull storage-write to indirect-command read must produce a RAW barrier")
     || !Check(buffer_barrier.srcAccessMask==VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
            && buffer_barrier.dstAccessMask==VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
               "Cull-to-indirect buffer barrier access masks are incorrect"))
        return 5;

    const FramePassResourceState buffer_read =
        State(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED);
    if(!Check(FramePassScheduler::BuildBufferBarrier(
                  (VkBuffer)(uintptr_t)4,buffer_read,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,buffer_barrier),
              "Buffer read-to-write must produce a WAR barrier"))
        return 6;

    if(!Check(FramePassScheduler::BuildBufferBarrier(
                  (VkBuffer)(uintptr_t)5,cull_storage_write,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,buffer_barrier),
              "Buffer write-to-write must produce a WAW barrier")
     || !Check(!FramePassScheduler::BuildBufferBarrier(
                    (VkBuffer)(uintptr_t)5,buffer_read,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT,buffer_barrier),
                "Buffer read-after-read must not emit a barrier"))
        return 7;

    // ═══════════════════════════════════════════════════════════════════════════
    // P3-C：两阶段主帧整链验收（EarlyCull → EarlyDepth → HZBearly → LateCull →
    // LateDepth → HZBfinal → UnifiedOpaque EQUAL → Translucent）逐段断言。
    // 前三段在文件开头已断言；这里补齐下半程，确保"归约读到的深度就是对应子 Pass
    // 刚写完的那份深度"，以及 Compute 读 HZB 与后续 Depth 重写之间没有 WAR 冒险。
    // ═══════════════════════════════════════════════════════════════════════════

    // 4) LateDepth 写深度 → HZBFinal 计算着色器采样读：必须是一次布局+WAR 屏障。
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,late_depth_access,early_depth_sample,depth_range,image_barrier),
              "LateDepth write to HZBfinal sampled-read must produce a layout barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && image_barrier.srcAccessMask==late_depth_access.access
            && image_barrier.dstAccessMask==early_depth_sample.access,
               "LateDepth to HZBfinal barrier fields were not preserved"))
        return 8;

    // 5) HZBFinal 采样读深度 → UnifiedOpaque 深度读写：同一份深度图从只读布局回到
    //    附件布局，且 Compute 的采样读必须先于片元的深度写完成（WAR）。
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,early_depth_sample,late_depth_access,depth_range,image_barrier),
              "HZBfinal sampled-read to UnifiedOpaque depth access must emit the WAR barrier")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            && image_barrier.srcStageMask==VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               "HZBfinal to UnifiedOpaque layout/stage transition is incorrect"))
        return 9;

    // 6) UnifiedOpaque EQUAL 深度读写 → Translucent 深度读写：两者都在同一附件布局上
    //    读写深度 ⇒ 必须只发内存依赖屏障（WAW），不得再翻一次布局。
    if(!Check(FramePassScheduler::BuildTextureBarrier(
                  (VkImage)(uintptr_t)1,late_depth_access,late_depth_access,depth_range,image_barrier),
              "UnifiedOpaque to Translucent depth write-after-write must produce a memory dependency")
     || !Check(image_barrier.oldLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            && image_barrier.newLayout==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
            && image_barrier.srcAccessMask==late_depth_access.access
            && image_barrier.dstAccessMask==late_depth_access.access,
               "UnifiedOpaque to Translucent must not re-transition the depth layout"))
        return 10;

    GLogInfo("[TestFramePassScheduler] Texture layout and RAW/WAR/WAW barrier contracts passed");
    GLogInfo("[TestFramePassScheduler] Two-phase chain contracts passed: "
             "EarlyDepth->HZBearly, HZBearly->LateDepth, LateDepth->HZBfinal, "
             "HZBfinal->UnifiedOpaque, UnifiedOpaque->Translucent");

    // ── S4：布局→初始 stage/access 映射（显式初态与 legacy 共用同一函数） ──
    {
        const FramePassResourceState undefined_state =
            FramePassScheduler::MapLayoutToState(VK_IMAGE_LAYOUT_UNDEFINED);
        if(!Check(undefined_state.stage==VK_PIPELINE_STAGE_2_NONE
               && undefined_state.access==VK_ACCESS_2_NONE,
                  "UNDEFINED must map to no stage/access (discard semantics)"))
            return 11;

        const FramePassResourceState present_state =
            FramePassScheduler::MapLayoutToState(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        if(!Check(present_state.stage==VK_PIPELINE_STAGE_2_NONE
               && present_state.access==VK_ACCESS_2_NONE,
                  "PRESENT_SRC must map to no stage/access"))
            return 12;

        // offscreen 收尾布局：内容已对采样可见，下一帧首次使用时需要 WAR 等它。
        const FramePassResourceState sampled_state =
            FramePassScheduler::MapLayoutToState(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if(!Check((sampled_state.stage&VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT)!=0
               && (sampled_state.stage&VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT)!=0
               && sampled_state.access==VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                  "SHADER_READ_ONLY must map to shader readers with sampled access"))
            return 13;

        const FramePassResourceState attachment_state =
            FramePassScheduler::MapLayoutToState(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if(!Check(attachment_state.stage==VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
               && (attachment_state.access&VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT)!=0,
                  "COLOR_ATTACHMENT must map to color output write"))
            return 14;

        const FramePassResourceState depth_state =
            FramePassScheduler::MapLayoutToState(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if(!Check((depth_state.stage&VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT)!=0
               && (depth_state.stage&VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT)!=0,
                  "DEPTH_STENCIL_ATTACHMENT must map to early|late fragment tests"))
            return 15;

        const FramePassResourceState general_state =
            FramePassScheduler::MapLayoutToState(VK_IMAGE_LAYOUT_GENERAL);
        if(!Check((general_state.stage&VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT)!=0
               && (general_state.access&VK_ACCESS_2_MEMORY_READ_BIT)!=0
               && (general_state.access&VK_ACCESS_2_MEMORY_WRITE_BIT)!=0,
                  "GENERAL must map to the conservative all-commands state"))
            return 16;
    }

    GLogInfo("[TestFramePassScheduler] S4 layout-to-state mapping contracts passed");

    // ── S5：buffer 跨帧状态与读声明的校验辅助 ─────────────────────────────
    {
        // 收尾状态往返：写入后能读回同样的 stage/access。
        hgl::ecs::FramePassScheduler scheduler;
        const VkBuffer hzb = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x9000));

        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2 access = VK_ACCESS_2_NONE;

        if(!Check(!scheduler.GetBufferFinalLayout(hzb,stage,access),
                  "an unknown buffer must report no history"))
            return 20;

        scheduler.NoteBufferFinalLayout(hzb,
                                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                        VK_ACCESS_2_SHADER_WRITE_BIT);

        if(!Check(scheduler.GetBufferFinalLayout(hzb,stage,access),
                  "a recorded buffer must report history"))
            return 21;
        if(!Check(stage==VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
               && access==VK_ACCESS_2_SHADER_WRITE_BIT,
                  "buffer final state must round-trip unchanged"))
            return 22;

        // 覆盖写：同一 buffer 更新为新的收尾状态。
        scheduler.NoteBufferFinalLayout(hzb,
                                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                                        VK_ACCESS_2_SHADER_READ_BIT);
        if(!Check(scheduler.GetBufferFinalLayout(hzb,stage,access)
               && access==VK_ACCESS_2_SHADER_READ_BIT,
                  "buffer final state must be replaceable"))
            return 23;

        // 清理后必须回到无历史。
        scheduler.ClearTrackedResources();
        if(!Check(!scheduler.GetBufferFinalLayout(hzb,stage,access),
                  "clearing must drop buffer history"))
            return 24;

        // 读声明只接受纯读访问。
        if(!Check(hgl::ecs::FramePassScheduler::IsReadOnlyAccess(VK_ACCESS_2_SHADER_READ_BIT),
                  "shader read must be accepted as read-only"))
            return 25;
        if(!Check(!hgl::ecs::FramePassScheduler::IsReadOnlyAccess(VK_ACCESS_2_SHADER_WRITE_BIT),
                  "shader write must not be accepted as read-only"))
            return 26;
        if(!Check(!hgl::ecs::FramePassScheduler::IsReadOnlyAccess(
                      VK_ACCESS_2_SHADER_READ_BIT|VK_ACCESS_2_TRANSFER_WRITE_BIT),
                  "a mixed mask must not be accepted as read-only"))
            return 27;

        // 范围归一化：size=0 表示到末尾；越界与零长必须拒绝。
        uint64_t ro = 0;
        uint64_t rs = 0;
        if(!Check(hgl::ecs::FramePassScheduler::ResolveBufferRange(1024u,0,0,ro,rs)
               && ro==0 && rs==1024u,
                  "size=0 must resolve to the whole buffer"))
            return 28;
        if(!Check(hgl::ecs::FramePassScheduler::ResolveBufferRange(1024u,256,128,ro,rs)
               && ro==256 && rs==128,
                  "an explicit range must resolve unchanged"))
            return 29;
        if(!Check(!hgl::ecs::FramePassScheduler::ResolveBufferRange(1024u,900,200,ro,rs),
                  "a range past the end must be rejected"))
            return 30;
        if(!Check(!hgl::ecs::FramePassScheduler::ResolveBufferRange(1024u,1024,0,ro,rs),
                  "a zero-length tail range must be rejected"))
            return 31;
        if(!Check(!hgl::ecs::FramePassScheduler::ResolveBufferRange(0,0,0,ro,rs),
                  "a zero-size buffer must be rejected"))
            return 32;
        if(!Check(!hgl::ecs::FramePassScheduler::ResolveBufferRange(1024u,2048,4,ro,rs),
                  "an offset past the end must be rejected"))
            return 33;
    }

    // ── S7：跨帧 buffer 状态回写→读取契约（回退隔离修复的前置不变式）──
    // 回退隔离修复把帧末回写从 if(auto_enabled) 门控里移了出来。这里钉住的是
    // 状态辅助函数本身的契约：回写后能读到、首帧读不到、字段保真——因为
    // "跨帧状态不依赖 auto 开关" 只能靠这些函数往返成立，门控移除才有意义。
    {
        FramePassScheduler scheduler;

        const VkBuffer hzb = (VkBuffer)(uintptr_t)0x1234u;

        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2 access = VK_ACCESS_2_NONE;

        // 首帧：无历史，必须查不到。
        if(!Check(!scheduler.GetBufferFinalLayout(hzb,stage,access),
                  "an unwritten buffer must have no cross-frame history"))
            return 34;

        // 回写一个写者：本帧以 compute 写结束。
        const VkPipelineStageFlags2 writer_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        const VkAccessFlags2 writer_access = VK_ACCESS_2_SHADER_WRITE_BIT;
        scheduler.NoteBufferFinalLayout(hzb,writer_stage,writer_access);

        // 下一帧读取：必须命中且字段保真。
        if(!Check(scheduler.GetBufferFinalLayout(hzb,stage,access),
                  "a written buffer must have cross-frame history"))
            return 35;
        if(!Check(stage==writer_stage && access==writer_access,
                  "cross-frame buffer history must preserve stage/access"))
            return 36;

        // 空句柄：无论读写都不得产生/读取历史。
        scheduler.NoteBufferFinalLayout(static_cast<VkBuffer>(VK_NULL_HANDLE),
                                        writer_stage,writer_access);
        if(!Check(!scheduler.GetBufferFinalLayout(static_cast<VkBuffer>(VK_NULL_HANDLE),
                                                  stage,access),
                  "a null buffer must never carry cross-frame history"))
            return 37;
    }

    GLogInfo("[TestFramePassScheduler] S5 buffer cross-frame and read-declaration contracts passed");
    return 0;
}
