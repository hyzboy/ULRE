#include <hgl/scene/vulkan/ManagedDeviceMatrixSourceRegistry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSemaphore.h>
#include <hgl/render/vulkan/VKFrameSubmission.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/BufferAccess.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <vulkan/vulkan.h>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"TestManagedMatrixSource FAIL: %s", what);
        }
    }

    bool ReasonIs(const char *actual, const char *expected)
    {
        return actual && std::strcmp(actual, expected) == 0;
    }

    bool WaitComplete(hgl::render::vulkan::Queue &queue, const GpuSubmissionToken &token)
    {
        for (int i = 0; i < 1000; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.005);
        }
        return false;
    }

    bool MakeEmptySubmission(Device *device, hgl::render::vulkan::Queue *queue, CommandBuffer *cmd,
                             GpuSubmissionToken &out_token,
                             Semaphore *signal = nullptr)
    {
        if (!device || !queue || !cmd)
            return false;
        if (!cmd->Begin() || !cmd->End())
            return false;
        SemaphoreSubmit signal_submit{};
        Semaphore *signal_ptr = signal;
        if (signal)
        {
            const uint64_t value = signal->PeekNextValue();
            signal_submit = SemaphoreSubmit::Signal(signal, value);
        }
        const SubmitResult submit = signal
            ? queue->SubmitDetailed(cmd, nullptr, 0, &signal_submit, 1)
            : queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
        if (!submit.IsSubmitted())
            return false;
        if (signal)
            signal->CommitSignalValue(signal_submit.value);
        out_token = submit.token;
        return true;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestManagedMatrixSource"));
    AppFramework app(OS_TEXT("TestManagedMatrixSource"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过受管矩阵来源验收");
        (void)app.Close();
        return 77;
    }

    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    Device *device = app.GetDevice();
    BufferManager *buffers = graphics ? graphics->GetBufferManager() : nullptr;
    ManagedDeviceMatrixSourceRegistry *registry =
        graphics ? graphics->GetManagedDeviceMatrixSourceRegistry() : nullptr;
    Check(graphics && device && buffers && registry && registry->IsReady(),
          "managed matrix registry service ready");
    if (failed)
    {
        (void)app.Close();
        return 1;
    }

    hgl::render::vulkan::Queue *queue = device->CreateQueue(ObjectNameBuilder("ManagedMatrixQueue"), 8);
    hgl::render::vulkan::Queue *consumer_queue = device->CreateQueue(ObjectNameBuilder("ManagedMatrixConsumerQueue"), 4);
    RenderCmdBuffer *producer_cmd = device->CreateRenderCommandBuffer(
        ObjectNameBuilder("ManagedMatrixProducerCmd"));
    Check(queue && consumer_queue && producer_cmd, "real queue and producer command ready");
    if (failed)
    {
        delete producer_cmd;
        delete consumer_queue;
        delete queue;
        (void)app.Close();
        return 1;
    }

    const uint32_t count = 4u;
    const uint64_t matrix_bytes = uint64_t(count) * 64ull;
    BufferHandle handle = buffers->CreateDeviceBuffer(
        ObjectNameBuilder("ManagedMatrixSource"),
        BufferUsageFlagBits::eStorageBuffer | BufferUsageFlagBits::eShaderDeviceAddress
            | BufferUsageFlagBits::eTransferDst,
        matrix_bytes, nullptr, BufferAllocPolicy::CPUVisible, SharingMode::Exclusive);
    Check(handle.IsValid(), "managed matrix buffer created");
    auto borrow = buffers->BorrowDeviceBuffer(handle);
    Buffer *buffer = static_cast<Buffer *>(borrow.Get());
    Check(buffer != nullptr && buffer->GetBufferSize() == matrix_bytes,
          "managed matrix buffer borrowed");
    ResourceIdentity buffer_identity;
    uint64_t buffer_base = 0u;
    if (buffer)
    {
        buffer_identity = buffer->GetResourceIdentity();
        buffer_base = device->GetBufferDeviceAddressAligned16(buffer->GetBuffer());
    }
    borrow.Reset();

    Semaphore *producer_signal = device->CreateTimelineSemaphore(
        ObjectNameBuilder("ManagedMatrixProducerSignal"), 0);
    Check(producer_signal != nullptr, "producer timeline signal created");

    // Real producer command: copy/write use of the exact managed buffer range,
    // submitted with a real token and a committed timeline signal.
    ResourceLease producer_write_lease;
    bool producer_ok = producer_cmd->Begin();
    if (producer_ok)
    {
        const FrameDiag write_use = producer_cmd->RecordResourceUse(
            buffer_identity, ResourceUsage::Write, producer_write_lease);
        producer_ok = write_use.Ok();
    }
    if (producer_ok)
        producer_ok = producer_cmd->End();
    const uint64_t producer_signal_value = producer_signal->PeekNextValue();
    const SemaphoreSubmit producer_signal_submit =
        SemaphoreSubmit::Signal(producer_signal, producer_signal_value);
    const SubmitResult producer_submit = producer_ok
        ? queue->SubmitDetailed(producer_cmd, nullptr, 0, &producer_signal_submit, 1)
        : SubmitResult{};
    Check(producer_submit.IsSubmitted() && producer_submit.token.IsValid(),
          "real producer submission with write use and signal issued");
    if (producer_submit.IsSubmitted())
        producer_signal->CommitSignalValue(producer_signal_value);
    const GpuSubmissionToken producer = producer_submit.token;

    // A mismatched real submission on the same queue (no write use) proves
    // tokens alone cannot stand in for the producer's write evidence.
    RenderCmdBuffer *spare_cmd = device->CreateRenderCommandBuffer(
        ObjectNameBuilder("ManagedMatrixSpareCmd"));
    GpuSubmissionToken spare_token{};
    Check(spare_cmd && MakeEmptySubmission(device, queue, spare_cmd, spare_token),
          "spare real submission token issued");

    RenderCmdBuffer *read_only_cmd = device->CreateRenderCommandBuffer(
        ObjectNameBuilder("ManagedMatrixReadOnlyCmd"));
    ResourceLease read_only_lease;
    bool read_only_ok = read_only_cmd && read_only_cmd->Begin();
    if (read_only_ok)
        read_only_ok = read_only_cmd->RecordResourceUse(
            buffer_identity, ResourceUsage::Read, read_only_lease).Ok();
    if (read_only_ok)
        read_only_ok = read_only_cmd->End();
    GpuSubmissionToken read_only_token{};
    if (read_only_ok)
    {
        const SubmitResult sr = queue->SubmitDetailed(read_only_cmd, nullptr, 0, nullptr, 0);
        if (sr.IsSubmitted())
            read_only_token = sr.token;
    }
    Check(read_only_token.IsValid(), "read-only producer token issued for negative case");

    ManagedDeviceMatrixSourceRequest request{};
    request.buffer = handle;
    request.byte_offset = 0u;
    request.instance_count = count;
    request.layout_version = kManagedModelMatrixLayoutRowMajor4x4;
    request.topology_generation = 1u;
    request.producer_completion = producer;
    request.producer_command = producer_cmd;
    request.producer_signal = producer_signal;
    request.producer_signal_value = producer_signal_value;

    ManagedDeviceMatrixPublication forged;
    ResolvedManagedDeviceMatrixSource resolved;
    const char *reason = nullptr;
    Check(!registry->Resolve(forged, resolved, &reason)
          && ReasonIs(reason, "missing-publication"),
          "unissued publication is rejected");

    ManagedDeviceMatrixSourceRequest bad = request;
    bad.producer_completion = GpuSubmissionToken{};
    ManagedDeviceMatrixPublication publication;
    Check(!registry->Publish(bad, publication, &reason)
          && !publication.IsIssued()
          && ReasonIs(reason, "invalid-producer-token"),
          "missing write credential is rejected");
    bad = request;
    bad.producer_completion.device_generation += 1u;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "invalid-producer-token"),
          "foreign device generation token is rejected");
    bad = request;
    bad.producer_command = nullptr;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "missing-producer-command"),
          "missing producer command is rejected");
    bad = request;
    bad.producer_command = read_only_cmd;
    bad.producer_completion = read_only_token;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "producer-write-missing"),
          "read-only producer command cannot publish a writable matrix source");
    bad = request;
    bad.producer_completion = spare_token;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "producer-token-mismatch"),
          "token from a different submission cannot bind the write evidence");
    bad = request;
    bad.producer_signal_value += 1u;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "invalid-producer-signal"),
          "uncommitted producer signal value is rejected");
    bad = request;
    bad.byte_offset = 8u;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "unaligned-byte-offset"),
          "unaligned matrix range is rejected");
    bad = request;
    bad.instance_count = count + 1u;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "range-out-of-bounds"),
          "out-of-range matrix count is rejected");
    bad = request;
    bad.layout_version = 2u;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "unsupported-layout"),
          "unsupported layout is rejected");
    bad = request;
    bad.topology_generation = 0u;
    Check(!registry->Publish(bad, publication, &reason)
          && ReasonIs(reason, "invalid-topology-generation"),
          "zero topology generation is rejected");

    ManagedDeviceMatrixPublication first;
    Check(registry->Publish(request, first, &reason) && first.IsIssued(),
          "real producer publication issued");
    request.byte_offset = 64u;
    request.instance_count = count - 1u;
    request.topology_generation = 2u;
    ManagedDeviceMatrixPublication second;
    Check(registry->Publish(request, second, &reason) && second.IsIssued(),
          "second managed range publication issued");
    ManagedDeviceMatrixSourceRegistry foreign_registry;
    Check(foreign_registry.Init(graphics), "foreign registry initialized");
    ManagedDeviceMatrixPublication foreign_publication;
    Check(foreign_registry.Publish(request, foreign_publication, &reason),
          "foreign registry publication issued");
    Check(!registry->Resolve(foreign_publication, resolved, &reason)
          && ReasonIs(reason, "unknown-publication"),
          "unrelated registry publication is rejected");

    request = ManagedDeviceMatrixSourceRequest{};
    request.buffer = handle;
    request.byte_offset = 0u;
    request.instance_count = count;
    request.layout_version = kManagedModelMatrixLayoutRowMajor4x4;
    request.topology_generation = 1u;
    request.producer_completion = producer;
    request.producer_command = producer_cmd;
    request.producer_signal = producer_signal;
    request.producer_signal_value = producer_signal_value;
    Check(registry->Resolve(first, resolved, &reason)
          && resolved.valid && resolved.buffer == handle
          && SameResourceIdentity(resolved.buffer_identity, buffer_identity)
          && resolved.byte_offset == 0u
          && resolved.device_address == buffer_base
          && resolved.instance_count == count
          && resolved.layout_version == kManagedModelMatrixLayoutRowMajor4x4
          && resolved.topology_generation == 1u
          && resolved.producer_completion.queue_instance == producer.queue_instance
          && resolved.producer_completion.submit_serial == producer.submit_serial
          && resolved.producer_queue_instance == producer.queue_instance
          && resolved.producer_semaphore == producer_signal
          && resolved.producer_semaphore_value == producer_signal_value,
          "resolve returns immutable validated source, token and producer signal");
    Check(registry->Resolve(second, resolved, &reason)
          && resolved.valid && resolved.byte_offset == 64u
          && resolved.device_address == buffer_base + 64u
          && resolved.instance_count == count - 1u
          && resolved.topology_generation == 2u,
          "resolve keeps second publication range and topology separate");

    // Per-pass read evidence and in-flight retirement. The color pass uses a
    // different queue wrapper (cross-queue wait required); the shadow pass uses
    // the producer queue wrapper (same queue, no semaphore wait required).
    ManagedDeviceMatrixReadClaim color_claim;
    ManagedDeviceMatrixReadClaim shadow_claim;
    Check(registry->AcquireRead(first, kManagedModelMatrixPassColor, consumer_queue,
                                resolved, color_claim, &reason)
          && color_claim.IsIssued() && color_claim.pass_index == kManagedModelMatrixPassColor
          && resolved.same_queue == false && resolved.requires_cross_queue_wait == true
          && resolved.producer_semaphore == producer_signal
          && resolved.producer_semaphore_value == producer_signal_value,
          "color pass cross-queue read requires producer timeline signal");
    ManagedDeviceMatrixReadClaim duplicate_claim;
    Check(!registry->AcquireRead(first, kManagedModelMatrixPassColor, consumer_queue,
                                 resolved, duplicate_claim, &reason)
          && ReasonIs(reason, "pass-read-already-claimed"),
          "duplicate color pass read claim is rejected");
    Check(!registry->AcquireRead(first, kManagedModelMatrixPassCount, consumer_queue,
                                 resolved, duplicate_claim, &reason)
          && ReasonIs(reason, "invalid-pass-index"),
          "out-of-range pass index is rejected");
    Check(registry->AcquireRead(first, kManagedModelMatrixPassShadow, queue,
                                resolved, shadow_claim, &reason)
          && shadow_claim.IsIssued() && shadow_claim.pass_index == kManagedModelMatrixPassShadow
          && resolved.same_queue == true && resolved.requires_cross_queue_wait == false,
          "shadow pass same-queue read resolves without cross wait");
    Check(!registry->Retire(first), "active pass read claims defer publication retire");

    // Force a deterministic pending consumer submission with a timeline wait;
    // host-signal the gate only after proving Retire still rejects in-flight.
    Semaphore *consumer_gate = device->CreateTimelineSemaphore(
        ObjectNameBuilder("ManagedMatrixConsumerGate"), 0);
    RenderCmdBuffer *color_consumer_cmd = device->CreateRenderCommandBuffer(
        ObjectNameBuilder("ManagedMatrixColorConsumer"));
    const uint64_t gate_value = consumer_gate ? consumer_gate->PeekNextValue() : 0u;
    const SemaphoreSubmit gate_wait = SemaphoreSubmit::Wait(consumer_gate, gate_value);
    bool color_submitted = color_consumer_cmd && color_consumer_cmd->Begin()
        && color_consumer_cmd->End();
    SubmitResult color_submit{};
    if (color_submitted)
        color_submit = consumer_queue->SubmitDetailed(color_consumer_cmd, &gate_wait, 1, nullptr, 0);
    Check(color_submit.IsSubmitted(), "cross-queue color consumer submission issued");
    Check(registry->CompleteRead(color_claim, color_submit.token, &reason),
          "real consumer token attaches to color read claim");
    Check(!registry->Retire(first), "in-flight color read submission defers retire");
    Check(!registry->CompleteRead(color_claim, color_submit.token, &reason)
          && ReasonIs(reason, "read-claim-stale"),
          "duplicate read completion is rejected");

    // Host signal releases the GPU wait (both queue wrappers share the same
    // VkQueue, so later same-queue submissions are blocked until this value is
    // signaled; proving the pending token blocks retire before signaling).
    bool gate_signaled = false;
    if (consumer_gate && gate_value != 0u)
    {
        VkSemaphore vk_gate = static_cast<VkSemaphore>(*consumer_gate);
        VkSemaphoreSignalInfo signal_info{};
        signal_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        signal_info.semaphore = vk_gate;
        signal_info.value = gate_value;
        gate_signaled = vkSignalSemaphore(device->GetDevice(), &signal_info) == VK_SUCCESS;
        if (gate_signaled)
            consumer_gate->CommitSignalValue(gate_value);
    }
    Check(gate_signaled, "host timeline signal releases pending color consumer");
    Check(gate_signaled && WaitComplete(*consumer_queue, color_submit.token),
          "pending color consumer reaches completion after gate signal");
    Check(!registry->Retire(first), "uncompleted shadow claim defers retire after color completes");

    RenderCmdBuffer *shadow_consumer_cmd = device->CreateRenderCommandBuffer(
        ObjectNameBuilder("ManagedMatrixShadowConsumer"));
    GpuSubmissionToken shadow_token{};
    Check(MakeEmptySubmission(device, queue, shadow_consumer_cmd, shadow_token),
          "shadow consumer real submission issued");
    Check(WaitComplete(*queue, shadow_token), "shadow consumer submission completed");
    Check(registry->CompleteRead(shadow_claim, shadow_token, &reason),
          "completed shadow consumer token attaches to shadow claim");
    Check(!registry->CancelRead(shadow_claim, &reason)
          && ReasonIs(reason, "read-claim-stale"),
          "completed shadow claim cannot be cancelled");
    Check(registry->Retire(first), "publication retires after all pass claims prove complete");
    Check(!registry->Resolve(first, resolved, &reason)
          && ReasonIs(reason, "publication-stale")
          && registry->Resolve(second, resolved, &reason) && resolved.valid,
          "retired publication stops resolving without touching peers");
    Check(!registry->Retire(first), "double retire rejected");

    // CancelRead releases an unsubmitted claim without inventing completion.
    ManagedDeviceMatrixReadClaim cancel_claim;
    Check(registry->AcquireRead(second, kManagedModelMatrixPassShadow, queue,
                                resolved, cancel_claim, &reason),
          "shadow claim opened for cancellation case");
    Check(registry->CancelRead(cancel_claim, &reason)
          && !registry->CancelRead(cancel_claim, &reason),
          "cancel releases unsubmitted claim exactly once");
    Check(registry->Retire(second), "second publication retires after cancelled claim");

    ManagedDeviceMatrixPublication third;
    Check(registry->Publish(request, third, &reason) && third.IsIssued()
          && !registry->Resolve(first, resolved, &reason)
          && registry->Resolve(third, resolved, &reason),
          "reused slot keeps old publication stale");

    // Cross-queue publication without a producer signal is legal only for
    // same-queue consumers; a cross-queue AcquireRead rejects it.
    ManagedDeviceMatrixSourceRequest no_signal_request = request;
    no_signal_request.producer_signal = nullptr;
    no_signal_request.producer_signal_value = 0u;
    ManagedDeviceMatrixPublication no_signal_pub;
    Check(registry->Publish(no_signal_request, no_signal_pub, &reason),
          "publication without optional producer signal issued");
    ManagedDeviceMatrixReadClaim no_signal_claim;
    Check(!registry->AcquireRead(no_signal_pub, kManagedModelMatrixPassColor, consumer_queue,
                                 resolved, no_signal_claim, &reason)
          && ReasonIs(reason, "missing-cross-queue-signal"),
          "cross-queue read rejects publication without producer signal");
    Check(registry->AcquireRead(no_signal_pub, kManagedModelMatrixPassColor, queue,
                                resolved, no_signal_claim, &reason)
          && resolved.same_queue == true,
          "same-queue read accepts publication without optional producer signal");
    Check(registry->CancelRead(no_signal_claim, &reason)
          && registry->Retire(no_signal_pub),
          "no-signal publication cleans up after same-queue read cancel");

    // Managed CPU upload: real staging GPU copy, real Write use, real token
    // publication, and actual target bytes readback.
    BufferHandle upload_handle = buffers->CreateDeviceBuffer(
        ObjectNameBuilder("ManagedMatrixUploadTarget"),
        BufferUsageFlagBits::eStorageBuffer | BufferUsageFlagBits::eShaderDeviceAddress
            | BufferUsageFlagBits::eTransferDst,
        128u, nullptr, BufferAllocPolicy::CPUVisible, SharingMode::Exclusive);
    Check(upload_handle.IsValid(), "CPU upload target buffer created");
    uint64_t upload_source[16] = {};
    for (uint32_t i = 0u; i < 16u; ++i)
        upload_source[i] = 0x11110000ull + i;
    const uint64_t upload_bytes_copy[16] = {
        1ull, 2ull, 3ull, 4ull, 5ull, 6ull, 7ull, 8ull,
        9ull, 10ull, 11ull, 12ull, 13ull, 14ull, 15ull, 16ull
    };
    std::memcpy(upload_source, upload_bytes_copy, sizeof(upload_bytes_copy));
    ManagedDeviceMatrixPublication upload_pub;
    const char *upload_reason = nullptr;
    Check(registry->UploadCpuMatrices(upload_handle, 0u, upload_source, 2u, 7u,
                                      upload_pub, &upload_reason)
          && upload_pub.IsIssued() && ReasonIs(upload_reason, "ok"),
          "managed CPU upload publishes real token and write use");
    ResolvedManagedDeviceMatrixSource upload_resolved;
    Check(registry->Resolve(upload_pub, upload_resolved, &upload_reason)
          && upload_resolved.valid && upload_resolved.buffer == upload_handle
          && upload_resolved.byte_offset == 0u && upload_resolved.instance_count == 2u
          && upload_resolved.topology_generation == 7u
          && upload_resolved.producer_semaphore != nullptr
          && upload_resolved.producer_semaphore_value != 0u,
          "upload publication resolves with producer signal and range");
    bool bytes_match = false;
    if (upload_handle.IsValid())
    {
        MappedWindow mapped = buffers->MapDeviceBuffer(upload_handle, 0u, 128u);
        if (mapped.IsValid())
        {
            uint64_t readback[16] = {};
            std::memcpy(readback, mapped.Resolve(), sizeof(readback));
            buffers->UnmapDeviceBuffer(upload_handle);
            bytes_match = true;
            for (int i = 0; i < 16; ++i)
                if (readback[i] != upload_source[i])
                    bytes_match = false;
        }
    }
    Check(bytes_match, "managed CPU upload target bytes match source after real GPU copy");
    ManagedDeviceMatrixReadClaim upload_claim;
    Check(registry->AcquireRead(upload_pub, kManagedModelMatrixPassColor, consumer_queue,
                                upload_resolved, upload_claim, &upload_reason),
          "uploaded publication acquires cross-queue read evidence");
    RenderCmdBuffer *upload_consumer_cmd = device->CreateRenderCommandBuffer(
        ObjectNameBuilder("ManagedMatrixUploadConsumer"));
    GpuSubmissionToken upload_consumer{};
    Check(MakeEmptySubmission(device, consumer_queue, upload_consumer_cmd, upload_consumer),
          "upload consumer submission issued");
    Check(WaitComplete(*consumer_queue, upload_consumer)
          && registry->CompleteRead(upload_claim, upload_consumer, &upload_reason)
          && registry->Retire(upload_pub),
          "uploaded publication retires after consumer completion");

    ManagedDeviceMatrixPublication invalid_upload;
    Check(!registry->UploadCpuMatrices(upload_handle, 0u, nullptr, 2u, 7u,
                                       invalid_upload, &upload_reason)
          && ReasonIs(upload_reason, "invalid-upload-arguments"),
          "null CPU upload payload is rejected");
    Check(!registry->UploadCpuMatrices(upload_handle, 0u, upload_source, 3u, 7u,
                                       invalid_upload, &upload_reason)
          && ReasonIs(upload_reason, "range-out-of-bounds"),
          "CPU upload exceeding target range is rejected");

    if (upload_handle.IsValid())
        Check(buffers->ReleaseDeviceBuffer(upload_handle) != BufferReleaseStatus::Failed,
              "upload target buffer release accepted");

    Check(WaitComplete(*queue, producer), "producer submission completed");
    Check(registry->Retire(third), "last publication retire accepted");
    Check(!registry->Resolve(third, resolved, &reason), "retired last publication invalid");
    Check(registry->Retire(foreign_publication) == false,
          "foreign registry publication cannot retire local registry");

    // Delete command buffers before releasing their use-set resource holds.
    delete upload_consumer_cmd;
    delete shadow_consumer_cmd;
    delete color_consumer_cmd;
    delete read_only_cmd;
    delete spare_cmd;
    delete producer_cmd;
    const BufferReleaseStatus release_status = buffers->ReleaseDeviceBuffer(handle);
    Check(release_status != BufferReleaseStatus::Failed, "managed matrix buffer release accepted");

    delete consumer_queue;
    delete queue;
    delete producer_signal;
    delete consumer_gate;
    (void)app.Close();
    if (failed == 0)
    {
        GLogInfo(u8"=== TestManagedMatrixSource: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestManagedMatrixSource: %d checks, %d failed ===", checks, failed);
    return 1;
}
