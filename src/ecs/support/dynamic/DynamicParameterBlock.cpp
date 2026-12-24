#include <hgl/ecs/support/dynamic/DynamicParameterBlock.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <cstring>

namespace hgl::ecs
{
    using hgl::mtl::contract::WaveRibbonParameterBlock;
    using hgl::mtl::contract::WAVE_RIBBON_BLOCK_BYTES;
    using hgl::render::vulkan::BufferRangeHandle;
    using hgl::render::vulkan::BufferRangePool;
    using hgl::render::vulkan::BufferRangePoolConfig;
    using hgl::render::vulkan::Device;
    using hgl::render::vulkan::RenderCmdBuffer;
    using hgl::render::vulkan::ResourceUsage;

    DynamicParameterBlockStore::~DynamicParameterBlockStore()
    {
        for(int i = 0; i < objects_.GetCount(); ++i)
            delete objects_[i];
        objects_.Clear();
    }

    bool DynamicParameterBlockStore::Init(Device *device,
                                           const BufferRangePoolConfig &config,
                                           const AnsiString &name)
    {
        if(pool_.IsReady())
            return true;
        if(!device)
            return false;
        BufferRangePoolConfig effective = config;
        if(effective.initial_block_bytes < WAVE_RIBBON_BLOCK_BYTES)
            effective.initial_block_bytes = 64u * 1024u;
        return pool_.Init(device, effective, name);
    }

    DynamicParameterBlockStore::ObjectState *DynamicParameterBlockStore::Find(const uint64_t object_id) const
    {
        if(object_id == 0u)
            return nullptr;
        for(int i = 0; i < objects_.GetCount(); ++i)
        {
            ObjectState *state = objects_[i];
            if(state && state->object_id == object_id)
                return state;
        }
        return nullptr;
    }

    bool DynamicParameterBlockStore::SetBlock(const uint64_t object_id,
                                               const WaveRibbonParameterBlock &block,
                                               const char **out_reason)
    {
        const auto fail = [out_reason](const char *reason)
        {
            if(out_reason) *out_reason = reason;
            return false;
        };
        if(out_reason) *out_reason = "ok";
        if(object_id == 0u)
            return fail("invalid-object-id");
        if(!mtl::contract::IsSupportedWaveRibbonParameterBlock(block))
            return fail("invalid-parameter-block");

        ObjectState *existing = Find(object_id);
        if(existing && std::memcmp(&existing->block, &block, sizeof(block)) == 0)
            return true;

        if(!pool_.IsReady())
            return fail("parameter-pool-not-ready");

        auto lease = pool_.Acquire(WAVE_RIBBON_BLOCK_BYTES,
                                   AnsiString("DynamicParameterBlock:") + AnsiString::numberOf(static_cast<int>(object_id)));
        if(!lease.IsValid())
            return fail("parameter-pool-acquire-failed");
        if(!lease.Write(0u, &block, sizeof(block)))
        {
            lease.Abort();
            return fail("parameter-pool-write-failed");
        }
        BufferRangeHandle next_handle;
        if(!lease.Commit(next_handle) || !next_handle.IsValid())
        {
            lease.Abort();
            return fail("parameter-pool-commit-failed");
        }

        if(!existing)
        {
            existing = new ObjectState();
            existing->object_id = object_id;
            objects_.Add(existing);
        }
        existing->block = block;
        existing->handle = next_handle;
        ++existing->version;
        if(existing->version == 0u)
            existing->version = 1u;
        return true;
    }

    bool DynamicParameterBlockStore::SetPhase(const uint64_t object_id,
                                               const float phase,
                                               const char **out_reason)
    {
        if(out_reason) *out_reason = "ok";
        if(!mtl::contract::IsFiniteWavePhase(phase))
        {
            if(out_reason) *out_reason = "non-finite-phase";
            return false;
        }
        ObjectState *state = Find(object_id);
        if(!state)
        {
            if(out_reason) *out_reason = "object-not-found";
            return false;
        }
        if(state->paused)
        {
            if(out_reason) *out_reason = "paused-preserved";
            return true;
        }
        if(state->block.phase == phase)
            return true;
        WaveRibbonParameterBlock next = state->block;
        next.phase = phase;
        return SetBlock(object_id, next, out_reason);
    }

    bool DynamicParameterBlockStore::SetPaused(const uint64_t object_id, const bool paused)
    {
        ObjectState *state = Find(object_id);
        if(!state)
            return false;
        state->paused = paused;
        return true;
    }

    bool DynamicParameterBlockStore::IsPaused(const uint64_t object_id) const
    {
        const ObjectState *state = Find(object_id);
        return state && state->paused;
    }

    bool DynamicParameterBlockStore::GetBlock(const uint64_t object_id,
                                               WaveRibbonParameterBlock &out) const
    {
        const ObjectState *state = Find(object_id);
        if(!state)
            return false;
        out = state->block;
        return true;
    }

    uint64_t DynamicParameterBlockStore::GetVersion(const uint64_t object_id) const
    {
        const ObjectState *state = Find(object_id);
        return state ? state->version : 0u;
    }

    BufferRangeHandle DynamicParameterBlockStore::GetCurrentHandle(const uint64_t object_id) const
    {
        const ObjectState *state = Find(object_id);
        return state ? state->handle : BufferRangeHandle{};
    }

    bool DynamicParameterBlockStore::BindForRecord(const uint64_t object_id,
                                                    RenderCmdBuffer *cmd,
                                                    uint64_t &out_device_address) const
    {
        out_device_address = 0u;
        const ObjectState *state = Find(object_id);
        if(!state || !cmd)
            return false;
        return state->handle.BindBda(cmd, ResourceUsage::Read, 0u,
                                     WAVE_RIBBON_BLOCK_BYTES, out_device_address)
            && out_device_address != 0u;
    }

    bool DynamicParameterBlockStore::RemoveObject(const uint64_t object_id)
    {
        for(int i = 0; i < objects_.GetCount(); ++i)
        {
            ObjectState *state = objects_[i];
            if(!state || state->object_id != object_id)
                continue;
            objects_.Delete(i, 1);
            delete state;
            return true;
        }
        return false;
    }

    void DynamicParameterBlockStore::Collect()
    {
        if(pool_.IsReady())
            pool_.Collect();
    }

    bool DynamicParameterBlockStore::Shutdown(const bool proof_all)
    {
        for(int i = 0; i < objects_.GetCount(); ++i)
            delete objects_[i];
        objects_.Clear();
        if(!pool_.IsReady())
            return true;
        return pool_.Shutdown(proof_all);
    }
}
