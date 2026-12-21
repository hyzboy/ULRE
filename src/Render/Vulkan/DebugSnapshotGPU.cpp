#include<hgl/render/vulkan/DebugSnapshotGPU.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstdio>
#include<cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    namespace
    {
        using DSQ=DebugSnapshotQueue;

        /// 成员上限×在途请求上限：任何合法请求组合都不会超出
        constexpr uint32_t kMaxEntries=DSQ::kMaxMembers*DSQ::kMaxInFlight;
        constexpr uint32_t kMaxPassOccurrences=64;
        /// 嵌套作用域上限：主帧 → CSM RenderTo → 更深离屏递归；远超实际父子深度
        constexpr uint32_t kMaxScopeDepth=8;

        struct ActiveRequest
        {
            DSQ::ActiveRequest summary;
            DSQ::PointSelection points[DSQ::kMaxPoints];
            /// 本帧已为该请求创建的 staging 字节（额外预算护栏）
            uint64_t staging_bytes=0;
        };

        struct PassOccurrence
        {
            char pass[64]{};
            uint32_t executions=0;
            /// before 边界已分配但尚未被同次执行的 after 复用：保证一次执行只递增一次序号。
            bool before_pending=false;
            uint32_t before_occurrence=0;
        };

        struct PendingEntry
        {
            uint64_t request_id=0;
            uint32_t member_index=0;
            uint64_t frame_token=0;
            CommandBuffer *cmd=nullptr;
            hgl::render::vulkan::BufferAutoDelete<Buffer> staging;
            uint64_t staging_bytes=0;
            Queue *queue=nullptr;
            SubmissionTracker *tracker=nullptr;
            /// 提交凭据（有效=完成证明只查 tracker，可跨 wrapper 注销；无效=回退旧组装路径）
            GpuSubmissionToken submit_token;
            uint64_t submit_serial=0;
            uint32_t fence_index=0;
            bool submitted=false;
            /// 请求已终态/过期：完成证明后直接退役，不再调用状态机
            bool orphaned=false;
            /// Shutdown 中 vkQueueWaitIdle 成功（队列空闲=完成证明）
            bool queue_waited=false;
        };

        /// 被挂起的外层作用域（内层 BeginFrame 压栈，内层 EndFrame 弹栈恢复）
        struct FrameScope
        {
            uint64_t token=0;
            CommandBuffer *cmd=nullptr;
        };

        struct ExecutorState
        {
            uint64_t next_frame_token=1;
            uint64_t active_frame_token=0;
            CommandBuffer *active_cmd=nullptr;
            /// 外层帧上下文：PrepareFrame 建立，最外层 EndFrame/AbortFrame 清除。
            /// 嵌套作用域共享 requests/occurrences，不重复起帧。
            uint64_t outer_world_id=0;
            uint64_t outer_epoch=0;
            bool outer_prepared=false;
            /// true=外层经 PrepareFrame 建立（runner 路径，EndOuterFrame 收口）；
            /// false=外层经独立 BeginFrame 建立（CPU/GPU 测试路径，EndFrame 收口）。
            bool outer_via_prepare=false;
            FrameScope scope_stack[kMaxScopeDepth];
            uint32_t scope_depth=0;
            ActiveRequest requests[DSQ::kMaxInFlight];
            uint32_t request_count=0;
            PassOccurrence occurrences[kMaxPassOccurrences];
            uint32_t occurrence_count=0;
            PendingEntry entries[kMaxEntries];
            uint32_t entry_count=0;
            hgl::UnorderedMap<Queue *,uint64_t> queue_tokens;
            uint64_t next_queue_token=1;
            DebugSnapshotGPU::Stats stats;
        };

        ExecutorState &State()
        {
            static ExecutorState state;
            return state;
        }

        /// swap-remove 退役：staging 由 AutoDelete RAII 释放，绝不手动 delete
        void RemoveEntry(ExecutorState &state,uint32_t index)
        {
            PendingEntry &e=state.entries[index];
            e.staging=nullptr;
            const uint32_t last=state.entry_count-1;
            if(index!=last)
            {
                PendingEntry &src=state.entries[last];
                e.request_id=src.request_id;
                e.member_index=src.member_index;
                e.frame_token=src.frame_token;
                e.cmd=src.cmd;
                e.staging_bytes=src.staging_bytes;
                e.queue=src.queue;
                e.tracker=src.tracker;
                e.submit_token=src.submit_token;
                e.submit_serial=src.submit_serial;
                e.fence_index=src.fence_index;
                e.submitted=src.submitted;
                e.orphaned=src.orphaned;
                e.queue_waited=src.queue_waited;
                e.staging=src.staging.Finish();
            }
            --state.entry_count;
        }

        void FailEntry(ExecutorState &state,uint32_t index,const char *error)
        {
            PendingEntry &e=state.entries[index];
            if(!e.orphaned)
                DSQ::FailMember(e.request_id,e.member_index,error);
            ++state.stats.members_failed;
            RemoveEntry(state,index);
        }

        /// 完成证明已成立：回读→发布→退役。孤儿/已终态成员不发布直接退役（非错误）。
        void PublishAndRetire(ExecutorState &state,uint32_t index)
        {
            PendingEntry &e=state.entries[index];
            bool published=false;
            bool file_published=false;
            bool retired=false;
            if(!e.orphaned && DSQ::CompleteMember(e.request_id,e.member_index))
            {
                GPUBuffer *gpu=e.staging->GetGPUBuffer();
                void *mapped=gpu?gpu->Map(0,e.staging_bytes):nullptr;
                if(mapped)
                {
                    DeviceMemory *memory=e.staging->GetMemory();
                    if(memory && memory->InvalidateMapped())
                    {
                        published=DSQ::PublishMember(e.request_id,e.member_index,mapped,e.staging_bytes,
                                                     &file_published);
                        if(!published)
                            DSQ::FailMember(e.request_id,e.member_index,"readback_failed");
                    }
                    else
                        DSQ::FailMember(e.request_id,e.member_index,"readback_failed");
                    gpu->Unmap();
                }
                else
                    DSQ::FailMember(e.request_id,e.member_index,"readback_failed");
            }
            else
                retired=true;   // 请求取消/终态：GPU 工作已完成，不发布退役
            if(published)
            {
                // 在途取消：PublishMember 妥善处置但未写文件 ⇒ 计入退休而非发布
                if(file_published)
                    ++state.stats.members_published;
                else
                    ++state.stats.members_retired;
            }
            else if(retired)
                ++state.stats.members_retired;
            else
                ++state.stats.members_failed;
            RemoveEntry(state,index);
        }

        uint64_t QueueToken(ExecutorState &state,Queue *queue)
        {
            if(uint64_t *found=state.queue_tokens.GetValuePointer(queue))
                return *found;
            const uint64_t token=state.next_queue_token++;
            state.queue_tokens.Add(queue,token);
            return token;
        }

        /// 查找/新建本帧该 pass 的 occurrence 槽位；表满返回 nullptr。
        PassOccurrence *FindOccurrenceSlot(ExecutorState &state,const char *pass)
        {
            for(uint32_t i=0;i<state.occurrence_count;++i)
                if(::strncmp(state.occurrences[i].pass,pass,sizeof(state.occurrences[i].pass))==0)
                    return &state.occurrences[i];
            if(state.occurrence_count>=kMaxPassOccurrences)
                return nullptr;
            PassOccurrence &occ=state.occurrences[state.occurrence_count++];
            ::snprintf(occ.pass,sizeof(occ.pass),"%s",pass);
            // 表槽位跨帧复用：executions/挂起标记必须显式清零，否则第二帧起序号漂移
            occ.executions=0;
            occ.before_pending=false;
            occ.before_occurrence=0;
            return &occ;
        }

        /// 本帧内该 pass 的执行序号（0 起）；表满返回 UINT32_MAX。
        /// before 分配新序号并挂起；after 优先复用同次执行挂起的 before 序号，
        /// 无挂起（仅 after 被请求/录制）时自行分配。一次执行只递增一次 executions。
        uint32_t AcquireOccurrence(ExecutorState &state,const char *pass,DSQ::Boundary boundary)
        {
            PassOccurrence *slot=FindOccurrenceSlot(state,pass);
            if(!slot)
                return UINT32_MAX;
            if(boundary==DSQ::Boundary::Before)
            {
                const uint32_t occ=slot->executions++;
                slot->before_pending=true;
                slot->before_occurrence=occ;
                return occ;
            }
            if(slot->before_pending)
            {
                slot->before_pending=false;
                return slot->before_occurrence;
            }
            return slot->executions++;
        }

        void RecordMemberCopy(ExecutorState &state,ActiveRequest &ar,
                              uint32_t point_index,uint32_t occurrence,
                              uint32_t buffer_index,uint32_t chunk_index,
                              const DSQ::MemberRuntime &runtime,
                              uint64_t resource_id,uint64_t generation,
                              uint64_t offset,uint64_t size)
        {
            const int member=DSQ::OpenMember(ar.summary.request_id,ar.summary.frame_index,
                                             point_index,occurrence,buffer_index,chunk_index,runtime);
            if(member<0)
                return;     // 过滤不匹配/去重/取消/预算：状态机已处理，不产生任何 GPU 工作
            const uint32_t member_index=static_cast<uint32_t>(member);

            const uint64_t chunk_offset=static_cast<uint64_t>(chunk_index)*DSQ::kMaxChunkBytes;
            const uint64_t remaining=size-chunk_offset;
            const uint64_t chunk_bytes=remaining<DSQ::kMaxChunkBytes?remaining:DSQ::kMaxChunkBytes;
            const uint64_t src_offset=offset+chunk_offset;

            // 边界复核：冻结身份 vs 当前注册表。各调用独立持锁，绝不嵌套（锁序 DCQ→DSQ）。
            CaptureBufferInfo info;
            const char *fail_error=nullptr;
            if(!DebugCaptureQueue::GetBufferInfo(resource_id,info) || !info.registered)
                fail_error="unknown_resource";
            else if(info.generation!=generation)
                fail_error="resource_generation_changed";
            else if(!info.has_buffer || info.unavailable_reason)
                fail_error="buffer_unavailable";
            else if(!info.transfer_src)
                fail_error="transfer_src_missing";
            else if(src_offset+chunk_bytes>info.size)
                fail_error="range_invalid";

            Buffer *source=nullptr;
            if(!fail_error)
            {
                source=DebugCaptureQueue::AcquireSnapshotSource(resource_id,generation);
                if(!source)
                    fail_error="resource_generation_changed";
            }
            if(fail_error)
            {
                DSQ::FailMember(ar.summary.request_id,member_index,fail_error);
                ++state.stats.members_failed;
                return;
            }

            // 先转移为 Recorded（取消/过期在此拒绝），再产生任何 GPU 工作
            if(!DSQ::RecordMember(ar.summary.request_id,member_index))
                return;

            if(state.entry_count>=kMaxEntries || ar.staging_bytes+chunk_bytes>DSQ::kMaxRequestBytes)
            {
                DSQ::FailMember(ar.summary.request_id,member_index,"budget_exceeded");
                ++state.stats.members_failed;
                return;
            }

            Device *device=Device::FromDevice(source->GetVkDevice());
            Buffer *staging=device?device->CreateBuffer(
                ObjectNameBuilder(AnsiString("BufferSnapshot:Staging")),
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,chunk_bytes,chunk_bytes,nullptr,
                BufferAllocPolicy::Readback,SharingMode::Exclusive):nullptr;
            if(!staging)
            {
                DSQ::FailMember(ar.summary.request_id,member_index,"readback_failed");
                ++state.stats.members_failed;
                return;
            }
            ar.staging_bytes+=chunk_bytes;
            ++state.stats.staging_created;

            // Capture 来源的 barrier+copy 录进同一命令缓冲；随后恢复原来源
            const SyncBarrierOrigin prev_origin=SyncTrace::GetOrigin();
            SyncTrace::SetOrigin(SyncBarrierOrigin::Capture);

            VkBufferMemoryBarrier2 pre{};
            pre.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            pre.srcStageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            pre.srcAccessMask=VK_ACCESS_2_MEMORY_WRITE_BIT;
            pre.dstStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            pre.dstAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT;
            pre.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            pre.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            pre.buffer=source->GetBuffer();
            pre.offset=src_offset;
            pre.size=chunk_bytes;
            VkDependencyInfo pre_dep{};
            pre_dep.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            pre_dep.bufferMemoryBarrierCount=1;
            pre_dep.pBufferMemoryBarriers=&pre;
            state.active_cmd->PipelineBarrier2(&pre_dep);

            VkBufferCopy region{};
            region.srcOffset=src_offset;
            region.dstOffset=0;
            region.size=chunk_bytes;
            vkCmdCopyBuffer(*state.active_cmd,source->GetBuffer(),staging->GetBuffer(),1,&region);

            VkBufferMemoryBarrier2 post{};
            post.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            post.srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            post.srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT;
            post.dstStageMask=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            post.dstAccessMask=VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT;
            post.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            post.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            post.buffer=source->GetBuffer();
            post.offset=src_offset;
            post.size=chunk_bytes;
            VkDependencyInfo post_dep{};
            post_dep.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            post_dep.bufferMemoryBarrierCount=1;
            post_dep.pBufferMemoryBarriers=&post;
            state.active_cmd->PipelineBarrier2(&post_dep);

            SyncTrace::SetOrigin(prev_origin);
            ++state.stats.copies_recorded;

            PendingEntry &e=state.entries[state.entry_count++];
            e.request_id=ar.summary.request_id;
            e.member_index=member_index;
            e.frame_token=state.active_frame_token;
            e.cmd=state.active_cmd;
            e.staging=staging;
            e.staging_bytes=chunk_bytes;
            e.queue=nullptr;
            e.tracker=nullptr;
            e.submit_token.Reset();
            e.submit_serial=0;
            e.fence_index=0;
            e.submitted=false;
            e.orphaned=false;
        }

        /// 中止活动帧：未提交成员显式失败 + AbortFrame 关闭帧作用域
        void AbortActiveFrame(ExecutorState &state,const char *error)
        {
            for(uint32_t i=0;i<state.entry_count;)
            {
                if(!state.entries[i].submitted)
                    FailEntry(state,i,error);
                else
                    ++i;
            }
            for(uint32_t r=0;r<state.request_count;++r)
                DSQ::AbortFrame(state.requests[r].summary.request_id,
                                state.requests[r].summary.frame_index,error);
            state.active_frame_token=0;
            state.active_cmd=nullptr;
            state.request_count=0;
            state.occurrence_count=0;
            state.outer_prepared=false;
            state.outer_via_prepare=false;
            state.outer_world_id=0;
            state.outer_epoch=0;
            state.scope_depth=0;
        }

        /// 收集活跃请求并按冻结身份起帧（PrepareFrame 与独立 BeginFrame 共用）。
        /// 返回起帧请求数；0=无匹配世界的活跃请求。
        uint32_t CollectAndArm(ExecutorState &state,uint64_t world_id,
                               const DSQ::FrameIdentity &identity)
        {
            DSQ::ActiveRequest collected[DSQ::kMaxInFlight];
            const uint32_t n=DSQ::CollectActiveRequests(collected,DSQ::kMaxInFlight);
            if(!n)
                return 0;
            uint32_t armed=0;
            for(uint32_t i=0;i<n;++i)
            {
                if(collected[i].world_id!=world_id)
                    continue;
                if(!DSQ::ArmFrame(collected[i].request_id,collected[i].frame_index,identity))
                    continue;
                ActiveRequest &ar=state.requests[armed];
                ar.summary=collected[i];
                ar.staging_bytes=0;
                for(uint32_t p=0;p<collected[i].point_count && p<DSQ::kMaxPoints;++p)
                    DSQ::GetPointSelection(collected[i].request_id,p,ar.points[p]);
                ++armed;
            }
            if(armed)
                DSQ::RegisterWorld(world_id);
            return armed;
        }
    }//anonymous namespace

    void DebugSnapshotGPU::PrepareFrame(uint64_t world_id,uint64_t capture_epoch_id,
                                        uint64_t world_frame_serial,uint32_t frame_slot)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return;
        ExecutorState &state=State();
        Poll();
        if(!world_id || !capture_epoch_id || state.outer_prepared)
            return;
        // 上一外层帧未收口（放弃/跨世界）：显式中止，绝不静默丢弃
        if(state.active_frame_token || state.request_count)
            AbortActiveFrame(state,"record_aborted");

        // 世界必须在请求接收前就已知：request_buffer_snapshots 以 WorldRegistered 为准入条件，
        // 而 CollectAndArm 仅在已接纳请求被武装后才注册世界——若只在那里注册会形成循环依赖，
        // 真实引擎中任何请求都会因 unknown_world 被拒。故只要外层主帧有效准备即注册（幂等）。
        DSQ::RegisterWorld(world_id);

        DSQ::FrameIdentity identity{};
        identity.capture_epoch_id=capture_epoch_id;
        // 最外层入口 serial/slot 可能尚未确定（frame_serial 在 PrepareRenderPassSetup 内
        // 自增、swapchain slot 在 acquire 后才知）：以当前值占位。首个命令缓冲作用域
        // BeginFrame 开启时即以真实 serial/slot 校正（早于任何成员 OpenMember），
        // 占位身份绝不会对外发布。
        identity.world_frame_serial=world_frame_serial?world_frame_serial:1;
        identity.frame_slot=frame_slot;
        const uint32_t armed=CollectAndArm(state,world_id,identity);
        if(!armed)
            return;     // 无请求：不起帧、零 GPU 工作
        state.request_count=armed;
        state.occurrence_count=0;
        state.outer_world_id=world_id;
        state.outer_epoch=capture_epoch_id;
        state.outer_prepared=true;
        state.outer_via_prepare=true;
    }

    void DebugSnapshotGPU::AbortFrame(uint64_t world_id,uint64_t capture_epoch_id)
    {
        ExecutorState &state=State();
        if(!state.outer_prepared || state.outer_world_id!=world_id || state.outer_epoch!=capture_epoch_id)
            return;
        AbortActiveFrame(state,"record_aborted");
    }

    uint64_t DebugSnapshotGPU::BeginFrame(uint64_t world_id,uint64_t capture_epoch_id,
                                          uint64_t world_frame_serial,uint32_t frame_slot,
                                          CommandBuffer *cmd)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return 0;
        ExecutorState &state=State();
        Poll();
        if(!cmd || !capture_epoch_id)
            return 0;

        // 嵌套/派生作用域：外层已 PrepareFrame 且 world+epoch 匹配 ⇒ 继承已起帧请求与
        // occurrence 表，绝不重复起帧或清 occurrence。当前已有活动作用域则压栈挂起。
        if(state.outer_prepared && state.outer_world_id==world_id && state.outer_epoch==capture_epoch_id)
        {
            if(state.active_frame_token)
            {
                if(state.scope_depth>=kMaxScopeDepth)
                {
                    MLogWarningF(Vulkan,"[SnapshotGPU] scope stack full, skip nested frame");
                    return 0;
                }
                state.scope_stack[state.scope_depth].token=state.active_frame_token;
                state.scope_stack[state.scope_depth].cmd=state.active_cmd;
                ++state.scope_depth;
            }
            // 每个作用域以自身真实 serial/slot 校正帧关联身份（FillMemberIdentity 在
            // OpenMember 时快照身份）：PrepareFrame 的占位 serial 在首个作用域开启时即被
            // 校正，任何成员都不会捕获占位身份；同 epoch 下嵌套各帧保留各自的 serial。
            if(world_frame_serial)
            {
                DSQ::FrameIdentity identity{};
                identity.capture_epoch_id=capture_epoch_id;
                identity.world_frame_serial=world_frame_serial;
                identity.frame_slot=frame_slot;
                for(uint32_t r=0;r<state.request_count;++r)
                    DSQ::UpdateFrameIdentity(state.requests[r].summary.request_id,
                                             state.requests[r].summary.frame_index,identity);
            }
            state.active_cmd=cmd;
            state.active_frame_token=state.next_frame_token++;
            return state.active_frame_token;
        }

        // 独立帧（无外层准备，或跨 world/epoch 接管）：缺帧关联不起帧；旧帧显式中止。
        if(!world_frame_serial)
            return 0;
        if(state.active_frame_token || state.outer_prepared)
            AbortActiveFrame(state,"record_aborted");

        DSQ::FrameIdentity identity{};
        identity.capture_epoch_id=capture_epoch_id;
        identity.world_frame_serial=world_frame_serial;
        identity.frame_slot=frame_slot;
        const uint32_t armed=CollectAndArm(state,world_id,identity);
        if(!armed)
            return 0;     // 无请求：不起帧、零 GPU 工作
        state.request_count=armed;
        state.occurrence_count=0;
        state.outer_world_id=world_id;
        state.outer_epoch=capture_epoch_id;
        state.outer_prepared=true;
        state.outer_via_prepare=false;
        state.active_cmd=cmd;
        state.active_frame_token=state.next_frame_token++;
        return state.active_frame_token;
    }

    void DebugSnapshotGPU::EndOuterFrame()
    {
        ExecutorState &state=State();
        if(!state.outer_prepared)
            return;
        // 外层收口：任何仍未提交证据的成员显式失败（本帧不会再提交）
        for(uint32_t i=0;i<state.entry_count;)
        {
            if(!state.entries[i].submitted)
                FailEntry(state,i,"submission_failed");
            else
                ++i;
        }
        for(uint32_t r=0;r<state.request_count;++r)
            DSQ::CloseFrame(state.requests[r].summary.request_id,state.requests[r].summary.frame_index);
        state.active_frame_token=0;
        state.active_cmd=nullptr;
        state.request_count=0;
        state.occurrence_count=0;
        state.outer_prepared=false;
        state.outer_via_prepare=false;
        state.outer_world_id=0;
        state.outer_epoch=0;
        state.scope_depth=0;
        Poll();
    }

    // 通用 Pass 边界记录：按 boundary+pass 名匹配冻结选择，共享 occurrence，逐缓冲逐块录制。
    // pass_type/pass_source 由能力表在 OpenMember 时派生，此处只填边界运行时身份。
    static void RecordPassBoundary(ExecutorState &state,CommandBuffer *cmd,const char *pass_name,
                                   uint32_t pass_ordinal,DSQ::Boundary boundary,const char *boundary_detail)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return;
        if(!state.active_frame_token || !cmd || cmd!=state.active_cmd || !pass_name || !pass_name[0])
            return;
        if(!state.request_count)
            return;

        const uint32_t occurrence=AcquireOccurrence(state,pass_name,boundary);
        if(occurrence==UINT32_MAX)
        {
            MLogWarningF(Vulkan,"[SnapshotGPU] pass occurrence table full, skip '{}'",pass_name);
            return;
        }

        DSQ::MemberRuntime runtime{};
        runtime.pass_ordinal=pass_ordinal;
        ::snprintf(runtime.boundary_detail,sizeof(runtime.boundary_detail),"%s",
                   boundary_detail?boundary_detail:"");
        runtime.render_target_id=0;
        runtime.cascade=DSQ::kNoFilter;
        runtime.camera_row=DSQ::kNoFilter;

        for(uint32_t r=0;r<state.request_count;++r)
        {
            ActiveRequest &ar=state.requests[r];
            for(uint32_t p=0;p<ar.summary.point_count;++p)
            {
                const DSQ::PointSelection &point=ar.points[p];
                if(point.boundary!=boundary)
                    continue;
                if(::strncmp(point.pass,pass_name,sizeof(point.pass))!=0)
                    continue;
                for(uint32_t b=0;b<ar.summary.buffer_count;++b)
                {
                    uint64_t resource_id=0,generation=0,offset=0,size=0;
                    uint32_t chunk_count=0;
                    if(!DSQ::GetFrozenBuffer(ar.summary.request_id,b,resource_id,generation,offset,size,chunk_count))
                        continue;
                    for(uint32_t c=0;c<chunk_count;++c)
                        RecordMemberCopy(state,ar,p,occurrence,b,c,runtime,
                                         resource_id,generation,offset,size);
                }
            }
        }
    }

    void DebugSnapshotGPU::RecordComputeBefore(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal)
    {
        RecordPassBoundary(State(),cmd,pass_name,pass_ordinal,
                           DSQ::Boundary::Before,"scheduler.compute.before_record");
    }

    void DebugSnapshotGPU::RecordComputeAfter(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal)
    {
        RecordPassBoundary(State(),cmd,pass_name,pass_ordinal,
                           DSQ::Boundary::After,"scheduler.compute.after_record");
    }

    void DebugSnapshotGPU::RecordGraphicsBefore(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal)
    {
        RecordPassBoundary(State(),cmd,pass_name,pass_ordinal,
                           DSQ::Boundary::Before,"scheduler.graphics.before_rendering");
    }

    void DebugSnapshotGPU::RecordGraphicsAfter(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal)
    {
        RecordPassBoundary(State(),cmd,pass_name,pass_ordinal,
                           DSQ::Boundary::After,"scheduler.graphics.after_rendering");
    }

    void DebugSnapshotGPU::RecordIndependentBefore(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal)
    {
        RecordPassBoundary(State(),cmd,pass_name,pass_ordinal,
                           DSQ::Boundary::Before,"independent.compute.before_dispatch");
    }

    void DebugSnapshotGPU::RecordIndependentAfter(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal)
    {
        RecordPassBoundary(State(),cmd,pass_name,pass_ordinal,
                           DSQ::Boundary::After,"independent.compute.after_dispatch");
    }

    void DebugSnapshotGPU::OnSubmit(CommandBuffer *cmd,Queue *queue,bool success,
                                   const GpuSubmissionToken *token)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return;
        ExecutorState &state=State();
        if(!cmd)
            return;
        for(uint32_t i=0;i<state.entry_count;)
        {
            PendingEntry &e=state.entries[i];
            if(e.cmd!=cmd || e.submitted)
            {
                ++i;
                continue;
            }
            if(!success || !queue)
            {
                // 提交失败：命令从未执行，staging 可立即释放
                FailEntry(state,i,(queue && queue->IsDeviceLost())?"device_lost":"submission_failed");
                continue;
            }
            if(token && token->IsValid()
               && token->queue_instance==queue->GetInstanceId()
               && token->device_generation==queue->GetDeviceGeneration())
            {
                // 凭据路径：证明只依赖 tracker（其生命周期晚于 wrapper），故队列注销后
                // 在途成员仍可判定完成，不存在悬垂指针解引用。
                e.tracker=queue->GetSubmissionTracker();
                e.submit_token=*token;
                e.submit_serial=token->submit_serial;
                e.fence_index=token->fence_index;
            }
            else if(token && token->IsValid())
            {
                // 交回了凭据却不属于本队列：契约违反，绝不猜测证据归属。
                FailEntry(state,i,"submission_evidence_mismatch");
                continue;
            }
            else
            {
                // 无凭据的旧入口（尚未交回 token）：沿用提交后的队列计数组装 + wrapper 指针判定。
                // R1 记为「未完全覆盖」：此路径仍可能在 wrapper 注销后失去证明能力。
                e.tracker=nullptr;
                e.submit_token.Reset();
                e.submit_serial=queue->GetSubmitCount();
                e.fence_index=queue->GetLastSubmittedFenceIndex();
            }
            e.queue=queue;
            e.submitted=true;
            DSQ::SubmitEvidence evidence{};
            evidence.cmd_token=e.frame_token;
            evidence.queue_token=QueueToken(state,queue);
            evidence.submission_serial=e.submit_serial;
            evidence.completion_serial=e.fence_index;
            if(!DSQ::SubmitMember(e.request_id,e.member_index,evidence))
                e.orphaned=true;    // 请求已终态/过期：完成证明后直接退役，不发布
            ++i;
        }
    }

    void DebugSnapshotGPU::EndFrame(uint64_t frame_token)
    {
        ExecutorState &state=State();
        if(!frame_token || frame_token!=state.active_frame_token)
            return;
        // 本作用域已结束仍无提交证据的成员：不会再提交，显式失败（不影响外层/兄弟作用域）
        for(uint32_t i=0;i<state.entry_count;)
        {
            PendingEntry &e=state.entries[i];
            if(!e.submitted && e.frame_token==frame_token)
                FailEntry(state,i,"submission_failed");
            else
                ++i;
        }
        if(state.scope_depth>0)
        {
            // 内层作用域结束：恢复外层活动作用域，保留请求与 occurrence，不 CloseFrame
            --state.scope_depth;
            state.active_frame_token=state.scope_stack[state.scope_depth].token;
            state.active_cmd=state.scope_stack[state.scope_depth].cmd;
            Poll();
            return;
        }
        state.active_frame_token=0;
        state.active_cmd=nullptr;
        if(!state.outer_via_prepare)
        {
            // 独立帧（测试/无 PrepareFrame 路径）：本帧即外层，关闭请求帧作用域
            for(uint32_t r=0;r<state.request_count;++r)
                DSQ::CloseFrame(state.requests[r].summary.request_id,state.requests[r].summary.frame_index);
            state.request_count=0;
            state.occurrence_count=0;
            state.outer_prepared=false;
            state.outer_world_id=0;
            state.outer_epoch=0;
        }
        // runner 路径：外层帧上下文保留，由最外层 EndOuterFrame 统一收口
        Poll();
    }

    void DebugSnapshotGPU::OnRecordAborted(uint64_t frame_token)
    {
        ExecutorState &state=State();
        if(!frame_token || frame_token!=state.active_frame_token)
            return;
        if(state.outer_via_prepare && state.scope_depth>0)
        {
            // 内层作用域录制中止：失败本作用域未提交成员并弹出，外层帧继续
            for(uint32_t i=0;i<state.entry_count;)
            {
                PendingEntry &e=state.entries[i];
                if(!e.submitted && e.frame_token==frame_token)
                    FailEntry(state,i,"record_aborted");
                else
                    ++i;
            }
            --state.scope_depth;
            state.active_frame_token=state.scope_stack[state.scope_depth].token;
            state.active_cmd=state.scope_stack[state.scope_depth].cmd;
            return;
        }
        if(state.outer_via_prepare)
        {
            // runner 外层作用域中止：失败本作用域未提交成员、清活动作用域；
            // 外层帧上下文由 runner 的 AbortFrame 收口（AbortFrame 会失败其余成员）
            for(uint32_t i=0;i<state.entry_count;)
            {
                PendingEntry &e=state.entries[i];
                if(!e.submitted && e.frame_token==frame_token)
                    FailEntry(state,i,"record_aborted");
                else
                    ++i;
            }
            state.active_frame_token=0;
            state.active_cmd=nullptr;
            return;
        }
        AbortActiveFrame(state,"record_aborted");
    }

    void DebugSnapshotGPU::Poll()
    {
        ExecutorState &state=State();
        for(uint32_t i=0;i<state.entry_count;)
        {
            PendingEntry &e=state.entries[i];
            if(!e.submitted)
            {
                ++i;
                continue;
            }
            if(e.submit_token.IsValid())
            {
                // 凭据路径：证明只来自 tracker（生命周期晚于 wrapper），因此队列 wrapper
                // 注销/析构后仍能判定，绝不解引用可能悬垂的指针。
                const SubmissionQueryResult verdict=
                    (e.tracker?e.tracker->QueryToken(e.submit_token):SubmissionQueryResult::Error);
                if(verdict==SubmissionQueryResult::DeviceLost)
                {
                    // device lost ⇒ 在途工作全部作废、GPU 空闲，可安全退役
                    FailEntry(state,i,"device_lost");
                    continue;
                }
                if(verdict!=SubmissionQueryResult::Complete)
                {
                    ++i;
                    continue;
                }
                PublishAndRetire(state,i);
                continue;
            }
            if(!e.queue)
            {
                ++i;
                continue;
            }
            if(e.queue->IsDeviceLost())
            {
                // device lost ⇒ 在途工作全部作废、GPU 空闲，可安全退役
                FailEntry(state,i,"device_lost");
                continue;
            }
            if(!e.queue->IsSubmissionComplete(e.submit_serial,e.fence_index))
            {
                ++i;
                continue;
            }

            // 完成证明成立：回读→发布→退役。任何失败都显式报成员错误。
            PublishAndRetire(state,i);
        }
    }

    void DebugSnapshotGPU::Shutdown()
    {
        ExecutorState &state=State();
        if(state.active_frame_token || state.outer_prepared)
            AbortActiveFrame(state,"record_aborted");
        // 退出路径允许阻塞：逐队列排空。vkQueueWaitIdle 成功本身即完成证明。
        for(uint32_t i=0;i<state.entry_count;++i)
        {
            PendingEntry &e=state.entries[i];
            if(e.submitted && e.queue && !e.queue_waited)
                e.queue_waited=e.queue->WaitQueue();
        }
        Poll();
        for(uint32_t i=0;i<state.entry_count;)
        {
            PendingEntry &e=state.entries[i];
            if(!e.submitted)
                FailEntry(state,i,"record_aborted");
            else if(e.queue && e.queue->IsDeviceLost())
                FailEntry(state,i,"device_lost");
            else if(e.queue_waited)
                PublishAndRetire(state,i);   // 队列空闲证明覆盖无栅栏环的队列
            else
            {
                // vkQueueWaitIdle 按规范只返回 SUCCESS/DEVICE_LOST，此分支理论不可达。
                // BufferOwner 析构无条件 vkDestroyBuffer——持 staging 跨过设备销毁是 UB，
                // 故显式失败并有意泄漏（Discard），由进程退出/驱动回收。
                MLogErrorF(Vulkan,"[SnapshotGPU] shutdown: member {} of request {} unproven, staging leaked intentionally",
                          e.member_index,static_cast<unsigned long long>(e.request_id));
                (void)e.staging.Finish();
                FailEntry(state,i,"shutdown_unproven");
            }
        }
    }

    void DebugSnapshotGPU::GetStats(Stats &out)
    {
        out=State().stats;
    }

    void DebugSnapshotGPU::Reset()
    {
        Shutdown();     // 先排空：绝不无证明释放 staging
        ExecutorState &state=State();
        state.entry_count=0;
        state.active_frame_token=0;
        state.active_cmd=nullptr;
        state.request_count=0;
        state.occurrence_count=0;
        state.outer_prepared=false;
        state.outer_via_prepare=false;
        state.outer_world_id=0;
        state.outer_epoch=0;
        state.scope_depth=0;
        state.queue_tokens.Clear();
        state.next_queue_token=1;
        state.next_frame_token=1;
        state.stats=Stats{};
    }
}//namespace hgl::render::vulkan