#include <hgl/scene/vulkan/ManagedDeviceMatrixSourceRegistry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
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

    hgl::render::vulkan::Queue *queue =
        device->CreateQueue(ObjectNameBuilder("ManagedMatrixQueue"), 4);
    RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("ManagedMatrixCmd"));
    Check(queue && cmd && cmd->Begin() && cmd->End(), "real queue command ready");
    if (failed)
    {
        delete cmd;
        delete queue;
        (void)app.Close();
        return 1;
    }
    const SubmitResult submit = queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
    Check(submit.IsSubmitted() && submit.token.IsValid(), "real producer token issued");
    const GpuSubmissionToken producer = submit.token;

    const uint32_t count = 4u;
    const uint64_t matrix_bytes = uint64_t(count) * 64ull;
    BufferHandle handle = buffers->CreateDeviceBuffer(
        ObjectNameBuilder("ManagedMatrixSource"),
        BufferUsageFlagBits::eStorageBuffer | BufferUsageFlagBits::eShaderDeviceAddress,
        matrix_bytes, nullptr, BufferAllocPolicy::Auto, SharingMode::Exclusive);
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

    ManagedDeviceMatrixSourceRequest request{};
    request.buffer = handle;
    request.byte_offset = 0u;
    request.instance_count = count;
    request.layout_version = kManagedModelMatrixLayoutRowMajor4x4;
    request.topology_generation = 1u;
    request.producer_completion = producer;

    ManagedDeviceMatrixPublication forged;
    ResolvedManagedDeviceMatrixSource resolved;
    const char *reason = nullptr;
    Check(!registry->Resolve(forged, resolved, &reason)
          && reason && std::strcmp(reason, "missing-publication") == 0,
          "unissued publication is rejected");

    ManagedDeviceMatrixSourceRequest bad = request;
    bad.producer_completion = GpuSubmissionToken{};
    ManagedDeviceMatrixPublication publication;
    Check(!registry->Publish(bad, publication, &reason)
          && !publication.IsIssued()
          && reason && std::strcmp(reason, "invalid-producer-token") == 0,
          "missing write credential is rejected");
    bad = request;
    bad.producer_completion.device_generation += 1u;
    Check(!registry->Publish(bad, publication, &reason)
          && reason && std::strcmp(reason, "invalid-producer-token") == 0,
          "foreign device generation token is rejected");
    bad = request;
    bad.byte_offset = 8u;
    Check(!registry->Publish(bad, publication, &reason)
          && reason && std::strcmp(reason, "unaligned-byte-offset") == 0,
          "unaligned matrix range is rejected");
    bad = request;
    bad.instance_count = count + 1u;
    Check(!registry->Publish(bad, publication, &reason)
          && reason && std::strcmp(reason, "range-out-of-bounds") == 0,
          "out-of-range matrix count is rejected");
    bad = request;
    bad.layout_version = 2u;
    Check(!registry->Publish(bad, publication, &reason)
          && reason && std::strcmp(reason, "unsupported-layout") == 0,
          "unsupported layout is rejected");
    bad = request;
    bad.topology_generation = 0u;
    Check(!registry->Publish(bad, publication, &reason)
          && reason && std::strcmp(reason, "invalid-topology-generation") == 0,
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
    // Opaque handles cannot be forged, but a publication from another manager
    // instance must not resolve against this registry.
    ManagedDeviceMatrixSourceRegistry foreign_registry;
    Check(foreign_registry.Init(graphics), "foreign registry initialized");
    ManagedDeviceMatrixPublication foreign_publication;
    Check(foreign_registry.Publish(request, foreign_publication, &reason),
          "foreign registry publication issued");
    Check(!registry->Resolve(foreign_publication, resolved, &reason)
          && reason && std::strcmp(reason, "unknown-publication") == 0,
          "unrelated registry publication is rejected");

    request = ManagedDeviceMatrixSourceRequest{};
    request.buffer = handle;
    request.byte_offset = 0u;
    request.instance_count = count;
    request.layout_version = kManagedModelMatrixLayoutRowMajor4x4;
    request.topology_generation = 1u;
    request.producer_completion = producer;
    Check(registry->Resolve(first, resolved, &reason)
          && resolved.valid && resolved.buffer == handle
          && SameResourceIdentity(resolved.buffer_identity, buffer_identity)
          && resolved.byte_offset == 0u
          && resolved.device_address == buffer_base
          && resolved.instance_count == count
          && resolved.layout_version == kManagedModelMatrixLayoutRowMajor4x4
          && resolved.topology_generation == 1u
          && resolved.producer_completion.queue_instance == producer.queue_instance
          && resolved.producer_completion.submit_serial == producer.submit_serial,
          "resolve returns immutable validated source and token");
    Check(registry->Resolve(second, resolved, &reason)
          && resolved.valid && resolved.byte_offset == 64u
          && resolved.device_address == buffer_base + 64u
          && resolved.instance_count == count - 1u
          && resolved.topology_generation == 2u,
          "resolve keeps second publication range and topology separate");

    Check(registry->Retire(first), "publication retire accepted");
    Check(!registry->Resolve(first, resolved, &reason)
          && reason && std::strcmp(reason, "publication-stale") == 0
          && registry->Resolve(second, resolved, &reason) && resolved.valid,
          "retired publication stops resolving without touching peers");
    Check(!registry->Retire(first), "double retire rejected");
    ManagedDeviceMatrixPublication third;
    Check(registry->Publish(request, third, &reason) && third.IsIssued()
          && !registry->Resolve(first, resolved, &reason)
          && registry->Resolve(third, resolved, &reason),
          "reused slot keeps old publication stale");

    Check(WaitComplete(*queue, producer), "producer submission completed");
    Check(registry->Retire(third), "last publication retire accepted");
    Check(!registry->Resolve(third, resolved, &reason), "retired last publication invalid");
    const BufferReleaseStatus release_status = buffers->ReleaseDeviceBuffer(handle);
    Check(release_status != BufferReleaseStatus::Failed, "managed matrix buffer release accepted");

    delete cmd;
    delete queue;
    (void)app.Close();
    if (failed == 0)
    {
        GLogInfo(u8"=== TestManagedMatrixSource: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestManagedMatrixSource: %d checks, %d failed ===", checks, failed);
    return 1;
}
