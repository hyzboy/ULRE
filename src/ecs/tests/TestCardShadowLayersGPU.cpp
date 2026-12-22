#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/scene/render/CardShadowExclusionContract.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::render::vulkan;

namespace
{
    constexpr uint32_t kPixels = 64u;
    constexpr uint32_t kCandidates = 12u;

    struct CandidateGpu
    {
        uint64_t owner = 0u;
        float depth = 0.0f;
        uint32_t pad = 0u;
    };

    struct LayersGpu
    {
        uint64_t nearest_owner = 0u;
        float nearest_depth = 0.0f;
        uint32_t pad0 = 0u;
        uint64_t secondary_owner = 0u;
        float secondary_depth = 0.0f;
        uint32_t pad1 = 0u;
    };

    struct PushConstants
    {
        uint64_t candidates_addr = 0u;
        uint64_t layers_addr = 0u;
        uint32_t pixel_count = 0u;
        uint32_t candidate_count = 0u;
    };

    static_assert(sizeof(CandidateGpu) == 16u);
    static_assert(sizeof(LayersGpu) == 32u);
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowLayersGPU"));
    AppFramework app(OS_TEXT("TestCardShadowLayersGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning("[CardShadowLayersGPU] no Vulkan device; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    GraphicsContext *gc = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    Device *dev = app.GetDevice();
    if (!gc || !dev || !gc->GetBufferManager())
    {
        GLogError("[CardShadowLayersGPU] graphics context unavailable");
        (void)app.Close();
        return 1;
    }

    ValueArray<CandidateGpu> candidates;
    ValueArray<LayersGpu> gpu_layers;
    ValueArray<LayersGpu> cpu_layers;
    candidates.Reserve(static_cast<int>(kPixels * kCandidates));
    gpu_layers.Reserve(static_cast<int>(kPixels));
    cpu_layers.Reserve(static_cast<int>(kPixels));

    for (uint32_t pixel = 0u; pixel < kPixels; ++pixel)
    {
        ShadowDepthLayers layers;
        for (uint32_t i = 0u; i < kCandidates; ++i)
        {
            CandidateGpu candidate;
            const uint32_t h = (pixel * 101u + i * 37u + (i * i * 13u)) % 97u;
            if (h < 2u)
            {
                // Invalid slots: zero owner, NaN/out-of-range depth.
                if (h == 0u)
                    candidate = { 0u, 0.5f, 0u };
                else
                    candidate = { uint64_t(1u + pixel), NAN, 0u };
            }
            else
            {
                candidate.owner = uint64_t(1u + (pixel % 5u));
                if (h % 3u == 0u)
                    candidate.owner = uint64_t(1u + ((pixel + 1u) % 5u));
                candidate.depth = static_cast<float>(1u + (h % 50u)) / 64.0f;
            }
            candidates.Add(candidate);
            InsertShadowLayerCandidate(layers, { candidate.depth, candidate.owner });
        }
        LayersGpu expected;
        expected.nearest_owner = layers.nearest_owner;
        expected.nearest_depth = layers.nearest_depth;
        expected.secondary_owner = layers.secondary_owner;
        expected.secondary_depth = layers.secondary_depth;
        cpu_layers.Add(expected);
    }

    const VkDeviceSize input_bytes = static_cast<VkDeviceSize>(candidates.GetCount()) * sizeof(CandidateGpu);
    ::hgl::render::vulkan::Buffer *input = dev->CreateBuffer(
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        input_bytes, input_bytes, BufferAllocPolicy::CPUVisible);
    if (input)
    {
        void *mapped = input->Map(0u, input_bytes);
        if (mapped)
        {
            memcpy(mapped, candidates.GetData(), static_cast<size_t>(input_bytes));
            input->Unmap();
        }
        else
            ok = false;
    }
    ::hgl::render::vulkan::Buffer *output = dev->CreateBuffer(
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        static_cast<VkDeviceSize>(kPixels) * sizeof(LayersGpu),
        static_cast<VkDeviceSize>(kPixels) * sizeof(LayersGpu),
        BufferAllocPolicy::CPUVisible);
    ok = input && output;
    const AnsiString glsl = ::hgl::scene::assets::LoadShaderLibrarySourceText("compute/card_shadow_layers_probe.glsl");
    ComputePipeline *pipeline = (ok && !glsl.IsEmpty())
        ? gc->GetMaterialManager()->CreateComputePipeline(
              "CardShadowLayersProbe.TwoLayer",
              glsl,
              sizeof(PushConstants))
        : nullptr;
    ok = ok && pipeline != nullptr;
    AutoDelete<ComputeCmdBuffer> cmd(ok ? dev->CreateComputeCommandBuffer("CardShadowLayersProbe") : nullptr);
    AutoDelete<::hgl::render::vulkan::Queue> queue(ok ? dev->CreateQueue("CardShadowLayersProbe") : nullptr);
    ok = ok && cmd && queue;
    GpuSubmissionToken submitted_token{};
    if (ok)
    {
        PushConstants pc;
        pc.candidates_addr = dev->GetBufferDeviceAddressAligned16(input->GetBuffer());
        pc.layers_addr = dev->GetBufferDeviceAddressAligned16(output->GetBuffer());
        pc.pixel_count = kPixels;
        pc.candidate_count = kCandidates;
        ok = pc.candidates_addr != 0u && pc.layers_addr != 0u;
        if (ok && cmd->Begin())
        {
            cmd->BindPipeline(pipeline);
            gc->BindGlobalDescriptorSets(cmd, pipeline->GetPipelineLayout());
            cmd->PushConstants(pipeline->GetPipelineLayout(), &pc, sizeof(pc));
            cmd->Dispatch((kPixels + 63u) / 64u);
            ok = cmd->End() && queue->Submit(cmd, nullptr, 0, nullptr, 0, &submitted_token)
              && queue->WaitLastSubmitFence();
        }
        else
            ok = false;
    }

    if (ok)
    {
        const void *mapped = output->Map(0u, output->GetSize());
        ok = mapped != nullptr;
        if (ok)
        {
            const LayersGpu *result = static_cast<const LayersGpu *>(mapped);
            for (uint32_t p = 0u; p < kPixels; ++p)
            {
                const LayersGpu &gpu = result[p];
                const LayersGpu &cpu = cpu_layers[p];
                if (gpu.nearest_owner != cpu.nearest_owner
                 || gpu.secondary_owner != cpu.secondary_owner
                 || gpu.nearest_depth != cpu.nearest_depth
                 || gpu.secondary_depth != cpu.secondary_depth)
                {
                    GLogError("[CardShadowLayersGPU] mismatch pixel=%u gpu=(%llu,%f,%llu,%f) cpu=(%llu,%f,%llu,%f)",
                              p,
                              static_cast<unsigned long long>(gpu.nearest_owner), gpu.nearest_depth,
                              static_cast<unsigned long long>(gpu.secondary_owner), gpu.secondary_depth,
                              static_cast<unsigned long long>(cpu.nearest_owner), cpu.nearest_depth,
                              static_cast<unsigned long long>(cpu.secondary_owner), cpu.secondary_depth);
                    ok = false;
                    break;
                }
            }
            output->Unmap();
        }
    }

    if (pipeline && gc && gc->GetMaterialManager())
        gc->GetMaterialManager()->ReleaseComputePipeline(pipeline);
    if (gc)
    {
        // Sanitize both success and failure paths: a valid submission credential
        // must be retired even when WaitLastSubmitFence or readback failed.
        if (submitted_token.IsValid() && queue && !queue->WaitLastSubmitFence())
            dev->WaitIdle();
        gc->DispatchCredentialRetires(submitted_token);
        gc->PumpBufferRetirement();
    }
    // Ensure the queue/commands no longer reference the buffers before destruction.
    if (dev && !dev->WaitIdle())
        ok = false;
    cmd = nullptr;
    queue = nullptr;
    if (input)
        BufferLifecycleAccess::Destroy(input);
    if (output)
        BufferLifecycleAccess::Destroy(output);
    ok = app.Close().IsTerminalSuccess() && ok;
    GLogInfo(u8"[CardShadowLayersGPU] %s", ok ? u8"GPU layer algorithm matched CPU" : u8"FAILED");
    return ok ? 0 : 1;
}
