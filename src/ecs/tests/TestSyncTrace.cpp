#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/render/vulkan/VKQueryProfiler.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/String.h>
#include<hgl/sync/Atomic.h>
#include<hgl/thread/Thread.h>

#include<cstring>
using namespace hgl::render;
using namespace hgl::render::vulkan;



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
        hgl::render::vulkan::SyncTrace::RecordDependency(dependency);
    }

    const hgl::render::vulkan::SyncTraceFrame *LatestFrame(uint32_t world_id,uint64_t frame_serial,
                                                  hgl::render::vulkan::SyncTraceReadLease &lease)
    {
        if(!hgl::render::vulkan::SyncTrace::AcquireFrame(world_id,frame_serial,lease))
            return nullptr;

        return lease.Get();
    }
    // ── R5 辅助：把 frame_serial 打进事件做水印，用于断言内容不跨帧混合 ──
    void RecordBarrierTagged(const uint64_t tag)
    {
        VkMemoryBarrier2 barrier{};
        barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        barrier.srcStageMask  = tag;
        barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        barrier.dstStageMask  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

        VkDependencyInfo dependency{};
        dependency.sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers    = &barrier;
        hgl::render::vulkan::SyncTrace::RecordDependency(dependency);
    }

    struct R5Context
    {
        uint64_t serial_begin = 0;
        uint64_t serial_end   = 0;
        uint32_t world        = 7u;

        hgl::atom_bool stop{false};
        hgl::atom_uint frame_checks{0};
        hgl::atom_uint capture_checks{0};
        hgl::atom_uint mismatches{0};
    };

    bool IsCoherentTaggedFrame(const hgl::render::vulkan::SyncTraceFrame &frame,const R5Context &ctx)
    {
        if(frame.schema_version != hgl::render::vulkan::kSyncTraceSchemaVersion) return false;
        if(frame.world_id != ctx.world) return false;
        if(frame.frame_serial < ctx.serial_begin || frame.frame_serial >= ctx.serial_end)
            return false;
        if(frame.event_count != 1u) return false;
        return frame.events[0].src_stage == frame.frame_serial;
    }

    class R5WriterThread : public hgl::Thread
    {
        R5Context &ctx_ref;
    public:
        explicit R5WriterThread(R5Context &c):ctx_ref(c) {}

        bool Execute() override
        {
            for(uint64_t serial=ctx_ref.serial_begin;serial<ctx_ref.serial_end;++serial)
            {
                hgl::render::vulkan::SyncTrace::BeginFrame(ctx_ref.world,serial);
                RecordBarrierTagged(serial);
                hgl::render::vulkan::SyncTrace::EndFrame(true);
            }
            return false;
        }
    };

    class R5ReaderThread : public hgl::Thread
    {
        R5Context &ctx_ref;
        const bool by_capture;
    public:
        R5ReaderThread(R5Context &c,bool capture_mode):ctx_ref(c),by_capture(capture_mode) {}

        bool Execute() override
        {
            while(!ctx_ref.stop.load(std::memory_order_relaxed) && !IsStopRequested())
            {
                hgl::render::vulkan::SyncTraceReadLease lease;
                if(by_capture)
                {
                    const uint64_t id = hgl::render::vulkan::SyncTrace::LatestCaptureId();
                    if(!id || !hgl::render::vulkan::SyncTrace::AcquireCapture(id,lease))
                        continue;

                    const uint64_t serial = lease.Get() ? lease.Get()->frame_serial : 0u;
                    if(serial < ctx_ref.serial_begin)
                        continue;   // 用例 19 遗留的旧帧：不属于并发窗口，不计断言

                    const hgl::render::vulkan::SyncTraceFrame *f = lease.Get();
                    if(!f || f->capture_id != id || !IsCoherentTaggedFrame(*f,ctx_ref))
                        ctx_ref.mismatches.fetch_add(1,std::memory_order_relaxed);
                    else
                        ctx_ref.capture_checks.fetch_add(1,std::memory_order_relaxed);
                }
                else
                {
                    if(!hgl::render::vulkan::SyncTrace::AcquireFrame(0u,0u,lease))
                        continue;

                    const hgl::render::vulkan::SyncTraceFrame *f = lease.Get();
                    if(!f)
                    {
                        ctx_ref.mismatches.fetch_add(1,std::memory_order_relaxed);
                        continue;
                    }
                    if(f->frame_serial < ctx_ref.serial_begin)
                        continue;   // 上一用例遗留的旧帧：不计入并发断言

                    if(!IsCoherentTaggedFrame(*f,ctx_ref))
                        ctx_ref.mismatches.fetch_add(1,std::memory_order_relaxed);
                    else
                        ctx_ref.frame_checks.fetch_add(1,std::memory_order_relaxed);
                }
            }
            return false;
        }
    };
}//namespace

int main()
{
    // 独立台架：自行初始化日志，否则断言失败信息无处可见（与 TestSubmissionTracker 同约定）。
    hgl::logger::InitLogger(OS_TEXT("TestSyncTrace"));

    using namespace hgl::scene;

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

    // ── 19. R5：长租约占槽 → 跳过发布、内容不变、释放后恢复 ──────────────
    // 连发 8 帧填满环形历史：下一写目标必然落回最旧槽（= 被租约占用的槽）。
    for(uint32_t i=0;i<kMaxSyncFrames;++i)
    {
        SyncTrace::BeginFrame(world,5200u+i);
        RecordBarrierTagged(5200u+i);
        SyncTrace::EndFrame(true);
    }
    {
        SyncTraceReadLease held;
        if(!Check(SyncTrace::AcquireFrame(world,5200u,held),
                  "R5: oldest published frame must be leasable"))
            return 52;

        const SyncTraceFrame *old = held.Get();
        if(!Check(old && old->capture_id!=0u,"R5: lease must expose a frozen frame"))
            return 53;

        // 冲突槽必须跳过发布（不得复用、不得撕坏被租约保护的帧）
        SyncTrace::BeginFrame(world,5300u);
        RecordBarrierTagged(5300u);   // 未录制态下必须无害
        SyncTrace::EndFrame(true);
        SyncTraceReadLease probe;
        if(!Check(!SyncTrace::AcquireFrame(world,5300u,probe),
                  "R5: conflicting write must skip publish, not evict the leased frame"))
            return 54;

        // 跳过后仍瞄准同一槽位重试，而不是越过被占槽写入别处
        SyncTrace::BeginFrame(world,5301u);
        SyncTrace::EndFrame(true);
        if(!Check(!SyncTrace::AcquireFrame(world,5301u,probe),
                  "R5: skip must keep retrying the leased slot instead of advancing past it"))
            return 55;

        if(!Check(old->frame_serial==5200u && old->event_count==1u
                  && old->events[0].src_stage==5200u,
                  "R5: leased frame content must be immutable while the lease is held"))
            return 56;
    }

    // 租约析构归还槽位后，新帧恢复正常录制与发布
    SyncTrace::BeginFrame(world,5302u);
    RecordBarrierTagged(5302u);
    SyncTrace::EndFrame(true);
    {
        SyncTraceReadLease lease;
        if(!Check(SyncTrace::AcquireFrame(world,5302u,lease),
                  "R5: slot must be reusable after the lease releases"))
            return 57;
        SyncTraceReadLease gone;
        if(!Check(!SyncTrace::AcquireFrame(world,5200u,gone),
                  "R5: reused slot must evict the previous capture"))
            return 58;
    }

    // ── 20. R5：真多线程并发发布/双入口读取，内容绝不跨帧混合 ────────────
    {
        R5Context ctx;
        ctx.world        = world;
        ctx.serial_begin = 6000u;
        ctx.serial_end   = 6000u + 128u;

        R5WriterThread   writer(ctx);
        R5ReaderThread   frame_reader(ctx,false);
        R5ReaderThread   capture_reader(ctx,true);

        if(!Check(frame_reader.Start() && capture_reader.Start() && writer.Start(),
                  "R5: test threads must start"))
            return 59;

        if(!Check(writer.Join(60.0),"R5: writer thread must finish"))
            return 60;

        ctx.stop.store(true,std::memory_order_relaxed);
        if(!Check(frame_reader.Join(60.0) && capture_reader.Join(60.0),
                  "R5: reader threads must stop after the writer finishes"))
            return 61;

        if(!Check(ctx.mismatches.load()==0u,
                  "R5: concurrent publish/read must never expose a torn or cross-frame capture"))
            return 62;
        if(!Check(ctx.frame_checks.load()>0u && ctx.capture_checks.load()>0u,
                  "R5: both read entries must succeed under concurrent load"))
            return 63;
        if(!Check(SyncTrace::PublishedFrameCount()<=kMaxSyncFrames
                  && SyncTrace::LatestCaptureId()>0u,
                  "R5: history bound and capture monotonicity must hold after stress"))
            return 64;
    }

    // ── 21. R7：barrier 稳定身份按解析器如实填充；没有证据就不许冒充 ──────
    {
        struct R7
        {
            static void Resolver(const uint32_t kind, const uint64_t native,
                                 uint64_t *out_id, uint64_t *out_generation)
            {
                *out_id = 0;
                *out_generation = 0;
                if(kind == static_cast<uint32_t>(SyncResourceKind::Buffer) && native == 0xB0ull)
                {
                    *out_id  = 77ull;
                    *out_generation = 3ull;
                }
            }
            static void RecordBufferBarrier(const uint64_t native)
            {
                VkBufferMemoryBarrier2 bb{};
                bb.sType          = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
                bb.buffer         = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(native));
                bb.offset         = 0;
                bb.size           = 64;
                bb.srcStageMask   = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                bb.srcAccessMask  = VK_ACCESS_2_SHADER_WRITE_BIT;
                bb.dstStageMask   = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                bb.dstAccessMask  = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

                VkDependencyInfo dep{};
                dep.sType                     = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                dep.bufferMemoryBarrierCount  = 1;
                dep.pBufferMemoryBarriers     = &bb;
                SyncTrace::RecordDependency(dep);
            }
        };

        // 未安装解析器：保留 IdentityUnknown，禁止拿原生句柄冒充身份
        SyncTrace::BeginFrame(world,7000);
        R7::RecordBufferBarrier(0xB0ull);
        SyncTrace::EndFrame(true);
        {
            SyncTraceReadLease lease;
            const SyncTraceFrame *frame = LatestFrame(world,7000,lease);
            if(!Check(frame && frame->event_count==1u
                      && (frame->events[0].flags & kSyncEventIdentityUnknown)!=0u
                      && frame->events[0].resource_id==0u
                      && frame->events[0].resource_handle==0xB0ull,
                      "R7: without a resolver the barrier keeps IdentityUnknown and never fakes an id"))
                return 65;
        }

        // 安装解析器：登记句柄补全身份并清标志；未登记句柄仍为 unknown
        SyncTrace::SetIdentityResolver(&R7::Resolver);
        SyncTrace::BeginFrame(world,7001);
        R7::RecordBufferBarrier(0xB0ull);
        R7::RecordBufferBarrier(0xB1ull);
        SyncTrace::EndFrame(true);
        {
            SyncTraceReadLease lease;
            const SyncTraceFrame *frame = LatestFrame(world,7001,lease);
            if(!Check(frame && frame->event_count==2u,
                      "R7: both buffer barriers must be recorded"))
                return 66;
            if(!Check(frame && frame->events[0].resource_id==77ull
                      && frame->events[0].generation==3ull
                      && (frame->events[0].flags & kSyncEventIdentityUnknown)==0u
                      && frame->events[1].resource_id==0ull
                      && (frame->events[1].flags & kSyncEventIdentityUnknown)!=0u,
                      "R7: registered handle must gain stable identity, unregistered stays unknown"))
                return 67;
        }
        SyncTrace::SetIdentityResolver(nullptr);

        // 卸载后回到 unknown：不能残留上一条的身份
        SyncTrace::BeginFrame(world,7002);
        R7::RecordBufferBarrier(0xB0ull);
        SyncTrace::EndFrame(true);
        {
            SyncTraceReadLease lease;
            const SyncTraceFrame *frame = LatestFrame(world,7002,lease);
            if(!Check(frame && frame->event_count==1u
                      && (frame->events[0].flags & kSyncEventIdentityUnknown)!=0u
                      && frame->events[0].resource_id==0u,
                      "R7: uninstalling the resolver must not leak a stale identity"))
                return 68;
        }
    }

    // R9：访问意图分类（FramePassScheduler::make_access 的唯一推导点）
    {
        if(!Check(ClassifySyncAccess(VK_ACCESS_2_SHADER_STORAGE_READ_BIT)
                      ==(uint32_t)SyncUseAccess::Read,
                  "R9: SHADER_STORAGE_READ alone must classify as read"))
            return 69;
        if(!Check(ClassifySyncAccess(VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
                      ==(uint32_t)SyncUseAccess::Write,
                  "R9: SHADER_STORAGE_WRITE alone must classify as write"))
            return 69;
        // 回归点：修复前 storage 读+写因读取集缺 SHADER_STORAGE_READ 被标成仅写
        if(!Check(ClassifySyncAccess(VK_ACCESS_2_SHADER_STORAGE_READ_BIT
                                   | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
                      ==(uint32_t)SyncUseAccess::ReadWrite,
                  "R9: storage read+write must classify as read_write, not write-only"))
            return 69;
        if(!Check(ClassifySyncAccess(0u) ==(uint32_t)SyncUseAccess::Unknown
                  && ClassifySyncAccess(VkAccessFlags2(1ull<<40)
                                        | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)
                      ==(uint32_t)SyncUseAccess::Unknown,
                  "R9: empty or unknown access bits must be Unknown, never guessed as read"))
            return 69;
    }

    // ── 22. P1：查询回收纯函数装配（部分回收 / 保序 / 单位 / 统计映射反例）───
    {
        using Profiler = hgl::render::vulkan::GpuQueryProfiler;
        const double period = 2.0;
        const uint32_t stats_cols = 4;
        uint32_t stat_map[Profiler::StatCount] = {3,0,2,1};

        Profiler::PassDesc descs[3];
        descs[0].name  = "Alpha"; descs[0].width = 1920; descs[0].height = 1080;
        descs[1].name  = "Beta";  descs[1].has_stats = true;
        descs[2].name  = "Gamma";

        // ts 布局：每 pass 4 个 u64（t0, t0_avail, t1, t1_avail）
        uint64_t ts[12];
        for(int i=0;i<12;i++) ts[i]=1;
        ts[0]=0;       ts[2]=500000;    // 500000×2ns = 1.0ms
        ts[4]=1000;    ts[6]=1501000;   // 3.0ms
        ts[8]=2000000; ts[10]=2250000;  // 0.5ms
        uint64_t st[15];
        for(int i=0;i<15;i++) st[i]=0;
        st[5]=10; st[6]=20; st[7]=30; st[8]=40; st[9]=1;   // pass1 行（stride=5）

        Profiler::FrameMetric m;
        if(!Check(Profiler::BuildFrameMetric(ts,st,descs,3,stats_cols,stat_map,period,777,m)==3
                  && m.dropped_pass_count==0 && m.frame_id==777
                  && m.passes[0].gpu_ms==1.0 && m.passes[1].gpu_ms==3.0 && m.passes[2].gpu_ms==0.5
                  && m.total_gpu_ms==4.5
                  && m.passes[0].width==1920 && m.passes[0].name==hgl::AnsiString("Alpha"),
                  "P1: fully available frame must collect in order with unit-correct timestamps"))
            return 70;
        if(!Check(m.passes[1].has_stats && m.passes[1].stats[0]==40 && m.passes[1].stats[1]==10
                  && m.passes[1].stats[2]==30 && m.passes[1].stats[3]==20
                  && !m.passes[0].has_stats,
                  "P1: stats counters must follow the dynamic result mapping, not slot order"))
            return 71;

        // 反例 1：中部 pass 末 timestamp 永不就绪 → 头尾按序回收，缺口计数
        uint64_t ts_mid[12]; memcpy(ts_mid,ts,sizeof(ts_mid)); ts_mid[7]=0;
        if(!Check(Profiler::BuildFrameMetric(ts_mid,st,descs,3,stats_cols,stat_map,period,778,m)==2
                  && m.dropped_pass_count==1 && m.pass_count==2
                  && m.passes[0].name==hgl::AnsiString("Alpha")
                  && m.passes[1].name==hgl::AnsiString("Gamma"),
                  "P1: one not-ready pass must not drop the whole frame; keep order of available passes"))
            return 72;

        // 反例 2：stats 不可用 → 保留有效 timestamp，仅该 pass 的 has_stats 保持 false（不得伪造计数）
        uint64_t st_na[15]; memcpy(st_na,st,sizeof(st_na)); st_na[9]=0;
        if(!Check(Profiler::BuildFrameMetric(ts,st_na,descs,3,stats_cols,stat_map,period,779,m)==3
                  && m.dropped_pass_count==0
                  && m.passes[1].gpu_ms==3.0
                  && !m.passes[1].has_stats
                  && m.passes[1].stats[0]==0,
                  "P1: missing stats availability must keep timestamp while leaving has_stats false"))
            return 73;

        // 反例 3：全部不可用 → 0 pass（调用方决定丢帧还是重试）
        uint64_t ts_zero[12]; for(int i=0;i<12;i++) ts_zero[i]=(i%2)?0:1;
        if(!Check(Profiler::BuildFrameMetric(ts_zero,nullptr,descs,3,0,nullptr,period,780,m)==0
                  && m.pass_count==0 && m.dropped_pass_count==3,
                  "P1: an all-not-ready frame must assemble to zero passes"))
            return 74;

        // 无统计池：has_stats 的 pass 也仅按 timestamp 回收（降级不判失败）
        if(!Check(Profiler::BuildFrameMetric(ts,nullptr,descs,3,0,nullptr,period,781,m)==3
                  && !m.passes[1].has_stats && m.dropped_pass_count==0,
                  "P1: without a stats pool collection must degrade to timestamps-only"))
            return 75;

        // 边界：pass_count=0 → 空指标，partial 复位
        Profiler::FrameMetric m0;
        if(!Check(Profiler::BuildFrameMetric(ts,st,descs,0,stats_cols,stat_map,period,782,m0)==0
                  && m0.dropped_pass_count==0 && !m0.partial,
                  "P1: empty pass list must assemble an empty metric"))
            return 76;
    }

    // ── 23. P2：查询回收状态机（持续 NOT_READY 不卡死 / 完成证据门控退休 / 安全丢样）───
    {
        using Profiler = hgl::render::vulkan::GpuQueryProfiler;

        // 无设备测试替身：覆盖全部设备侧接缝，纯驱动环状态机。
        class FakeProfiler : public Profiler
        {
        public:
            VkResult ts_result = VK_NOT_READY;
            VkResult stats_result = VK_SUCCESS;
            uint32_t avail_passes = 0;          // 前 N 个 pass 的 timestamp 可用
            bool fence_complete = false;        // fence 完成证据
            uint64_t complete_through = 0;      // 仅 generation<=此值才视为完成
            int begin_calls = 0;
            int end_calls = 0;
            uint64_t pending_queue = 0;

            void SubmitFrame(uint32_t passes,uint32_t fence_index)
            {
                for(uint32_t i=0;i<passes;i++){ PassBegin(nullptr,"P",64,64); PassEnd(nullptr); }
                // 合成一次「已提交」的凭据：生产路径由 Queue::Submit() 输出，测试替身
                // 只需身份字段有效；完成判据由下面的 IsSubmissionComplete 覆盖决定。
                hgl::render::vulkan::GpuSubmissionToken tok;
                tok.queue_instance    = 1;
                tok.device_generation = 1;
                tok.submit_serial     = fence_index + 1;
                tok.fence_index       = fence_index;
                tok.submitted         = 1;
                CommandBufferSubmitted(nullptr,nullptr,tok);
                FrameSubmitted(nullptr,tok);
            }
        protected:
            VkResult ReadTimestampResults(uint32_t,uint32_t pass_count,uint64_t *buf) override
            {
                for(uint32_t i=0;i<pass_count;i++)
                {
                    const bool a = (i < avail_passes);
                    buf[i*4+0]=1000*i;     buf[i*4+1]=a?1:0;
                    buf[i*4+2]=1000*i+500; buf[i*4+3]=a?1:0;
                }
                return ts_result;
            }
            VkResult ReadStatsResults(uint32_t,uint32_t,uint64_t*) override { return stats_result; }
            bool IsSubmissionComplete(hgl::render::vulkan::Queue *,const hgl::render::vulkan::GpuSubmissionToken &token,uint64_t generation) override
            { return token.IsValid() && token.queue_instance!=pending_queue
                  && fence_complete && generation<=complete_through; }
            void CmdBeginPassQueries(VkCommandBuffer,PassSlot&) override { ++begin_calls; }
            void CmdEndPassQueries(VkCommandBuffer,PassSlot&) override { ++end_calls; }
        };

        // A. 持续 NOT_READY 远超环长：不得永久卡死；无完成证据时绝不 host reset 在飞查询。
        {
            FakeProfiler p;
            p.ts_result=VK_NOT_READY; p.avail_passes=0; p.fence_complete=false;
            for(uint32_t f=0;f<20;f++) p.SubmitFrame(1,f%4);

            if(!Check(p.GetBlockedFrameCount()>0,
                      "P2-A: ring-full must safely drop frames (bounded), not silently stall"))
                return 77;
            if(!Check(p.IsSlotQueriesDirty(0),
                      "P2-A: without GPU completion evidence in-flight slots must stay dirty"))
                return 78;
            bool any_awaiting=false;
            for(uint32_t i=0;i<8;i++) any_awaiting = any_awaiting || p.IsSlotAwaitingRetirement(i);
            if(!Check(any_awaiting,
                      "P2-A: forced collection must run (slots await retirement), proving Collect is polled past ring-full"))
                return 79;
            if(!Check(p.GetFifoCount()<=8,"P2-A: fifo must never exceed the ring length"))
                return 80;

            // 恢复：fence 完成 + 结果就绪 ⇒ 待退休槽释放、续录、完整帧进历史。
            p.fence_complete=true; p.complete_through=1000;
            p.ts_result=VK_SUCCESS; p.avail_passes=1;
            const int begins_before=p.begin_calls;
            for(uint32_t f=0;f<12;f++) p.SubmitFrame(1,f%4);
            if(!Check(!p.IsSlotAwaitingRetirement(0),
                      "P2-A: once completion is proven, retired slots must be released for reuse"))
                return 81;
            if(!Check(p.GetHistoryCount()>0,
                      "P2-A: after GPU recovery complete frames must reach history (no permanent deadlock)"))
                return 82;
            if(!Check(p.begin_calls>begins_before,
                      "P2-A: recording must resume into reclaimed slots after recovery"))
                return 83;
        }

        // B. partial 传播：超限强收可用子集，完成证据成立时安全释放槽位。
        {
            FakeProfiler p;
            p.ts_result=VK_NOT_READY; p.avail_passes=1;   // 2 pass 中仅 1 可用
            p.fence_complete=true; p.complete_through=1000;
            for(uint32_t f=0;f<14;f++) p.SubmitFrame(2,f%4);

            Profiler::FrameMetric m;
            if(!Check(p.GetHistoryCount()>0 && p.GetLatestFrameSnapshot(m)
                      && m.partial && m.pass_count==1 && m.dropped_pass_count==1,
                      "P2-B: forced collection must publish a partial metric with the available subset"))
                return 84;
            if(!Check(!p.IsSlotAwaitingRetirement(0),
                      "P2-B: partial slot with proven completion must be released for reuse"))
                return 85;
        }

        // B2. 重试上限必须小于帧槽环深度：持续 partial 不得把 write_slot 顶死成连环丢样。
        {
            FakeProfiler p;
            p.ts_result=VK_NOT_READY; p.avail_passes=1;   // 4 pass 中仅 1 可用
            p.fence_complete=true; p.complete_through=1000;
            for(uint32_t f=0;f<64;f++) p.SubmitFrame(4,f%4);

            if(!Check(p.GetBlockedFrameCount()==0,
                      "P2-B2: partial collection must recycle slots before ring wrap without blocked frames"))
                return 93;
            Profiler::FrameMetric m;
            if(!Check(p.GetHistoryCount()>0 && p.GetLatestFrameSnapshot(m)
                      && m.partial && m.pass_count==1 && m.dropped_pass_count==3,
                      "P2-B2: bounded partial history must keep advancing every frame"))
                return 94;
        }

        // C. 空帧：及时出队、不累积、不复位、不进历史。
        // Collect 在 FrameSubmitted 开头轮询，故最近一帧空帧恒留队至下一轮 ⇒ fifo<=1。
        {
            FakeProfiler p;
            for(uint32_t f=0;f<6;f++) p.SubmitFrame(0,f%4);
            if(!Check(p.GetFifoCount()<=1 && p.GetHistoryCount()==0 && !p.IsSlotQueriesDirty(0),
                      "P2-C: empty frames must dequeue promptly without dirty queries or history"))
                return 86;
        }

        // D. 设备错误：计入重试上限并安全丢样，不无限等待、不复位在飞查询。
        {
            FakeProfiler p;
            p.ts_result=VK_ERROR_DEVICE_LOST; p.avail_passes=0; p.fence_complete=false;
            for(uint32_t f=0;f<14;f++) p.SubmitFrame(1,f%4);
            if(!Check(p.IsSlotQueriesDirty(0) && p.GetHistoryCount()==0 && p.GetFifoCount()<=8,
                      "P2-D: device-lost reads must bound retries and retain dirty in-flight slots"))
                return 87;
            if(!Check(p.GetBlockedFrameCount()>0,
                      "P2-D: device-lost ring-full must safely drop frames"))
                return 88;
        }

        // E. 待退休槽不可录制：强收后无完成证据的槽必须拒绝新查询（不覆盖 GPU 仍在用的查询）。
        {
            FakeProfiler p;
            p.ts_result=VK_NOT_READY; p.avail_passes=0; p.fence_complete=false;
            for(uint32_t f=0;f<10;f++) p.SubmitFrame(1,f%4);
            bool any_awaiting=false; uint32_t awaiting_slot=0;
            for(uint32_t i=0;i<8;i++) if(p.IsSlotAwaitingRetirement(i)){any_awaiting=true;awaiting_slot=i;break;}
            if(!Check(any_awaiting,"P2-E: expected a forced-collected slot awaiting retirement"))
                return 89;
            const int begins_before=p.begin_calls;
            const uint32_t pc_before=p.GetSlotPassCount(awaiting_slot);
            p.PassBegin(nullptr,"X",64,64);   // write_slot 停在待退休槽 ⇒ 必须被守卫拒绝
            if(!Check(p.begin_calls==begins_before && p.GetSlotPassCount(awaiting_slot)==pc_before,
                      "P2-E: a slot awaiting retirement must reject new recording"))
                return 90;
        }

        // Available query results do not prove that the submitting command buffer has completed.
        {
            FakeProfiler p;
            p.ts_result=VK_SUCCESS; p.avail_passes=1;
            p.SubmitFrame(1,0);
            p.Collect();
            if(!Check(p.GetHistoryCount()==0 && p.IsSlotQueriesDirty(0)
                      && p.IsSlotSubmitted(0),
                      "P2-F: unfinished submissions must not publish stale query results"))
                return 91;
            p.fence_complete=true; p.complete_through=1;
            p.Collect();
            if(!Check(p.GetHistoryCount()==1 && !p.IsSlotQueriesDirty(0)
                      && !p.IsSlotSubmitted(0),
                      "P2-F: completed submission must retire the query slot"))
                return 92;
        }

        // The frame fence cannot retire queries still owned by an independent compute submit.
        {
            FakeProfiler p;
            p.ts_result=VK_SUCCESS; p.avail_passes=2;
            p.fence_complete=true; p.complete_through=1000; p.pending_queue=2;
            int compute_identity=0,graphics_identity=0;
            const VkCommandBuffer compute_cb=reinterpret_cast<VkCommandBuffer>(&compute_identity);
            const VkCommandBuffer graphics_cb=reinterpret_cast<VkCommandBuffer>(&graphics_identity);
            p.PassBegin(graphics_cb,"Draw",64,64);
            p.PassBegin(compute_cb,"Cull",0,0); p.PassEnd(compute_cb);
            p.PassEnd(graphics_cb);
            p.PassEnd(graphics_cb);
            if(!Check(p.end_calls==2,
                      "P2-G: interleaved compute must not prevent graphics query closure"))
                return 98;
            hgl::render::vulkan::GpuSubmissionToken graphics_token{1,1,1,0,1};
            hgl::render::vulkan::GpuSubmissionToken compute_token{2,1,1,0,1};
            p.CommandBufferSubmitted(compute_cb,nullptr,compute_token);
            p.CommandBufferSubmitted(graphics_cb,nullptr,graphics_token);
            p.FrameSubmitted(nullptr,graphics_token);
            for(uint32_t i=0;i<Profiler::kMaxCollectAttempts;++i)
                p.Collect();
            if(!Check(p.IsSlotQueriesDirty(0) && p.GetHistoryCount()==0
                      && p.IsSlotAwaitingRetirement(0) && p.GetSlotPassCount(0)==2,
                      "P2-G: completed graphics must not retire pending compute queries"))
                return 95;
            p.pending_queue=0;
            p.Collect();
            if(!Check(!p.IsSlotQueriesDirty(0) && !p.IsSlotAwaitingRetirement(0),
                      "P2-G: retired slot must retain compute evidence until completion"))
                return 96;
        }

        // Missing per-command-buffer evidence must never be replaced by the frame token.
        {
            FakeProfiler p;
            p.ts_result=VK_SUCCESS; p.avail_passes=1;
            p.fence_complete=true; p.complete_through=1000;
            p.PassBegin(nullptr,"Unproven",0,0); p.PassEnd(nullptr);
            hgl::render::vulkan::GpuSubmissionToken token{1,1,1,0,1};
            p.FrameSubmitted(nullptr,token);
            for(uint32_t i=0;i<Profiler::kMaxCollectAttempts+1;++i)
                p.Collect();
            if(!Check(p.IsSlotQueriesDirty(0) && p.GetHistoryCount()==0
                      && p.IsSlotAwaitingRetirement(0),
                      "P2-H: unbound pass must remain quarantined despite a completed frame"))
                return 97;
        }

        // Unready pipeline statistics must not block or drop completed timestamp metrics.
        {
            FakeProfiler p;
            p.ts_result=VK_SUCCESS; p.stats_result=VK_NOT_READY;
            p.avail_passes=2; p.fence_complete=true; p.complete_through=1000;
            p.SubmitFrame(2,0);
            p.Collect();
            Profiler::FrameMetric m;
            if(!Check(p.GetHistoryCount()==1 && p.GetLatestFrameSnapshot(m)
                      && !m.partial && m.pass_count==2 && m.dropped_pass_count==0
                      && !m.passes[0].has_stats && !m.passes[1].has_stats
                      && !p.IsSlotSubmitted(0) && !p.IsSlotAwaitingRetirement(0),
                      "P2-I: unready stats must not stall or partial-drop completed timestamps"))
                return 99;
        }
    }

    GLogInfo("[TestSyncTrace] PASS");
    return 0;
}
