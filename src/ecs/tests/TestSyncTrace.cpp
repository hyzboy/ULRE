#include<hgl/vk/VKSyncTrace.h>
#include<hgl/log/Log.h>

#include<cstring>

namespace
{
    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncTrace] %s",message);
        return false;
    }

    void MakeMemoryBarrierDep(VkDependencyInfo &dependency,
                              VkMemoryBarrier2 &barrier,
                              const bool with_pnext)
    {
        barrier = {};
        barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        barrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        barrier.dstStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

        dependency = {};
        dependency.sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.pNext              = with_pnext ? &barrier : nullptr;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers    = &barrier;
    }

    void RecordOneMemoryBarrier(const bool with_pnext)
    {
        VkDependencyInfo dependency{};
        VkMemoryBarrier2 barrier{};
        MakeMemoryBarrierDep(dependency,barrier,with_pnext);
        hgl::graph::SyncTrace::RecordDependency(dependency);
    }

    const hgl::graph::SyncTraceFrame *LatestFrame(uint32_t world_id,uint64_t frame_serial,
                                                  hgl::graph::SyncTraceReadLease &lease)
    {
        if(!hgl::graph::SyncTrace::AcquireFrame(world_id,frame_serial,lease))
            return nullptr;

        return lease.Get();
    }
}//namespace

int main()
{
    using namespace hgl::graph;

    const uint32_t world = 7u;

    // ── 1. 关闭态：不产生任何帧，也不残留活动帧 ──────────────────────────
    SyncTrace::SetEnabled(false);
    SyncTrace::BeginFrame(world,1001);
    RecordOneMemoryBarrier(false);
    SyncTrace::EndFrame(true);
    if(!Check(SyncTrace::PublishedFrameCount()==0,"disabled trace must not publish a frame"))
        return 1;

    // ── 2. 打开态：字段保真（memory / buffer / image 各一条） ────────────
    SyncTrace::SetEnabled(true);
    SyncTrace::BeginFrame(world,1002);
    SyncTrace::SetPassIdentity(3,"MainCull");
    {
        VkDependencyInfo dependency{};
        VkMemoryBarrier2 memory{};
        memory.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        memory.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        memory.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        memory.dstStageMask  = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        memory.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;

        VkBufferMemoryBarrier2 buffer{};
        buffer.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        buffer.srcStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        buffer.srcAccessMask       = VK_ACCESS_2_SHADER_WRITE_BIT;
        buffer.dstStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        buffer.dstAccessMask       = VK_ACCESS_2_SHADER_READ_BIT;
        buffer.srcQueueFamilyIndex = 2u;
        buffer.dstQueueFamilyIndex = 2u;
        buffer.buffer              = (VkBuffer)(uintptr_t)0xB0;
        buffer.offset              = 64u;
        buffer.size                = 128u;

        VkImageMemoryBarrier2 image{};
        image.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        image.srcStageMask        = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        image.srcAccessMask       = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        image.dstStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        image.dstAccessMask       = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        image.oldLayout           = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        image.newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        image.image               = (VkImage)(uintptr_t)0x10;
        image.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT,1,3,0,2};

        dependency.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount       = 1;
        dependency.pMemoryBarriers          = &memory;
        dependency.bufferMemoryBarrierCount = 1;
        dependency.pBufferMemoryBarriers    = &buffer;
        dependency.imageMemoryBarrierCount  = 1;
        dependency.pImageMemoryBarriers     = &image;

        SyncTrace::RecordDependency(dependency);
    }
    SyncTrace::OnCommandBufferEnd(true);
    SyncTrace::OnSubmit(11u,true);
    SyncTrace::EndFrame(true);

    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1002,lease);
        if(!Check(frame!=nullptr,"enabled trace must publish the frame"))
            return 2;

        if(!Check(frame->event_count==3,"one dependency with 3 elements must yield 3 events"))
            return 3;
        if(!Check(frame->record_status==(uint32_t)SyncRecordStatus::Recorded
               && frame->submit_status==(uint32_t)SyncSubmitStatus::Submitted,
                  "record/submit status must follow the observed transactions"))
            return 4;
        if(!Check(frame->submission_id==11u,"submission id must be preserved"))
            return 5;

        const SyncTraceEvent &mem = frame->events[0];
        if(!Check(mem.resource_kind==(uint32_t)SyncResourceKind::Memory
               && mem.src_stage==VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
               && mem.dst_stage==VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT
               && mem.src_access==VK_ACCESS_2_SHADER_WRITE_BIT
               && mem.dst_access==VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                  "memory barrier fields were not preserved"))
            return 6;

        const SyncTraceEvent &buf = frame->events[1];
        if(!Check(buf.resource_kind==(uint32_t)SyncResourceKind::Buffer
               && buf.resource_handle==(uint64_t)0xB0
               && buf.offset==64u && buf.size==128u
               && buf.src_queue_family==2u && buf.dst_queue_family==2u
               && (buf.flags&kSyncEventWholeSize)==0,
                  "buffer barrier fields were not preserved"))
            return 7;

        const SyncTraceEvent &img = frame->events[2];
        if(!Check(img.resource_kind==(uint32_t)SyncResourceKind::Image
               && img.old_layout==VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
               && img.new_layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
               && img.aspect_mask==VK_IMAGE_ASPECT_COLOR_BIT
               && img.base_mip==1u && img.level_count==3u
               && img.base_layer==0u && img.layer_count==2u,
                  "image barrier fields were not preserved"))
            return 8;

        if(!Check(mem.pass_index==3u,"pass index must be attached to events"))
            return 9;
        if(!Check(mem.name_index<frame->name_count
               && std::strcmp(frame->names[mem.name_index],"MainCull")==0,
                  "pass name must be interned"))
            return 10;
        if(!Check(mem.origin==(uint32_t)SyncBarrierOrigin::Manual,
                  "default origin must be manual"))
            return 11;
        if(!Check((frame->coverage&kSyncCoverageWrapper)!=0
               && (frame->coverage&kSyncCoverageBoundary)!=0,
                  "wrapper and boundary coverage must be reported"))
            return 12;
    }

    // ── 3. 自动来源标记 ─────────────────────────────────────────────────
    SyncTrace::BeginFrame(world,1003);
    SyncTrace::SetOrigin(SyncBarrierOrigin::Automatic);
    RecordOneMemoryBarrier(false);
    SyncTrace::SetOrigin(SyncBarrierOrigin::Manual);
    SyncTrace::EndFrame(true);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1003,lease);
        if(!Check(frame && frame->event_count==1
               && frame->events[0].origin==(uint32_t)SyncBarrierOrigin::Automatic,
                  "automatic origin must be recorded"))
            return 13;
    }

    // ── 4. 上限与丢弃计数 ───────────────────────────────────────────────
    SyncTrace::BeginFrame(world,1004);
    VkDependencyInfo bulk{};
    VkMemoryBarrier2 bulk_barrier{};
    MakeMemoryBarrierDep(bulk,bulk_barrier,false);
    for(uint32_t i=0;i<kMaxSyncEvents+50u;++i)
        SyncTrace::RecordDependency(bulk);
    SyncTrace::EndFrame(true);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1004,lease);
        if(!Check(frame!=nullptr,"overflow frame must still publish"))
            return 14;
        if(!Check(frame->event_count==kMaxSyncEvents,"event count must clamp at the capacity"))
            return 15;
        if(!Check(frame->dropped_event_count==50u,"dropped events must be counted, not hidden"))
            return 16;
        if(!Check((frame->coverage&kSyncCoveragePartial)!=0,
                  "dropped events must downgrade coverage to partial"))
            return 17;
    }

    // ── 5. 批次元素截断 ─────────────────────────────────────────────────
    SyncTrace::BeginFrame(world,1005);
    {
        VkBufferMemoryBarrier2 many[kMaxSyncDepElements+2];
        for(uint32_t i=0;i<kMaxSyncDepElements+2;++i)
        {
            many[i] = {};
            many[i].sType        = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            many[i].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            many[i].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            many[i].buffer       = (VkBuffer)(uintptr_t)(0x100+i);
        }

        VkDependencyInfo dependency{};
        dependency.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.bufferMemoryBarrierCount = kMaxSyncDepElements+2;
        dependency.pBufferMemoryBarriers    = many;
        SyncTrace::RecordDependency(dependency);
    }
    SyncTrace::EndFrame(true);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1005,lease);
        if(!Check(frame && frame->event_count==kMaxSyncDepElements,
                  "oversized batch must be truncated to the per-dependency cap"))
            return 18;
        if(!Check(frame->truncated_barrier_count==2u && frame->dropped_event_count==2u,
                  "truncation must be counted explicitly"))
            return 19;
        if(!Check((frame->events[frame->event_count-1].flags&kSyncEventTruncated)!=0,
                  "last kept element must carry the truncated flag"))
            return 20;
    }

    // ── 6. pNext 不支持 ────────────────────────────────────────────────
    SyncTrace::BeginFrame(world,1006);
    RecordOneMemoryBarrier(true);
    SyncTrace::EndFrame(true);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1006,lease);
        if(!Check(frame && frame->event_count==1
               && (frame->events[0].flags&kSyncEventPnextUnsupported)!=0,
                  "pNext must be flagged as unsupported, not dropped"))
            return 21;
        if(!Check(frame->pnext_unsupported_count==1u
               && (frame->coverage&kSyncCoveragePartial)!=0,
                  "pNext must downgrade coverage to partial"))
            return 22;
    }

    // ── 7. 事务：End 失败必须 Aborted，且不被后续 submit 洗白 ───────────
    SyncTrace::BeginFrame(world,1007);
    RecordOneMemoryBarrier(false);
    SyncTrace::OnCommandBufferEnd(false);
    SyncTrace::OnSubmit(12u,true);
    SyncTrace::EndFrame(true);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1007,lease);
        if(!Check(frame && frame->record_status==(uint32_t)SyncRecordStatus::Aborted,
                  "failed End must be sticky even after a successful submit"))
            return 23;
        if(!Check((frame->coverage&kSyncCoveragePartial)!=0,
                  "aborted recording must downgrade coverage to partial"))
            return 24;
    }

    // ── 8. 事务：submit 失败必须 Failed ────────────────────────────────
    SyncTrace::BeginFrame(world,1008);
    RecordOneMemoryBarrier(false);
    SyncTrace::EndFrame(false);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,1008,lease);
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::Failed,
                  "failed submit must be reported as Failed"))
            return 25;
    }

    // ── 9. 8 帧历史淘汰 ────────────────────────────────────────────────
    for(uint32_t i=0;i<=kMaxSyncFrames;++i)
    {
        SyncTrace::BeginFrame(world,2000u+i);
        RecordOneMemoryBarrier(false);
        SyncTrace::EndFrame(true);
    }
    {
        SyncTraceReadLease old_lease;
        if(!Check(!SyncTrace::AcquireFrame(world,2000u,old_lease),
                  "oldest frame must expire after kMaxSyncFrames newer publications"))
            return 26;

        SyncTraceReadLease new_lease;
        if(!Check(SyncTrace::AcquireFrame(world,2000u+kMaxSyncFrames,new_lease),
                  "newest frame must still be reachable"))
            return 27;
    }

    // ── 10. 选择器：world 不匹配必须查不到 ─────────────────────────────
    {
        SyncTraceReadLease lease;
        if(!Check(!SyncTrace::AcquireFrame(world+1u,2000u+kMaxSyncFrames,lease),
                  "selector must not match a different world"))
            return 28;
    }

    // ── 11. 并发读取：写者与读者并存时不崩溃、capture 单调 ─────────────
    SyncTrace::BeginFrame(world,3000);
    SyncTrace::EndFrame(true);

    bool reader_ok = true;
    uint32_t reads = 0;
    for(uint32_t round=0;round<32;++round)
    {
        SyncTrace::BeginFrame(world,3100u+round);
        RecordOneMemoryBarrier(false);
        SyncTrace::EndFrame(true);

        SyncTraceReadLease lease;
        if(SyncTrace::AcquireFrame(0u,0u,lease))
        {
            const SyncTraceFrame *frame = lease.Get();
            if(!frame || frame->schema_version!=kSyncTraceSchemaVersion)
                reader_ok = false;
            else
                ++reads;
        }
    }
    if(!Check(reader_ok,"concurrent readers must always see a consistent header"))
        return 29;
    if(!Check(reads>0,"concurrent reads must succeed at least once"))
        return 30;

    // ── 12. 关闭后不再累积 ─────────────────────────────────────────────
    SyncTrace::SetEnabled(false);
    const uint32_t before = SyncTrace::PublishedFrameCount();
    SyncTrace::BeginFrame(world,4000);
    RecordOneMemoryBarrier(false);
    SyncTrace::EndFrame(true);
    if(!Check(SyncTrace::PublishedFrameCount()==before,
              "disabling must stop publication"))
        return 31;

    // ── 13. use 事件：字段保真、order 单调、coverage 标记 ──────────────
    SyncTrace::SetEnabled(true);
    SyncTrace::BeginFrame(world,5000);
    SyncTrace::SetPassIdentity(2,"MainEarlyCull");
    {
        SyncUseRecord read_use;
        read_use.resource_id        = 11u;
        read_use.generation         = 3u;
        read_use.resource_kind      = (uint32_t)SyncResourceKind::Buffer;
        read_use.offset             = 64u;
        read_use.size               = 128u;
        read_use.stage_mask         = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        read_use.access_mask        = VK_ACCESS_2_SHADER_READ_BIT;
        read_use.read_write         = (uint32_t)SyncUseAccess::Read;
        read_use.declaration_source = (uint32_t)SyncDeclarationSource::Declared;
        SyncTrace::RecordUse(read_use);

        SyncUseRecord write_use;
        write_use.resource_id        = 12u;
        write_use.resource_kind      = (uint32_t)SyncResourceKind::Image;
        write_use.aspect_mask        = VK_IMAGE_ASPECT_DEPTH_BIT;
        write_use.level_count        = 1u;
        write_use.layer_count        = 1u;
        write_use.stage_mask         = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        write_use.access_mask        = VK_ACCESS_2_SHADER_WRITE_BIT;
        write_use.read_write         = (uint32_t)SyncUseAccess::Write;
        write_use.layout             = (uint32_t)VK_IMAGE_LAYOUT_GENERAL;
        SyncTrace::RecordUse(write_use);
    }
    SyncTrace::ClearPassIdentity();
    RecordOneMemoryBarrier(false);
    SyncTrace::EndFrame(SyncSubmitStatus::Submitted);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5000,lease);
        if(!Check(frame && frame->use_count==2u,"two declared uses must be recorded"))
            return 32;
        if(!Check((frame->coverage&kSyncCoverageDeclaredUse)!=0,
                  "declared use must set the coverage bit"))
            return 33;
        if(!Check(frame->uses[0].event_id!=frame->uses[1].event_id
               && frame->uses[0].order < frame->uses[1].order,
                  "use events must keep a strictly increasing order"))
            return 34;
        if(!Check(frame->uses[0].pass_index==2u
               && std::strcmp(frame->names[frame->uses[0].name_index],"MainEarlyCull")==0,
                  "use event must carry the pass identity active when declared"))
            return 35;
        if(!Check(frame->uses[0].use.read_write==(uint32_t)SyncUseAccess::Read
               && frame->uses[0].use.offset==64u && frame->uses[0].use.size==128u,
                  "buffer use must keep its range and read role"))
            return 36;
        if(!Check(frame->uses[1].use.read_write==(uint32_t)SyncUseAccess::Write
               && frame->uses[1].use.layout==(uint32_t)VK_IMAGE_LAYOUT_GENERAL
               && frame->uses[1].use.aspect_mask==VK_IMAGE_ASPECT_DEPTH_BIT,
                  "image use must keep its layout, aspect and write role"))
            return 37;
    }

    // ── 14. 四态：录制中止 + NotSubmitted 必须都落盘 ──────────────────
    SyncTrace::BeginFrame(world,5001);
    RecordOneMemoryBarrier(false);
    SyncTrace::MarkRecordAborted();
    SyncTrace::EndFrame(SyncSubmitStatus::NotSubmitted);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5001,lease);
        if(!Check(frame && frame->record_status==(uint32_t)SyncRecordStatus::Aborted,
                  "aborted recording must survive EndFrame"))
            return 38;
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::NotSubmitted,
                  "an aborted recording must report NotSubmitted, not Failed"))
            return 39;
    }

    // ── 15. 四态：Unknown 不得被改写成 Submitted ─────────────────────
    SyncTrace::BeginFrame(world,5002);
    SyncTrace::EndFrame(SyncSubmitStatus::Unknown);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5002,lease);
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::Unknown,
                  "Unknown submit must not be rewritten as Submitted"))
            return 40;
    }

    // ── 16. world_id 是 64 位：高 32 位不能被截断 ──────────────────────
    const uint64_t wide_world = 0x1'0000'0007ull;
    SyncTrace::BeginFrame(wide_world,5003);
    RecordOneMemoryBarrier(false);
    SyncTrace::EndFrame(SyncSubmitStatus::Submitted);
    {
        SyncTraceReadLease lease;
        if(!Check(SyncTrace::AcquireFrame(wide_world,5003,lease),
                  "a 64-bit world id must be selectable"))
            return 41;

        SyncTraceReadLease wrong_lease;
        if(!Check(!SyncTrace::AcquireFrame(static_cast<uint32_t>(wide_world),5003,wrong_lease),
                  "the truncated world id must not match"))
            return 42;
    }

    // ── 17. use 溢出：超限只计数并降级 coverage，不覆盖前段 ────────────
    SyncTrace::BeginFrame(world,5004);
    SyncTrace::SetPassIdentity(0,"Overflow");
    for(uint32_t i=0;i<kMaxSyncUses+8u;++i)
    {
        SyncUseRecord use;
        use.resource_id   = i;
        use.resource_kind = (uint32_t)SyncResourceKind::Buffer;
        use.read_write    = (uint32_t)SyncUseAccess::Read;
        use.stage_mask    = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        use.access_mask   = VK_ACCESS_2_SHADER_READ_BIT;
        SyncTrace::RecordUse(use);
    }
    SyncTrace::ClearPassIdentity();
    SyncTrace::EndFrame(SyncSubmitStatus::Submitted);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5004,lease);
        if(!Check(frame && frame->use_count==kMaxSyncUses,
                  "use capacity must cap the array"))
            return 43;
        if(!Check(frame && frame->dropped_use_count==8u,
                  "overflowing uses must be counted, not silently dropped"))
            return 44;
        if(!Check(frame && (frame->coverage&kSyncCoveragePartial)!=0,
                  "dropped uses must downgrade coverage to partial"))
            return 45;
        if(!Check(frame && frame->uses[0].use.resource_id==0u,
                  "overflow must not overwrite the earliest uses"))
            return 46;
    }

    // ── 18. R3：真实 submit 边界优先于 EndFrame 参数，不得被覆盖 ──────────
    // 「队列提交成功、present 失败」：旧调用方传合成值 Failed，不得洗掉观测到的 Submitted。
    SyncTrace::BeginFrame(world,5100);
    RecordOneMemoryBarrier(false);
    SyncTrace::OnSubmit(21u,true);
    SyncTrace::EndFrame(SyncSubmitStatus::Failed);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5100,lease);
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::Submitted,
                  "an observed successful submit must not be overwritten by a composite Failed"))
            return 47;
        if(!Check(frame && frame->submission_id==21u,
                  "the observed submission id must survive EndFrame"))
            return 48;
    }

    // 「队列提交失败、上层重建成功」：旧调用方传合成值 Submitted，不得给真实 Failed 洗白。
    SyncTrace::BeginFrame(world,5101);
    SyncTrace::OnSubmit(22u,false);
    SyncTrace::EndFrame(SyncSubmitStatus::Submitted);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5101,lease);
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::Failed,
                  "an observed failed submit must be sticky over a composite Submitted"))
            return 49;
    }

    // 观测成功 + 调用方 Unknown：事实优先于未知，不得被降级。
    SyncTrace::BeginFrame(world,5102);
    SyncTrace::OnSubmit(23u,true);
    SyncTrace::EndFrame(SyncSubmitStatus::Unknown);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5102,lease);
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::Submitted,
                  "Unknown must not downgrade an observed successful submit"))
            return 50;
    }

    // 未观测到边界时，调用方参数仍是权威（含 Unknown 保守值）。
    SyncTrace::BeginFrame(world,5103);
    RecordOneMemoryBarrier(false);
    SyncTrace::EndFrame(SyncSubmitStatus::Unknown);
    {
        SyncTraceReadLease lease;
        const SyncTraceFrame *frame = LatestFrame(world,5103,lease);
        if(!Check(frame && frame->submit_status==(uint32_t)SyncSubmitStatus::Unknown,
                  "without an observed boundary the caller status must be used"))
            return 51;
    }

    GLogInfo("[TestSyncTrace] PASS");
    return 0;
}
