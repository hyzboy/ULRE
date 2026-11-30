#include<hgl/vk/SyncPlan.h>
#include<hgl/log/Log.h>

namespace
{
    using namespace hgl::graph;

    constexpr VkPipelineStageFlags2 kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr VkPipelineStageFlags2 kFragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr VkPipelineStageFlags2 kTransfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    constexpr VkPipelineStageFlags2 kColorOut = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    constexpr VkAccessFlags2 kShaderWrite = VK_ACCESS_2_SHADER_WRITE_BIT;
    constexpr VkAccessFlags2 kShaderRead  = VK_ACCESS_2_SHADER_READ_BIT;
    constexpr VkAccessFlags2 kTransferWrite = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    constexpr VkAccessFlags2 kColorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;

    constexpr VkImageLayout kGeneral    = VK_IMAGE_LAYOUT_GENERAL;
    constexpr VkImageLayout kSampled    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    constexpr VkImageLayout kColorAttach = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncPlan] %s",message);
        return false;
    }

    struct Ctx
    {
        SyncResourceRegistry registry;
        SyncPlanBuilder      planner;

        Ctx() { planner.SetRegistry(&registry); }

        Ctx(const Ctx &) = delete;
        Ctx &operator=(const Ctx &) = delete;

        SyncResourceHandle Image(const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                                 const uint32_t mips = 1,
                                 const uint32_t layers = 1)
        {
            return registry.RegisterImage(0x1000,VK_FORMAT_R8G8B8A8_UNORM,aspect,mips,layers);
        }

        SyncResourceHandle Buffer(const uint64_t bytes)
        {
            return registry.RegisterBuffer(0x2000,bytes);
        }
    };

    SyncResourceUse ImageUse(const SyncResourceHandle resource,
                             const uint32_t pass,
                             const SyncAccessIntent intent,
                             const VkImageLayout layout,
                             const VkPipelineStageFlags2 stage,
                             const VkAccessFlags2 access,
                             const uint32_t base_mip = 0,
                             const uint32_t levels = 1,
                             const uint32_t base_layer = 0,
                             const uint32_t layer_count = 1,
                             const bool discard = false)
    {
        SyncResourceUse use;
        use.resource = resource;
        use.pass_index = pass;
        use.intent = intent;
        use.layout = layout;
        use.stage = stage;
        use.access = access;
        use.image_range.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        use.image_range.base_mip = base_mip;
        use.image_range.level_count = levels;
        use.image_range.base_layer = base_layer;
        use.image_range.layer_count = layer_count;
        use.discard = discard;
        return use;
    }

    SyncResourceUse BufferUse(const SyncResourceHandle resource,
                              const uint32_t pass,
                              const SyncAccessIntent intent,
                              const VkPipelineStageFlags2 stage,
                              const VkAccessFlags2 access,
                              const uint64_t offset,
                              const uint64_t size)
    {
        SyncResourceUse use;
        use.resource = resource;
        use.pass_index = pass;
        use.intent = intent;
        use.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        use.stage = stage;
        use.access = access;
        use.buffer_offset = offset;
        use.buffer_size = size;
        return use;
    }

    bool SameBarrier(const SyncPlanBarrier &a,const SyncPlanBarrier &b)
    {
        return a.producer_use == b.producer_use
            && a.consumer_use == b.consumer_use
            && a.reason == b.reason
            && a.is_image == b.is_image
            && a.image.srcStageMask == b.image.srcStageMask
            && a.image.dstStageMask == b.image.dstStageMask
            && a.image.oldLayout == b.image.oldLayout
            && a.image.newLayout == b.image.newLayout
            && a.image.subresourceRange.baseMipLevel == b.image.subresourceRange.baseMipLevel
            && a.image.subresourceRange.levelCount == b.image.subresourceRange.levelCount
            && a.buffer.offset == b.buffer.offset
            && a.buffer.size == b.buffer.size;
    }
}//namespace

int main()
{
    using namespace hgl::graph;

    // ── 1. RAW：已知写者 → 读者 ──────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,kCompute,kShaderWrite);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"RAW build must succeed"))
            return 1;
        if(!Check(c.planner.GetBarriers().GetCount()==1,"RAW must emit exactly one barrier"))
            return 2;

        const SyncPlanBarrier &b = c.planner.GetBarriers()[0];
        if(!Check((b.reason&kSyncPlanReasonRAW)!=0,"RAW reason missing"))
            return 3;
        if(!Check(b.image.srcStageMask==kCompute && b.image.dstStageMask==kFragment,
                  "RAW must use writer stage as source and reader stage as destination"))
            return 4;
        if(!Check(b.producer_use==0xFFFFFFFFu && b.consumer_use==0u,
                  "RAW must link the producer/consumer uses"))
            return 5;
    }

    // ── 2. WAR：读者 → 写者，src 必须是全部读者 ─────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Read,kGeneral,kCompute,kShaderRead));
        c.planner.AddUse(ImageUse(img,2,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead));
        c.planner.AddUse(ImageUse(img,3,SyncAccessIntent::Write,kGeneral,kTransfer,kTransferWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"WAR build must succeed"))
            return 6;
        if(!Check(c.planner.GetBarriers().GetCount()==1,"WAR must emit exactly one barrier"))
            return 7;

        const SyncPlanBarrier &b = c.planner.GetBarriers()[0];
        if(!Check((b.reason&kSyncPlanReasonWAR)!=0,"WAR reason missing"))
            return 8;
        if(!Check(b.image.srcStageMask==(kCompute|kFragment),
                  "WAR source must wait for every reader, not just the last one"))
            return 9;
    }

    // ── 3. WAW ───────────────────────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));
        c.planner.AddUse(ImageUse(img,2,SyncAccessIntent::Write,kGeneral,kTransfer,kTransferWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"WAW build must succeed"))
            return 10;
        if(!Check(c.planner.GetBarriers().GetCount()==1
               && (c.planner.GetBarriers()[0].reason&kSyncPlanReasonWAW)!=0,
                  "WAW must emit one barrier with the WAW reason"))
            return 11;
    }

    // ── 4. RAR：不发 barrier，但读者要累积 ───────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kSampled,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Read,kSampled,kCompute,kShaderRead));
        c.planner.AddUse(ImageUse(img,2,SyncAccessIntent::Read,kSampled,kFragment,kShaderRead));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"RAR build must succeed"))
            return 12;
        if(!Check(c.planner.GetBarriers().GetCount()==0,"RAR must not emit a barrier"))
            return 13;

        c.planner.AddUse(ImageUse(img,3,SyncAccessIntent::Write,kGeneral,kTransfer,kTransferWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"RAR then write build must succeed"))
            return 14;
        if(!Check(c.planner.GetBarriers().GetCount()==1
               && c.planner.GetBarriers()[0].image.srcStageMask==(kCompute|kFragment),
                  "write after RAR must still wait for both readers"))
            return 15;
    }

    // ── 5. 可见性不继承：write → compute read → fragment read → transfer write ──
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));
        c.planner.AddUse(ImageUse(img,2,SyncAccessIntent::Read,kGeneral,kCompute,kShaderRead));
        c.planner.AddUse(ImageUse(img,3,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead));
        c.planner.AddUse(ImageUse(img,4,SyncAccessIntent::Write,kGeneral,kTransfer,kTransferWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"multi-reader build must succeed"))
            return 16;
        if(!Check(c.planner.GetBarriers().GetCount()==3,
                  "each consumer of a write needs its own dependency"))
            return 17;

        const SyncPlanBarrier &second_read = c.planner.GetBarriers()[1];
        if(!Check((second_read.reason&kSyncPlanReasonRAW)!=0
               && second_read.image.srcStageMask==kCompute
               && second_read.image.dstStageMask==kFragment,
                  "second reader must still take availability from the writer"))
            return 18;

        const SyncPlanBarrier &last_write = c.planner.GetBarriers()[2];
        if(!Check((last_write.reason&kSyncPlanReasonWAR)!=0
               && last_write.image.srcStageMask==(kCompute|kFragment),
                  "final write must wait for the union of both readers"))
            return 19;
    }

    // ── 6. layout 变更叠加依赖 ───────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kColorAttach,kColorOut,kColorWrite);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"layout build must succeed"))
            return 20;

        const SyncPlanBarrier &b = c.planner.GetBarriers()[0];
        if(!Check((b.reason&kSyncPlanReasonLayout)!=0 && (b.reason&kSyncPlanReasonWAW)!=0,
                  "layout change must stack with WAW"))
            return 21;
        if(!Check(b.image.oldLayout==kColorAttach && b.image.newLayout==kGeneral,
                  "layout transition must keep old/new layouts"))
            return 22;
    }

    // ── 7. layout=UNDEFINED 作为目标非法 ─────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);
        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,VK_IMAGE_LAYOUT_UNDEFINED,
                                  kCompute,kShaderWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::InvisibleLayoutTransition,
                  "UNDEFINED as destination must be rejected"))
            return 23;
        if(!Check(c.planner.GetBarriers().GetCount()==0,"rejected use must not emit a barrier"))
            return 24;
    }

    // ── 8. 初始状态缺失 / external ───────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::UnknownInitialState,
                  "missing initial state must fail instead of guessing"))
            return 25;
    }
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.MarkExternal(img);
        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::UnknownInitialState,
                  "external resources must not be taken over"))
            return 26;
    }

    // ── 9. buffer 部分交叠：只有交叠段出 barrier ─────────────────────────
    {
        Ctx c;
        const SyncResourceHandle buf = c.Buffer(1024);
        c.planner.SetInitialBufferState(buf,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(BufferUse(buf,1,SyncAccessIntent::Write,kTransfer,kTransferWrite,0,512));
        c.planner.AddUse(BufferUse(buf,2,SyncAccessIntent::Write,kTransfer,kTransferWrite,256,512));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"partial overlap build must succeed"))
            return 27;
        if(!Check(c.planner.GetBarriers().GetCount()==1,"only the overlapping interval needs a barrier"))
            return 28;
        if(!Check(c.planner.GetBarriers()[0].buffer.offset==256
               && c.planner.GetBarriers()[0].buffer.size==256,
                  "barrier must cover the exact overlap"))
            return 29;
    }

    // ── 10. buffer 不交叠：0 条 barrier ─────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle buf = c.Buffer(1024);
        c.planner.SetInitialBufferState(buf,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(BufferUse(buf,1,SyncAccessIntent::Write,kTransfer,kTransferWrite,0,256));
        c.planner.AddUse(BufferUse(buf,2,SyncAccessIntent::Write,kTransfer,kTransferWrite,512,256));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"disjoint build must succeed"))
            return 30;
        if(!Check(c.planner.GetBarriers().GetCount()==0,"disjoint intervals must not serialize"))
            return 31;
    }

    // ── 11. image 多 mip / 多 layer：范围精确 ────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image(VK_IMAGE_ASPECT_COLOR_BIT,4,2);
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite,0,2,0,1));
        c.planner.AddUse(ImageUse(img,2,SyncAccessIntent::Write,kGeneral,kTransfer,kTransferWrite,1,1,0,1));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"mip overlap build must succeed"))
            return 32;
        if(!Check(c.planner.GetBarriers().GetCount()==1,"only mip1 overlaps"))
            return 33;
        if(!Check(c.planner.GetBarriers()[0].range.baseMipLevel==1
               && c.planner.GetBarriers()[0].range.levelCount==1,
                  "barrier must target the exact mip"))
            return 34;
        if(!Check(c.planner.GetSegmentCount(img)>=2,"segments must be split at the mip boundary"))
            return 35;
    }

    // ── 12. 同 pass 冲突 layout ─────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(ImageUse(img,7,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));
        c.planner.AddUse(ImageUse(img,7,SyncAccessIntent::Read,kSampled,kFragment,kShaderRead));

        if(!Check(c.planner.Build()==SyncPlanStatus::IncompatibleLayoutInPass,
                  "one pass must not declare two layouts for the same range"))
            return 36;
    }

    // ── 13. 同 native、不同 generation ──────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle old_handle = c.Image();
        c.planner.SetInitialImageState(old_handle,kGeneral,kCompute,kShaderWrite);
        c.registry.Destroy(old_handle);

        const SyncResourceHandle new_handle = c.Image();   // 复用槽位，generation 递增
        c.planner.SetInitialImageState(new_handle,kGeneral,kCompute,kShaderWrite);

        c.planner.AddUse(ImageUse(old_handle,1,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead));

        if(!Check(c.planner.Build()==SyncPlanStatus::StaleHandle,
                  "destroyed generation must be rejected"))
            return 37;
    }

    // ── 14. device_generation 提升 ──────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,kCompute,kShaderWrite);

        c.registry.SetDeviceGeneration(1);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead));

        if(!Check(c.planner.Build()==SyncPlanStatus::StaleHandle,
                  "handles from an older device generation must be rejected"))
            return 38;
    }

    // ── 15. 范围溢出 ────────────────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle buf = c.Buffer(1024);
        c.planner.SetInitialBufferState(buf,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);
        c.planner.AddUse(BufferUse(buf,1,SyncAccessIntent::Write,kTransfer,kTransferWrite,900,200));

        if(!Check(c.planner.Build()==SyncPlanStatus::InvalidRange,"buffer overflow must be rejected"))
            return 39;
    }
    {
        Ctx c;
        const SyncResourceHandle img = c.Image(VK_IMAGE_ASPECT_COLOR_BIT,2,1);
        c.planner.SetInitialImageState(img,kGeneral,kCompute,kShaderWrite);
        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite,4,1,0,1));

        if(!Check(c.planner.Build()==SyncPlanStatus::InvalidRange,"mip out of range must be rejected"))
            return 40;
    }

    // ── 16. aspect 与 format 不匹配 ─────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image(VK_IMAGE_ASPECT_COLOR_BIT,1,1);
        c.planner.SetInitialImageState(img,kGeneral,kCompute,kShaderWrite);

        SyncResourceUse use = ImageUse(img,1,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead);
        use.image_range.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        c.planner.AddUse(use);

        if(!Check(c.planner.Build()==SyncPlanStatus::UnsupportedAccess,
                  "declaring an aspect the resource does not have must fail"))
            return 41;
    }

    // ── 17. 段数超过上限 → 拒绝接管该资源 ───────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle buf = c.Buffer(256);
        c.planner.SetInitialBufferState(buf,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        for(uint32_t i=0;i<kMaxRangeSegmentsPerResource+2;++i)
            c.planner.AddUse(BufferUse(buf,i+1,SyncAccessIntent::Write,kTransfer,kTransferWrite,i,1));

        if(!Check(c.planner.Build()==SyncPlanStatus::RangeFragmented,
                  "exceeding the segment cap must be reported, not silently coarsened"))
            return 42;
        if(!Check(c.planner.GetBarriers().GetCount()==0,
                  "a fragmented resource must not keep partial barriers"))
            return 43;
    }

    // ── 18. 销毁后状态清理 ──────────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kGeneral,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);
        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"cleanup build must succeed"))
            return 44;
        if(!Check(c.planner.GetSegmentCount(img)==1,"segment must exist after build"))
            return 45;

        c.registry.Destroy(img);

        if(!Check(c.planner.Build()==SyncPlanStatus::StaleHandle,
                  "build after destroy must fail"))
            return 46;
        if(!Check(c.planner.GetSegmentCount(img)==0,"stale build must clear the segment table"))
            return 47;

        c.planner.Reset();

        if(!Check(c.planner.GetUseCount()==0 && c.planner.GetBarriers().GetCount()==0,
                  "reset must drop uses and barriers"))
            return 48;
    }

    // ── 19. 确定性 ──────────────────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image(VK_IMAGE_ASPECT_COLOR_BIT,2,2);
        c.planner.SetInitialImageState(img,kColorAttach,kColorOut,kColorWrite);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite,0,1,0,1));
        c.planner.AddUse(ImageUse(img,2,SyncAccessIntent::Read,kGeneral,kFragment,kShaderRead,0,1,0,1));
        c.planner.AddUse(ImageUse(img,3,SyncAccessIntent::Write,kGeneral,kTransfer,kTransferWrite,1,1,1,1));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"determinism build must succeed"))
            return 49;

        hgl::ValueArray<SyncPlanBarrier> first;
        for(int i=0;i<c.planner.GetBarriers().GetCount();++i)
            first.Add(c.planner.GetBarriers()[i]);

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"second build must succeed"))
            return 50;
        if(!Check(first.GetCount()==c.planner.GetBarriers().GetCount(),
                  "repeat build must produce the same barrier count"))
            return 51;

        for(int i=0;i<first.GetCount();++i)
            if(!Check(SameBarrier(first[i],c.planner.GetBarriers()[i]),
                      "repeat build must produce identical barriers"))
                return 52;
    }

    // ── 20. WHOLESIZE 归一化 ────────────────────────────────────────────
    {
        Ctx c;
        const SyncResourceHandle buf = c.Buffer(1024);
        c.planner.SetInitialBufferState(buf,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        c.planner.AddUse(BufferUse(buf,1,SyncAccessIntent::Write,kTransfer,kTransferWrite,0,0));
        c.planner.AddUse(BufferUse(buf,2,SyncAccessIntent::Write,kTransfer,kTransferWrite,0,1024));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"whole-size build must succeed"))
            return 53;
        if(!Check(c.planner.GetBarriers().GetCount()==1
               && c.planner.GetBarriers()[0].buffer.offset==0
               && c.planner.GetBarriers()[0].buffer.size==1024,
                  "size=0 must normalize to the whole range and not duplicate segments"))
            return 54;
        if(!Check(c.planner.GetSegmentCount(buf)==1,"whole-size must not create a second segment"))
            return 55;
    }

    // ── 21. discard：旧内容可丢弃，只保留 layout 依赖 ────────────────────
    {
        Ctx c;
        const SyncResourceHandle img = c.Image();
        c.planner.SetInitialImageState(img,kColorAttach,kColorOut,kColorWrite);

        c.planner.AddUse(ImageUse(img,1,SyncAccessIntent::Write,kGeneral,kCompute,kShaderWrite,
                                  0,1,0,1,true));

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,"discard build must succeed"))
            return 56;

        const SyncPlanBarrier &b = c.planner.GetBarriers()[0];
        if(!Check(b.image.oldLayout==VK_IMAGE_LAYOUT_UNDEFINED,
                  "discard must transition from UNDEFINED"))
            return 57;
        if(!Check(b.image.srcStageMask==VK_PIPELINE_STAGE_2_NONE
               && b.image.srcAccessMask==VK_ACCESS_2_NONE,
                  "discard must not wait for discarded history"))
            return 58;
        if(!Check((b.reason&kSyncPlanReasonLayout)!=0
               && (b.reason&kSyncPlanReasonWAW)==0,
                  "discard keeps only the layout dependency"))
            return 59;
    }

    // ── 22. discard 允许缺失初始状态（内容本来就要被覆盖） ──────────────
    {
        Ctx c;
        const SyncResourceHandle buf = c.Buffer(512);

        // 故意不调用 SetInitialBufferState：discard 表示旧内容无关。
        SyncResourceUse use = BufferUse(buf,1,SyncAccessIntent::Write,kTransfer,kTransferWrite,0,512);
        use.discard = true;

        if(!Check(c.planner.AddUse(use),"discard case must accept the use"))
            return 60;

        if(!Check(c.planner.Build()==SyncPlanStatus::Ok,
                  "discard must not require an initial state"))
            return 61;
        if(!Check(c.planner.GetBarriers().GetCount()==0,
                  "discard on a fresh resource has no predecessor to wait for"))
            return 62;
    }

    // ── 23. indirect 命令缓冲：discard 写不产生跨帧 WAR（T6，只钉实际行为）──
    //
    // 真实场景（契约 §7.5.1）：
    //   帧 N   cull compute 写 indirect_commands_buffer_，graphics 侧经
    //          DrawMeshTasksIndirect 以 DRAW_INDIRECT/INDIRECT_COMMAND_READ 读它；
    //   帧 N+1 同一 buffer 先 FillBuffer 清零，再以 discard 写声明。
    //
    // 规划器把 discard 视为"旧内容无关"，因此**不产生**对上一帧 graphics 读的
    // WAR。这**不是 bug**——是 discard 的定义。风险在于：这条 WAR 是否真的不
    // 需要，取决于 submit 与下一帧录制之间的实际等待点，本模型不掌握该信息。
    //
    // 本用例只断言规划器的**实际**行为，不期望它做 WAR（表 5 U8 仍 UNKNOWN）。
    {
        // 帧 N 的收尾状态：graphics 阶段读过这块 buffer。
        constexpr VkPipelineStageFlags2 kDrawIndirect = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        constexpr VkAccessFlags2 kIndirectRead = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;

        // (a) discard 写：0 条 barrier —— 上一帧的 graphics 读不被等待。
        {
            Ctx c;
            const SyncResourceHandle buf = c.Buffer(4096);

            c.planner.SetInitialBufferState(buf,kDrawIndirect,kIndirectRead);

            SyncResourceUse use = BufferUse(buf,1,SyncAccessIntent::Write,
                                            kCompute,kShaderWrite,0,4096);
            use.discard = true;

            if(!Check(c.planner.AddUse(use),"discard indirect write must be accepted"))
                return 63;
            if(!Check(c.planner.Build()==SyncPlanStatus::Ok,
                      "discard indirect write must plan"))
                return 64;
            if(!Check(c.planner.GetBarriers().GetCount()==0,
                      "discard must not emit the cross-frame WAR against the previous graphics read"))
                return 65;
        }

        // (b) 对照：同样的初始状态，但**不**用 discard —— 必须产生一条 WAW，
        //     证明"没有 barrier"是 discard 的结果，不是规划器漏了这条边。
        {
            Ctx c;
            const SyncResourceHandle buf = c.Buffer(4096);

            c.planner.SetInitialBufferState(buf,kDrawIndirect,kIndirectRead);

            SyncResourceUse use = BufferUse(buf,1,SyncAccessIntent::Write,
                                            kCompute,kShaderWrite,0,4096);

            if(!Check(c.planner.AddUse(use),"non-discard indirect write must be accepted"))
                return 66;
            if(!Check(c.planner.Build()==SyncPlanStatus::Ok,
                      "non-discard indirect write must plan"))
                return 67;
            if(!Check(c.planner.GetBarriers().GetCount()==1,
                      "without discard the same history must produce exactly one barrier"))
                return 68;

            const SyncPlanBarrier &b = c.planner.GetBarriers()[0];
            if(!Check(!b.is_image && (b.reason&kSyncPlanReasonWAR)!=0,
                      "the non-discard barrier must be a buffer WAR (graphics read then compute write)"))
                return 69;
        }
    }

    GLogInfo("[TestSyncPlan] PASS");
    return 0;
}
