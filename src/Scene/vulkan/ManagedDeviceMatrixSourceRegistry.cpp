#include <hgl/scene/vulkan/ManagedDeviceMatrixSourceRegistry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/sync/Mutex.h>

namespace hgl::scene
{
    namespace
    {
        uint64_t AllocateRegistryInstanceId()
        {
            static hgl::Mutex lock;
            static uint64_t serial = 0u;
            hgl::MutexLock guard(&lock);
            return ++serial;
        }

        bool ResolveLiveBuffer(GraphicsContext *graphics,
                               const BufferHandle handle,
                               hgl::render::vulkan::Buffer *&out_buffer,
                               const char **out_reason)
        {
            out_buffer = nullptr;
            if (!graphics || !graphics->GetDevice() || !graphics->GetBufferManager())
            {
                if (out_reason) *out_reason = "graphics-unavailable";
                return false;
            }
            if (!handle.IsValid())
            {
                if (out_reason) *out_reason = "invalid-buffer-handle";
                return false;
            }
            auto borrow = graphics->GetBufferManager()->BorrowDeviceBuffer(handle);
            hgl::render::vulkan::Buffer *buffer =
                static_cast<hgl::render::vulkan::Buffer *>(borrow.Get());
            if (!buffer)
            {
                if (out_reason) *out_reason = "stale-buffer-handle";
                return false;
            }
            out_buffer = buffer;
            return true;
        }
    }

    bool ManagedDeviceMatrixSourceRegistry::Init(GraphicsContext *graphics)
    {
        if (!graphics || !graphics->GetDevice() || !graphics->GetBufferManager())
            return false;
        if (graphics_ && graphics_ != graphics)
            return false;
        if (!graphics_)
        {
            graphics_ = graphics;
            instance_id_ = AllocateRegistryInstanceId();
        }
        records_.Clear();
        return true;
    }

    void ManagedDeviceMatrixSourceRegistry::Reset()
    {
        graphics_ = nullptr;
        instance_id_ = 0u;
        records_.Clear();
    }

    bool ManagedDeviceMatrixSourceRegistry::Publish(const ManagedDeviceMatrixSourceRequest &request,
                                                    ManagedDeviceMatrixPublication &out,
                                                    const char **out_reason)
    {
        out = ManagedDeviceMatrixPublication{};
        if (out_reason) *out_reason = "ok";
        if (!graphics_)
        {
            if (out_reason) *out_reason = "registry-not-ready";
            return false;
        }
        if (request.layout_version != kManagedModelMatrixLayoutRowMajor4x4)
        {
            if (out_reason) *out_reason = "unsupported-layout";
            return false;
        }
        if (request.instance_count == 0u
            || request.instance_count > kModelExpansionBatchMatrixCapacity)
        {
            if (out_reason) *out_reason = "invalid-instance-count";
            return false;
        }
        if (request.topology_generation == 0u)
        {
            if (out_reason) *out_reason = "invalid-topology-generation";
            return false;
        }
        if ((request.byte_offset % 16u) != 0u)
        {
            if (out_reason) *out_reason = "unaligned-byte-offset";
            return false;
        }
        const uint64_t required_bytes = uint64_t(request.instance_count) * 64ull;
        if (request.byte_offset > UINT64_MAX - required_bytes)
        {
            if (out_reason) *out_reason = "range-overflow";
            return false;
        }

        hgl::render::vulkan::Buffer *buffer = nullptr;
        if (!ResolveLiveBuffer(graphics_, request.buffer, buffer, out_reason))
            return false;
        const uint64_t buffer_bytes = buffer->GetBufferSize();
        if (request.byte_offset > buffer_bytes
            || required_bytes > buffer_bytes - request.byte_offset)
        {
            if (out_reason) *out_reason = "range-out-of-bounds";
            return false;
        }
        const hgl::render::vulkan::ResourceIdentity identity = buffer->GetResourceIdentity();
        const VkBuffer vk_buffer = buffer->GetBuffer();
        if (!hgl::render::vulkan::IsUsableResourceIdentity(identity)
            || vk_buffer == VK_NULL_HANDLE)
        {
            if (out_reason) *out_reason = "invalid-buffer-identity";
            return false;
        }
        const uint64_t base_address = graphics_->GetDevice()->GetBufferDeviceAddressAligned16(vk_buffer);
        if (base_address == 0u)
        {
            if (out_reason) *out_reason = "missing-device-address";
            return false;
        }

        hgl::render::vulkan::SubmissionTracker *tracker =
            graphics_->GetDevice()->GetSubmissionTracker();
        if (!request.producer_completion.IsValid()
            || !tracker
            || !tracker->ValidateTokenStructure(request.producer_completion))
        {
            if (out_reason) *out_reason = "invalid-producer-token";
            return false;
        }

        uint32_t slot = UINT32_MAX;
        for (int i = 0; i < records_.GetCount(); ++i)
        {
            if (!records_[i].used)
            {
                slot = static_cast<uint32_t>(i);
                break;
            }
        }
        if (slot == UINT32_MAX)
        {
            Record fresh;
            records_.Add(fresh);
            slot = static_cast<uint32_t>(records_.GetCount() - 1);
        }
        Record &record = records_[static_cast<int>(slot)];
        ++record.generation;
        if (record.generation == 0u)
            ++record.generation;
        record.used = true;
        record.published = true;
        record.buffer = request.buffer;
        record.identity = identity;
        record.byte_offset = request.byte_offset;
        record.buffer_size = buffer_bytes;
        record.instance_count = request.instance_count;
        record.layout_version = request.layout_version;
        record.topology_generation = request.topology_generation;
        record.producer_completion = request.producer_completion;
        out.registry_instance_ = instance_id_;
        out.slot_ = slot;
        out.generation_ = record.generation;
        return true;
    }

    bool ManagedDeviceMatrixSourceRegistry::Resolve(const ManagedDeviceMatrixPublication &publication,
                                                    ResolvedManagedDeviceMatrixSource &out,
                                                    const char **out_reason) const
    {
        out = ResolvedManagedDeviceMatrixSource{};
        if (out_reason) *out_reason = "ok";
        if (!graphics_)
        {
            if (out_reason) *out_reason = "registry-not-ready";
            return false;
        }
        if (!publication.IsIssued())
        {
            if (out_reason) *out_reason = "missing-publication";
            return false;
        }
        if (publication.registry_instance_ != instance_id_)
        {
            if (out_reason) *out_reason = "unknown-publication";
            return false;
        }
        const uint32_t slot = publication.slot_;
        if (slot >= static_cast<uint32_t>(records_.GetCount()))
        {
            if (out_reason) *out_reason = "unknown-publication";
            return false;
        }
        const Record &record = records_[static_cast<int>(slot)];
        if (!record.used || !record.published
            || record.generation != publication.generation_)
        {
            if (out_reason) *out_reason = "publication-stale";
            return false;
        }

        hgl::render::vulkan::Buffer *buffer = nullptr;
        if (!ResolveLiveBuffer(graphics_, record.buffer, buffer, out_reason))
            return false;
        const hgl::render::vulkan::ResourceIdentity identity = buffer->GetResourceIdentity();
        if (!hgl::render::vulkan::SameResourceIdentity(identity, record.identity))
        {
            if (out_reason) *out_reason = "buffer-identity-mismatch";
            return false;
        }
        const VkBuffer vk_buffer = buffer->GetBuffer();
        const uint64_t buffer_bytes = buffer->GetBufferSize();
        const uint64_t required_bytes = uint64_t(record.instance_count) * 64ull;
        if (vk_buffer == VK_NULL_HANDLE || buffer_bytes < record.buffer_size
            || record.byte_offset > buffer_bytes
            || required_bytes > buffer_bytes - record.byte_offset)
        {
            if (out_reason) *out_reason = "range-out-of-bounds";
            return false;
        }
        const uint64_t base_address = graphics_->GetDevice()->GetBufferDeviceAddressAligned16(vk_buffer);
        if (base_address == 0u || record.byte_offset > UINT64_MAX - base_address)
        {
            if (out_reason) *out_reason = "missing-device-address";
            return false;
        }
        hgl::render::vulkan::SubmissionTracker *tracker =
            graphics_->GetDevice()->GetSubmissionTracker();
        if (!record.producer_completion.IsValid()
            || !tracker
            || !tracker->ValidateTokenStructure(record.producer_completion))
        {
            if (out_reason) *out_reason = "invalid-producer-token";
            return false;
        }

        out.valid = true;
        out.buffer = record.buffer;
        out.buffer_identity = record.identity;
        out.byte_offset = record.byte_offset;
        out.device_address = base_address + record.byte_offset;
        out.instance_count = record.instance_count;
        out.layout_version = record.layout_version;
        out.topology_generation = record.topology_generation;
        out.producer_completion = record.producer_completion;
        return true;
    }

    bool ManagedDeviceMatrixSourceRegistry::Retire(const ManagedDeviceMatrixPublication &publication)
    {
        if (!graphics_ || !publication.IsIssued()
            || publication.registry_instance_ != instance_id_)
            return false;
        const uint32_t slot = publication.slot_;
        if (slot >= static_cast<uint32_t>(records_.GetCount()))
            return false;
        Record &record = records_[static_cast<int>(slot)];
        if (!record.used || !record.published
            || record.generation != publication.generation_)
            return false;
        record.published = false;
        record.used = false;
        return true;
    }
}
