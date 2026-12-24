#include <hgl/scene/vulkan/ManagedDeviceMatrixSourceRegistry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSemaphore.h>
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

        bool SameSubmissionToken(const hgl::render::vulkan::GpuSubmissionToken &a,
                                 const hgl::render::vulkan::GpuSubmissionToken &b) noexcept
        {
            return a.queue_instance == b.queue_instance
                && a.device_generation == b.device_generation
                && a.submit_serial == b.submit_serial
                && a.fence_index == b.fence_index
                && a.submitted == b.submitted;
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
        records_.Clear();
        upload_queue_owner_ = nullptr;
        upload_signal_owner_ = nullptr;
        upload_queue_ = nullptr;
        upload_signal_ = nullptr;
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
        if (request.producer_signal)
        {
            if (!request.producer_signal->IsTimeline()
                || request.producer_signal_value == 0u
                || request.producer_signal->GetValue() != request.producer_signal_value)
            {
                if (out_reason) *out_reason = "invalid-producer-signal";
                return false;
            }
        }
        else if (request.producer_signal_value != 0u)
        {
            if (out_reason) *out_reason = "invalid-producer-signal";
            return false;
        }
        if (!request.producer_command)
        {
            if (out_reason) *out_reason = "missing-producer-command";
            return false;
        }
        const hgl::render::vulkan::ResourceUseSet &producer_uses =
            request.producer_command->GetUseSet();
        hgl::render::vulkan::ResourceUsage use = hgl::render::vulkan::ResourceUsage::Read;
        uint32_t closure = 0u;
        if (!producer_uses.QueryUse(identity, use, closure)
            || use != hgl::render::vulkan::ResourceUsage::Write)
        {
            if (out_reason) *out_reason = "producer-write-missing";
            return false;
        }
        bool token_bound = false;
        for (uint32_t i = 0u; i < hgl::render::vulkan::kResourceUseSetMaxSubmits; ++i)
        {
            const auto *record = producer_uses.PeekSubmit(static_cast<int>(i));
            if (record && SameSubmissionToken(record->token, request.producer_completion))
            {
                if (record->invalid)
                {
                    if (out_reason) *out_reason = "invalid-producer-token";
                    return false;
                }
                token_bound = true;
                break;
            }
        }
        if (!token_bound)
        {
            if (out_reason) *out_reason = "producer-token-mismatch";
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
        record.producer_signal = request.producer_signal;
        record.producer_signal_value = request.producer_signal_value;
        for (uint32_t p = 0u; p < kManagedModelMatrixPassCount; ++p)
            record.reads[p] = ReadSlot{};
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
        out.producer_queue_instance = record.producer_completion.queue_instance;
        out.producer_semaphore = record.producer_signal;
        out.producer_semaphore_value = record.producer_signal_value;
        out.same_queue = false;
        out.requires_cross_queue_wait = false;
        return true;
    }

    bool ManagedDeviceMatrixSourceRegistry::AcquireRead(
        const ManagedDeviceMatrixPublication &publication,
        const uint32_t pass_index,
        hgl::render::vulkan::Queue *consumer_queue,
        ResolvedManagedDeviceMatrixSource &out,
        ManagedDeviceMatrixReadClaim &out_claim,
        const char **out_reason)
    {
        out = ResolvedManagedDeviceMatrixSource{};
        out_claim = ManagedDeviceMatrixReadClaim{};
        if (out_reason) *out_reason = "ok";
        if (!consumer_queue)
        {
            if (out_reason) *out_reason = "missing-consumer-queue";
            return false;
        }
        if (pass_index >= kManagedModelMatrixPassCount)
        {
            if (out_reason) *out_reason = "invalid-pass-index";
            return false;
        }
        if (!Resolve(publication, out, out_reason))
            return false;
        const uint32_t slot = publication.slot_;
        Record &record = records_[static_cast<int>(slot)];
        ReadSlot &read = record.reads[pass_index];
        if (read.active)
        {
            if (out_reason) *out_reason = "pass-read-already-claimed";
            out = ResolvedManagedDeviceMatrixSource{};
            return false;
        }
        out.same_queue = consumer_queue->GetInstanceId() == record.producer_completion.queue_instance;
        out.requires_cross_queue_wait = !out.same_queue;
        if (!out.same_queue)
        {
            if (!record.producer_signal
                || record.producer_signal_value == 0u
                || record.producer_signal->GetValue() != record.producer_signal_value)
            {
                if (out_reason) *out_reason = "missing-cross-queue-signal";
                out = ResolvedManagedDeviceMatrixSource{};
                return false;
            }
        }
        ++read.claim_generation;
        if (read.claim_generation == 0u)
            ++read.claim_generation;
        read.active = true;
        read.completion_attached = false;
        read.consumer_queue_instance = consumer_queue->GetInstanceId();
        read.consumer_completion = hgl::render::vulkan::GpuSubmissionToken{};
        out_claim.registry_instance = instance_id_;
        out_claim.slot = slot;
        out_claim.generation = record.generation;
        out_claim.pass_index = pass_index;
        out_claim.claim_generation = read.claim_generation;
        return true;
    }

    bool ManagedDeviceMatrixSourceRegistry::CompleteRead(
        const ManagedDeviceMatrixReadClaim &claim,
        const hgl::render::vulkan::GpuSubmissionToken &consumer_completion,
        const char **out_reason)
    {
        if (out_reason) *out_reason = "ok";
        if (!graphics_ || !claim.IsIssued()
            || claim.registry_instance != instance_id_
            || claim.slot >= static_cast<uint32_t>(records_.GetCount()))
        {
            if (out_reason) *out_reason = "invalid-read-claim";
            return false;
        }
        Record &record = records_[static_cast<int>(claim.slot)];
        if (!record.used || !record.published
            || record.generation != claim.generation)
        {
            if (out_reason) *out_reason = "read-claim-stale";
            return false;
        }
        ReadSlot &read = record.reads[claim.pass_index];
        if (!read.active || read.claim_generation != claim.claim_generation
            || read.completion_attached)
        {
            if (out_reason) *out_reason = "read-claim-stale";
            return false;
        }
        auto *tracker = graphics_->GetDevice()->GetSubmissionTracker();
        if (!consumer_completion.IsValid() || !tracker
            || !tracker->ValidateTokenStructure(consumer_completion))
        {
            if (out_reason) *out_reason = "invalid-consumer-token";
            return false;
        }
        if (consumer_completion.queue_instance != read.consumer_queue_instance)
        {
            if (out_reason) *out_reason = "consumer-queue-mismatch";
            return false;
        }
        read.completion_attached = true;
        read.consumer_completion = consumer_completion;
        return true;
    }

    bool ManagedDeviceMatrixSourceRegistry::CancelRead(
        const ManagedDeviceMatrixReadClaim &claim,
        const char **out_reason)
    {
        if (out_reason) *out_reason = "ok";
        if (!graphics_ || !claim.IsIssued()
            || claim.registry_instance != instance_id_
            || claim.slot >= static_cast<uint32_t>(records_.GetCount()))
        {
            if (out_reason) *out_reason = "invalid-read-claim";
            return false;
        }
        Record &record = records_[static_cast<int>(claim.slot)];
        if (!record.used || !record.published
            || record.generation != claim.generation)
        {
            if (out_reason) *out_reason = "read-claim-stale";
            return false;
        }
        ReadSlot &read = record.reads[claim.pass_index];
        if (!read.active || read.claim_generation != claim.claim_generation
            || read.completion_attached)
        {
            if (out_reason) *out_reason = "read-claim-stale";
            return false;
        }
        read = ReadSlot{};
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
        auto *tracker = graphics_->GetDevice()->GetSubmissionTracker();
        for (uint32_t p = 0u; p < kManagedModelMatrixPassCount; ++p)
        {
            const ReadSlot &read = record.reads[p];
            if (!read.active)
                continue;
            if (!read.completion_attached)
                return false;
            if (!tracker
                || tracker->QueryToken(read.consumer_completion)
                    != hgl::render::vulkan::SubmissionQueryResult::Complete)
                return false;
        }
        for (uint32_t p = 0u; p < kManagedModelMatrixPassCount; ++p)
            record.reads[p] = ReadSlot{};
        record.published = false;
        record.used = false;
        return true;
    }

    bool ManagedDeviceMatrixSourceRegistry::UploadCpuMatrices(
        const BufferHandle &buffer_handle,
        const uint64_t byte_offset,
        const void *data,
        const uint32_t instance_count,
        const uint64_t topology_generation,
        ManagedDeviceMatrixPublication &out,
        const char **out_reason)
    {
        out = ManagedDeviceMatrixPublication{};
        if (out_reason) *out_reason = "ok";
        if (!graphics_ || !graphics_->GetDevice() || !data)
        {
            if (out_reason) *out_reason = "invalid-upload-arguments";
            return false;
        }
        if (instance_count == 0u
            || instance_count > kModelExpansionBatchMatrixCapacity
            || topology_generation == 0u
            || (byte_offset % 16u) != 0u)
        {
            if (out_reason) *out_reason = "invalid-upload-arguments";
            return false;
        }
        hgl::render::vulkan::Device *device = graphics_->GetDevice();
        hgl::render::vulkan::Buffer *target = nullptr;
        if (!ResolveLiveBuffer(graphics_, buffer_handle, target, out_reason))
            return false;
        const uint64_t upload_bytes = uint64_t(instance_count) * 64ull;
        const uint64_t target_bytes = target->GetBufferSize();
        if (byte_offset > target_bytes || upload_bytes > target_bytes - byte_offset)
        {
            if (out_reason) *out_reason = "range-out-of-bounds";
            return false;
        }
        if (!target->GetUsage().Has(hgl::render::vulkan::BufferUsageFlagBits::eTransferDst))
        {
            if (out_reason) *out_reason = "target-missing-transfer-dst";
            return false;
        }

        if (!upload_queue_)
        {
            upload_queue_owner_ = device->CreateQueue("ManagedMatrixUploadQueue", 4);
            upload_queue_ = upload_queue_owner_;
        }
        if (!upload_signal_)
        {
            upload_signal_owner_ = device->CreateTimelineSemaphore("ManagedMatrixUploadSignal", 0);
            upload_signal_ = upload_signal_owner_;
        }
        if (!upload_queue_ || !upload_signal_)
        {
            if (out_reason) *out_reason = "upload-queue-unavailable";
            return false;
        }

        hgl::render::vulkan::Buffer *staging = device->CreateBuffer(
            hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc,
            upload_bytes, data, hgl::render::vulkan::BufferAllocPolicy::CPUVisible,
            hgl::render::vulkan::SharingMode::Exclusive);
        if (!staging)
        {
            if (out_reason) *out_reason = "staging-buffer-failed";
            return false;
        }
        hgl::AutoDelete<hgl::render::vulkan::TextureCmdBuffer> owned_cmd(
            device->CreateTextureCommandBuffer(hgl::render::vulkan::ObjectNameBuilder(
                "ManagedMatrixUploadCmd")));
        if (!owned_cmd)
        {
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
            if (out_reason) *out_reason = "upload-command-buffer-failed";
            return false;
        }
        hgl::render::vulkan::TextureCmdBuffer *cmd = owned_cmd;

        auto destroy_staging = [&]()
        {
            if (staging)
            {
                hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
                staging = nullptr;
            }
        };
        auto fail_command = [&](const char *reason) -> bool
        {
            if (cmd)
            {
                cmd->RequestUseDiscard(reason);
                cmd->ConfirmUseDiscard(reason);
                cmd = nullptr;
            }
            owned_cmd = nullptr;
            destroy_staging();
            if (out_reason) *out_reason = reason;
            return false;
        };

        if (!cmd->Begin())
            return fail_command("upload-begin-failed");
        hgl::render::vulkan::ResourceLease write_lease;
        const hgl::render::vulkan::FrameDiag use_result = cmd->RecordResourceUse(
            target->GetResourceIdentity(), hgl::render::vulkan::ResourceUsage::Write,
            write_lease);
        if (!use_result.Ok())
            return fail_command("upload-write-use-rejected");

        const VkBuffer dst_vk = target->GetBuffer();
        cmd->BufferMemoryBarrier2(staging->GetBuffer(),
                                  VK_PIPELINE_STAGE_2_HOST_BIT,
                                  VK_PIPELINE_STAGE_2_COPY_BIT,
                                  VK_ACCESS_2_HOST_WRITE_BIT,
                                  VK_ACCESS_2_TRANSFER_READ_BIT,
                                  0u, upload_bytes);
        VkBufferCopy region{};
        region.srcOffset = 0u;
        region.dstOffset = byte_offset;
        region.size = upload_bytes;
        vkCmdCopyBuffer(static_cast<VkCommandBuffer>(*cmd), staging->GetBuffer(), dst_vk, 1u, &region);
        cmd->BufferMemoryBarrier2(dst_vk,
                                  VK_PIPELINE_STAGE_2_COPY_BIT,
                                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                                  byte_offset, upload_bytes);
        if (!cmd->End())
            return fail_command("upload-end-failed");

        const uint64_t signal_value = upload_signal_->PeekNextValue();
        const hgl::render::vulkan::SemaphoreSubmit signal =
            hgl::render::vulkan::SemaphoreSubmit::Signal(upload_signal_, signal_value);
        const hgl::render::vulkan::SubmitResult submit =
            upload_queue_->SubmitDetailed(cmd, nullptr, 0u, &signal, 1u);
        if (!submit.IsSubmitted())
        {
            if (submit.IsDeterministicNotSubmitted())
                return fail_command("upload-not-submitted");
            if (out_reason) *out_reason = "upload-outcome-unknown";
            return false;
        }
        upload_signal_->CommitSignalValue(signal_value);
        auto *tracker = device->GetSubmissionTracker();
        if (!tracker
            || tracker->WaitToken(submit.token, 5000000000ull)
                != hgl::render::vulkan::SubmissionQueryResult::Complete)
        {
            if (out_reason) *out_reason = "upload-completion-timeout";
            return false;
        }

        ManagedDeviceMatrixSourceRequest request{};
        request.buffer = buffer_handle;
        request.byte_offset = byte_offset;
        request.instance_count = instance_count;
        request.layout_version = kManagedModelMatrixLayoutRowMajor4x4;
        request.topology_generation = topology_generation;
        request.producer_completion = submit.token;
        request.producer_command = cmd;
        request.producer_signal = upload_signal_;
        request.producer_signal_value = signal_value;
        const bool published = Publish(request, out, out_reason);
        cmd = nullptr;
        owned_cmd = nullptr;
        destroy_staging();
        return published;
    }
}
