#include<hgl/ecs/support/render/FramePassScheduler.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/log/Log.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    using hgl::render::vulkan::IsUsableResourceIdentity;
    using hgl::render::vulkan::ResourceIdentity;
    using hgl::render::vulkan::SameResourceIdentity;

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

    // R4-pre-c 探针：AddPass 在收集模式下立刻执行 setup，因此无需设备即可造出 use 表，
    // 用来钉死「buffer 覆盖增量」的取值口径（谁能解析到注册表身份、读写如何归一）。
    struct R4ProbeResult
    {
        ResourceIdentity named_identity;
    };

    bool R4ProbeSetup(hgl::ecs::FramePassScheduler &scheduler, void *user_data)
    {
        R4ProbeResult &out = *static_cast<R4ProbeResult *>(user_data);

        const VkBuffer named = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x5A5A0001ull));
        const VkBuffer anonymous = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x5A5A0002ull));

        const auto handle = scheduler.EnsureBufferHandle(named,128,out.named_identity);
        if(!scheduler.GetSyncRegistry().IsValid(handle))
            return false;

        const auto *desc = scheduler.GetSyncRegistry().Get(handle);
        if(desc == nullptr || !desc->alive || desc->generation == 0u
           || !SameResourceIdentity(desc->authority_identity,out.named_identity))
            return false;

        const auto group = scheduler.TrackBufferGroup(0xC0FFEEu);
        if(!group.IsValid())
            return false;

        // legacy 入口不登记身份：named 已被上面登记，anonymous 永远查不到。
        if(!scheduler.UseBufferGroup(group,named,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT))
            return false;
        if(!scheduler.UseBufferGroup(group,anonymous,VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_READ_BIT))
            return false;

        // 影子入口自带身份登记，此处只声明读。
        return scheduler.DeclareShadowBuffer(named,128,0,128,
                                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                             VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }

    bool R4ProbeRecord(hgl::render::vulkan::RenderCmdBuffer *, void *)
    {
        return true;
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

    // ── R2：跨帧状态按实际提交事务发布（pending/committed 两层） ──────────
    // 钉住事务入口本身的契约：录制只写 pending；只有 queue submit 成功的发布点
    // 才进入 committed；提交失败/未知必须显式作废，绝不把未提交状态带进下一帧。
    {
        FramePassScheduler scheduler;

        const VkBuffer buf = (VkBuffer)(uintptr_t)0x5500u;
        const VkPipelineStageFlags2 w_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        const VkAccessFlags2 w_access = VK_ACCESS_2_SHADER_WRITE_BIT;
        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2 access = VK_ACCESS_2_NONE;

        // 录制后、发布前：pending 存在且帧内可读，但尚未提交。
        scheduler.NoteBufferFinalLayout(buf,w_stage,w_access);
        if(!Check(scheduler.HasUnpublishedState(),
                  "a note before publishing must leave unpublished state"))
            return 38;
        if(!Check(scheduler.GetBufferFinalLayout(buf,stage,access),
                  "recording must see its own pending state within the frame"))
            return 39;

        // queue submit 成功 ⇒ 发布；pending 清空，读取落到 committed。
        scheduler.PublishCommittedState(true);
        if(!Check(!scheduler.HasUnpublishedState(),
                  "publishing must drain the pending layer"))
            return 40;
        if(!Check(scheduler.GetBufferFinalLayout(buf,stage,access)
               && stage==w_stage && access==w_access,
                  "published state must survive as cross-frame history"))
            return 41;

        // 下一帧改了收尾布局但提交失败 ⇒ 丢弃 pending **并作废** committed：
        // 既不读到未提交的新值，也不许把旧 committed 当前提（GPU 布局不可证明）。
        scheduler.NoteBufferFinalLayout(buf,w_stage,VK_ACCESS_2_SHADER_READ_BIT);
        scheduler.PublishCommittedState(false);
        if(!Check(!scheduler.GetBufferFinalLayout(buf,stage,access),
                  "a failed submit must invalidate touched history, not keep stale state"))
            return 42;

        // 作废后重新成功提交 ⇒ 历史恢复可信。
        scheduler.NoteBufferFinalLayout(buf,w_stage,w_access);
        scheduler.PublishCommittedState(true);
        if(!Check(scheduler.GetBufferFinalLayout(buf,stage,access)
               && access==w_access,
                  "a resubmitted buffer must regain committed history"))
            return 43;

        // 失败发布、且 pending 为空 ⇒ 无副作用（未触及的 committed 历史必须保留）。
        scheduler.PublishCommittedState(false);
        if(!Check(scheduler.GetBufferFinalLayout(buf,stage,access)
               && access==w_access
               && !scheduler.HasUnpublishedState(),
                  "publishing with empty pending must not disturb committed history"))
            return 44;

        // 设备重建/清理必须连 pending 一起作废（防悬空句柄跨代际复用）。
        scheduler.NoteBufferFinalLayout(buf,w_stage,w_access);
        scheduler.NotifyDeviceRecreated();
        if(!Check(!scheduler.HasUnpublishedState()
               && !scheduler.GetBufferFinalLayout(buf,stage,access),
                  "device recreation must drop pending and committed state"))
            return 45;
    }

    GLogInfo("[TestFramePassScheduler] S5 buffer cross-frame and read-declaration contracts passed");

    // ── R7：trace 身份解析器所有者生命周期（世界切换/析构不得悬空或串身份）──
    // B 先创建（存活最久）、A 后创建（先析构），覆盖「A 绑定→B 覆盖→A 销毁→B 继续→B 销毁」。
    {
        using hgl::render::vulkan::SyncTrace;
        using hgl::render::vulkan::SyncTraceReadLease;
        using hgl::render::vulkan::SyncTraceFrame;
        using hgl::render::vulkan::kSyncEventIdentityUnknown;

        const uint64_t world    = 0x5151ull;
        const uint64_t native_a = 0xA0ull;
        const uint64_t native_b = 0xB0ull;

        auto record_barrier = [](const uint64_t native)
        {
            VkBufferMemoryBarrier2 bb{};
            bb.sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            bb.buffer        = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(native));
            bb.offset        = 0;
            bb.size          = 64;
            bb.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            bb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            bb.dstStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            bb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            VkDependencyInfo dep{};
            dep.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.bufferMemoryBarrierCount = 1;
            dep.pBufferMemoryBarriers    = &bb;
            SyncTrace::RecordDependency(dep);
        };
        auto latest = [&](const uint64_t serial, SyncTraceReadLease &lease) -> const SyncTraceFrame *
        {
            SyncTrace::AcquireFrame(world, serial, lease);
            return lease.Get();
        };

        SyncTrace::SetEnabled(true);

        uint64_t id_a = 0;
        uint64_t id_b = 0;

        {
            FramePassScheduler b;
            const auto hb = b.EnsureBufferHandle(
                reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(native_b)), 64);
            id_b = b.GetSyncRegistry().Get(hb)->id;

            {
                FramePassScheduler a;
                const auto ha = a.EnsureBufferHandle(
                    reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(native_a)), 64);
                id_a = a.GetSyncRegistry().Get(ha)->id;
                a.AttachSyncTraceIdentity();

                SyncTrace::BeginFrame(world, 8000);
                record_barrier(native_a);
                SyncTrace::EndFrame(true);
                {
                    SyncTraceReadLease lease;
                    const SyncTraceFrame *f = latest(8000, lease);
                    if(!Check(f && f->event_count==1u && f->events[0].resource_id==id_a
                              && (f->events[0].flags & kSyncEventIdentityUnknown)==0u,
                              "R7: bound scheduler A must resolve its registered buffer identity"))
                        return 46;
                }

                // B 覆盖绑定（A 仍存活）。
                b.AttachSyncTraceIdentity();
                SyncTrace::BeginFrame(world, 8001);
                record_barrier(native_b);
                SyncTrace::EndFrame(true);
                {
                    SyncTraceReadLease lease;
                    const SyncTraceFrame *f = latest(8001, lease);
                    if(!Check(f && f->event_count==1u && f->events[0].resource_id==id_b,
                              "R7: scheduler B overriding the binding must resolve its own identity"))
                        return 47;
                }
            } // A 析构：当前所有者是 B，不得清掉 B 的绑定。

            // A 已销毁：B 仍绑定，native_b 解析到 B；native_a 不在 B 的 registry → unknown，
            // 绝不复用 A 的旧身份，也不解引用已释放的 A.registry。
            SyncTrace::BeginFrame(world, 8002);
            record_barrier(native_b);
            record_barrier(native_a);
            SyncTrace::EndFrame(true);
            {
                SyncTraceReadLease lease;
                const SyncTraceFrame *f = latest(8002, lease);
                if(!Check(f && f->event_count==2u && f->events[0].resource_id==id_b
                          && (f->events[0].flags & kSyncEventIdentityUnknown)==0u,
                          "R7: destroying A must not clear B's binding"))
                    return 48;
                if(!Check(f && f->events[1].resource_id==0u
                          && (f->events[1].flags & kSyncEventIdentityUnknown)!=0u,
                          "R7: A's freed registry must not leak a stale identity for native_a"))
                    return 49;
            }
        } // B 析构：当前所有者是 B，解除绑定并卸载解析器。

        // 全部销毁后：无有效 registry，barrier 身份保持 unknown（不悬空、不串身份）。
        SyncTrace::BeginFrame(world, 8003);
        record_barrier(native_b);
        SyncTrace::EndFrame(true);
        {
            SyncTraceReadLease lease;
            const SyncTraceFrame *f = latest(8003, lease);
            if(!Check(f && f->event_count==1u && f->events[0].resource_id==0u
                      && (f->events[0].flags & kSyncEventIdentityUnknown)!=0u,
                      "R7: after the owner is destroyed barriers must stay identity-unknown"))
                return 50;
        }

        SyncTrace::SetEnabled(false);
    }

    // ── R4-pre-c：buffer use 身份游标（覆盖增量的取值口径） ────────────────────
    {
        R4ProbeResult probe;
        const uint64_t authority_domain = hgl::GetResourceDomainRegistry().Allocate(
            hgl::ResourceDomainDesc::CpuOnly(hgl::ResourceKind::Buffer));
        hgl::ResourceHandle<hgl::BufferObjectTag>::SlotRef probe_slot{};
        probe_slot.index = 2u;
        probe_slot.generation = 1u;
        probe.named_identity = ResourceIdentity::Of(
            hgl::ResourceHandle<hgl::BufferObjectTag>::Make(authority_domain,probe_slot));
        FramePassScheduler scheduler;

        if(!Check(scheduler.AddComputePass("r4_identity_probe",R4ProbeSetup,R4ProbeRecord,&probe),
                  "R4-pre-c: buffer use setup must succeed"))
            return 51;

        const uint32_t legacy_count = scheduler.GetBufferUseCount();
        const uint32_t shadow_count = scheduler.GetShadowBufferUseCount();

        if(!Check(legacy_count >= 2u && shadow_count >= 1u,
                  "R4-pre-c: cursors must enumerate legacy and shadow buffer uses"))
            return 52;

        int resolved_write = 0;
        int unlocated = 0;

        for(uint32_t i = 0u; i < legacy_count; ++i)
        {
            ResourceIdentity identity;
            bool is_write = true;

            if(!scheduler.GetBufferUseIdentity(i,identity,is_write))
            {
                ++unlocated;
                continue;
            }

            if(!Check(IsUsableResourceIdentity(identity),
                      "R4-pre-c: a located legacy use must carry a full registry identity"))
                return 53;

            if(SameResourceIdentity(identity,probe.named_identity) && is_write)
                ++resolved_write;
        }

        if(!Check(resolved_write == 1 && unlocated == 1,
                  "R4-pre-c: registered buffer resolves, unregistered one stays unlocated"))
            return 54;

        ResourceIdentity shadow_identity;
        bool shadow_write = true;

        if(!Check(scheduler.GetShadowBufferUseIdentity(0u,shadow_identity,shadow_write)
                  && SameResourceIdentity(shadow_identity,probe.named_identity)
                  && !shadow_write,
                  "R4-pre-c: shadow use must resolve to the registered identity as a read"))
            return 55;

        ResourceIdentity stale_identity;
        bool stale_write = true;

        if(!Check(!scheduler.GetBufferUseIdentity(legacy_count,stale_identity,stale_write)
                  && !IsUsableResourceIdentity(stale_identity) && !stale_write,
                  "R4-pre-c: out-of-range cursor must fail and reset its outputs"))
            return 56;

        bool stable = true;

        for(uint32_t i = 0u; i < legacy_count; ++i)
        {
            ResourceIdentity a, b;
            bool wa = false, wb = false;

            const bool ra = scheduler.GetBufferUseIdentity(i,a,wa);
            const bool rb = scheduler.GetBufferUseIdentity(i,b,wb);

            if(ra != rb || !SameResourceIdentity(a,b) || wa != wb)
                stable = false;
        }

        // 游标只读：查询本身不得新建句柄、不得改变表长（否则合并时机影响可复现性）。
        if(!Check(stable && scheduler.GetBufferUseCount() == legacy_count
                  && scheduler.GetShadowBufferUseCount() == shadow_count,
                  "R4-pre-c: identity cursors must be side-effect free"))
            return 57;

        hgl::GetResourceDomainRegistry().BeginClose(authority_domain);
        hgl::GetResourceDomainRegistry().MarkClosed(authority_domain);
    }

    GLogInfo("[TestFramePassScheduler] R4-pre-c buffer identity cursor contracts passed");
    GLogInfo("[TestFramePassScheduler] R7 sync-trace identity resolver lifetime contracts passed");

    // Same native handle and size can denote a new buffer lifetime after Vulkan recycles it.
    {
        hgl::ResourceDomainRegistry &domains = hgl::GetResourceDomainRegistry();
        const uint64_t authority_domain = domains.Allocate(
            hgl::ResourceDomainDesc::CpuOnly(hgl::ResourceKind::Buffer));

        hgl::ResourceHandle<hgl::BufferObjectTag>::SlotRef slot_a{};
        slot_a.index = 3u;
        slot_a.generation = 1u;
        const hgl::render::vulkan::ResourceIdentity authority_a = hgl::render::vulkan::ResourceIdentity::Of(
            hgl::ResourceHandle<hgl::BufferObjectTag>::Make(authority_domain,slot_a));

        hgl::ResourceHandle<hgl::BufferObjectTag>::SlotRef slot_b{};
        slot_b.index = 3u;
        slot_b.generation = 2u;
        const hgl::render::vulkan::ResourceIdentity authority_b = hgl::render::vulkan::ResourceIdentity::Of(
            hgl::ResourceHandle<hgl::BufferObjectTag>::Make(authority_domain,slot_b));

        if(!Check(authority_domain != 0u
                  && IsUsableResourceIdentity(authority_a)
                  && IsUsableResourceIdentity(authority_b),
                  "buffer handle reuse test identities must be valid"))
            return 58;

        FramePassScheduler scheduler;
        const VkBuffer reused_native =
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0xB0FF3Eull));
        const auto first = scheduler.EnsureBufferHandle(reused_native,256u,authority_a);
        const auto *first_desc = scheduler.GetSyncRegistry().Get(first);

        if(!Check(first_desc
                  && SameResourceIdentity(first_desc->authority_identity,authority_a),
                  "first native buffer lifetime must retain its authority identity"))
            return 59;

        const auto second = scheduler.EnsureBufferHandle(reused_native,256u,authority_b);
        const auto *second_desc = scheduler.GetSyncRegistry().Get(second);

        if(!Check(second_desc
                  && SameResourceIdentity(second_desc->authority_identity,authority_b),
                  "reused native handle must replace the stale authority identity"))
            return 60;

        domains.BeginClose(authority_domain);
        domains.MarkClosed(authority_domain);
    }

    return 0;
}
