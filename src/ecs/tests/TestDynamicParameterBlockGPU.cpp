#include <hgl/ecs/support/dynamic/DynamicParameterBlock.h>
#include <hgl/mtl/contract/WaveRibbonContract.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/app/AppFramework.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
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
            GLogError(u8"DynamicParameterBlockGPU FAIL: %s", what);
        }
    }

    mtl::contract::WaveRibbonParameterBlock MakeBlock(const uint32_t payload,
                                                      const float phase,
                                                      const uint32_t shadow_flags = 0u)
    {
        mtl::contract::WaveRibbonParameterBlock block{};
        block.material.payload_index = payload;
        block.material.texture_reference_index = payload + 1u;
        block.material.shadow_bias_multiplier = 1.25f;
        block.material.shadow_flags = shadow_flags;
        block.material.shadow_owner_lo = 11u;
        block.material.shadow_owner_hi = 22u;
        block.phase = phase;
        block.layout_version = mtl::contract::WAVE_RIBBON_LAYOUT_VERSION;
        return block;
    }

    BufferRangePoolConfig MakeConfig(const uint32_t max_ranges)
    {
        BufferRangePoolConfig config;
        config.initial_block_bytes = 4096u;
        config.max_total_bytes = 4096u;
        config.max_ranges = max_ranges;
        config.alignment = 16u;
        return config;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestDynamicParameterBlockGPU"));
    GLogInfo(u8"=== sc-dparam: per-object immutable dynamic parameter blocks ===");

    AppFramework app(OS_TEXT("TestDynamicParameterBlockGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 DynamicParameterBlock 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    Check(device != nullptr, "device init");
    if (!device)
        return 1;

    RenderCmdBuffer *cmd_a = device->CreateRenderCommandBuffer(ObjectNameBuilder("ParamCmdA"));
    RenderCmdBuffer *cmd_old = device->CreateRenderCommandBuffer(ObjectNameBuilder("ParamCmdOld"));
    RenderCmdBuffer *cmd_new = device->CreateRenderCommandBuffer(ObjectNameBuilder("ParamCmdNew"));
    Check(cmd_a && cmd_old && cmd_new, "command buffers created");
    if (!cmd_a || !cmd_old || !cmd_new)
        return 1;

    // Scenario 1: multiple objects, pause, identical value, re-record and old-version retention.
    {
        DynamicParameterBlockStore store;
        const char *reason = nullptr;
        Check(store.Init(device, MakeConfig(16u), "DynamicParamBlocks"), "store init");
        const auto b1 = MakeBlock(7u, 0.25f, 2u);
        const auto b2 = MakeBlock(9u, 0.75f, 1u);
        Check(store.SetBlock(101u, b1, &reason) && store.SetBlock(102u, b2, &reason),
              "two objects publish independent v1 blocks");
        Check(store.GetVersion(101u) == 1u && store.GetVersion(102u) == 1u,
              "versions start at 1 per object");
        Check(store.SetBlock(101u, b1, &reason) && store.GetVersion(101u) == 1u,
              "identical block does not create a new version");
        Check(store.SetPhase(101u, 0.25f, &reason) && store.GetVersion(101u) == 1u,
              "identical phase does not create a new version");

        Check(cmd_a->Begin(), "cmd_a begin");
        uint64_t addr1 = 0u;
        uint64_t addr2 = 0u;
        Check(store.BindForRecord(101u, cmd_a, addr1)
              && store.BindForRecord(102u, cmd_a, addr2)
              && addr1 != 0u && addr2 != 0u && addr1 != addr2,
              "per-object addresses differ and record read uses");
        Check(cmd_a->End(), "cmd_a end");
        Check(cmd_a->RequestUseDiscard("param-test").Ok()
              && cmd_a->ConfirmUseDiscard("param-test").Ok(),
              "cmd_a uses confirmed discarded");

        Check(store.SetPaused(101u, true) && store.IsPaused(101u), "pause object");
        Check(store.SetPhase(101u, 0.9f, &reason)
              && reason && std::strcmp(reason, "paused-preserved") == 0
              && store.GetVersion(101u) == 1u,
              "paused object keeps value and version");
        mtl::contract::WaveRibbonParameterBlock got{};
        Check(store.GetBlock(101u, got) && got.phase == 0.25f && got.material.payload_index == 7u,
              "paused object block unchanged");
        Check(store.SetPaused(101u, false) && !store.IsPaused(101u), "resume object");

        BufferRangeHandle old_handle = store.GetCurrentHandle(101u);
        Check(old_handle.IsValid(), "capture old v1 handle");
        Check(cmd_old->Begin(), "cmd_old begin");
        uint64_t old_addr = 0u;
        Check(old_handle.BindBda(cmd_old, ResourceUsage::Read, 0u,
                                 sizeof(mtl::contract::WaveRibbonParameterBlock), old_addr)
              && old_addr != 0u,
              "old version recorded in command use");
        Check(cmd_old->End(), "cmd_old end");
        old_handle = BufferRangeHandle{};

        Check(store.SetPhase(101u, 0.5f, &reason) && store.GetVersion(101u) == 2u,
              "phase change publishes v2");
        Check(store.GetBlock(101u, got) && got.phase == 0.5f
              && got.material.payload_index == 7u && got.material.shadow_flags == 2u
              && got.material.shadow_owner_lo == 11u && got.layout_version == mtl::contract::WAVE_RIBBON_LAYOUT_VERSION,
              "v2 preserves standard material row prefix");
        store.Collect();
        Check(store.GetPoolStats().active_ranges == 3u,
              "old v1 range retained while command use unresolved");

        Check(cmd_new->Begin(), "cmd_new begin");
        uint64_t new_addr = 0u;
        Check(store.BindForRecord(101u, cmd_new, new_addr) && new_addr != 0u
              && new_addr != old_addr,
              "v2 records new immutable range");
        Check(cmd_new->End(), "cmd_new end");
        Check(cmd_new->RequestUseDiscard("param-new-test").Ok()
              && cmd_new->ConfirmUseDiscard("param-new-test").Ok(),
              "cmd_new uses discarded");
        Check(cmd_old->RequestUseDiscard("param-old-test").Ok()
              && cmd_old->ConfirmUseDiscard("param-old-test").Ok(),
              "cmd_old uses discarded");
        store.Collect();
        Check(store.GetPoolStats().active_ranges == 2u,
              "old v1 recycled after use convergence");

        // Re-record the same current handle on a reset command buffer.
        Check(cmd_a->Begin(), "cmd_a re-begin");
        uint64_t re_addr = 0u;
        Check(store.BindForRecord(101u, cmd_a, re_addr) && re_addr == new_addr,
              "re-record returns same immutable range address");
        Check(cmd_a->End(), "cmd_a re-end");
        Check(cmd_a->RequestUseDiscard("param-re-test").Ok()
              && cmd_a->ConfirmUseDiscard("param-re-test").Ok(),
              "cmd_a re-record uses discarded");

        Check(store.SetPhase(101u, 0.9f, &reason) && store.GetVersion(101u) == 3u,
              "resumed object advances phase");
        Check(!store.SetPhase(101u, NAN, &reason) && store.GetVersion(101u) == 3u
              && reason && std::strcmp(reason, "non-finite-phase") == 0,
              "non-finite phase rejected preserving version");

        auto bad = MakeBlock(7u, 0.4f, 2u);
        bad.layout_version = mtl::contract::WAVE_RIBBON_LAYOUT_VERSION + 1u;
        Check(!store.SetBlock(101u, bad, &reason) && store.GetVersion(101u) == 3u,
              "invalid layout version rejected preserving old version");

        Check(store.RemoveObject(102u) && store.GetVersion(102u) == 0u, "object removal");
        store.Collect();
        Check(store.GetPoolStats().active_ranges == 1u, "removed object range reclaimed");
        Check(store.Shutdown(true), "store shutdown");
    }

    // Scenario 2: capacity/budget failure preserves previous complete version.
    {
        DynamicParameterBlockStore store;
        const char *reason = nullptr;
        Check(store.Init(device, MakeConfig(1u), "DynamicParamBudget"), "budget store init");
        const auto b1 = MakeBlock(3u, 0.1f);
        Check(store.SetBlock(201u, b1, &reason) && store.GetVersion(201u) == 1u,
              "first block fits max_ranges=1");
        mtl::contract::WaveRibbonParameterBlock b2 = b1;
        b2.phase = 0.2f;
        Check(!store.SetBlock(201u, b2, &reason)
              && reason && std::strcmp(reason, "parameter-pool-acquire-failed") == 0,
              "budget failure reports acquire failure");
        mtl::contract::WaveRibbonParameterBlock got{};
        Check(store.GetVersion(201u) == 1u && store.GetBlock(201u, got) && got.phase == 0.1f,
              "budget failure preserves previous complete block");
        Check(store.GetPoolStats().allocation_failures > 0u, "budget failure counted");
        Check(store.Shutdown(true), "budget store shutdown");
    }

    // Scenario 3: unknown completion remains held and is not recycled.
    {
        DynamicParameterBlockStore store;
        const char *reason = nullptr;
        Check(store.Init(device, MakeConfig(8u), "DynamicParamUnknown"), "unknown store init");
        const auto b1 = MakeBlock(5u, 0.3f);
        Check(store.SetBlock(301u, b1, &reason), "unknown scenario v1");
        BufferRangeHandle old_handle = store.GetCurrentHandle(301u);
        Check(cmd_old->Begin(), "unknown cmd begin");
        uint64_t addr = 0u;
        Check(old_handle.BindBda(cmd_old, ResourceUsage::Read, 0u,
                                 sizeof(mtl::contract::WaveRibbonParameterBlock), addr),
              "unknown old range bound");
        Check(cmd_old->End(), "unknown cmd end");
        old_handle = BufferRangeHandle{};
        Check(store.SetPhase(301u, 0.4f, &reason) && store.GetVersion(301u) == 2u,
              "unknown scenario v2");
        ResourceUseIndexAccess access = device->GetDevAttr()->AcquireUseIndexForRetirement();
        ResourceUseIndex *index = access.Get();
        Check(index != nullptr, "resource use index available");
        if (index)
        {
            index->SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultReserve);
            store.Collect();
        }
        Check(cmd_old->RequestUseDiscard("param-unknown").Ok()
              && cmd_old->ConfirmUseDiscard("param-unknown").Ok(),
              "unknown command uses discarded");
        store.Collect();
        Check(store.GetPoolStats().active_ranges == 2u,
              "unknown completion keeps old range unrecycled even after use discard");
        if (index)
        {
            index->SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultNone);
            store.Collect();
        }
        Check(store.GetPoolStats().active_ranges == 1u,
              "old range recycles only after evidence becomes provable");
        Check(store.Shutdown(true), "unknown store final shutdown");
    }

    delete cmd_a;
    delete cmd_old;
    delete cmd_new;
    (void)app.Close();

    if (failed == 0)
    {
        GLogInfo(u8"=== TestDynamicParameterBlockGPU: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestDynamicParameterBlockGPU: %d checks, %d failed ===", checks, failed);
    return 1;
}
