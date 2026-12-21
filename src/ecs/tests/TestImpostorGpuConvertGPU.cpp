#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKTextureCreateInfo.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<cmath>
#include<cstdio>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::render::vulkan;

namespace
{
    constexpr const char *kModelURI = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";

    bool Check(const bool ok, const char *what)
    {
        if (!ok) GLogError("[ImpostorGpuConvertGPU] %s", what);
        return ok;
    }

    ImpostorGenerateSpec MakeSpec(const ImpostorMaterialMode mode,
                                  const ImpostorDepthEncoding depth,
                                  const ImpostorOutputFormat format,
                                  const char *name)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = name;
        spec.model_uri = kModelURI;
        spec.mode = mode;
        spec.depth = depth;
        spec.SetAllChannelFormats(format);
        spec.width = 32u;
        spec.height = 32u;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 2u;
        spec.views.elevation_count = 1u;
        spec.light_direction[0] = 0.2f;
        spec.light_direction[1] = 0.7f;
        spec.light_direction[2] = 0.68f;
        spec.light_color[0] = 1.0f;
        spec.light_color[1] = 0.98f;
        spec.light_color[2] = 0.94f;
        spec.ambient_color[0] = 0.22f;
        spec.ambient_color[1] = 0.24f;
        spec.ambient_color[2] = 0.28f;
        return spec;
    }

    VkFormat OutputVkFormat(const ImpostorOutputFormat format)
    {
        switch (format)
        {
        case ImpostorOutputFormat::RGB5A1: return PF_RGB5A1;
        case ImpostorOutputFormat::R8UN: return PF_R8UN;
        default: return PF_RGBA8UN;
        }
    }

    uint32_t OutputBpp(const ImpostorOutputFormat format)
    {
        switch (format)
        {
        case ImpostorOutputFormat::RGB5A1: return 2u;
        case ImpostorOutputFormat::R8UN: return 1u;
        default: return 4u;
        }
    }

    bool IsRequiredChannel(const ImpostorMaterialMode mode,
                           const ImpostorDepthEncoding depth,
                           const ImpostorChannel channel)
    {
        if (channel == ImpostorChannel::ShadedColor)
            return true;
        if (channel == ImpostorChannel::Depth)
            return depth == ImpostorDepthEncoding::Unorm8;
        return mode == ImpostorMaterialMode::PBRSurface;
    }

    ::hgl::render::vulkan::Texture2DArray *CreateTestArray(TextureManager *tm,
                                        const uint32_t width,
                                        const uint32_t height,
                                        const uint32_t layers,
                                        const VkFormat format,
                                        const char *name)
    {
        AutoDelete<::hgl::render::vulkan::TextureCreateInfo> tci(new ::hgl::render::vulkan::TextureCreateInfo(format));
        if (!tm || !tci)
            return nullptr;
        tci->extent.width = width;
        tci->extent.height = height;
        tci->extent.depth = layers;
        tci->origin_mipmaps = 1u;
        tci->target_mipmaps = 1u;
        tci->usage |= ImageUsageFlagBits::eTransferSrc;
        return tm->CreateTexture2DArray(tci.Finish());
    }

    uint32_t Quant5(const uint8_t value)
    {
        return static_cast<uint32_t>(std::floor(static_cast<float>(value) * (31.0f / 255.0f) + 0.5f));
    }

    bool CompareReadbackToCapture(const ValueArray<uint8_t> &gpu_pixels,
                                  const TextureReadbackInfo &info,
                                  const ImpostorChannelImage &cpu,
                                  const ImpostorOutputFormat format,
                                  const char *label)
    {
        if (!info.valid || info.width != cpu.width || info.height != cpu.height)
            return Check(false, label);
        const uint32_t bpp = OutputBpp(format);
        if (info.pixel_size != bpp)
            return Check(false, label);
        if (format == ImpostorOutputFormat::R8UN)
        {
            for (uint32_t y = 0u; y < cpu.height; ++y)
            {
                const uint8_t *gpu_row = gpu_pixels.GetData() + static_cast<size_t>(y) * info.row_pitch;
                const uint8_t *cpu_row = cpu.rgba.GetData() + static_cast<size_t>(y) * cpu.width * 4u;
                for (uint32_t x = 0u; x < cpu.width; ++x)
                    if (gpu_row[x] != cpu_row[x * 4u])
                        return Check(false, label);
            }
            return true;
        }
        if (format == ImpostorOutputFormat::RGBA8UN)
        {
            for (uint32_t y = 0u; y < cpu.height; ++y)
            {
                const uint8_t *gpu_row = gpu_pixels.GetData() + static_cast<size_t>(y) * info.row_pitch;
                const uint8_t *cpu_row = cpu.rgba.GetData() + static_cast<size_t>(y) * cpu.width * 4u;
                for (uint32_t x = 0u; x < cpu.width * 4u; ++x)
                    if (gpu_row[x] != cpu_row[x])
                        return Check(false, label);
            }
            return true;
        }

        for (uint32_t y = 0u; y < cpu.height; ++y)
        {
            const uint8_t *gpu_row = gpu_pixels.GetData() + static_cast<size_t>(y) * info.row_pitch;
            const uint8_t *cpu_row = cpu.rgba.GetData() + static_cast<size_t>(y) * cpu.width * 4u;
            for (uint32_t x = 0u; x < cpu.width; ++x)
            {
                const uint16_t packed = static_cast<uint16_t>(gpu_row[x * 2u])
                                      | (static_cast<uint16_t>(gpu_row[x * 2u + 1u]) << 8u);
                const int r5 = (packed >> 11u) & 31u;
                const int g5 = (packed >> 6u) & 31u;
                const int b5 = (packed >> 1u) & 31u;
                const int a1 = packed & 1u;
                const uint8_t *c = cpu_row + x * 4u;
                if (std::abs(r5 - static_cast<int>(Quant5(c[0]))) > 1
                 || std::abs(g5 - static_cast<int>(Quant5(c[1]))) > 1
                 || std::abs(b5 - static_cast<int>(Quant5(c[2]))) > 1
                 || a1 != (c[3] >= 128u ? 1 : 0))
                    return Check(false, label);
            }
        }
        return true;
    }

    bool TestDirectConversion(GraphicsContext *gc,
                              const ImpostorMaterialMode mode,
                              const ImpostorDepthEncoding depth,
                              const ImpostorOutputFormat format,
                              const char *name)
    {
        bool ok = true;
        TextureManager *tm = gc ? gc->GetTextureManager() : nullptr;
        ::hgl::render::vulkan::Device *device = gc ? gc->GetDevice() : nullptr;
        ok = Check(tm && device, "graphics resources") && ok;
        if (!ok)
            return false;

        ImpostorGenerateSpec spec = MakeSpec(mode, depth, format, name);
        AutoDelete<ImpostorCaptureRenderer> renderer(new ImpostorCaptureRenderer(gc));
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        ok = Check(renderer->Initialize(spec, kModelURI, &reason), "renderer init") && ok;
        if (!ok)
            return false;

        SharedPtr<ImpostorSnapshot> channel_owner(new ImpostorSnapshot());
        channel_owner->owner = tm;
        const VkFormat fmt = OutputVkFormat(format);
        const ImpostorChannel channels[] = {
            ImpostorChannel::ShadedColor,
            ImpostorChannel::BaseColor,
            ImpostorChannel::Normal,
            ImpostorChannel::Material,
            ImpostorChannel::Emissive,
            ImpostorChannel::Depth,
        };
        for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
        {
            if (!IsRequiredChannel(mode, depth, channels[i]))
                continue;
            ::hgl::render::vulkan::Texture2DArray *array = CreateTestArray(
                tm, spec.width, spec.height, 2u, fmt, GetImpostorChannelName(channels[i]));
            ok = Check(array != nullptr, "create test output array") && ok;
            if (!ok)
                return false;
            channel_owner->channels[i] = array;
        }

        for (uint32_t layer = 0u; layer < 2u && ok; ++layer)
            ok = Check(renderer->CaptureViewToTextures(layer, channel_owner->channels, &reason),
                       "capture view into GPU arrays") && ok;
        ImpostorCaptureData cpu;
        if (ok)
            ok = Check(renderer->CaptureAll(cpu, &reason), "capture CPU reference") && ok;
        if (!ok)
            return false;

        for (uint32_t i = 0u; i < kImpostorChannelCount && ok; ++i)
        {
            if (!IsRequiredChannel(mode, depth, channels[i]))
                continue;
            ::hgl::render::vulkan::Texture2DArray *array = channel_owner->channels[i];
            ValueArray<uint8_t> pixels;
            TextureReadbackInfo info;
            ok = Check(ReadbackTexture(device, array, pixels, &info),
                       "readback GPU-converted array") && ok;
            if (!ok)
                break;
            const ImpostorChannelImage *cpu_img = cpu.GetChannel(channels[i], 0u);
            ok = Check(cpu_img != nullptr, "CPU reference channel") && ok;
            if (ok)
                ok = CompareReadbackToCapture(pixels, info, *cpu_img, format,
                                              "GPU conversion differs from CPU reference") && ok;
        }
        return ok;
    }

    bool TestJobPublishesGpuConvertedFormat(GraphicsContext *gc)
    {
        bool ok = true;
        TextureManager *tm = gc ? gc->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr, "job tm") && ok;
        if (!ok)
            return false;

        ImpostorGenerateSpec spec = MakeSpec(ImpostorMaterialMode::FixedColor,
                                             ImpostorDepthEncoding::None,
                                             ImpostorOutputFormat::RGB5A1,
                                             "GpuConvertJob");
        spec.width = 32u;
        spec.height = 32u;
        ImpostorJobManager jobs(gc);
        jobs.SetBudget(64ull * 1024ull * 1024ull, 1u);
        ImpostorJobRequest request;
        request.spec = spec;
        request.model_uri = kModelURI;
        request.views_per_step = 2u;
        const uint64_t expected_bytes = 32ull * 32ull * 2ull * 2ull;
        request.max_bytes = expected_bytes - 1ull;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        ok = Check(jobs.Submit(request, &reason) == 0u && reason == ImpostorStatusReason::OutOfMemory,
                   "RGB5A1 budget accounts 16-bit texels") && ok;
        request.max_bytes = expected_bytes;
        const uint64_t job = jobs.Submit(request, &reason);
        ok = Check(job != 0u && reason == ImpostorStatusReason::None, "submit RGB5A1 job") && ok;
        ImpostorJobInfo info;
        if (ok)
        {
            ok = Check(jobs.Step() == 1u && jobs.GetJob(job, info)
                    && info.status == ImpostorStatus::Ready && info.has_snapshot,
                       "RGB5A1 job ready in one step") && ok;
        }
        SharedPtr<ImpostorSnapshot> snapshot = jobs.GetPublishedSnapshot("GpuConvertJob");
        ok = Check(snapshot && snapshot->IsValid(), "RGB5A1 snapshot valid") && ok;
        if (snapshot)
        {
            ::hgl::render::vulkan::Texture2DArray *shaded = snapshot->GetChannelTexture(ImpostorChannel::ShadedColor);
            ok = Check(shaded && shaded->GetFormat() == PF_RGB5A1
                    && shaded->GetWidth() == 32u && shaded->GetHeight() == 32u
                    && shaded->GetLayer() == 2u, "RGB5A1 snapshot format/layout") && ok;
            ok = Check(!snapshot->HasChannel(ImpostorChannel::Depth)
                    && !snapshot->HasChannel(ImpostorChannel::BaseColor), "RGB5A1 fixed channels") && ok;
            ok = Check(snapshot->GetTextureBytes() == expected_bytes, "RGB5A1 snapshot byte accounting") && ok;
        }
        jobs.Shutdown();
        return ok;
    }

    bool TestInvalidSpec(GraphicsContext *gc)
    {
        bool ok = true;
        ImpostorGenerateSpec odd = MakeSpec(ImpostorMaterialMode::FixedColor,
                                            ImpostorDepthEncoding::None,
                                            ImpostorOutputFormat::RGB5A1,
                                            "GpuConvertOdd");
        odd.width = 17u;
        AutoDelete<ImpostorCaptureRenderer> renderer(new ImpostorCaptureRenderer(gc));
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        ok = Check(!renderer->Initialize(odd, kModelURI, &reason)
                && reason == ImpostorStatusReason::InvalidSpec, "odd width RGB5A1 rejected by renderer") && ok;

        ImpostorJobManager jobs(gc);
        ImpostorJobRequest request;
        request.spec = odd;
        request.model_uri = kModelURI;
        request.views_per_step = 1u;
        request.max_bytes = 16ull * 1024ull * 1024ull;
        ok = Check(jobs.Submit(request, &reason) == 0u
                && reason == ImpostorStatusReason::InvalidSpec, "odd width RGB5A1 rejected by job") && ok;

        ImpostorGenerateSpec bad_format = odd;
        bad_format.width = 16u;
        bad_format.SetChannelFormat(ImpostorChannel::ShadedColor, static_cast<ImpostorOutputFormat>(99u));
        request.spec = bad_format;
        ok = Check(jobs.Submit(request, &reason) == 0u
                && reason == ImpostorStatusReason::InvalidSpec, "unknown output format rejected") && ok;

        ImpostorGenerateSpec bad_r8_channel = odd;
        bad_r8_channel.width = 16u;
        bad_r8_channel.SetChannelFormat(ImpostorChannel::ShadedColor, ImpostorOutputFormat::R8UN);
        request.spec = bad_r8_channel;
        ok = Check(jobs.Submit(request, &reason) == 0u
                && reason == ImpostorStatusReason::InvalidSpec, "R8UN on color channel rejected") && ok;
        return ok;
    }

    bool TestMixedPerChannelFormats(GraphicsContext *gc)
    {
        bool ok = true;
        TextureManager *tm = gc->GetTextureManager();
        ImpostorGenerateSpec spec = MakeSpec(ImpostorMaterialMode::PBRSurface,
                                             ImpostorDepthEncoding::Unorm8,
                                             ImpostorOutputFormat::RGBA8UN,
                                             "GpuConvertMixed");
        spec.SetChannelFormat(ImpostorChannel::ShadedColor, ImpostorOutputFormat::RGB5A1);
        spec.SetChannelFormat(ImpostorChannel::BaseColor, ImpostorOutputFormat::RGB5A1);
        spec.SetChannelFormat(ImpostorChannel::Depth, ImpostorOutputFormat::R8UN);

        ImpostorJobManager jobs(gc);
        jobs.SetBudget(64ull * 1024ull * 1024ull, 1u);
        ImpostorJobRequest req;
        req.spec = spec;
        req.model_uri = kModelURI;
        req.views_per_step = 2u;
        req.max_bytes = 32ull * 1024ull * 1024ull;

        ImpostorStatusReason reason = ImpostorStatusReason::None;
        const uint64_t job_id = jobs.Submit(req, &reason);
        ok = Check(job_id != 0u && reason == ImpostorStatusReason::None, "submit mixed format job") && ok;
        if (!ok) return false;
        ok = Check(jobs.Step() == 1u, "advance mixed format job") && ok;

        SharedPtr<ImpostorSnapshot> snapshot = jobs.GetPublishedSnapshot("GpuConvertMixed");
        ok = Check(snapshot && snapshot->IsValid(), "mixed format snapshot valid") && ok;
        if (snapshot)
        {
            ok = Check(snapshot->GetChannelTexture(ImpostorChannel::ShadedColor)->GetFormat() == PF_RGB5A1
                    && snapshot->GetChannelTexture(ImpostorChannel::BaseColor)->GetFormat() == PF_RGB5A1
                    && snapshot->GetChannelTexture(ImpostorChannel::Normal)->GetFormat() == PF_RGBA8UN
                    && snapshot->GetChannelTexture(ImpostorChannel::Material)->GetFormat() == PF_RGBA8UN
                    && snapshot->GetChannelTexture(ImpostorChannel::Emissive)->GetFormat() == PF_RGBA8UN
                    && snapshot->GetChannelTexture(ImpostorChannel::Depth)->GetFormat() == PF_R8UN,
                       "mixed per-channel VkFormats match") && ok;
            // 2 layers * 32 * 32 * (2 + 2 + 4 + 4 + 4 + 1 = 17 BPP)
            const uint64_t expected_bytes = 32ull * 32ull * 2ull * 17ull;
            ok = Check(snapshot->GetTextureBytes() == expected_bytes, "mixed format byte accounting") && ok;

            AutoDelete<ImpostorCaptureRenderer> renderer(new ImpostorCaptureRenderer(gc));
            ImpostorCaptureData capture;
            ok = Check(renderer->Initialize(spec, kModelURI, &reason)
                    && renderer->CaptureAll(capture, &reason), "CPU ref capture for mixed format") && ok;

            SharedPtr<ImpostorSnapshot> readback_owner(new ImpostorSnapshot());
            readback_owner->owner = tm;
            const ImpostorChannel channels[] = {
                ImpostorChannel::ShadedColor, ImpostorChannel::BaseColor,
                ImpostorChannel::Normal, ImpostorChannel::Material,
                ImpostorChannel::Emissive, ImpostorChannel::Depth,
            };
            for (ImpostorChannel ch : channels)
            {
                const uint32_t idx = static_cast<uint32_t>(ch);
                readback_owner->channels[idx] = CreateTestArray(
                    tm, spec.width, spec.height, 2u,
                    OutputVkFormat(spec.GetChannelFormat(ch)),
                    AnsiString("MixedReadback_") + GetImpostorChannelName(ch));
                ok = Check(readback_owner->channels[idx] != nullptr, "create mixed readback array") && ok;
            }
            if (ok)
                for (uint32_t layer = 0u; layer < 2u && ok; ++layer)
                    ok = Check(renderer->CaptureViewToTextures(layer, readback_owner->channels, &reason),
                               "capture mixed format into GPU arrays") && ok;
            if (ok)
            {
                for (ImpostorChannel ch : channels)
                {
                    ::hgl::render::vulkan::Texture2DArray *tex = readback_owner->GetChannelTexture(ch);
                    const ImpostorChannelImage *cpu = capture.GetChannel(ch, 0u);
                    ValueArray<uint8_t> pixels;
                    TextureReadbackInfo rb_info;
                    ok = Check(tex && cpu && ReadbackTexture(gc->GetDevice(), tex, pixels, &rb_info),
                               "mixed format readback") && ok;
                    if (ok)
                        ok = CompareReadbackToCapture(pixels, rb_info, *cpu, spec.GetChannelFormat(ch),
                                                      "mixed per-channel readback matches CPU") && ok;
                }
            }

            // Verify ExportImpostorSnapshot reads back live snapshot directly to PNG/TGA.
            const OSString temp_dir = OS_TEXT("build/TestImpostorSnapshotExportTmp");
            filesystem::MakePath(temp_dir);
            ImpostorExportOptions exp_opts;
            exp_opts.output_directory = temp_dir;
            exp_opts.write_png = true;
            exp_opts.write_tga = true;
            exp_opts.overwrite_existing = true;
            ImpostorExportResult exp_res;
            ok = Check(ExportImpostorSnapshot(gc, *snapshot, exp_opts, exp_res) && exp_res.IsOk()
                    && exp_res.png_count == 12u && exp_res.tga_count == 12u
                    && filesystem::FileExist(ToOSString(exp_res.metadata_path.c_str())),
                       "ExportImpostorSnapshot writes PNG/TGA and metadata") && ok;
            {
                const OSString sub_dir = ToOSString(exp_res.output_directory.c_str());
                ValueArray<filesystem::FileInfo> files;
                filesystem::GetFileInfoList(files, sub_dir, true, true, true);
                for (int fi = 0; fi < files.GetCount(); ++fi)
                    if (files[fi].is_file)
                        filesystem::FileDelete(OSString(files[fi].fullname));
                filesystem::DeletePath(sub_dir);
                filesystem::DeletePath(temp_dir);
            }

            // Verify ImpostorCaptureScratchPool reuses offscreen RT and pipelines across renderers.
            ImpostorCaptureScratchPool scratch_pool(gc);
            {
                AutoDelete<ImpostorCaptureRenderer> r1(new ImpostorCaptureRenderer(gc, &scratch_pool));
                AutoDelete<ImpostorCaptureRenderer> r2(new ImpostorCaptureRenderer(gc, &scratch_pool));
                ok = Check(r1->Initialize(spec, kModelURI, &reason)
                        && r2->Initialize(spec, kModelURI, &reason)
                        && scratch_pool.GetCachedTargetCount() == 2u
                        && scratch_pool.GetCachedPipelineCount() == 1u,
                           "ImpostorCaptureScratchPool shares immutable pipelines but leases exclusive RTs") && ok;
                r1 = nullptr;
                AutoDelete<ImpostorCaptureRenderer> r3(new ImpostorCaptureRenderer(gc, &scratch_pool));
                ok = Check(r3->Initialize(spec, kModelURI, &reason)
                        && scratch_pool.GetCachedTargetCount() == 2u,
                           "ImpostorCaptureScratchPool reuses released RT lease") && ok;
            }
        }
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorGpuConvertGPU"));
    AppFramework app(OS_TEXT("TestImpostorGpuConvertGPU"));
    if (!app.Init(64, 64))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorGpuConvertGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *gc = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(gc != nullptr, "graphics context") && ok;
    if (ok)
    {
        ok = TestDirectConversion(gc, ImpostorMaterialMode::FixedColor,
                                  ImpostorDepthEncoding::None,
                                  ImpostorOutputFormat::RGBA8UN, "GpuConvFixedRgba8") && ok;
        ok = TestDirectConversion(gc, ImpostorMaterialMode::FixedColor,
                                  ImpostorDepthEncoding::Unorm8,
                                  ImpostorOutputFormat::RGB5A1, "GpuConvFixedRgb5a1") && ok;
        ok = TestDirectConversion(gc, ImpostorMaterialMode::PBRSurface,
                                  ImpostorDepthEncoding::Unorm8,
                                  ImpostorOutputFormat::RGB5A1, "GpuConvPbrRgb5a1") && ok;
        ok = TestJobPublishesGpuConvertedFormat(gc) && ok;
        ok = TestMixedPerChannelFormats(gc) && ok;
        ok = TestInvalidSpec(gc) && ok;
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    GLogInfo(u8"[ImpostorGpuConvertGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}
