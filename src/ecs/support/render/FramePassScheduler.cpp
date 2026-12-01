#include<hgl/ecs/support/render/FramePassScheduler.h>
#include<hgl/vk/VKSyncTrace.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/log/Log.h>
#include<hgl/vk/VKQueryProfiler.h>
#include<hgl/common/DebugChannel.h>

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

            graph::SyncResourceRegistry *registry =
                reinterpret_cast<graph::SyncResourceRegistry*>(context);
            if(!registry)
                return;

            const graph::SyncResourceDesc *desc = registry->FindByNative(
                native, static_cast<graph::SyncResourceKind>(resource_kind));

            if(desc)
            {
                *out_id = desc->id;
                *out_generation = desc->generation;
            }
        }
    }

    FramePassScheduler::~FramePassScheduler()
    {
        DetachSyncTraceIdentity();
    }

    void FramePassScheduler::AttachSyncTraceIdentity()
    {
        graph::SyncTrace::SetIdentityResolver(TraceSyncIdentityResolver,
                                              &sync_registry,
                                              this);
    }

    void FramePassScheduler::DetachSyncTraceIdentity()
    {
        graph::SyncTrace::SetIdentityResolver(nullptr, nullptr, this);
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
            graph::Texture2D *texture = textures[i].texture;

            if(!texture)
                continue;

            graph::SyncResourceHandle handle;
            if(texture_handles.Get(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texture)),handle))
                sync_registry.Destroy(handle);
        }

        for(int i=0;i<buffer_states.GetCount();++i)
        {
            graph::SyncResourceHandle handle;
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

    graph::SyncResourceHandle FramePassScheduler::EnsureTextureHandle(const uint32_t texture_index)
    {
        if(texture_index>=static_cast<uint32_t>(textures.GetCount()))
            return {};

        graph::Texture2D *texture = textures[texture_index].texture;

        if(!texture || !texture->GetImage())
            return {};

        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texture));

        graph::SyncResourceHandle handle;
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

    graph::SyncResourceHandle FramePassScheduler::EnsureBufferHandle(const VkBuffer buffer,
                                                                     const uint64_t byte_size)
    {
        if(buffer==VK_NULL_HANDLE)
            return {};

        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer));

        graph::SyncResourceHandle handle;
        uint64_t known_size = 0;

        if(buffer_handles.Get(key,handle))
        {
            buffer_sizes.Get(key,known_size);

            if(sync_registry.IsValid(handle) && known_size==byte_size)
                return handle;

            // 尺寸变化或身份已作废：重建身份，避免用旧范围做校验。
            if(sync_registry.IsValid(handle))
                sync_registry.Destroy(handle);
        }

        handle = sync_registry.RegisterBuffer(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buffer)),
            byte_size);

        if(!handle.IsValid())
            return {};

        buffer_handles.Add(key,handle);
        buffer_sizes.Add(key,byte_size);
        return handle;
    }

    FramePassTextureHandle FramePassScheduler::TrackTexture(graph::Texture2D *texture)
    {
        return TrackTexture(texture,texture ? texture->GetImageLayout() : VK_IMAGE_LAYOUT_UNDEFINED);
    }

    FramePassTextureHandle FramePassScheduler::TrackTexture(graph::Texture2D *texture,
                                                             const VkImageLayout initial_layout)
    {
        if(!texture || !texture->GetImage())
        {
            GLogError("[FramePassScheduler] Cannot track a null or uninitialized texture");
            return {};
        }

        for(uint32_t i=0;i<static_cast<uint32_t>(textures.GetCount());++i)
            if(textures[i].texture==texture)
                return {i};

        TextureRecord record;
        record.texture = texture;
        record.state = InitialTextureState(initial_layout);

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
            GLogError("[FramePassScheduler] Invalid texture use declaration");
            return false;
        }

        return UseTexture(texture,stage,access,layout,DefaultImageRange(texture.index),false);
    }

    graph::SyncImageSubresource FramePassScheduler::DefaultImageRange(const uint32_t texture_index) const
    {
        graph::SyncImageSubresource range;

        if(texture_index<static_cast<uint32_t>(textures.GetCount()))
        {
            graph::Texture2D *texture = textures[texture_index].texture;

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
                                        const graph::SyncImageSubresource &range,
                                        const bool discard)
    {
        if(!collecting_setup || !texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount())
         || stage==VK_PIPELINE_STAGE_2_NONE
         || layout==VK_IMAGE_LAYOUT_UNDEFINED
         || range.level_count==0 || range.layer_count==0)
        {
            GLogError("[FramePassScheduler] Invalid texture use declaration");
            return false;
        }

        graph::Texture2D *tracked = textures[texture.index].texture;

        if(tracked)
        {
            // Texture2D 单 layer；真实 layer 维度由 Texture2DArray 提供，本层暂不跟踪。
            constexpr uint32_t layer_limit = 1u;

            if(range.aspect==0 || (range.aspect & ~tracked->GetAspect())!=0
            || range.base_mip + range.level_count > tracked->GetMipLevel()
            || range.base_layer + range.layer_count > layer_limit)
            {
                GLogError("[FramePassScheduler] Texture use range is not a subset of the resource");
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
        const graph::SyncAccessIntent intent = write
                                             ? (read ? graph::SyncAccessIntent::ReadWrite
                                                     : graph::SyncAccessIntent::Write)
                                             : graph::SyncAccessIntent::Read;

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
                GLogError("[FramePassScheduler] One pass declares incompatible layouts for a texture");
                return false;
            }

            existing.state.stage |= stage;
            existing.state.access |= access;
            existing.intent = (existing.intent==graph::SyncAccessIntent::Read
                            && intent!=graph::SyncAccessIntent::Read)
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
                                            graph::DeviceBuffer *buffer,
                                            const uint64_t offset,
                                            const uint64_t size,
                                            const VkPipelineStageFlags2 stage,
                                            const VkAccessFlags2 access)
    {
        if(!buffer)
        {
            GLogError("[FramePassScheduler] Invalid buffer group use declaration");
            return false;
        }

        // 从 DeviceBuffer 拿到真实容量：登记身份与归一化 size 都要用它。
        const VkBuffer native = buffer->GetBuffer();
        const uint64_t byte_size = static_cast<uint64_t>(buffer->GetBufferSize());

        EnsureBufferHandle(native,byte_size);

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
            GLogError("[FramePassScheduler] Invalid buffer group use declaration");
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
        const graph::SyncAccessIntent intent = write
                                             ? (read ? graph::SyncAccessIntent::ReadWrite
                                                     : graph::SyncAccessIntent::Write)
                                             : graph::SyncAccessIntent::Read;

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

            if(existing.intent==graph::SyncAccessIntent::Read
            && intent!=graph::SyncAccessIntent::Read)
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
            GLogError("[FramePassScheduler] Cannot add a nested pass or a pass without a name");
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
            GLogError("[FramePassScheduler] Resource setup failed for pass '%s'",pass.name);
            return false;
        }

        pass.texture_use_count = static_cast<uint32_t>(texture_uses.GetCount()) - pass.texture_use_begin;
        pass.buffer_use_count = static_cast<uint32_t>(buffer_uses.GetCount()) - pass.buffer_use_begin;
        pass.shadow_texture_use_count = static_cast<uint32_t>(shadow_texture_uses.GetCount()) - pass.shadow_texture_use_begin;
        pass.shadow_buffer_use_count = static_cast<uint32_t>(shadow_buffer_uses.GetCount()) - pass.shadow_buffer_use_begin;
        passes.Add(pass);
        return true;
    }

    bool FramePassScheduler::DeclareShadowTexture(const FramePassTextureHandle texture,
                                                  const VkPipelineStageFlags2 stage,
                                                  const VkAccessFlags2 access,
                                                  const VkImageLayout layout,
                                                  const graph::SyncImageSubresource &range,
                                                  const bool discard)
    {
        if(!collecting_setup || !texture.IsValid()
         || texture.index>=static_cast<uint32_t>(textures.GetCount())
         || stage==VK_PIPELINE_STAGE_2_NONE
         || range.level_count==0 || range.layer_count==0)
        {
            GLogError("[FramePassScheduler] Invalid shadow texture declaration");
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
                   ? graph::SyncAccessIntent::Write
                   : graph::SyncAccessIntent::Read;

        shadow_texture_uses.Add(use);
        return true;
    }

    bool FramePassScheduler::DeclareShadowBuffer(graph::DeviceBuffer *buffer,
                                                 const uint64_t offset,
                                                 const uint64_t size,
                                                 const VkPipelineStageFlags2 stage,
                                                 const VkAccessFlags2 access,
                                                 const bool discard)
    {
        if(!buffer)
        {
            GLogError("[FramePassScheduler] Invalid shadow buffer declaration");
            return false;
        }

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
            GLogError("[FramePassScheduler] Invalid shadow buffer declaration");
            return false;
        }

        const uint64_t resolved_size = size==0 ? byte_size - offset : size;

        if(offset > byte_size || resolved_size==0
        || offset + resolved_size > byte_size)
        {
            GLogError("[FramePassScheduler] Shadow buffer declaration exceeds the resource");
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
                   ? graph::SyncAccessIntent::Write
                   : graph::SyncAccessIntent::Read;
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
            GLogError("[FramePassScheduler] Compute pass requires a name and a record callback");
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
                                             graph::IRenderTarget *render_target,
                                             const graph::RenderPassOptions &options,
                                             PassSetupFn setup,
                                             GraphicsRecordFn record,
                                             void *user_data)
    {
        if(!name || !render_target || !record)
        {
            GLogError("[FramePassScheduler] Graphics pass requires a name, target, and record callback");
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

    bool FramePassScheduler::ApplyPassResources(graph::RenderCmdBuffer *cmd,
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
        if(!graph::SyncTrace::IsEnabled())
            return;

        // R7：采集开启时把身份解析器绑定到本调度器（所有者令牌见 AttachSyncTraceIdentity）。
        // 析构只解除自身绑定；世界切换后旧调度器不会清掉新调度器的绑定，无有效 registry
        // 时 barrier 身份保持 unknown，绝不复用旧身份或解引用悬空指针。
        AttachSyncTraceIdentity();

        // read_write 角色统一在这里推导一次；SyncTrace 不再重算，避免两处规则漂移。
        // R9：分类逻辑收敛到 graph::ClassifySyncAccess（VKSyncTrace.h），可直接单测。
        auto make_access = [](const VkAccessFlags2 access) -> uint32_t
        {
            return graph::ClassifySyncAccess(access);
        };

        auto emit_texture = [&](const TextureUse &use)
        {
            const graph::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);
            if(!handle.IsValid())
                return;

            const graph::SyncResourceDesc *desc = sync_registry.Get(handle);

            graph::SyncUseRecord record;
            record.resource_id        = desc ? desc->id : 0u;
            record.generation         = handle.generation;
            record.stage_mask         = use.state.stage;
            record.access_mask        = use.state.access;
            record.resource_kind      = static_cast<uint32_t>(graph::SyncResourceKind::Image);
            record.aspect_mask        = use.range.aspect;
            record.base_mip           = use.range.base_mip;
            record.level_count        = use.range.level_count;
            record.base_layer         = use.range.base_layer;
            record.layer_count        = use.range.layer_count;
            record.layout             = static_cast<uint32_t>(use.state.layout);
            record.read_write         = make_access(use.state.access);
            record.declaration_source = static_cast<uint32_t>(graph::SyncDeclarationSource::Declared);
            if(!desc)
                record.flags |= graph::kSyncEventIdentityUnknown;

            graph::SyncTrace::RecordUse(record);
        };

        auto emit_buffer = [&](const BufferUse &use)
        {
            uint64_t byte_size = 0;
            buffer_sizes.Get(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(use.buffer)),byte_size);
            const graph::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);
            if(!handle.IsValid())
                return;

            const graph::SyncResourceDesc *desc = sync_registry.Get(handle);

            graph::SyncUseRecord record;
            record.resource_id        = desc ? desc->id : 0u;
            record.generation         = handle.generation;
            record.offset             = use.offset;
            record.size               = use.size;
            record.stage_mask         = use.stage;
            record.access_mask        = use.access;
            record.resource_kind      = static_cast<uint32_t>(graph::SyncResourceKind::Buffer);
            record.read_write         = make_access(use.access);
            record.declaration_source = static_cast<uint32_t>(graph::SyncDeclarationSource::Declared);
            if(!desc)
                record.flags |= graph::kSyncEventIdentityUnknown;
            if(use.size==VK_WHOLE_SIZE)
                record.flags |= graph::kSyncEventWholeSize;

            graph::SyncTrace::RecordUse(record);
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
    }

    bool FramePassScheduler::ExecutePass(graph::RenderCmdBuffer *cmd,
                                         const ScheduledPass &pass,
                                         const uint32_t pass_index,
                                         const bool finalize_target)
    {
        // 只标注身份与来源：本调度器发出的 barrier 记为 Automatic，
        // pass 回调内部的手工 barrier 保持 Manual。记录不改变任何决策。
        graph::SyncTrace::SetPassIdentity(pass_index,pass.name);
        graph::SyncTrace::SetOrigin(graph::SyncBarrierOrigin::Automatic);

        // S6：先把本 pass 的 use 声明记进 trace，再发 barrier。
        // 顺序决定审计能否把 barrier 归到正确的声明上。
        RecordPassUses(pass,pass_index);

        const bool applied = ApplyPassResources(cmd,pass,pass_index);

        graph::SyncTrace::SetOrigin(graph::SyncBarrierOrigin::Manual);

        if(!applied)
        {
            GLogError("[FramePassScheduler] Resource transition failed for pass '%s'",pass.name);
            graph::SyncTrace::ClearPassIdentity();
            return false;
        }

        if(pass.type==PassType::Compute)
        {
            graph::GpuQueryProfiler *profiler = graph::GpuQueryProfiler::GetActive();
            if(profiler)
                profiler->PassBegin(*cmd,pass.name,0,0);

            const bool record_ok = pass.compute_record && pass.compute_record(cmd,pass.user_data);

            if(profiler)
                profiler->PassEnd(*cmd);

            if(!record_ok)
                GLogError("[FramePassScheduler] Compute recording failed for pass '%s'",pass.name);
            graph::SyncTrace::ClearPassIdentity();
            return record_ok;
        }

        graph::RenderPassOptions options = pass.render_options;
        options.resources_prepared = true;
        if(!cmd->BeginRendering(pass.render_target,&options))
        {
            GLogError("[FramePassScheduler] Could not begin graphics pass '%s'",pass.name);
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
                graph::Texture2D *texture = pass.render_target->GetColorTexture(color);
                for(int i=0;i<textures.GetCount();++i)
                    if(textures[i].texture==texture)
                        textures[i].state = InitialTextureState(texture->GetImageLayout());
            }

            graph::Texture2D *depth = pass.render_target->hasDepth()
                                    ? pass.render_target->GetDepthTexture()
                                    : nullptr;
            if(depth)
                for(int i=0;i<textures.GetCount();++i)
                    if(textures[i].texture==depth)
                        textures[i].state = InitialTextureState(depth->GetImageLayout());
        }

        if(!record_ok)
            GLogError("[FramePassScheduler] Graphics recording failed for pass '%s'",pass.name);
        graph::SyncTrace::ClearPassIdentity();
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

    void FramePassScheduler::NoteBufferFinalLayout(graph::DeviceBuffer *buffer,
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

    bool FramePassScheduler::DeclareShadowBufferRead(graph::DeviceBuffer *buffer,
                                                     const uint64_t offset,
                                                     const uint64_t size,
                                                     const VkPipelineStageFlags2 stage,
                                                     const VkAccessFlags2 access)
    {
        if(!buffer)
        {
            GLogError("[FramePassScheduler] Invalid shadow buffer read declaration");
            return false;
        }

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
            GLogError("[FramePassScheduler] Invalid shadow buffer read declaration");
            return false;
        }

        // 读声明只允许读访问位：误带写位说明调用方想声明写，应走 DeclareShadowBuffer。
        if(!IsReadOnlyAccess(access))
        {
            GLogError("[FramePassScheduler] Shadow buffer read declaration must not carry write access");
            return false;
        }

        uint64_t resolved_offset = 0;
        uint64_t resolved_size = 0;

        if(!ResolveBufferRange(byte_size,offset,size,resolved_offset,resolved_size))
        {
            GLogError("[FramePassScheduler] Shadow buffer read declaration exceeds the resource");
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
        use.intent = graph::SyncAccessIntent::Read;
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
        auto_status = graph::SyncPlanStatus::Ok;

        // 1. 显式初态：来自跨帧收尾布局 + 调用方声明的初始布局，绝不读 legacy record.state。
        for(int i=0;i<textures.GetCount();++i)
        {
            const uint32_t index = static_cast<uint32_t>(i);
            const graph::SyncResourceHandle handle = EnsureTextureHandle(index);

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

            const graph::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);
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
                const graph::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);
                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = graph::SyncBarrierOrigin::Automatic;

                auto_builder.AddUse(planned);
                use_pass.Add(p);
            }

            // 影子声明里的 image（HZB 的 depth 精确范围）也要纳入，否则深度依赖会缺边。
            for(uint32_t i=0;i<pass.shadow_texture_use_count;++i)
            {
                const TextureUse &use = shadow_texture_uses[pass.shadow_texture_use_begin+i];
                const graph::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);
                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = graph::SyncBarrierOrigin::Automatic;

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

                const graph::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);
                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource      = handle;
                planned.pass_index    = p;
                planned.order         = order++;
                planned.intent        = use.intent;
                planned.stage         = use.stage;
                planned.access        = use.access;
                planned.buffer_offset = use.offset;
                planned.buffer_size   = use.size;
                planned.discard       = use.discard;
                planned.origin        = graph::SyncBarrierOrigin::Automatic;

                auto_builder.AddUse(planned);
                use_pass.Add(p);
            }
        }
        auto_status = auto_builder.Build();

        const ValueArray<graph::SyncPlanBarrier> &barriers = auto_builder.GetBarriers();
        auto_barrier_pass.Resize(barriers.GetCount());

        for(int i=0;i<barriers.GetCount();++i)
        {
            const uint32_t consumer = barriers[i].consumer_use;
            auto_barrier_pass[i] = consumer<static_cast<uint32_t>(use_pass.GetCount())
                                 ? use_pass[consumer]
                                 : 0xFFFFFFFFu;
        }

        return auto_status==graph::SyncPlanStatus::Ok;
    }

    bool FramePassScheduler::ApplyAutomaticBarriers(graph::RenderCmdBuffer *cmd,
                                                       const uint32_t pass_index)
    {
        if(!cmd || auto_status!=graph::SyncPlanStatus::Ok)
            return false;

        const ValueArray<graph::SyncPlanBarrier> &barriers = auto_builder.GetBarriers();

        ValueArray<VkImageMemoryBarrier2> image_barriers;
        ValueArray<VkBufferMemoryBarrier2> buffer_barriers;

        for(int i=0;i<barriers.GetCount();++i)
        {
            const graph::SyncPlanBarrier &barrier = barriers[i];

            if(auto_barrier_pass[i]!=pass_index)
                continue;

            if(barrier.is_image)
                image_barriers.Add(barrier.image);
            else
                buffer_barriers.Add(barrier.buffer);
        }

        if(image_barriers.GetCount()==0 && buffer_barriers.GetCount()==0)
            return true;

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = static_cast<uint32_t>(image_barriers.GetCount());
        dependency.pImageMemoryBarriers = image_barriers.GetData();
        dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(buffer_barriers.GetCount());
        dependency.pBufferMemoryBarriers = buffer_barriers.GetData();
        cmd->PipelineBarrier2(dependency);
        return true;
    }

    bool FramePassScheduler::BuildShadowPlan()
    {
        shadow_builder.Reset();
        shadow_builder.SetRegistry(&sync_registry);
        shadow_status = graph::SyncPlanStatus::Ok;

        // 1. 初始状态：沿用 legacy 记录里的"上一帧收尾状态"。
        for(int i=0;i<textures.GetCount();++i)
        {
            const graph::SyncResourceHandle handle = EnsureTextureHandle(static_cast<uint32_t>(i));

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

            const graph::SyncResourceHandle handle = EnsureBufferHandle(native,byte_size);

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
                const graph::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);

                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = graph::SyncBarrierOrigin::Automatic;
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

                const graph::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);

                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource      = handle;
                planned.pass_index    = p;
                planned.order         = order++;
                planned.intent        = use.intent;
                planned.stage         = use.stage;
                planned.access        = use.access;
                planned.buffer_offset = use.offset;
                planned.buffer_size   = use.size;
                planned.origin        = graph::SyncBarrierOrigin::Automatic;
                shadow_builder.AddUse(planned);
            }

            for(uint32_t i=0;i<pass.shadow_texture_use_count;++i)
            {
                const TextureUse &use = shadow_texture_uses[pass.shadow_texture_use_begin+i];
                const graph::SyncResourceHandle handle = EnsureTextureHandle(use.texture_index);

                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource    = handle;
                planned.pass_index  = p;
                planned.order       = order++;
                planned.intent      = use.intent;
                planned.stage       = use.state.stage;
                planned.access      = use.state.access;
                planned.layout      = use.state.layout;
                planned.image_range = use.range;
                planned.discard     = use.discard;
                planned.origin      = graph::SyncBarrierOrigin::Automatic;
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

                const graph::SyncResourceHandle handle = EnsureBufferHandle(use.buffer,byte_size);

                if(!handle.IsValid())
                    continue;

                graph::SyncResourceUse planned;
                planned.resource      = handle;
                planned.pass_index    = p;
                planned.order         = order++;
                planned.intent        = use.intent;
                planned.stage         = use.stage;
                planned.access        = use.access;
                planned.buffer_offset = use.offset;
                planned.buffer_size   = use.size;
                planned.discard       = use.discard;
                planned.origin        = graph::SyncBarrierOrigin::Automatic;
                shadow_builder.AddUse(planned);
            }
        }

        shadow_status = shadow_builder.Build();
        return true;
    }

    bool FramePassScheduler::Execute(graph::RenderCmdBuffer *cmd)
    {
        if(!cmd || !cmd->IsBegin() || collecting_setup)
        {
            GLogError("[FramePassScheduler] Execute requires a recording command buffer and a closed setup phase");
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
            GLogWarning("[FramePassScheduler] Execute called without ResetFrame; seeding sync policy");
            SeedFrameSyncPolicy();
        }

        auto_enabled   = frame_sync_policy.auto_enabled;
        shadow_enabled = frame_sync_policy.shadow_enabled;

        if(auto_enabled)
        {
            if(!BuildAutomaticPlan())
            {
                // 计划不完整：本帧整帧回退 legacy，避免半接管。
                GLogWarning("[FramePassScheduler] automatic plan failed status=%d; falling back to legacy",
                            static_cast<int>(auto_status));
                auto_enabled = false;
            }
        }

        if(shadow_enabled)
            BuildShadowPlan();

        for(int i=0;i<passes.GetCount();++i)
            if(!ExecutePass(cmd,passes[i],static_cast<uint32_t>(i),i==last_graphics_pass))
                return false;

        if(last_graphics_pass >= 0)
        {
            const ScheduledPass &last_pass = passes[last_graphics_pass];
            if(last_pass.render_target && last_pass.render_target->IsSwapchain())
            {
                cmd->TransitionSwapchainToPresent(last_pass.render_target);

                const uint32_t color_count = last_pass.render_target->GetColorCount();
                for(uint32_t color=0;color<color_count;++color)
                {
                    graph::Texture2D *texture = last_pass.render_target->GetColorTexture(color);
                    for(int i=0;i<textures.GetCount();++i)
                        if(textures[i].texture==texture)
                            textures[i].state = InitialTextureState(texture->GetImageLayout());
                }

                graph::Texture2D *depth = last_pass.render_target->hasDepth()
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
            graph::Texture2D *texture = textures[i].texture;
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

            if(use.intent==graph::SyncAccessIntent::Read)
                continue;

            NoteBufferFinalLayout(use.buffer,use.stage,use.access);
        }

        return true;
    }
}
