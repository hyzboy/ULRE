#include<hgl/ecs/support/render/FramePassScheduler.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/ecs/core/render/FixedSyncEdgeLedger.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/debug/DebugChannel.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<hgl/render/vulkan/DebugSnapshotGPU.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#endif
#if ULRE_ENABLE_PROFILING
#include<hgl/render/vulkan/VKQueryProfiler.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#endif
#include<cstdio>



namespace hgl::ecs
{
    namespace
    {
        bool HasWriteAccess(VkAccessFlags2 access)
        {
            const VkAccessFlags2 write_access =
                VK_ACCESS_2_SHADER_WRITE_BIT
                | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                | VK_ACCESS_2_TRANSFER_WRITE_BIT
                | VK_ACCESS_2_HOST_WRITE_BIT
                | VK_ACCESS_2_MEMORY_WRITE_BIT;

            return (access & write_access) != 0;
        }

        void TraceSyncIdentityResolver(void *context,
                                       const uint32_t resource_kind,
                                       const uint64_t native,
                                       uint64_t *out_id,
                                       uint64_t *out_generation)
        {
            *out_id = 0;
            *out_generation = 0;

            ::hgl::render::vulkan::SyncResourceRegistry *registry =
                reinterpret_cast<::hgl::render::vulkan::SyncResourceRegistry*>(context);
            if(!registry)
                return;

            const ::hgl::render::vulkan::SyncResourceDesc *desc = registry->FindByNative(
                native, static_cast<::hgl::render::vulkan::SyncResourceKind>(resource_kind));

            if(desc)
            {
                *out_id = desc->id;
                *out_generation = desc->generation;
            }
        }
    }

    FramePassScheduler::~FramePassScheduler()
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        // 顺序：先撤销按本表解析的 trace 绑定，再关域（否则解析器会读到已关闭的表）。
        DetachSyncTraceIdentity();
#endif

        // 关域：旧同步身份必须确定失效，域名录条目可回收。不关会让「创建/销毁世界
        // 调度器」按次数稳定消耗 4096 条域名录，长期运行最终无法再分配任何域。
        sync_registry.ReleaseIdentityDomain();
    }

    void FramePassScheduler::AttachSyncTraceIdentity()
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::SetIdentityResolver(TraceSyncIdentityResolver,
                                              &sync_registry,
                                              this);
    }

    void FramePassScheduler::DetachSyncTraceIdentity()
    {
        ::hgl::render::vulkan::SyncTrace::SetIdentityResolver(nullptr, nullptr, this);
#endif
    }

    FramePassResourceState FramePassScheduler::MapLayoutToState(const VkImageLayout layout)
    {
        return InitialTextureState(layout);
    }

    bool FramePassScheduler::IsReadOnlyAccess(const VkAccessFlags2 access)
    {
        return (access & (VK_ACCESS_2_SHADER_WRITE_BIT
                        | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                        | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                        | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                        | VK_ACCESS_2_TRANSFER_WRITE_BIT
                        | VK_ACCESS_2_HOST_WRITE_BIT
                        | VK_ACCESS_2_MEMORY_WRITE_BIT))==0;
    }

    bool FramePassScheduler::ResolveBufferRange(const uint64_t byte_size,
                                                const uint64_t offset,
                                                const uint64_t size,
                                                uint64_t &resolved_offset,
                                                uint64_t &resolved_size)
    {
        if(byte_size==0 || offset > byte_size)
            return false;

        const uint64_t length = size==0 ? byte_size - offset : size;

        if(length==0
        || offset > (~static_cast<uint64_t>(0)) - length
        || offset + length > byte_size)
            return false;

        resolved_offset = offset;
        resolved_size   = length;
        return true;
    }

    FramePassResourceState FramePassScheduler::InitialTextureState(const VkImageLayout layout)
    {
        FramePassResourceState state;
        state.layout = layout;

        switch(layout)
        {
            case VK_IMAGE_LAYOUT_UNDEFINED:
            case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
                break;
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                state.stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                state.access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
                             | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                break;
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                state.stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                            | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                state.access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                             | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                break;
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                state.stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                            | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                state.access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                break;
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                state.stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                state.access = VK_ACCESS_2_TRANSFER_READ_BIT;
                break;
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                state.stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                state.access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                break;
            case VK_IMAGE_LAYOUT_GENERAL:
                state.stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                state.access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                break;
            default:
                state.stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                state.access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                break;
        }

        return state;
    }

    int FramePassScheduler::FindBufferState(const VkBuffer buffer) const
    {
        for(int i=0;i<buffer_states.GetCount();++i)
            if(buffer_states[i].buffer==buffer)
                return i;

        return -1;
    }

    void FramePassScheduler::ResetFrame()
    {
        passes.Clear();
        texture_uses.Clear();
        buffer_uses.Clear();
        shadow_texture_uses.Clear();
        shadow_buffer_uses.Clear();
        collecting_setup = false;
        active_texture_use_begin = 0;
        active_buffer_use_begin = 0;
        shadow_texture_use_begin = 0;
        shadow_buffer_use_begin = 0;

        // 帧边界：调试通道只在这里读一次，本帧后续（建计划、发屏障、回退判断）
        // 全部沿用同一份前提，避免帧内热切造成半接管。
        SeedFrameSyncPolicy();

        // 上一帧若被判作废，到这里才重新获得可信起点（在此之前禁止再次 Execute）。
        frame_transaction_state = FrameTransactionState::Idle;
        frame_transaction_abort_reason = FrameTransactionAbortReason::None;
        frame_sync_fallback_reason = FrameSyncFallbackReason::None;
        last_pass_abort_reason = FrameTransactionAbortReason::None;
        attachment_layout_unknown_count = 0u;
        shadow_injection_refusals = 0u;
    }

    const char *FramePassScheduler::FrameSyncFallbackReasonName(const FrameSyncFallbackReason reason)
    {
        switch(reason)
        {
        case FrameSyncFallbackReason::PlanIncomplete: return "plan_incomplete";
        case FrameSyncFallbackReason::ScopeViolation: return "scope_violation";
        case FrameSyncFallbackReason::None:
        default:                                      return "none";
        }
    }

    const char *FramePassScheduler::FrameTransactionStateName(const FrameTransactionState state)
    {
        switch(state)
        {
        case FrameTransactionState::Idle:      return "idle";
        case FrameTransactionState::Emitting:  return "emitting";
        case FrameTransactionState::Completed: return "completed";
        case FrameTransactionState::Aborted:   return "aborted";
        default:                               return "unknown";
        }
    }

    const char *FramePassScheduler::FrameTransactionAbortReasonName(
        const FrameTransactionAbortReason reason)
    {
        switch(reason)
        {
        case FrameTransactionAbortReason::NullCommandBuffer:       return "null_command_buffer";
        case FrameTransactionAbortReason::SetupNotClosed:          return "setup_not_closed";
        case FrameTransactionAbortReason::ReentryWithoutReset:     return "reentry_without_reset";
        case FrameTransactionAbortReason::ApplyResourcesFailed:    return "apply_resources_failed";
        case FrameTransactionAbortReason::BeforeGraphicsRecordFailed: return "before_graphics_record_failed";
        case FrameTransactionAbortReason::BeginRenderingFailed:    return "begin_rendering_failed";
        case FrameTransactionAbortReason::GraphicsRecordFailed:    return "graphics_record_failed";
        case FrameTransactionAbortReason::ComputeRecordFailed:     return "compute_record_failed";
        case FrameTransactionAbortReason::None:
        default:                                                   return "none";
        }
    }

    void FramePassScheduler::AbortFrameTransaction(const FrameTransactionAbortReason reason)
    {
        frame_transaction_abort_reason = reason;

        // 只作废一次：后续 pass 的错误不得覆盖首个原因（首个原因才是根因）。
        if(frame_transaction_state == FrameTransactionState::Aborted)
            return;

        frame_transaction_state = FrameTransactionState::Aborted;

        // 已发出的命令无法撤回 ⇒ 本帧的跨帧布局事实不可证明：丢弃 pending 并作废
        // 被触及的 committed，下一帧退回声明初态（UNKNOWN），不会消费半帧前提。
        PublishCommittedState(false);

        // 先标记中止再落 trace：否则 record_status 会假报 Recorded。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::MarkRecordAborted();
        ::hgl::render::vulkan::SyncTrace::ClearPassIdentity();
#endif
    }

    void FramePassScheduler::SeedFrameSyncPolicy()
    {
        const bool auto_on = ULRE_DEBUG_ON(VkSyncAuto);

        frame_sync_policy.auto_enabled = auto_on;
        frame_sync_policy.shadow_enabled = !auto_on && ULRE_DEBUG_ON(VkSyncShadow);
        frame_sync_policy.frozen = true;
        ++frame_sync_policy.epoch;
    }

    void FramePassScheduler::ClearTrackedResources()
    {
        ResetFrame();

        for(int i=0;i<textures.GetCount();++i)
        {
            ::hgl::render::vulkan::Texture2D *texture = textures[i].texture;

            if(!texture)
                continue;

            ::hgl::render::vulkan::SyncResourceHandle handle;
            if(texture_handles.Get(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texture)),handle))
                sync_registry.Destroy(handle);
        }

        for(int i=0;i<buffer_states.GetCount();++i)
        {
            ::hgl::render::vulkan::SyncResourceHandle handle;
            if(buffer_handles.Get(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer_states[i].buffer)),handle))
                sync_registry.Destroy(handle);
        }

        texture_handles.Clear();
        buffer_handles.Clear();
        buffer_sizes.Clear();
        attachment_states.Clear();
        buffer_frame_states.Clear();
        ClearPendingState();

        textures.Clear();
        buffer_groups.Clear();
        buffer_states.Clear();
    }

    void FramePassScheduler::NotifyDeviceRecreated()
    {
        // 代际提升让所有旧身份失效；映射与跟踪表一并清空。
        sync_registry.SetDeviceGeneration(sync_registry.GetDeviceGeneration()+1);
        texture_handles.Clear();
        buffer_handles.Clear();
        buffer_sizes.Clear();
        attachment_states.Clear();
        buffer_frame_states.Clear();
        ClearPendingState();

        ResetFrame();

        textures.Clear();
        buffer_groups.Clear();
        buffer_states.Clear();
    }

    void FramePassScheduler::BindSyncIdentityDomainOnce()
    {
        // 每个调度器实例一份同步注册域：同类型的两张表（或表销毁后重建）必须得到
        // 不同身份，否则跨表旧身份会静默命中别人的对象。
        if(sync_registry.GetIdentityDomain()!=0)
            return;

        sync_registry.BindIdentityDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)));
    }

    ::hgl::render::vulkan::SyncResourceHandle FramePassScheduler::EnsureTextureHandle(const uint32_t texture_index)
    {
        BindSyncIdentityDomainOnce();

        if(texture_index>=static_cast<uint32_t>(textures.GetCount()))
            return {};

        ::hgl::render::vulkan::Texture2D *texture = textures[texture_index].texture;

        if(!texture || !texture->GetImage())
            return {};

        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texture));

        ::hgl::render::vulkan::SyncResourceHandle handle;
        if(texture_handles.Get(key,handle))
        {
            if(sync_registry.IsValid(handle))
                return handle;

            // 已作废：重新登记（旧代际保留在 registry 中，不复活）。
        }

        const uint32_t mip_count = texture->GetMipLevel() > 0 ? texture->GetMipLevel() : 1u;

        handle = sync_registry.RegisterImage(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texture->GetImage())),
            texture->GetFormat(),
            texture->GetAspect(),
            mip_count,
            1u);

        if(!handle.IsValid())
            return {};

        texture_handles.Add(key,handle);
        return handle;
    }

    ::hgl::render::vulkan::SyncResourceHandle FramePassScheduler::EnsureBufferHandle(const VkBuffer buffer,
                                                                     const uint64_t byte_size,
                                                                     const ::hgl::render::vulkan::ResourceIdentity &authority_identity)
    {
        BindSyncIdentityDomainOnce();

        if(buffer==VK_NULL_HANDLE)
            return {};

        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer));

        ::hgl::render::vulkan::SyncResourceHandle handle;
        uint64_t known_size = 0;

        if(buffer_handles.Get(key,handle))
        {
            buffer_sizes.Get(key,known_size);

            if(sync_registry.IsValid(handle) && known_size==byte_size)
            {
                // 已登记且尺寸一致：未知身份可在获得生产者证据后收敛；若证据与
                // 已登记身份不同，则 native handle 已进入新的本体生命周期，必须重建。
                const ::hgl::render::vulkan::SyncResourceDesc *desc = sync_registry.Get(handle);

                const bool known_authority =
                    desc && ::hgl::render::vulkan::IsUsableResourceIdentity(desc->authority_identity);
                const bool incoming_authority =
                    ::hgl::render::vulkan::IsUsableResourceIdentity(authority_identity);

                if((known_authority
                        && (!incoming_authority
                            || ::hgl::render::vulkan::SameResourceIdentity(desc->authority_identity,authority_identity)))
                   || (!known_authority && !incoming_authority))
                    return handle;

                sync_registry.Destroy(handle);
            }
            else if(sync_registry.IsValid(handle))
            {
                // 尺寸变化或身份已作废：重建身份，避免用旧范围做校验。
                sync_registry.Destroy(handle);
            }
        }

        handle = sync_registry.RegisterBuffer(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer)),
            byte_size,
            authority_identity);

        if(!handle.IsValid())
            return {};

        buffer_handles.Add(key,handle);
        buffer_sizes.Add(key,byte_size);
        return handle;
    }

    bool FramePassScheduler::BufferUseIdentity(const ValueArray<BufferUse> &uses,
                                               const uint32_t use_index,
                                               ::hgl::render::vulkan::ResourceIdentity &out_identity,
                                               bool &is_write) const
    {
        out_identity = ::hgl::render::vulkan::ResourceIdentity();
        is_write     = false;

        if(use_index>=(uint32_t)uses.GetCount())
            return false;

        const BufferUse &use = uses[use_index];
        if(use.buffer==VK_NULL_HANDLE)
            return false;

        // 身份键与 RecordPassUses::emit_buffer 同源。这里**只查不建**：读取路径必须无
        // 副作用，否则同一帧的登记顺序会受审计/合并时机影响，破坏可复现性。
        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer));

        ::hgl::render::vulkan::SyncResourceHandle handle;
        if(!buffer_handles.Get(key,handle) || !sync_registry.IsValid(handle))
            return false;

        const ::hgl::render::vulkan::SyncResourceDesc *desc = sync_registry.Get(handle);
        if(desc==nullptr || !desc->alive)
            return false;

        // 只交**生产者给出的本体身份**：同步规划身份（desc->identity）回答的是
        // 「这是哪条同步登记」，与用途账本的对象身份不是同一权威，拿它顶替会让
        // 同一个 buffer 在账本里出现两种身份。身份未知 ⇒ 游标失败，调用方据此
        // 把它记为「覆盖未知」，不得伪造。
        if(!::hgl::render::vulkan::IsUsableResourceIdentity(desc->authority_identity))
            return false;

        out_identity = desc->authority_identity;
        // 读写按写计：覆盖归并的用途是「谁可能改过这块内存」，保守一侧才有意义。
        is_write     = (use.intent!=::hgl::render::vulkan::SyncAccessIntent::Read);
        return true;
    }

    FramePassTextureHandle FramePassScheduler::TrackTexture(::hgl::render::vulkan::Texture2D *texture)
    {
        return TrackTexture(texture,texture ? texture->GetImageLayout() : VK_IMAGE_LAYOUT_UNDEFINED);
    }

    FramePassTextureHandle FramePassScheduler::TrackTexture(::hgl::render::vulkan::Texture2D *texture,
                                                             const VkImageLayout initial_layout)
    {
        if(!texture || !texture->GetImage())
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Cannot track a null or uninitialized texture");
            return {};
        }

        for(uint32_t i=0;i<static_cast<uint32_t>(textures.GetCount());++i)
        {
            if(textures[i].texture!=texture)
                continue;

            // C5：同一对象换了 VkImage（resize/recreate）时，旧历史不再适用于新图像。
            // 调用方这次显式声明的 initial_layout 就是新图像的帧边界事实。
            const VkImage image = texture->GetImage();
            if(textures[i].image_key != image)
            {
                textures[i].image_key = image;
                EnsureAttachmentSlot(i);
                EnsurePendingAttachmentSlot(i);
                attachment_states[i].has_final = 0u;
                pending_attachment_states[i].has_final = 0u;
                attachment_states[i].declared_initial = initial_layout;
                textures[i].state = InitialTextureState(initial_layout);
            }

            return {i};
        }

        TextureRecord record;
        record.texture = texture;
        record.state = InitialTextureState(initial_layout);
        record.image_key = texture->GetImage();

        const uint32_t index = static_cast<uint32_t>(textures.Add(record));
        EnsureTextureHandle(index);
        EnsureAttachmentSlot(index);
        attachment_states[index].declared_initial = initial_layout;

        return {index};
    }

    FramePassBufferGroupHandle FramePassScheduler::TrackBufferGroup(const uint32_t group_key)
    {
        for(uint32_t i=0;i<static_cast<uint32_t>(buffer_groups.GetCount());++i)
            if(buffer_groups[i].key==group_key)
                return {i};

        BufferGroupRecord record;
        record.key = group_key;
        return {static_cast<uint32_t>(buffer_groups.Add(record))};
    }

    bool FramePassScheduler::UseTexture(const FramePassTextureHandle texture,
                                        const VkPipelineStageFlags2 stage,
                                        const VkAccessFlags2 access,
                                        const VkImageLayout layout)
    {
        if(!texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount()))
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid texture use declaration");
            return false;
        }

        return UseTexture(texture,stage,access,layout,DefaultImageRange(texture.index),false);
    }

    ::hgl::render::vulkan::SyncImageSubresource FramePassScheduler::DefaultImageRange(const uint32_t texture_index) const
    {
        ::hgl::render::vulkan::SyncImageSubresource range;

        if(texture_index<static_cast<uint32_t>(textures.GetCount()))
        {
            ::hgl::render::vulkan::Texture2D *texture = textures[texture_index].texture;

            if(texture)
            {
                range.aspect      = texture->GetAspect();
                range.base_mip    = 0;
                range.level_count = texture->GetMipLevel();
                if(range.level_count==0)
                    range.level_count=1;
                range.base_layer  = 0;
                range.layer_count = 1;
            }
        }

        return range;
    }

    bool FramePassScheduler::UseTexture(const FramePassTextureHandle texture,
                                        const VkPipelineStageFlags2 stage,
                                        const VkAccessFlags2 access,
                                        const VkImageLayout layout,
                                        const ::hgl::render::vulkan::SyncImageSubresource &range,
                                        const bool discard)
    {
        if(!collecting_setup || !texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount())
         || stage==VK_PIPELINE_STAGE_2_NONE
         || layout==VK_IMAGE_LAYOUT_UNDEFINED
         || range.level_count==0 || range.layer_count==0)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid texture use declaration");
            return false;
        }

        ::hgl::render::vulkan::Texture2D *tracked = textures[texture.index].texture;

        if(tracked)
        {
            // ::hgl::render::vulkan::Texture2D 单 layer；真实 layer 维度由 ::hgl::render::vulkan::Texture2DArray 提供，本层暂不跟踪。
            constexpr uint32_t layer_limit = 1u;

            if(range.aspect==0 || (range.aspect & ~tracked->GetAspect())!=0
            || range.base_mip + range.level_count > tracked->GetMipLevel()
            || range.base_layer + range.layer_count > layer_limit)
            {
                MLogErrorF(ECSRender,"[FramePassScheduler] ::hgl::render::vulkan::Texture use range is not a subset of the resource");
                return false;
            }
        }

        const bool write = (access & (VK_ACCESS_2_SHADER_WRITE_BIT
                                    | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                                    | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                                    | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                    | VK_ACCESS_2_TRANSFER_WRITE_BIT
                                    | VK_ACCESS_2_HOST_WRITE_BIT
                                    | VK_ACCESS_2_MEMORY_WRITE_BIT))!=0;
        const bool read = (access & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
                                   | VK_ACCESS_2_SHADER_READ_BIT
                                   | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
                                   | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                   | VK_ACCESS_2_TRANSFER_READ_BIT
                                   | VK_ACCESS_2_MEMORY_READ_BIT))!=0;
        const ::hgl::render::vulkan::SyncAccessIntent intent = write
                                             ? (read ? ::hgl::render::vulkan::SyncAccessIntent::ReadWrite
                                                     : ::hgl::render::vulkan::SyncAccessIntent::Write)
                                             : ::hgl::render::vulkan::SyncAccessIntent::Read;

        for(int i=static_cast<int>(active_texture_use_begin);i<texture_uses.GetCount();++i)
        {
            TextureUse &existing = texture_uses[i];
            if(existing.texture_index!=texture.index)
                continue;

            const bool same_range = existing.range.aspect==range.aspect
                                 && existing.range.base_mip==range.base_mip
                                 && existing.range.level_count==range.level_count
                                 && existing.range.base_layer==range.base_layer
                                 && existing.range.layer_count==range.layer_count;

            // 同一 pass 内同范围可以合并；不同范围必须各自成条，否则范围信息会被抹掉。
            if(!same_range)
                continue;

            if(existing.state.layout!=layout)
            {
                MLogErrorF(ECSRender,"[FramePassScheduler] One pass declares incompatible layouts for a texture");
                return false;
            }

            existing.state.stage |= stage;
            existing.state.access |= access;
            existing.intent = (existing.intent==::hgl::render::vulkan::SyncAccessIntent::Read
                            && intent!=::hgl::render::vulkan::SyncAccessIntent::Read)
                            ? intent
                            : existing.intent;
            existing.discard = existing.discard && discard;
            return true;
        }

        TextureUse use;
        use.texture_index = texture.index;
        use.state.stage = stage;
        use.state.access = access;
        use.state.layout = layout;
        use.range = range;
        use.intent = intent;
        use.discard = discard;
        texture_uses.Add(use);
        return true;
    }

    bool FramePassScheduler::UseBufferGroup(const FramePassBufferGroupHandle group,
                                            const VkBuffer buffer,
                                            const VkPipelineStageFlags2 stage,
                                            const VkAccessFlags2 access)
    {
        return UseBufferGroup(group,buffer,0,0,stage,access);
    }

    bool FramePassScheduler::UseBufferGroup(const FramePassBufferGroupHandle group,
                                            ::hgl::render::vulkan::Buffer *buffer,
                                            const uint64_t offset,
                                            const uint64_t size,
                                            const VkPipelineStageFlags2 stage,
                                            const VkAccessFlags2 access)
    {
        if(!buffer)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid buffer group use declaration");
            return false;
        }

        // 从 ::hgl::render::vulkan::Buffer 拿到真实容量：登记身份与归一化 size 都要用它。
        const VkBuffer native = buffer->GetBuffer();
        const uint64_t byte_size = static_cast<uint64_t>(buffer->GetBufferSize());

        // 生产者身份沿声明传入：这是同一 buffer 在用途账本与同步路径上收敛的唯一来源。
        EnsureBufferHandle(native,byte_size,
                           ::hgl::render::vulkan::MakeResourceIdentity(buffer->GetObjectHandle()));

        return UseBufferGroup(group,native,offset,size,stage,access);
    }

    bool FramePassScheduler::UseBufferGroup(const FramePassBufferGroupHandle group,
                                            const VkBuffer buffer,
                                            const uint64_t offset,
                                            const uint64_t size,
                                            const VkPipelineStageFlags2 stage,
                                            const VkAccessFlags2 access)
    {
        if(!collecting_setup || !group.IsValid()
         || group.index>=static_cast<uint32_t>(buffer_groups.GetCount())
         || buffer==VK_NULL_HANDLE
         || stage==VK_PIPELINE_STAGE_2_NONE)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid buffer group use declaration");
            return false;
        }

        const bool write = (access & (VK_ACCESS_2_SHADER_WRITE_BIT
                                    | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                                    | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                                    | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                    | VK_ACCESS_2_TRANSFER_WRITE_BIT
                                    | VK_ACCESS_2_HOST_WRITE_BIT
                                    | VK_ACCESS_2_MEMORY_WRITE_BIT))!=0;
        const bool read = (access & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
                                   | VK_ACCESS_2_SHADER_READ_BIT
                                   | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
                                   | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                   | VK_ACCESS_2_TRANSFER_READ_BIT
                                   | VK_ACCESS_2_MEMORY_READ_BIT))!=0;
        const ::hgl::render::vulkan::SyncAccessIntent intent = write
                                             ? (read ? ::hgl::render::vulkan::SyncAccessIntent::ReadWrite
                                                     : ::hgl::render::vulkan::SyncAccessIntent::Write)
                                             : ::hgl::render::vulkan::SyncAccessIntent::Read;

        for(int i=static_cast<int>(active_buffer_use_begin);i<buffer_uses.GetCount();++i)
        {
            BufferUse &existing = buffer_uses[i];
            if(existing.buffer!=buffer)
                continue;

            // 范围不同不能合并，否则区间信息会丢。
            if(existing.offset!=offset || existing.size!=size)
                continue;

            existing.stage |= stage;
            existing.access |= access;

            if(existing.intent==::hgl::render::vulkan::SyncAccessIntent::Read
            && intent!=::hgl::render::vulkan::SyncAccessIntent::Read)
                existing.intent = intent;

            return true;
        }

        BufferUse use;
        use.group_index = group.index;
        use.buffer = buffer;
        use.offset = offset;
        use.size = size;
        use.stage = stage;
        use.access = access;
        use.intent = intent;
        buffer_uses.Add(use);
        return true;
    }

    bool FramePassScheduler::AddPass(ScheduledPass &pass)
    {
        if(collecting_setup || !pass.name)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Cannot add a nested pass or a pass without a name");
            return false;
        }

        pass.texture_use_begin = static_cast<uint32_t>(texture_uses.GetCount());
        pass.buffer_use_begin = static_cast<uint32_t>(buffer_uses.GetCount());
        pass.shadow_texture_use_begin = static_cast<uint32_t>(shadow_texture_uses.GetCount());
        pass.shadow_buffer_use_begin = static_cast<uint32_t>(shadow_buffer_uses.GetCount());
        active_texture_use_begin = pass.texture_use_begin;
        active_buffer_use_begin = pass.buffer_use_begin;
        shadow_texture_use_begin = pass.shadow_texture_use_begin;
        shadow_buffer_use_begin = pass.shadow_buffer_use_begin;
        collecting_setup = true;

        const bool setup_ok = !pass.setup || pass.setup(*this,pass.user_data);
        collecting_setup = false;

        if(!setup_ok)
        {
            texture_uses.Resize(static_cast<int>(pass.texture_use_begin));
            buffer_uses.Resize(static_cast<int>(pass.buffer_use_begin));
            shadow_texture_uses.Resize(static_cast<int>(pass.shadow_texture_use_begin));
            shadow_buffer_uses.Resize(static_cast<int>(pass.shadow_buffer_use_begin));
            MLogErrorF(ECSRender,"[FramePassScheduler] Resource setup failed for pass '{}'",pass.name);
            return false;
        }

        pass.texture_use_count = static_cast<uint32_t>(texture_uses.GetCount()) - pass.texture_use_begin;
        pass.buffer_use_count = static_cast<uint32_t>(buffer_uses.GetCount()) - pass.buffer_use_begin;
        pass.shadow_texture_use_count = static_cast<uint32_t>(shadow_texture_uses.GetCount()) - pass.shadow_texture_use_begin;
        pass.shadow_buffer_use_count = static_cast<uint32_t>(shadow_buffer_uses.GetCount()) - pass.shadow_buffer_use_begin;

        // P3：compute/graphics pass 的 before/after 边界能力注册（幂等；DebugBridge 关闭时零开销）。
        // 能力表是 list_snapshot_points 的权威来源：声明的边界必须与 ExecutePass 实际接入一致。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(ULRE_DEBUG_ON(DebugBridge)
           && (pass.type==PassType::Compute || pass.type==PassType::Graphics))
        {
            ::hgl::render::vulkan::DebugSnapshotQueue::PointCapability capability{};
            ::snprintf(capability.pass,sizeof(capability.pass),"%s",pass.name);
            capability.before_supported=true;
            capability.after_supported=true;
            capability.pass_type=(pass.type==PassType::Compute)
                                 ?::hgl::render::vulkan::DebugSnapshotQueue::PassType::Compute
                                 : ::hgl::render::vulkan::DebugSnapshotQueue::PassType::Graphics;
            capability.pass_source=::hgl::render::vulkan::DebugSnapshotQueue::PassSource::Scheduler;
            capability.owner_world=0;
            ::hgl::render::vulkan::DebugSnapshotQueue::RegisterPoint(capability);
        }
#endif

        passes.Add(pass);
        return true;
    }

    bool FramePassScheduler::DeclareShadowTexture(const FramePassTextureHandle texture,
                                                  const VkPipelineStageFlags2 stage,
                                                  const VkAccessFlags2 access,
                                                  const VkImageLayout layout,
                                                  const ::hgl::render::vulkan::SyncImageSubresource &range,
                                                  const bool discard)
    {
        if(!collecting_setup || !texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount())
         || stage==VK_PIPELINE_STAGE_2_NONE
         || range.level_count==0 || range.layer_count==0)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid shadow texture declaration");
            return false;
        }

        TextureUse use;
        use.texture_index = texture.index;
        use.state.stage = stage;
        use.state.access = access;
        use.state.layout = layout;
        use.range = range;
        use.discard = discard;
        use.intent = (access & (VK_ACCESS_2_SHADER_WRITE_BIT
                              | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                              | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                              | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                              | VK_ACCESS_2_TRANSFER_WRITE_BIT
                              | VK_ACCESS_2_MEMORY_WRITE_BIT))!=0
                   ? ::hgl::render::vulkan::SyncAccessIntent::Write
                   : ::hgl::render::vulkan::SyncAccessIntent::Read;

        shadow_texture_uses.Add(use);
        return true;
    }

    bool FramePassScheduler::DeclareShadowBuffer(::hgl::render::vulkan::Buffer *buffer,
                                                 const uint64_t offset,
                                                 const uint64_t size,
                                                 const VkPipelineStageFlags2 stage,
                                                 const VkAccessFlags2 access,
                                                 const bool discard)
    {
        if(!buffer)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid shadow buffer declaration");
            return false;
        }

        // 先按生产者身份登记同步条目，再走原生重载（它只做声明、不覆盖身份）。
        EnsureBufferHandle(buffer->GetBuffer(),
                           static_cast<uint64_t>(buffer->GetBufferSize()),
                           ::hgl::render::vulkan::MakeResourceIdentity(buffer->GetObjectHandle()));

        return DeclareShadowBuffer(buffer->GetBuffer(),
                                   static_cast<uint64_t>(buffer->GetBufferSize()),
                                   offset,size,stage,access,discard);
    }

    bool FramePassScheduler::DeclareShadowBuffer(const VkBuffer native,
                                                 const uint64_t byte_size,
                                                 const uint64_t offset,
                                                 const uint64_t size,
                                                 const VkPipelineStageFlags2 stage,
                                                 const VkAccessFlags2 access,
                                                 const bool discard)
    {
        if(!collecting_setup || native==VK_NULL_HANDLE || byte_size==0
         || stage==VK_PIPELINE_STAGE_2_NONE)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid shadow buffer declaration");
            return false;
        }

        const uint64_t resolved_size = size==0 ? byte_size - offset : size;

        if(offset > byte_size || resolved_size==0
        || offset + resolved_size > byte_size)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Shadow buffer declaration exceeds the resource");
            return false;
        }

        EnsureBufferHandle(native,byte_size);

        BufferUse use;
        use.group_index = 0;
        use.buffer = native;
        use.offset = offset;
        use.size = resolved_size;
        use.stage = stage;
        use.access = access;
        use.intent = (access & (VK_ACCESS_2_SHADER_WRITE_BIT
                              | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                              | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                              | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                              | VK_ACCESS_2_TRANSFER_WRITE_BIT
                              | VK_ACCESS_2_MEMORY_WRITE_BIT))!=0
                   ? ::hgl::render::vulkan::SyncAccessIntent::Write
                   : ::hgl::render::vulkan::SyncAccessIntent::Read;
        use.discard = discard;

        shadow_buffer_uses.Add(use);
        return true;
    }

    bool FramePassScheduler::AddComputePass(const char *name,
                                            PassSetupFn setup,
                                            ComputeRecordFn record,
                                            void *user_data)
    {
        if(!name || !record)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Compute pass requires a name and a record callback");
            return false;
        }

        ScheduledPass pass;
        pass.name = name;
        pass.type = PassType::Compute;
        pass.setup = setup;
        pass.compute_record = record;
        pass.user_data = user_data;
        return AddPass(pass);
    }

    bool FramePassScheduler::AddGraphicsPass(const char *name,
                                             ::hgl::render::vulkan::IRenderTarget *render_target,
                                             const ::hgl::render::vulkan::RenderPassOptions &options,
                                             PassSetupFn setup,
                                             GraphicsRecordFn record,
                                             void *user_data,
                                             GraphicsBeforeRenderingFn before_rendering,
                                             void *before_rendering_user_data)
    {
        if(!name || !render_target || !record)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Graphics pass requires a name, target, and record callback");
            return false;
        }

        ScheduledPass pass;
        pass.name = name;
        pass.type = PassType::Graphics;
        pass.render_target = render_target;
        pass.render_options = options;
        pass.render_options.pass_name = name;
        pass.setup = setup;
        pass.graphics_record = record;
        pass.user_data = user_data;
        pass.before_rendering = before_rendering;
        pass.before_rendering_user_data = before_rendering_user_data;
        return AddPass(pass);
    }

    bool FramePassScheduler::BuildTextureBarrier(const VkImage image,
                                                  const FramePassResourceState &before,
                                                  const FramePassResourceState &after,
                                                  const VkImageSubresourceRange &range,
                                                  VkImageMemoryBarrier2 &barrier)
    {
        if(image==VK_NULL_HANDLE)
            return false;

        const bool layout_change = before.layout!=after.layout;
        const bool memory_dependency = before.stage!=VK_PIPELINE_STAGE_2_NONE
                                   && (HasWriteAccess(before.access)||HasWriteAccess(after.access));
        if(!layout_change && !memory_dependency)
            return false;

        barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = before.stage;
        barrier.srcAccessMask = before.access;
        barrier.dstStageMask = after.stage;
        barrier.dstAccessMask = after.access;
        barrier.oldLayout = before.layout;
        barrier.newLayout = after.layout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = range;
        return true;
    }

    bool FramePassScheduler::BuildBufferBarrier(const VkBuffer buffer,
                                                 const FramePassResourceState &before,
                                                 const VkPipelineStageFlags2 dst_stage,
                                                 const VkAccessFlags2 dst_access,
                                                 VkBufferMemoryBarrier2 &barrier)
    {
        if(buffer==VK_NULL_HANDLE)
            return false;

        if(before.stage==VK_PIPELINE_STAGE_2_NONE
         || (!HasWriteAccess(before.access)&&!HasWriteAccess(dst_access)))
            return false;

        barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        barrier.srcStageMask = before.stage;
        barrier.srcAccessMask = before.access;
        barrier.dstStageMask = dst_stage;
        barrier.dstAccessMask = dst_access;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = buffer;
        barrier.offset = 0;
        barrier.size = VK_WHOLE_SIZE;
        return true;
    }

    bool FramePassScheduler::ApplyPassResources(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                const ScheduledPass &pass,
                                                const uint32_t pass_index)
    {
        ValueArray<VkImageMemoryBarrier2> image_barriers;
        ValueArray<VkBufferMemoryBarrier2> buffer_barriers;

        if(auto_enabled)
        {
            // 附件由规划器接管：提交本 pass 的附件 image barrier；
            // legacy 的附件 barrier 生成被跳过（下面 loop 里跳过 texture）。
            if(!ApplyAutomaticBarriers(cmd,pass_index))
                return false;
        }

        if(!auto_enabled)
        for(uint32_t i=0;i<pass.texture_use_count;++i)
        {
            const TextureUse &use = texture_uses[pass.texture_use_begin+i];
            if(use.texture_index>=static_cast<uint32_t>(textures.GetCount()))
                return false;

            TextureRecord &record = textures[use.texture_index];
            if(!record.texture || !record.texture->GetImage())
                return false;

            VkImageSubresourceRange range{};
            range.aspectMask = record.texture->GetAspect();
            range.baseMipLevel = 0;
            range.levelCount = record.texture->GetMipLevel();
            if(range.levelCount==0)
                range.levelCount=1;
            range.baseArrayLayer = 0;
            range.layerCount = 1;

            VkImageMemoryBarrier2 barrier{};
            if(BuildTextureBarrier(record.texture->GetImage(),record.state,use.state,range,barrier))
                image_barriers.Add(barrier);
        }

        for(uint32_t i=0;i<pass.buffer_use_count;++i)
        {
            const BufferUse &use = buffer_uses[pass.buffer_use_begin+i];
            if(use.group_index>=static_cast<uint32_t>(buffer_groups.GetCount()))
                return false;

            int state_index = FindBufferState(use.buffer);
            if(state_index<0)
            {
                BufferStateRecord record;
                record.buffer = use.buffer;
                state_index = buffer_states.Add(record);
            }

            VkBufferMemoryBarrier2 barrier{};
            const FramePassResourceState &before = buffer_states[state_index].state;
            if(BuildBufferBarrier(use.buffer,before,use.stage,use.access,barrier))
                buffer_barriers.Add(barrier);
        }

        if(image_barriers.GetCount() || buffer_barriers.GetCount())
        {
            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.imageMemoryBarrierCount = static_cast<uint32_t>(image_barriers.GetCount());
            dependency.pImageMemoryBarriers = image_barriers.GetData();
            dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(buffer_barriers.GetCount());
            dependency.pBufferMemoryBarriers = buffer_barriers.GetData();
            cmd->PipelineBarrier2(dependency);
        }

        for(uint32_t i=0;i<pass.texture_use_count;++i)
        {
            const TextureUse &use = texture_uses[pass.texture_use_begin+i];
            TextureRecord &record = textures[use.texture_index];
            record.state = use.state;
            record.texture->SetImageLayout(use.state.layout);
        }

        for(uint32_t i=0;i<pass.buffer_use_count;++i)
        {
            const BufferUse &use = buffer_uses[pass.buffer_use_begin+i];
            const int state_index = FindBufferState(use.buffer);
            if(state_index<0)
                return false;

            FramePassResourceState &state = buffer_states[state_index].state;
            state.stage = use.stage;
            state.access = use.access;
        }

        return true;
    }

    void FramePassScheduler::RecordPassUses(const ScheduledPass &pass,
                                            const uint32_t pass_index)
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(!::hgl::render::vulkan::SyncTrace::IsEnabled())
            return;

        // R7：采集开启时把身份解析器绑定到本调度器（所有者令牌见 AttachSyncTraceIdentity）。
        // 析构只解除自身绑定；世界切换后旧调度器不会清掉新调度器的绑定，无有效 registry
        // 时 barrier 身份保持 unknown，绝不复用旧身份或解引用悬空指针。
        AttachSyncTraceIdentity();

        // read_write 角色统一在这里推导一次；::hgl::render::vulkan::SyncTrace 不再重算，避免两处规则漂移。
        // R9：分类逻辑收敛到 scene::ClassifySyncAccess（VKSyncTrace.h），可直接单测。
        auto make_access = [](const VkAccessFlags2 access) -> uint32_t
        {
            return ::hgl::render::vulkan::ClassifySyncAccess(access);
        };

        auto emit_texture = [&](const TextureUse &use)
        {
            const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);
            if(!handle.IsValid())
                return;

            const ::hgl::render::vulkan::SyncResourceDesc *desc = sync_registry.Get(handle);

            ::hgl::render::vulkan::SyncUseRecord record;
            record.resource_id        = desc ? desc->id : 0u;
            record.generation         = handle.generation;
            record.stage_mask         = use.state.stage;
            record.access_mask        = use.state.access;
            record.resource_kind      = static_cast<uint32_t>(::hgl::render::vulkan::SyncResourceKind::Image);
            record.aspect_mask        = use.range.aspect;
            record.base_mip           = use.range.base_mip;
            record.level_count        = use.range.level_count;
            record.base_layer         = use.range.base_layer;
            record.layer_count        = use.range.layer_count;
            record.layout             = static_cast<uint32_t>(use.state.layout);
            record.read_write         = make_access(use.state.access);
            record.declaration_source = static_cast<uint32_t>(::hgl::render::vulkan::SyncDeclarationSource::Declared);
            if(!desc)
                record.flags |= ::hgl::render::vulkan::kSyncEventIdentityUnknown;

            ::hgl::render::vulkan::SyncTrace::RecordUse(record);
        };

        auto emit_buffer = [&](const BufferUse &use)
        {
            uint64_t byte_size = 0;
            buffer_sizes.Get(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer)),byte_size);
            const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);
            if(!handle.IsValid())
                return;

            const ::hgl::render::vulkan::SyncResourceDesc *desc = sync_registry.Get(handle);

            ::hgl::render::vulkan::SyncUseRecord record;
            record.resource_id        = desc ? desc->id : 0u;
            record.generation         = handle.generation;
            record.offset             = use.offset;
            record.size               = use.size;
            record.stage_mask         = use.stage;
            record.access_mask        = use.access;
            record.resource_kind      = static_cast<uint32_t>(::hgl::render::vulkan::SyncResourceKind::Buffer);
            record.read_write         = make_access(use.access);
            record.declaration_source = static_cast<uint32_t>(::hgl::render::vulkan::SyncDeclarationSource::Declared);
            if(!desc)
                record.flags |= ::hgl::render::vulkan::kSyncEventIdentityUnknown;
            if(use.size==VK_WHOLE_SIZE)
                record.flags |= ::hgl::render::vulkan::kSyncEventWholeSize;

            ::hgl::render::vulkan::SyncTrace::RecordUse(record);
        };

        for(uint32_t i=0;i<pass.texture_use_count;++i)
            emit_texture(texture_uses[pass.texture_use_begin+i]);
        for(uint32_t i=0;i<pass.shadow_texture_use_count;++i)
            emit_texture(shadow_texture_uses[pass.shadow_texture_use_begin+i]);
        for(uint32_t i=0;i<pass.buffer_use_count;++i)
            emit_buffer(buffer_uses[pass.buffer_use_begin+i]);
        for(uint32_t i=0;i<pass.shadow_buffer_use_count;++i)
            emit_buffer(shadow_buffer_uses[pass.shadow_buffer_use_begin+i]);

        (void)pass_index;   // 身份已由 SetPassIdentity 注入 trace
#else
        (void)pass;
        (void)pass_index;
#endif
    }

    bool FramePassScheduler::ExecutePass(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                         const ScheduledPass &pass,
                                         const uint32_t pass_index,
                                         const bool finalize_target)
    {
        // 只标注身份与来源：本调度器发出的 barrier 记为 Automatic，
        // pass 回调内部的手工 barrier 保持 Manual。记录不改变任何决策。
        last_pass_abort_reason = FrameTransactionAbortReason::None;
#if ULRE_ENABLE_PROFILING
        profile::SpanContext profile_pass_context;
        profile_pass_context.pass_instance = pass_index;
        profile_pass_context.element_type = static_cast<uint64_t>(pass.type);
        profile::RenderProfileScope profile_pass_scope(profile::RenderProfileRuntime::Current(),
            profile::RenderProfileMetric::PassExecute, profile_pass_context);
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::SetPassIdentity(pass_index,pass.name);
        ::hgl::render::vulkan::SyncTrace::SetOrigin(::hgl::render::vulkan::SyncBarrierOrigin::Automatic);

        // S6：先把本 pass 的 use 声明记进 trace，再发 barrier。
        // 顺序决定审计能否把 barrier 归到正确的声明上。
        RecordPassUses(pass,pass_index);
#endif

        const bool applied = ApplyPassResources(cmd,pass,pass_index);

#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::SetOrigin(::hgl::render::vulkan::SyncBarrierOrigin::Manual);
#endif

        if(!applied)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Resource transition failed for pass '{}'",pass.name);
            last_pass_abort_reason = FrameTransactionAbortReason::ApplyResourcesFailed;
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::SyncTrace::ClearPassIdentity();
#endif
            return false;
        }

        if(pass.type==PassType::Compute)
        {
#if ULRE_ENABLE_PROFILING
            ::hgl::render::vulkan::GpuQueryProfiler *profiler = ::hgl::render::vulkan::GpuQueryProfiler::GetActive();
            if(profiler)
                profiler->PassBegin(*cmd,pass.name,0,0);
#endif

            // P3：compute before_record 边界——资源准备/前置屏障之后、录制回调之前。
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::DebugSnapshotGPU::RecordComputeBefore(cmd,pass.name,pass_index);
#endif

            const bool record_ok = pass.compute_record && pass.compute_record(cmd,pass.user_data);

#if ULRE_ENABLE_PROFILING
            if(profiler)
                profiler->PassEnd(*cmd);
#endif

            if(!record_ok)
            {
                MLogErrorF(ECSRender,"[FramePassScheduler] Compute recording failed for pass '{}'",pass.name);
                last_pass_abort_reason = FrameTransactionAbortReason::ComputeRecordFailed;
            }
            else
            {
                // P2：真实 compute after_record 边界（无活动快照请求时内部 no-op）
#if ULRE_ENABLE_DEBUG_BRIDGE
                ::hgl::render::vulkan::DebugSnapshotGPU::RecordComputeAfter(cmd,pass.name,pass_index);
#endif
            }
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::SyncTrace::ClearPassIdentity();
#endif
            return record_ok;
        }

        if(pass.before_rendering
         && !pass.before_rendering(cmd,pass.before_rendering_user_data))
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Graphics before-rendering failed for pass '{}'",pass.name);
            last_pass_abort_reason = FrameTransactionAbortReason::BeforeGraphicsRecordFailed;
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::SyncTrace::ClearPassIdentity();
#endif
            return false;
        }

        ::hgl::render::vulkan::RenderPassOptions options = pass.render_options;
        options.resources_prepared = true;

        // P3：graphics before_rendering 边界——资源准备之后、BeginRendering 之前（scope 之外）。
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::DebugSnapshotGPU::RecordGraphicsBefore(cmd,pass.name,pass_index);
#endif

        if(!cmd->BeginRendering(pass.render_target,&options))
        {
            // 旧实现在这里直接 return false，把 pass 身份留在了 trace 里：
            // 之后同帧的任何记录都会被错误归因到失败的 pass 上。
            MLogErrorF(ECSRender,"[FramePassScheduler] Could not begin graphics pass '{}'",pass.name);
            last_pass_abort_reason = FrameTransactionAbortReason::BeginRenderingFailed;
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::SyncTrace::ClearPassIdentity();
#endif
            return false;
        }

        const bool record_ok = pass.graphics_record && pass.graphics_record(cmd,pass.user_data);
        const bool defer_swapchain_present = finalize_target && pass.render_target && pass.render_target->IsSwapchain();

        if(finalize_target && !defer_swapchain_present)
            cmd->EndRenderingPresent(pass.render_target);
        else
            cmd->EndRendering();

        if(finalize_target && !defer_swapchain_present)
        {
            const uint32_t color_count = pass.render_target->GetColorCount();
            for(uint32_t color=0;color<color_count;++color)
            {
                ::hgl::render::vulkan::Texture2D *texture = pass.render_target->GetColorTexture(color);
                for(int i=0;i<textures.GetCount();++i)
                    if(textures[i].texture==texture)
                        textures[i].state = InitialTextureState(texture->GetImageLayout());
            }

            ::hgl::render::vulkan::Texture2D *depth = pass.render_target->hasDepth()
                                    ? pass.render_target->GetDepthTexture()
                                    : nullptr;
            if(depth)
                for(int i=0;i<textures.GetCount();++i)
                    if(textures[i].texture==depth)
                        textures[i].state = InitialTextureState(depth->GetImageLayout());
        }

        // P3：graphics after_rendering 边界——渲染实例已结束、目标收尾/present 顺序之后
        // （rendering scope 之外）；仅回调成功时记录，失败不得将 after 标成成功。
        if(record_ok)
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::DebugSnapshotGPU::RecordGraphicsAfter(cmd,pass.name,pass_index);
#endif

        if(!record_ok)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Graphics recording failed for pass '{}'",pass.name);
            last_pass_abort_reason = FrameTransactionAbortReason::GraphicsRecordFailed;
        }
#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::vulkan::SyncTrace::ClearPassIdentity();
#endif
        return record_ok;
    }

    void FramePassScheduler::EnsureAttachmentSlot(const uint32_t texture_index)
    {
        while(static_cast<int>(attachment_states.GetCount()) <= static_cast<int>(texture_index))
            attachment_states.Add(AttachmentFrameState{});
    }

    void FramePassScheduler::EnsurePendingAttachmentSlot(const uint32_t texture_index)
    {
        while(static_cast<int>(pending_attachment_states.GetCount()) <= static_cast<int>(texture_index))
            pending_attachment_states.Add(AttachmentFrameState{});
    }

    void FramePassScheduler::ClearPendingState()
    {
        pending_attachment_states.Clear();
        pending_buffer_frame_states.Clear();
        has_pending_state = false;
    }

    void FramePassScheduler::PublishCommittedState(const bool queue_submitted_ok)
    {
        // R2：pending → committed 的唯一发布点。提交成功即 GPU 已接收命令（顺序
        // 由 barrier/lane 保证），与 GPU 完成无关；失败/未知则丢弃并把被触及项
        // 显式置为无历史，绝不把未提交状态当作后续提交的前提。

        // C4：中途失败而作废的帧，即便后续 EndFrame/Submit 成功也不得发布 committed
        // ——半帧的布局事实不可证明，只能退回 UNKNOWN（无历史）。
        if(frame_transaction_state == FrameTransactionState::Aborted && queue_submitted_ok)
        {
            MLogWarningF(ECSRender,"[FramePassScheduler] PublishCommittedState ignored on aborted frame transaction reason={}",
                        FrameTransactionAbortReasonName(frame_transaction_abort_reason));
            PublishCommittedState(false);
            return;
        }

        if(queue_submitted_ok)
        {
            for(uint32_t i=0;i<static_cast<uint32_t>(pending_attachment_states.GetCount());++i)
            {
                const AttachmentFrameState &pending = pending_attachment_states[i];
                if(!pending.has_final)
                    continue;

                EnsureAttachmentSlot(i);
                attachment_states[i].final_layout = pending.final_layout;
                attachment_states[i].has_final    = 1u;
            }

            for(const auto &pair:pending_buffer_frame_states)
            {
                const uint64_t key = pair.first;
                if(buffer_frame_states.ContainsKey(key))
                    buffer_frame_states.Update(key,pair.second);
                else
                    buffer_frame_states.Add(key,pair.second);
            }
        }
        else
        {
            for(uint32_t i=0;i<static_cast<uint32_t>(pending_attachment_states.GetCount());++i)
            {
                if(!pending_attachment_states[i].has_final)
                    continue;

                // 本帧动过布局但没提交成功：GPU 实际布局不可证明 ⇒ 显式作废。
                EnsureAttachmentSlot(i);
                attachment_states[i].has_final = 0u;
            }

            for(const auto &pair:pending_buffer_frame_states)
            {
                BufferFrameState state;
                if(buffer_frame_states.Get(pair.first,state) && state.has_history)
                {
                    state.has_history = 0u;
                    buffer_frame_states.Update(pair.first,state);
                }
            }
        }

        ClearPendingState();
    }

    void FramePassScheduler::NoteAttachmentFinalLayout(const FramePassTextureHandle texture,
                                                       const VkImageLayout layout)
    {
        if(!texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount()))
            return;

        // R2：录制期只写 pending；发布点在 PublishCommittedState。
        EnsurePendingAttachmentSlot(texture.index);

        AttachmentFrameState &state = pending_attachment_states[texture.index];
        state.final_layout = layout;
        state.has_final    = 1u;
        has_pending_state  = true;
    }

    bool FramePassScheduler::GetAttachmentFinalLayout(const FramePassTextureHandle texture,
                                                      VkImageLayout &layout) const
    {
        if(!texture.IsValid())
            return false;

        // 帧内链接优先看 pending（同一帧后续 pass 必须看到前面 pass 的真实收尾）；
        // 跨帧前提只看已发布的 committed。
        if(texture.index<static_cast<uint32_t>(pending_attachment_states.GetCount()))
        {
            const AttachmentFrameState &pending = pending_attachment_states[texture.index];
            if(pending.has_final)
            {
                layout = pending.final_layout;
                return true;
            }
        }

        if(texture.index>=static_cast<uint32_t>(attachment_states.GetCount()))
            return false;

        const AttachmentFrameState &state = attachment_states[texture.index];

        if(!state.has_final)
            return false;

        layout = state.final_layout;
        return true;
    }

    bool FramePassScheduler::GetAttachmentInitialState(const FramePassTextureHandle texture,
                                                       const VkImageLayout declared_initial_layout,
                                                       FramePassResourceState &state) const
    {
        if(!texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount()))
            return false;

        VkImageLayout initial = declared_initial_layout;

        // 显式来源：优先使用跨帧记录的收尾布局；没有历史时用调用方声明的初态。
        // 绝不读取 textures[i].state —— 那是 legacy 单状态模型，接管后不可依赖。
        if(!GetAttachmentFinalLayout(texture,initial))
            initial = declared_initial_layout;

        state = InitialTextureState(initial);
        return true;
    }

    bool FramePassScheduler::GetAttachmentFrameLayout(::hgl::render::vulkan::Texture2D *texture,
                                                      VkImageLayout &layout)
    {
        if(!texture)
            return false;

        VkImage image = texture->GetImage();

        for(uint32_t i=0;i<static_cast<uint32_t>(textures.GetCount());++i)
        {
            if(textures[i].texture != texture)
                continue;

            // C5：对象换代（resize / recreate / 重新分配 image）后，之前记录的收尾
            // 布局属于旧 VkImage，继续消费就是假前提 ⇒ 作废历史并显式判为 UNKNOWN。
            if(image != VK_NULL_HANDLE && textures[i].image_key != VK_NULL_HANDLE
             && textures[i].image_key != image)
            {
                textures[i].image_key = image;

                if(i<static_cast<uint32_t>(attachment_states.GetCount()))
                    attachment_states[i].has_final = 0u;
                if(i<static_cast<uint32_t>(pending_attachment_states.GetCount()))
                    pending_attachment_states[i].has_final = 0u;

                ++attachment_layout_unknown_count;
                return false;
            }

            if(i<static_cast<uint32_t>(pending_attachment_states.GetCount())
             && pending_attachment_states[i].has_final)
            {
                layout = pending_attachment_states[i].final_layout;
                return true;
            }

            if(i<static_cast<uint32_t>(attachment_states.GetCount())
             && attachment_states[i].has_final)
            {
                layout = attachment_states[i].final_layout;
                return true;
            }

            // 没有历史，但首次登记时声明过初态：那仍是「帧边界声明」，不是对象实时值。
            if(i<static_cast<uint32_t>(attachment_states.GetCount())
             && attachment_states[i].declared_initial != VK_IMAGE_LAYOUT_UNDEFINED)
            {
                layout = attachment_states[i].declared_initial;
                return true;
            }

            ++attachment_layout_unknown_count;
            return false;
        }

        // 本帧从未跟踪过该资源：没有快照可言，调用方需要在 TrackTexture 时显式声明初态。
        ++attachment_layout_unknown_count;
        return false;
    }

    void FramePassScheduler::NoteBufferFinalLayout(::hgl::render::vulkan::Buffer *buffer,
                                                   const VkPipelineStageFlags2 stage,
                                                   const VkAccessFlags2 access)
    {
        if(!buffer)
            return;

        NoteBufferFinalLayout(buffer->GetBuffer(),stage,access);
    }

    void FramePassScheduler::NoteBufferFinalLayout(const VkBuffer buffer,
                                                   const VkPipelineStageFlags2 stage,
                                                   const VkAccessFlags2 access)
    {
        if(buffer==VK_NULL_HANDLE)
            return;

        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer));

        BufferFrameState state;
        state.stage       = stage;
        state.access      = access;
        state.has_history = 1u;

        // R2：录制期只写 pending；发布点在 PublishCommittedState。
        if(pending_buffer_frame_states.ContainsKey(key))
            pending_buffer_frame_states.Update(key,state);
        else
            pending_buffer_frame_states.Add(key,state);
        has_pending_state = true;
    }

    bool FramePassScheduler::GetBufferFinalLayout(const VkBuffer buffer,
                                                  VkPipelineStageFlags2 &stage,
                                                  VkAccessFlags2 &access) const
    {
        if(buffer==VK_NULL_HANDLE)
            return false;

        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer));

        BufferFrameState state;

        // 帧内链接优先 pending；跨帧前提只认已发布 committed。
        if(pending_buffer_frame_states.Get(key,state) && state.has_history)
        {
            stage  = state.stage;
            access = state.access;
            return true;
        }

        if(!buffer_frame_states.Get(key,state) || !state.has_history)
            return false;

        stage  = state.stage;
        access = state.access;
        return true;
    }

    bool FramePassScheduler::DeclareShadowBufferRead(::hgl::render::vulkan::Buffer *buffer,
                                                     const uint64_t offset,
                                                     const uint64_t size,
                                                     const VkPipelineStageFlags2 stage,
                                                     const VkAccessFlags2 access)
    {
        if(!buffer)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid shadow buffer read declaration");
            return false;
        }

        // 同 DeclareShadowBuffer：先按生产者身份登记，再走原生重载做声明。
        EnsureBufferHandle(buffer->GetBuffer(),
                           static_cast<uint64_t>(buffer->GetBufferSize()),
                           ::hgl::render::vulkan::MakeResourceIdentity(buffer->GetObjectHandle()));

        return DeclareShadowBufferRead(buffer->GetBuffer(),
                                       static_cast<uint64_t>(buffer->GetBufferSize()),
                                       offset,size,stage,access);
    }

    bool FramePassScheduler::DeclareShadowBufferRead(const VkBuffer native,
                                                     const uint64_t byte_size,
                                                     const uint64_t offset,
                                                     const uint64_t size,
                                                     const VkPipelineStageFlags2 stage,
                                                     const VkAccessFlags2 access)
    {
        if(!collecting_setup || native==VK_NULL_HANDLE || byte_size==0
         || stage==VK_PIPELINE_STAGE_2_NONE)
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Invalid shadow buffer read declaration");
            return false;
        }

        // 读声明只允许读访问位：误带写位说明调用方想声明写，应走 DeclareShadowBuffer。
        if(!IsReadOnlyAccess(access))
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Shadow buffer read declaration must not carry write access");
            return false;
        }

        uint64_t resolved_offset = 0;
        uint64_t resolved_size = 0;

        if(!ResolveBufferRange(byte_size,offset,size,resolved_offset,resolved_size))
        {
            MLogErrorF(ECSRender,"[FramePassScheduler] Shadow buffer read declaration exceeds the resource");
            return false;
        }

        EnsureBufferHandle(native,byte_size);

        BufferUse use;
        use.group_index = 0;
        use.buffer = native;
        use.offset = resolved_offset;
        use.size = resolved_size;
        use.stage = stage;
        use.access = access;
        use.intent = ::hgl::render::vulkan::SyncAccessIntent::Read;
        use.discard = false;

        shadow_buffer_uses.Add(use);
        return true;
    }

    bool FramePassScheduler::IsAutoAttachment(const uint32_t texture_index) const
    {
        // 自动模式接管全部已跟踪的 image 附件（color/depth），buffer 仍走 legacy。
        return texture_index<static_cast<uint32_t>(textures.GetCount());
    }

    bool FramePassScheduler::BuildAutomaticPlan()
    {
        auto_builder.Reset();
        auto_builder.SetRegistry(&sync_registry);
        auto_barrier_pass.Clear();
        auto_attachment_index.Clear();
        auto_status = ::hgl::render::vulkan::SyncPlanStatus::Ok;

        // 1. 显式初态：来自跨帧收尾布局 + 调用方声明的初始布局，绝不读 legacy record.state。
        for(int i=0;i<textures.GetCount();++i)
        {
            const uint32_t index = static_cast<uint32_t>(i);
            const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(index);

            if(!handle.IsValid())
                continue;

            VkImageLayout declared = VK_IMAGE_LAYOUT_UNDEFINED;
            if(index<static_cast<uint32_t>(attachment_states.GetCount()))
                declared = attachment_states[index].declared_initial;

            FramePassResourceState initial;
            if(!GetAttachmentInitialState({index},declared,initial))
                continue;

            auto_builder.SetInitialImageState(handle,initial.layout,initial.stage,initial.access);
            auto_attachment_index.Add(index);
        }

        // 2a. S5：HZB 等经 device-address 访问的 buffer，其初态来自跨帧回写。
        //     首帧无历史 ⇒ 由 discard 处理（写声明已带 discard），这里只补有历史的情形。
        //     只登记影子声明里出现过的 buffer，不碰 legacy buffer_states。
        for(int i=0;i<shadow_buffer_uses.GetCount();++i)
        {
            const BufferUse &use = shadow_buffer_uses[i];
            const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer));

            uint64_t byte_size = 0;
            buffer_sizes.Get(key,byte_size);
            if(byte_size==0)
                continue;

            const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);
            if(!handle.IsValid())
                continue;

            VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2 access = VK_ACCESS_2_NONE;

            if(GetBufferFinalLayout(use.buffer,stage,access))
                auto_builder.SetInitialBufferState(handle,stage,access);
        }

        // 2b. 附件 image 与声明的 HZB buffer 都由规划器接管；其余 buffer 的 legacy
        //     依赖仍留在 ApplyPassResources，不参与本计划。
        ValueArray<uint32_t> use_pass;

        for(uint32_t p=0;p<static_cast<uint32_t>(passes.GetCount());++p)
        {
            const ScheduledPass &pass = passes[p];
            uint32_t order = 0;

            for(uint32_t i=0;i<pass.texture_use_count;++i)
            {
                const TextureUse &use = texture_uses[pass.texture_use_begin+i];
                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);
                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;

                auto_builder.AddUse(planned);
                use_pass.Add(p);
            }

            // 影子声明里的 image（HZB 的 depth 精确范围）也要纳入，否则深度依赖会缺边。
            for(uint32_t i=0;i<pass.shadow_texture_use_count;++i)
            {
                const TextureUse &use = shadow_texture_uses[pass.shadow_texture_use_begin+i];
                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);
                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;

                auto_builder.AddUse(planned);
                use_pass.Add(p);
            }

            // S5：HZB buffer 的写/读声明（HZB 构建 pass 与 cull pass 各一条）。
            for(uint32_t i=0;i<pass.shadow_buffer_use_count;++i)
            {
                const BufferUse &use = shadow_buffer_uses[pass.shadow_buffer_use_begin+i];
                const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer));

                uint64_t byte_size = 0;
                buffer_sizes.Get(key,byte_size);
                if(byte_size==0)
                    continue;

                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);
                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource      = handle;
                planned.pass_index    = p;
                planned.order         = order++;
                planned.intent        = use.intent;
                planned.stage         = use.stage;
                planned.access        = use.access;
                planned.buffer_offset = use.offset;
                planned.buffer_size   = use.size;
                planned.discard       = use.discard;
                planned.origin        = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;

                auto_builder.AddUse(planned);
                use_pass.Add(p);
            }
        }
        auto_status = auto_builder.Build();

        const ValueArray<::hgl::render::vulkan::SyncPlanBarrier> &barriers = auto_builder.GetBarriers();
        auto_barrier_pass.Resize(barriers.GetCount());

        for(int i=0;i<barriers.GetCount();++i)
        {
            const uint32_t consumer = barriers[i].consumer_use;
            auto_barrier_pass[i] = consumer<static_cast<uint32_t>(use_pass.GetCount())
                                 ? use_pass[consumer]
                                 : 0xFFFFFFFFu;
        }

        return auto_status==::hgl::render::vulkan::SyncPlanStatus::Ok;
    }

    /*
     * 批次 C3：把 doc/resource-sync-mrt-edge-ledger.md §4 的回退白名单变成代码判据。
     *
     * 台账规定 M-02 / M-03 / M-04（附件布局边）在 automatic 生效时必须由计划器**独占**：
     * 一部分附件由 automatic 发屏障、另一部分仍由 legacy 发，就是文档禁止的「半接管」。
     * 但 `BuildAutomaticPlan()` 只在句柄注册成功时把附件写进 `auto_attachment_index`，
     * 所以「计划构建成功」并不等价于「覆盖面完整」，这里显式补齐这一步。
     *
     * 白名单里允许保持 legacy 的边（M-01 acquire、M-05 每帧 discard 的 buffer、
     * M-08 present、M-09 fence、O-01/O-02/O-05、C-01..C-03）都不属于附件布局边，
     * 因此不需要计划器覆盖，也不在这里报错。
     *
     * M-10（采样器隐式读）永远是 `unknown`：CPU 侧无法证明，也**不得**因为某帧
     * automatic 成功就被视为已覆盖 —— 这里不去伪造判据，只在单元测试里锁住它的状态。
     */
    FramePassScheduler::FrameSyncFallbackReason FramePassScheduler::AuditAutomaticScope() const
    {
        // 需要计划器覆盖 = 本帧真的出现在同步声明里（pass 附件或显式 UseTexture/影子声明）。
        // 逐条核对它是否进了 auto_attachment_index；漏一条就意味着该附件的布局边会被
        // 拆成「automatic 管一半、legacy 管一半」，正是台账禁止的半接管。
        auto covered = [&](const uint32_t index)
        {
            for(int k=0;k<auto_attachment_index.GetCount();++k)
                if(auto_attachment_index[k]==index)
                    return true;
            return false;
        };

        auto audit = [&](const char *kind,uint32_t index) -> FrameSyncFallbackReason
        {
            if(covered(index))
                return FrameSyncFallbackReason::None;

            // 缺的就是 M-02（附件初态登记）：它属计划器独占、不在回退白名单内，
            // 因此只能拒绝 automatic，不能留给 legacy 发半套屏障。
            MLogWarningF(ECSRender,"[FramePassScheduler] {} texture use {} has edge {} ({}) outside planner coverage",
                        kind,
                        index,
                        FixedSyncEdgeName(FixedSyncEdge::M02_AttachmentInitialLayout),
                        FixedSyncEdgeStateName(GetFixedSyncEdgeState(FixedSyncEdge::M02_AttachmentInitialLayout)));
            return FrameSyncFallbackReason::ScopeViolation;
        };

        for(int i=0;i<texture_uses.GetCount();++i)
        {
            const FrameSyncFallbackReason reason = audit("declared",texture_uses[i].texture_index);
            if(reason != FrameSyncFallbackReason::None)
                return reason;
        }

        for(int i=0;i<shadow_texture_uses.GetCount();++i)
        {
            const FrameSyncFallbackReason reason = audit("shadow",shadow_texture_uses[i].texture_index);
            if(reason != FrameSyncFallbackReason::None)
                return reason;
        }

        return FrameSyncFallbackReason::None;
    }

    bool FramePassScheduler::ApplyAutomaticBarriers(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                       const uint32_t pass_index)
    {
        // C2 不变量：影子模式（shadow_enabled 且 auto_enabled==false）的产出只用于对照，
        // 任何把它接到命令缓冲的路径都是「影子注入」。这里显式拒绝并计数，使
        // 「影子零注入」成为可断言的事实而不是口头约定（计数应恒为 0）。
        if(!auto_enabled)
        {
            if(shadow_enabled)
                ++shadow_injection_refusals;
            return false;
        }

        if(!cmd || auto_status!=::hgl::render::vulkan::SyncPlanStatus::Ok)
            return false;

        const ValueArray<::hgl::render::vulkan::SyncPlanBarrier> &barriers = auto_builder.GetBarriers();

        ValueArray<VkImageMemoryBarrier2> image_barriers;
        ValueArray<VkBufferMemoryBarrier2> buffer_barriers;
        ValueArray<VkMemoryBarrier2> memory_barriers;

        for(int i=0;i<barriers.GetCount();++i)
        {
            const ::hgl::render::vulkan::SyncPlanBarrier &barrier = barriers[i];

            if(auto_barrier_pass[i]!=pass_index)
                continue;

            if(barrier.is_image)
            {
                image_barriers.Add(barrier.image);
                continue;
            }

            const VkBufferMemoryBarrier2 &buffer_barrier = barrier.buffer;

            if(buffer_barrier_merge_enabled
               && buffer_barrier.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED
               && buffer_barrier.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED)
            {
                bool merged = false;
                const int memory_count = memory_barriers.GetCount();
                for(int m=0;m<memory_count;++m)
                {
                    VkMemoryBarrier2 &memory = memory_barriers[m];
                    if(memory.srcStageMask == buffer_barrier.srcStageMask
                       && memory.dstStageMask == buffer_barrier.dstStageMask)
                    {
                        memory.srcAccessMask |= buffer_barrier.srcAccessMask;
                        memory.dstAccessMask |= buffer_barrier.dstAccessMask;
                        merged = true;
                        break;
                    }
                }

                if(!merged)
                {
                    VkMemoryBarrier2 memory{};
                    memory.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
                    memory.srcStageMask = buffer_barrier.srcStageMask;
                    memory.srcAccessMask = buffer_barrier.srcAccessMask;
                    memory.dstStageMask = buffer_barrier.dstStageMask;
                    memory.dstAccessMask = buffer_barrier.dstAccessMask;
                    memory_barriers.Add(memory);
                }
            }
            else
            {
                buffer_barriers.Add(buffer_barrier);
            }
        }

        if(image_barriers.GetCount()==0
           && buffer_barriers.GetCount()==0
           && memory_barriers.GetCount()==0)
            return true;

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = static_cast<uint32_t>(image_barriers.GetCount());
        dependency.pImageMemoryBarriers = image_barriers.GetData();
        dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(buffer_barriers.GetCount());
        dependency.pBufferMemoryBarriers = buffer_barriers.GetData();
        dependency.memoryBarrierCount = static_cast<uint32_t>(memory_barriers.GetCount());
        dependency.pMemoryBarriers = memory_barriers.GetData();
        cmd->PipelineBarrier2(dependency);
        return true;
    }

    bool FramePassScheduler::BuildShadowPlan()
    {
        shadow_builder.Reset();
        shadow_builder.SetRegistry(&sync_registry);
        shadow_status = ::hgl::render::vulkan::SyncPlanStatus::Ok;

        // 1. 初始状态：沿用 legacy 记录里的"上一帧收尾状态"。
        for(int i=0;i<textures.GetCount();++i)
        {
            const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(static_cast<uint32_t>(i));

            if(!handle.IsValid())
                continue;

            const FramePassResourceState &state = textures[i].state;

            shadow_builder.SetInitialImageState(handle,state.layout,state.stage,state.access);
        }

        for(int i=0;i<buffer_states.GetCount();++i)
        {
            const VkBuffer native = buffer_states[i].buffer;
            const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(native));

            uint64_t byte_size = 0;
            buffer_sizes.Get(key,byte_size);

            if(byte_size==0)
                continue;

            const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureBufferHandle(native,byte_size);

            if(!handle.IsValid())
                continue;

            const FramePassResourceState &state = buffer_states[i].state;
            shadow_builder.SetInitialBufferState(handle,state.stage,state.access);
        }

        // 2. 按 pass 顺序灌入声明；legacy 的附件/HZB 声明与影子声明一起构成完整输入。
        for(uint32_t p=0;p<static_cast<uint32_t>(passes.GetCount());++p)
        {
            const ScheduledPass &pass = passes[p];
            uint32_t order = 0;

            for(uint32_t i=0;i<pass.texture_use_count;++i)
            {
                const TextureUse &use = texture_uses[pass.texture_use_begin+i];
                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);

                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;
                shadow_builder.AddUse(planned);
            }

            for(uint32_t i=0;i<pass.buffer_use_count;++i)
            {
                const BufferUse &use = buffer_uses[pass.buffer_use_begin+i];
                const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer));

                uint64_t byte_size = 0;
                buffer_sizes.Get(key,byte_size);

                if(byte_size==0)
                    continue;

                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);

                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource      = handle;
                planned.pass_index    = p;
                planned.order         = order++;
                planned.intent        = use.intent;
                planned.stage         = use.stage;
                planned.access        = use.access;
                planned.buffer_offset = use.offset;
                planned.buffer_size   = use.size;
                planned.origin        = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;
                shadow_builder.AddUse(planned);
            }

            for(uint32_t i=0;i<pass.shadow_texture_use_count;++i)
            {
                const TextureUse &use = shadow_texture_uses[pass.shadow_texture_use_begin+i];
                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);

                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;
                shadow_builder.AddUse(planned);
            }

            for(uint32_t i=0;i<pass.shadow_buffer_use_count;++i)
            {
                const BufferUse &use = shadow_buffer_uses[pass.shadow_buffer_use_begin+i];
                const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer));

                uint64_t byte_size = 0;
                buffer_sizes.Get(key,byte_size);

                if(byte_size==0)
                    continue;

                const ::hgl::render::vulkan::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);

                if(!handle.IsValid())
                    continue;

                ::hgl::render::vulkan::SyncResourceUse planned;
                planned.resource      = handle;
                planned.pass_index    = p;
                planned.order         = order++;
                planned.intent        = use.intent;
                planned.stage         = use.stage;
                planned.access        = use.access;
                planned.buffer_offset = use.offset;
                planned.buffer_size   = use.size;
                planned.discard       = use.discard;
                planned.origin        = ::hgl::render::vulkan::SyncBarrierOrigin::Automatic;
                shadow_builder.AddUse(planned);
            }
        }

        shadow_status = shadow_builder.Build();
        return true;
    }

    bool FramePassScheduler::Execute(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if(!cmd || !cmd->IsBegin() || collecting_setup)
        {
            // 尚未发出任何命令：不算作废，调用方修正前置条件后可重试。
            last_pass_abort_reason = collecting_setup
                ? FrameTransactionAbortReason::SetupNotClosed
                : FrameTransactionAbortReason::NullCommandBuffer;
            MLogErrorF(ECSRender,"[FramePassScheduler] Execute requires a recording command buffer and a closed setup phase ({})",
                      FrameTransactionAbortReasonName(last_pass_abort_reason));
            return false;
        }

        if(frame_transaction_state == FrameTransactionState::Aborted ||
           frame_transaction_state == FrameTransactionState::Completed)
        {
            // 本帧已发过命令（或已中途失败）。同一帧内再次 Execute 会把两批前提
            // 混进同一个命令缓冲（半帧切换），必须显式 ResetFrame 开启新帧。
            AbortFrameTransaction(FrameTransactionAbortReason::ReentryWithoutReset);
            MLogErrorF(ECSRender,"[FramePassScheduler] Execute called twice without ResetFrame; frame transaction aborted");
            return false;
        }

        // Compute passes may follow the final draw; finalize the last graphics target
        // before those passes instead of leaving its swapchain image unpresentable.
        int32_t last_graphics_pass = -1;
        for(int32_t i=0;i<passes.GetCount();++i)
            if(passes[i].type==PassType::Graphics)
                last_graphics_pass = i;

        // S3/S4：automatic 优先，且与 shadow 互斥。auto 只算附件计划，且会接管附件 barrier。
        // 前提取自帧边界冻结的策略快照（不再每帧热读调试通道，见 ResetFrame）。
        if(!frame_sync_policy.frozen)
        {
            // 未经帧边界就直接 Execute 的调用方：补播种一次并留痕，行为与旧版等价。
            MLogWarningF(ECSRender,"[FramePassScheduler] Execute called without ResetFrame; seeding sync policy");
            SeedFrameSyncPolicy();
        }

        auto_enabled   = frame_sync_policy.auto_enabled;
        shadow_enabled = frame_sync_policy.shadow_enabled;

        // 从这一行起本帧开始发命令，之后任何失败都必须走 AbortFrameTransaction。
        frame_transaction_state = FrameTransactionState::Emitting;

        if(auto_enabled)
        {
            if(!BuildAutomaticPlan())
            {
                // 计划不完整：本帧整帧回退 legacy，避免半接管。
                frame_sync_fallback_reason = FrameSyncFallbackReason::PlanIncomplete;
                MLogWarningF(ECSRender,"[FramePassScheduler] automatic plan failed status={}; falling back to legacy",
                            static_cast<int>(auto_status));
                auto_enabled = false;
            }
            else
            {
                // 批次 C3：计划「成功」不等于覆盖完整。回退白名单（台账 §4）规定了
                // 哪些 legacy 边是已证明的；白名单之外、又没被计划器接管的边会造成
                // 半接管，因此这里逐条核对覆盖面，不合格同样整帧回退并记录结构化原因。
                const FrameSyncFallbackReason violation = AuditAutomaticScope();
                if(violation != FrameSyncFallbackReason::None)
                {
                    frame_sync_fallback_reason = violation;
                    MLogWarningF(ECSRender,"[FramePassScheduler] automatic refused by edge whitelist reason={}; falling back to legacy",
                                FrameSyncFallbackReasonName(violation));
                    auto_enabled = false;
                }
            }
        }

        if(shadow_enabled)
            BuildShadowPlan();

        for(int i=0;i<passes.GetCount();++i)
        {
            if(!ExecutePass(cmd,passes[i],static_cast<uint32_t>(i),i==last_graphics_pass))
            {
                // 缺口 G1：已发出的命令无法撤回 ⇒ 作废整帧同步事实，且不再执行后续 pass。
                AbortFrameTransaction(last_pass_abort_reason != FrameTransactionAbortReason::None
                    ? last_pass_abort_reason : FrameTransactionAbortReason::ApplyResourcesFailed);
                return false;
            }
        }

        if(last_graphics_pass >= 0)
        {
            const ScheduledPass &last_pass = passes[last_graphics_pass];
            if(last_pass.render_target && last_pass.render_target->IsSwapchain())
            {
                cmd->TransitionSwapchainToPresent(last_pass.render_target);

                const uint32_t color_count = last_pass.render_target->GetColorCount();
                for(uint32_t color=0;color<color_count;++color)
                {
                    ::hgl::render::vulkan::Texture2D *texture = last_pass.render_target->GetColorTexture(color);
                    for(int i=0;i<textures.GetCount();++i)
                        if(textures[i].texture==texture)
                            textures[i].state = InitialTextureState(texture->GetImageLayout());
                }

                ::hgl::render::vulkan::Texture2D *depth = last_pass.render_target->hasDepth()
                                        ? last_pass.render_target->GetDepthTexture()
                                        : nullptr;
                if(depth)
                    for(int i=0;i<textures.GetCount();++i)
                        if(textures[i].texture==depth)
                            textures[i].state = InitialTextureState(depth->GetImageLayout());
            }
        }

        // S4：帧末回写附件收尾布局，作为下一帧 automatic 模式的显式初态。
        // 此时 EndRenderingPresent / TransitionSwapchainToPresent 都已更新 SetImageLayout，
        // 因此 GetImageLayout() 就是本帧真实收尾布局。
        //
        // S7：回写**不**受 auto_enabled 门控。计划失败回退 legacy 的那一帧也会真实
        // 改变 GPU 布局（ApplyPassResources 仍 SetImageLayout + 发手动屏障）；若跳过
        // 回写，下一帧 automatic 会读到上一帧 auto 成功时的过期收尾布局，违反
        // "回退前后状态必须隔离"。跨帧状态只在 auto 模式被消费，legacy 帧回写无害。
        for(int i=0;i<textures.GetCount();++i)
        {
            ::hgl::render::vulkan::Texture2D *texture = textures[i].texture;
            if(!texture || !texture->GetImage())
                continue;

            NoteAttachmentFinalLayout({static_cast<uint32_t>(i)},texture->GetImageLayout());
        }

        // S5：HZB 等影子声明过的 buffer，本帧以 compute 写结束 ⇒ 下一帧读者要等它。
        // 只回写有写声明的 buffer，避免把只读缓冲误记成写者。
        // 与附件同理：回写不依赖 auto_enabled，legacy 帧的写者同样真实。
        for(int i=0;i<shadow_buffer_uses.GetCount();++i)
        {
            const BufferUse &use = shadow_buffer_uses[i];

            if(use.intent==::hgl::render::vulkan::SyncAccessIntent::Read)
                continue;

            NoteBufferFinalLayout(use.buffer,use.stage,use.access);
        }

        // 全部 pass 正常发完：本帧进入 Completed，下一次 ResetFrame 之前不得再次 Execute。
        frame_transaction_state = FrameTransactionState::Completed;
        return true;
    }
}
