#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    namespace
    {
        struct SyncTraceSlot
        {
            SyncTraceFrame frame;
            atom_bool      writing{false};   ///< 写入方独占本槽位
            atom_uint      readers{0};       ///< 读取租约计数
        };

        struct SyncTraceState
        {
            atom_bool enabled{false};

            uint64_t device_generation = 0;

            // 渲染线程私有：只有写者访问，无需加锁
            SyncTraceFrame *writing         = nullptr;
            uint32_t        write_slot      = 0;
            uint32_t        next_write_slot = 0;
            bool            frame_active    = false;
            bool            frame_recording = false;
            uint64_t        next_event_id   = 1;
            uint64_t        next_use_order  = 0;
            uint32_t        origin          = static_cast<uint32_t>(SyncBarrierOrigin::Manual);
            uint32_t        pass_index      = 0xFFFFFFFFu;
            uint32_t        name_index      = 0xFFFFFFFFu;
            uint64_t        submission_id   = 0;
        // 本帧是否观测到真实 submit 边界（OnSubmit）。R3：提交状态以底层事实为准，
        // EndFrame 的参数不得覆盖已观测到的边界结果（含 Failed 粘滞）。
        bool            frame_submit_observed = false;

            SyncTraceBoundary pending[kMaxPendingBoundaries];
            uint32_t          pending_count = 0;

            // 跨线程发布状态
            Mutex    mutex;
            SyncIdentityResolver         identity_resolver = nullptr;
            SyncContextIdentityResolver  context_identity_resolver = nullptr;
            void                        *identity_context = nullptr;
            const void                  *identity_owner = nullptr;
            uint32_t published_head  = 0;
            uint32_t published_count = 0;
            uint64_t next_capture_id = 1;
            uint64_t publish_skipped = 0;
            uint64_t total_events    = 0;
            uint64_t total_uses      = 0;
            uint64_t total_frames    = 0;
        };

        SyncTraceSlot *Slots()
        {
            static SyncTraceSlot slots[kMaxSyncFrames];
            return slots;
        }

        SyncTraceState &State()
        {
            static SyncTraceState state;
            return state;
        }

        SyncTraceEvent *AppendEvent(SyncTraceState &state)
        {
            SyncTraceFrame *frame = state.writing;
            if(!frame)
                return nullptr;

            if(frame->event_count >= kMaxSyncEvents)
            {
                ++frame->dropped_event_count;
                return nullptr;
            }

            SyncTraceEvent *event = &frame->events[frame->event_count++];
            *event = SyncTraceEvent{};
            event->event_id   = state.next_event_id++;
            event->origin     = state.origin;
            event->pass_index = state.pass_index;
            event->name_index = state.name_index;
            event->flags      = kSyncEventIdentityUnknown;
            return event;
        }

        void MarkObserved(SyncTraceState &state)
        {
            SyncTraceFrame *frame = state.writing;
            if(!frame)
                return;

            frame->coverage |= kSyncCoverageWrapper;
            if(state.origin == static_cast<uint32_t>(SyncBarrierOrigin::Manual))
                frame->coverage |= kSyncCoverageManual;
            if(state.origin == static_cast<uint32_t>(SyncBarrierOrigin::External))
                frame->coverage |= kSyncCoverageExternal;
        }

        void AppendBoundaryToFrame(SyncTraceFrame *frame,const SyncTraceBoundary &boundary)
        {
            if(!frame)
                return;

            if(frame->boundary_count >= kMaxSyncBoundaries)
            {
                ++frame->dropped_event_count;
                frame->coverage |= kSyncCoveragePartial;
                return;
            }

            frame->boundaries[frame->boundary_count++] = boundary;
            frame->coverage |= kSyncCoverageBoundary;
        }

        SyncTraceUse *AppendUse(SyncTraceState &state)
        {
            SyncTraceFrame *frame = state.writing;
            if(!frame)
                return nullptr;

            if(frame->use_count >= kMaxSyncUses)
            {
                ++frame->dropped_use_count;
                ++frame->dropped_event_count;
                frame->coverage |= kSyncCoveragePartial;
                return nullptr;
            }

            SyncTraceUse *use = &frame->uses[frame->use_count++];
            *use = SyncTraceUse{};
            use->event_id     = state.next_event_id++;
            use->order        = state.next_use_order++;
            use->pass_index   = state.pass_index;
            use->name_index   = state.name_index;
            frame->coverage  |= kSyncCoverageDeclaredUse;
            return use;
        }

        uint32_t InternName(SyncTraceFrame *frame,const char *name)
        {
            if(!frame || !name || !name[0])
                return 0xFFFFFFFFu;

            for(uint32_t i=0;i<frame->name_count;++i)
                if(std::strcmp(frame->names[i],name)==0)
                    return i;

            if(frame->name_count >= kMaxSyncPassNames)
                return 0xFFFFFFFFu;

            const uint32_t index = frame->name_count++;
            std::strncpy(frame->names[index],name,kSyncPassNameBytes-1);
            frame->names[index][kSyncPassNameBytes-1]=0;
            return index;
        }
    }//namespace

    // R7：barrier 原生句柄 → 稳定身份解析器。约定在 SetEnabled(true) 之前安装、
    // 关闭后卸载；录制线程只读，不做逐事件加锁。
    static void ApplyIdentityResolver(SyncTraceEvent *event)
    {
        SyncTraceState &state = State();
        uint64_t id = 0;
        uint64_t generation = 0;

        // 持锁调用解析器，使析构卸载必须先等解析结束；
        // 卸载发生在调度器成员销毁前，解析期间所有者不会失效。
        MutexLock lock(&state.mutex);
        if(state.context_identity_resolver)
        {
            state.context_identity_resolver(state.identity_context,
                                            event->resource_kind,
                                            event->resource_handle,
                                            &id,
                                            &generation);
        }
        else if(state.identity_resolver)
        {
            state.identity_resolver(event->resource_kind,
                                    event->resource_handle,
                                    &id,
                                    &generation);
        }

        if(id != 0)
        {
            event->resource_id = id;
            event->generation  = generation;
            event->flags      &= ~static_cast<uint32_t>(kSyncEventIdentityUnknown);
        }
    }

    // ── SyncTraceReadLease ───────────────────────────────────────────────

    void SyncTraceReadLease::Release()
    {
        if(!held || slot == 0xFFFFFFFFu)
        {
            slot  = 0xFFFFFFFFu;
            frame = nullptr;
            held  = false;
            return;
        }

        Slots()[slot].readers.fetch_sub(1,std::memory_order_acq_rel);
        slot  = 0xFFFFFFFFu;
        frame = nullptr;
        held  = false;
    }

    SyncTraceReadLease::~SyncTraceReadLease()
    {
        Release();
    }

    // ── 开关 ─────────────────────────────────────────────────────────────

    bool SyncTrace::IsEnabled()
    {
        return State().enabled.load(std::memory_order_relaxed);
    }

    void SyncTrace::SetEnabled(const bool enabled)
    {
        SyncTraceState &state = State();
        state.enabled.store(enabled,std::memory_order_relaxed);

        if(!enabled)
        {
            // R5：帧中途关闭时，已占用的槽位必须归还。
            // 否则 slots[slot].writing 永远为 true：该槽位既不可读也不可写，
            // 环转满后整个 trace 永久停摆。EndFrame 不会再来收口这条帧。
            const bool release_slot = state.frame_recording && state.writing != nullptr;

            state.frame_active    = false;
            state.frame_recording = false;
            state.writing         = nullptr;
            state.pending_count   = 0;

            if(release_slot)
            {
                MutexLock lock(&state.mutex);
                Slots()[state.write_slot].writing.store(false,std::memory_order_release);
                ++state.publish_skipped;
            }
        }
    }

    bool SyncTrace::RefreshEnabledFromChannel()
    {
        // shadow 只对照屏障，也需要看到实际屏障，因此两个通道任一开启都采集。
        const bool enabled = ULRE_DEBUG_ON(VkSync) || ULRE_DEBUG_ON(VkSyncShadow);
        SetEnabled(enabled);
        return enabled;
    }

    void SyncTrace::SetDeviceGeneration(const uint64_t generation)
    {
        State().device_generation = generation;
    }

    // ── 身份 / 来源 ──────────────────────────────────────────────────────

    void SyncTrace::SetPassIdentity(const uint32_t pass_index,const char *pass_name)
    {
        SyncTraceState &state = State();
        state.pass_index = pass_index;
        state.name_index = InternName(state.writing,pass_name);
    }

    void SyncTrace::ClearPassIdentity()
    {
        SyncTraceState &state = State();
        state.pass_index = 0xFFFFFFFFu;
        state.name_index = 0xFFFFFFFFu;
    }

    void SyncTrace::SetOrigin(const SyncBarrierOrigin origin)
    {
        State().origin = static_cast<uint32_t>(origin);
    }

    SyncBarrierOrigin SyncTrace::GetOrigin()
    {
        return static_cast<SyncBarrierOrigin>(State().origin);
    }

    void SyncTrace::SetIdentityResolver(const SyncIdentityResolver resolver)
    {
        SyncTraceState &state = State();
        MutexLock lock(&state.mutex);
        state.identity_resolver = resolver;
        state.context_identity_resolver = nullptr;
        state.identity_context = nullptr;
        state.identity_owner = nullptr;
    }

    void SyncTrace::SetIdentityResolver(const SyncContextIdentityResolver resolver,
                                        void *context,
                                        const void *owner)
    {
        SyncTraceState &state = State();
        MutexLock lock(&state.mutex);

        if(resolver == nullptr)
        {
            // 所有者令牌不匹配时，旧调度器析构不得清掉新调度器的绑定。
            if(owner != nullptr && state.identity_owner != owner)
                return;

            state.context_identity_resolver = nullptr;
            state.identity_resolver = nullptr;
            state.identity_context = nullptr;
            state.identity_owner = nullptr;
            return;
        }

        state.identity_resolver = nullptr;
        state.context_identity_resolver = resolver;
        state.identity_context = context;
        state.identity_owner = owner;
    }

    // ── 帧作用域 ─────────────────────────────────────────────────────────

    void SyncTrace::BeginFrame(const uint64_t world_id,const uint64_t frame_serial)
    {
        SyncTraceState &state = State();

        if(!state.enabled.load(std::memory_order_relaxed))
        {
            state.frame_active    = false;
            state.frame_recording = false;
            state.writing         = nullptr;
            state.pending_count   = 0;
            return;
        }

        // 上一帧未收口：按未提交处理，避免事件串帧
        if(state.frame_active)
        {
            MarkRecordAborted();
            EndFrame(SyncSubmitStatus::NotSubmitted);
        }

        SyncTraceSlot *slots = Slots();
        const uint32_t slot  = state.next_write_slot % kMaxSyncFrames;

        bool conflict = false;
        {
            MutexLock lock(&state.mutex);
            if(slots[slot].readers.load(std::memory_order_acquire) != 0
             || slots[slot].writing.load(std::memory_order_acquire))
                conflict = true;
            else
                slots[slot].writing.store(true,std::memory_order_release);
        }

        state.frame_active = true;

        if(conflict)
        {
            // 不阻塞帧线程：本帧放弃记录，只累计计数
            state.frame_recording = false;
            state.writing         = nullptr;
            state.pending_count   = 0;
            {
                MutexLock lock(&state.mutex);
                ++state.publish_skipped;
            }
            return;
        }

        SyncTraceFrame *frame = &slots[slot].frame;

        frame->schema_version             = kSyncTraceSchemaVersion;
        frame->capture_id                 = 0;
        frame->world_id                   = world_id;
        frame->frame_serial               = frame_serial;
        frame->device_generation          = state.device_generation;
        frame->submission_id              = 0;
        frame->record_status              = static_cast<uint32_t>(SyncRecordStatus::Recording);
        frame->submit_status              = static_cast<uint32_t>(SyncSubmitStatus::NotSubmitted);
        frame->coverage                   = kSyncCoverageNone;
        frame->dropped_event_count        = 0;
        frame->pnext_unsupported_count    = 0;
        frame->truncated_barrier_count    = 0;
        frame->event_count                = 0;
        frame->use_count                  = 0;
        frame->dropped_use_count          = 0;
        frame->name_count                 = 0;
        frame->boundary_count             = 0;
        frame->published                  = 0;

        state.frame_recording = true;
        state.writing         = frame;
        state.write_slot      = slot;
        state.next_event_id   = 1;
        state.next_use_order  = 0;
        state.origin          = static_cast<uint32_t>(SyncBarrierOrigin::Manual);
        state.pass_index      = 0xFFFFFFFFu;
        state.name_index      = 0xFFFFFFFFu;
        state.submission_id   = 0;
        state.frame_submit_observed = false;

        // 帧开始前观测到的边界（例如 swapchain acquire）补记到本帧头部
        for(uint32_t i=0;i<state.pending_count;++i)
            AppendBoundaryToFrame(frame,state.pending[i]);
        state.pending_count = 0;
    }

    void SyncTrace::EndFrame(const SyncSubmitStatus submit_status)
    {
        SyncTraceState &state = State();

        if(!state.frame_active)
            return;

        if(!state.frame_recording || !state.writing)
        {
            state.frame_active    = false;
            state.frame_recording = false;
            state.writing         = nullptr;
            return;
        }

        SyncTraceSlot  *slots = Slots();
        SyncTraceFrame *frame = state.writing;

        // R3：提交状态以帧内观测到的**真实 submit 边界**为准。
        //  - 观测过边界 ⇒ 保留 OnSubmit 落盘的结果（Submitted / Failed 粘滞），
        //    调用方参数不得覆盖（旧实现用"提交+present"合成 bool 覆盖，
        //    会把「队列成功、present 失败」误记为 Failed、把「队列失败、重建成功」误记为 Submitted）。
        //  - 未观测到边界（关闭队列提交路径、测试注入等）⇒ 采用调用方参数。
        if(!state.frame_submit_observed)
            frame->submit_status = static_cast<uint32_t>(submit_status);

        if(frame->record_status == static_cast<uint32_t>(SyncRecordStatus::Recording))
            frame->record_status = static_cast<uint32_t>(SyncRecordStatus::Recorded);

        if(frame->dropped_event_count
         || frame->dropped_use_count
         || frame->pnext_unsupported_count
         || frame->truncated_barrier_count
         || frame->record_status != static_cast<uint32_t>(SyncRecordStatus::Recorded))
            frame->coverage |= kSyncCoveragePartial;

        {
            MutexLock lock(&state.mutex);
            frame->capture_id = state.next_capture_id++;
            frame->published  = 1;
            state.published_head = state.write_slot;
            ++state.published_count;
            state.total_events += frame->event_count;
            state.total_uses   += frame->use_count;
            ++state.total_frames;
            slots[state.write_slot].writing.store(false,std::memory_order_release);
        }

        state.next_write_slot = (state.write_slot + 1u) % kMaxSyncFrames;
        state.frame_active    = false;
        state.frame_recording = false;
        state.writing         = nullptr;

        // 仅在开启态输出；该通道默认关闭，开启时本就期望有日志量。
        MLogInfoF(Vulkan,"{}",GetSummary().c_str());
    }

    void SyncTrace::MarkRecordAborted()
    {
        SyncTraceState &state = State();

        if(!state.frame_active || !state.frame_recording || !state.writing)
            return;

        state.writing->record_status = static_cast<uint32_t>(SyncRecordStatus::Aborted);
        state.writing->coverage |= kSyncCoveragePartial;
    }

    // ── 记录 ─────────────────────────────────────────────────────────────

    void SyncTrace::RecordDependency(const VkDependencyInfo &dependency)
    {
        SyncTraceState &state = State();

        if(!state.enabled.load(std::memory_order_relaxed))
            return;

        if(!state.frame_active || !state.frame_recording || !state.writing)
            return;

        SyncTraceFrame *frame = state.writing;
        const uint32_t base_flags = dependency.pNext
                                  ? static_cast<uint32_t>(kSyncEventPnextUnsupported)
                                  : static_cast<uint32_t>(kSyncEventNone);
        if(base_flags)
            ++frame->pnext_unsupported_count;

        // memory barriers
        if(dependency.memoryBarrierCount && dependency.pMemoryBarriers)
        {
            const uint32_t count = dependency.memoryBarrierCount > kMaxSyncDepElements
                                 ? kMaxSyncDepElements
                                 : dependency.memoryBarrierCount;
            const uint32_t first_event = frame->event_count;
            const bool truncated = dependency.memoryBarrierCount > count;
            if(truncated)
            {
                frame->truncated_barrier_count += dependency.memoryBarrierCount - count;
                frame->dropped_event_count     += dependency.memoryBarrierCount - count;
            }

            for(uint32_t i=0;i<count;++i)
            {
                const VkMemoryBarrier2 &src = dependency.pMemoryBarriers[i];
                SyncTraceEvent *event = AppendEvent(state);
                if(!event)
                    continue;

                event->resource_kind = static_cast<uint32_t>(SyncResourceKind::Memory);
                event->src_stage     = src.srcStageMask;
                event->dst_stage     = src.dstStageMask;
                event->src_access    = src.srcAccessMask;
                event->dst_access    = src.dstAccessMask;
                event->flags        |= base_flags;
            }

            if(truncated && frame->event_count > first_event)
                frame->events[frame->event_count-1].flags |= kSyncEventTruncated;
        }

        // buffer barriers
        if(dependency.bufferMemoryBarrierCount && dependency.pBufferMemoryBarriers)
        {
            const uint32_t count = dependency.bufferMemoryBarrierCount > kMaxSyncDepElements
                                 ? kMaxSyncDepElements
                                 : dependency.bufferMemoryBarrierCount;
            const uint32_t first_event = frame->event_count;
            const bool truncated = dependency.bufferMemoryBarrierCount > count;
            if(truncated)
            {
                frame->truncated_barrier_count += dependency.bufferMemoryBarrierCount - count;
                frame->dropped_event_count     += dependency.bufferMemoryBarrierCount - count;
            }

            for(uint32_t i=0;i<count;++i)
            {
                const VkBufferMemoryBarrier2 &src = dependency.pBufferMemoryBarriers[i];
                SyncTraceEvent *event = AppendEvent(state);
                if(!event)
                    continue;

                event->resource_kind       = static_cast<uint32_t>(SyncResourceKind::Buffer);
                event->resource_handle     = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src.buffer));
                event->offset              = src.offset;
                event->size                = src.size;
                event->src_stage           = src.srcStageMask;
                event->dst_stage           = src.dstStageMask;
                event->src_access          = src.srcAccessMask;
                event->dst_access          = src.dstAccessMask;
                event->src_queue_family    = src.srcQueueFamilyIndex;
                event->dst_queue_family    = src.dstQueueFamilyIndex;
                event->flags              |= base_flags;
                if(src.size == VK_WHOLE_SIZE)
                    event->flags |= kSyncEventWholeSize;
                ApplyIdentityResolver(event);
            }

            if(truncated && frame->event_count > first_event)
                frame->events[frame->event_count-1].flags |= kSyncEventTruncated;
        }

        // image barriers
        if(dependency.imageMemoryBarrierCount && dependency.pImageMemoryBarriers)
        {
            const uint32_t count = dependency.imageMemoryBarrierCount > kMaxSyncDepElements
                                 ? kMaxSyncDepElements
                                 : dependency.imageMemoryBarrierCount;
            const uint32_t first_event = frame->event_count;
            const bool truncated = dependency.imageMemoryBarrierCount > count;
            if(truncated)
            {
                frame->truncated_barrier_count += dependency.imageMemoryBarrierCount - count;
                frame->dropped_event_count     += dependency.imageMemoryBarrierCount - count;
            }

            for(uint32_t i=0;i<count;++i)
            {
                const VkImageMemoryBarrier2 &src = dependency.pImageMemoryBarriers[i];
                SyncTraceEvent *event = AppendEvent(state);
                if(!event)
                    continue;

                event->resource_kind    = static_cast<uint32_t>(SyncResourceKind::Image);
                event->resource_handle  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src.image));
                event->src_stage        = src.srcStageMask;
                event->dst_stage        = src.dstStageMask;
                event->src_access       = src.srcAccessMask;
                event->dst_access       = src.dstAccessMask;
                event->old_layout       = static_cast<uint32_t>(src.oldLayout);
                event->new_layout       = static_cast<uint32_t>(src.newLayout);
                event->src_queue_family = src.srcQueueFamilyIndex;
                event->dst_queue_family = src.dstQueueFamilyIndex;
                event->aspect_mask      = static_cast<uint32_t>(src.subresourceRange.aspectMask);
                event->base_mip         = src.subresourceRange.baseMipLevel;
                event->level_count      = src.subresourceRange.levelCount;
                event->base_layer       = src.subresourceRange.baseArrayLayer;
                event->layer_count      = src.subresourceRange.layerCount;
                event->flags           |= base_flags;
                ApplyIdentityResolver(event);
            }

            if(truncated && frame->event_count > first_event)
                frame->events[frame->event_count-1].flags |= kSyncEventTruncated;
        }

        MarkObserved(state);
    }

    void SyncTrace::RecordUse(const SyncUseRecord &use)
    {
        SyncTraceState &state = State();

        if(!state.enabled.load(std::memory_order_relaxed))
            return;

        if(!state.frame_active || !state.frame_recording || !state.writing)
            return;

        SyncTraceUse *slot = AppendUse(state);
        if(!slot)
            return;

        slot->use = use;
    }

    // ── 事务边界 ─────────────────────────────────────────────────────────

    void SyncTrace::OnCommandBufferBegin()
    {
        SyncTraceState &state = State();
        if(!state.frame_active || !state.frame_recording || !state.writing)
            return;

        state.writing->record_status = static_cast<uint32_t>(SyncRecordStatus::Recording);
    }

    void SyncTrace::OnCommandBufferEnd(const bool ok)
    {
        SyncTraceState &state = State();
        if(!state.frame_active || !state.frame_recording || !state.writing)
            return;

        SyncTraceFrame *frame = state.writing;

        if(!ok)
        {
            frame->record_status = static_cast<uint32_t>(SyncRecordStatus::Aborted);
            return;
        }

        if(frame->record_status != static_cast<uint32_t>(SyncRecordStatus::Aborted))
            frame->record_status = static_cast<uint32_t>(SyncRecordStatus::Recorded);
    }

    void SyncTrace::OnCommandBufferReset()
    {
        SyncTraceState &state = State();
        if(!state.frame_active || !state.frame_recording || !state.writing)
            return;

        state.writing->record_status = static_cast<uint32_t>(SyncRecordStatus::Aborted);
    }

    void SyncTrace::OnSubmit(const uint64_t submission_id,const bool ok)
    {
        SyncTraceState &state = State();

        SyncTraceBoundary boundary;
        boundary.kind     = static_cast<uint32_t>(SyncBoundaryKind::Submit);
        boundary.success  = ok ? 1u : 0u;
        boundary.sequence = submission_id;

        if(!state.frame_active || !state.frame_recording || !state.writing)
        {
            if(state.pending_count < kMaxPendingBoundaries)
                state.pending[state.pending_count++] = boundary;
            return;
        }

        SyncTraceFrame *frame = state.writing;
        AppendBoundaryToFrame(frame,boundary);
        state.frame_submit_observed = true;

        if(submission_id)
        {
            state.submission_id    = submission_id;
            frame->submission_id   = submission_id;
        }

        if(!ok)
            frame->submit_status = static_cast<uint32_t>(SyncSubmitStatus::Failed);
        else if(frame->submit_status != static_cast<uint32_t>(SyncSubmitStatus::Failed))
            frame->submit_status = static_cast<uint32_t>(SyncSubmitStatus::Submitted);
    }

    void SyncTrace::OnBoundary(const SyncBoundaryKind kind,const bool ok)
    {
        SyncTraceState &state = State();

        SyncTraceBoundary boundary;
        boundary.kind     = static_cast<uint32_t>(kind);
        boundary.success  = ok ? 1u : 0u;
        boundary.sequence = 0;

        if(!state.frame_active || !state.frame_recording || !state.writing)
        {
            if(state.pending_count < kMaxPendingBoundaries)
                state.pending[state.pending_count++] = boundary;
            return;
        }

        AppendBoundaryToFrame(state.writing,boundary);
    }

    // ── 读取 ─────────────────────────────────────────────────────────────

    bool SyncTrace::AcquireFrame(const uint64_t world_id,const uint64_t frame_serial,
                                 SyncTraceReadLease &out)
    {
        out.Release();

        SyncTraceState &state = State();
        SyncTraceSlot  *slots = Slots();

        MutexLock lock(&state.mutex);

        const uint32_t available = state.published_count < kMaxSyncFrames
                                 ? state.published_count
                                 : kMaxSyncFrames;

        for(uint32_t n=0;n<available;++n)
        {
            const uint32_t index = (state.published_head + kMaxSyncFrames - n) % kMaxSyncFrames;
            SyncTraceSlot *slot = &slots[index];

            // R5：writing 检查必须先于任何非原子字段读取。
            // 写方 BeginFrame 拿到槽位后（writing=true）会在锁外清零 published
            // 并重写字段；只有先确认 writing==false，随后读到的头字段才可能是
            // 稳定的（要么从未发布，要么已收口冻结）。租约计数与读字段同在
            // mutex 临界区内：此后写方占槽必然看到 readers!=0 而让位，
            // 读到的帧内容在租约期内不会再被改动。
            if(slot->writing.load(std::memory_order_acquire))
                continue;

            SyncTraceFrame *frame = &slot->frame;
            if(!frame->published)
                continue;
            if(world_id != 0u && frame->world_id != world_id)
                continue;
            if(frame_serial != 0u && frame->frame_serial != frame_serial)
                continue;

            slots[index].readers.fetch_add(1,std::memory_order_acq_rel);
            out.slot  = index;
            out.frame = frame;
            out.held  = true;
            return true;
        }

        return false;
    }

    bool SyncTrace::AcquireCapture(const uint64_t capture_id,SyncTraceReadLease &out)
    {
        out.Release();

        if(capture_id==0u)
            return false;

        SyncTraceState &state = State();
        SyncTraceSlot  *slots = Slots();

        MutexLock lock(&state.mutex);

        // 只有已发布的帧才在 history 里；逐个比 capture_id，命中即租用。
        // R5：与 AcquireFrame 同理，writing 必须最先判定，之后才允许读字段。
        for(uint32_t index=0;index<kMaxSyncFrames;++index)
        {
            SyncTraceSlot *slot = &slots[index];

            if(slot->writing.load(std::memory_order_acquire))
                continue;

            SyncTraceFrame *frame = &slot->frame;
            if(!frame->published || frame->capture_id!=capture_id)
                continue;

            slots[index].readers.fetch_add(1,std::memory_order_acq_rel);
            out.slot  = index;
            out.frame = frame;
            out.held  = true;
            return true;
        }

        return false;
    }

    uint32_t SyncTrace::PublishedFrameCount()    {
        SyncTraceState &state = State();
        MutexLock lock(&state.mutex);
        return state.published_count < kMaxSyncFrames
             ? state.published_count
             : kMaxSyncFrames;
    }

    uint64_t SyncTrace::LatestCaptureId()
    {
        SyncTraceState &state = State();
        MutexLock lock(&state.mutex);
        return state.next_capture_id > 1 ? state.next_capture_id - 1 : 0;
    }

    AnsiString SyncTrace::GetSummary()
    {
        SyncTraceState &state = State();

        uint64_t skipped = 0;
        uint64_t events  = 0;
        uint64_t uses    = 0;
        uint64_t frames  = 0;
        {
            MutexLock lock(&state.mutex);
            skipped = state.publish_skipped;
            events  = state.total_events;
            uses    = state.total_uses;
            frames  = state.total_frames;
        }

        AnsiString text = "[SYNC-TRACE] enabled=";
        text += AnsiString(state.enabled.load(std::memory_order_relaxed) ? "1" : "0");
        text += AnsiString(" frames=");
        text += AnsiString::numberOf(static_cast<uint64_t>(frames));
        text += AnsiString(" events=");
        text += AnsiString::numberOf(static_cast<uint64_t>(events));
        text += AnsiString(" uses=");
        text += AnsiString::numberOf(static_cast<uint64_t>(uses));
        text += AnsiString(" publish_skipped=");
        text += AnsiString::numberOf(static_cast<uint64_t>(skipped));
        text += AnsiString(" latest_capture=");
        text += AnsiString::numberOf(static_cast<uint64_t>(LatestCaptureId()));
        return text;
    }
}//namespace hgl::render::vulkan
