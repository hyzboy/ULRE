#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/scene/impostor/ImpostorTexConv.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/vk/Format.h>
#include<hgl/2d/TGA.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<glm/glm.hpp>
#include<glm/gtc/matrix_transform.hpp>
#include<algorithm>
#include<cmath>
#include<cstdio>
#include<cstring>
#include<cmath>

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::scene::impostor;

namespace
{
    constexpr const char *kTempRoot = "build/test_impostor_texconv";

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorTexConvTest] %s", what);
        return ok;
    }

    void RemoveTree(const OSString &dir)
    {
        if (filesystem::FileExist(dir) && !filesystem::IsDirectory(dir))
        {
            filesystem::FileDelete(dir);
            return;
        }
        if (!filesystem::IsDirectory(dir))
            return;
        ValueArray<filesystem::FileInfo> infos;
        const int count = filesystem::GetFileInfoList(infos, dir, true, true, true);
        for (int i = 0; i < count; ++i)
            if (infos[i].is_file)
                filesystem::FileDelete(OSString(infos[i].fullname));
        for (int pass = 0; pass < 32; ++pass)
        {
            bool removed = false;
            for (int i = 0; i < count; ++i)
            {
                if (!infos[i].is_directory)
                    continue;
                const OSString path(infos[i].fullname);
                if (filesystem::IsDirectory(path) && filesystem::DeletePath(path))
                    removed = true;
            }
            if (!removed)
                break;
        }
        filesystem::DeletePath(dir);
    }

    OSString TempPath(const char *rel)
    {
        OSString path = ToOSString(kTempRoot);
        if (rel && rel[0])
        {
            path += OS_TEXT("/");
            path += ToOSString(rel);
        }
        return path;
    }

    void FillChannelImage(const ImpostorChannel channel, const uint32_t layer, ImpostorChannelImage &img)
    {
        const uint32_t w = img.width;
        const uint32_t h = img.height;
        uint8_t *dst = img.rgba.GetData();
        for (uint32_t y = 0u; y < h; ++y)
        {
            for (uint32_t x = 0u; x < w; ++x)
            {
                uint8_t *p = dst + (static_cast<size_t>(y) * w + x) * 4u;
                // 4px transparent border + 2x2 holes for coverage-edge mip tests.
                const bool border = x < 4u || y < 4u || x >= w - 4u || y >= h - 4u;
                const bool hole = ((x / 2u + y / 2u + layer) % 7u) == 0u;
                const uint8_t coverage = (border || hole) ? 0u : 255u;
                if (channel == ImpostorChannel::Normal)
                {
                    // 负 Z 法线占绝大多数，验证转换/mip 不会翻转或按 octahedral 丢失 Z。
                    glm::vec3 n((x >= w / 2u) ? 0.55f : -0.55f,
                                (y >= h / 2u) ? 0.35f : -0.35f,
                                (layer % 2u == 0u) ? -0.76f : -0.6f);
                    n = glm::normalize(n);
                    p[0] = static_cast<uint8_t>(std::clamp(n.x * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    p[1] = static_cast<uint8_t>(std::clamp(n.y * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    p[2] = static_cast<uint8_t>(std::clamp(n.z * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    p[3] = coverage;
                }
                else if (channel == ImpostorChannel::Depth)
                {
                    p[0] = static_cast<uint8_t>((x * 7u + y * 3u + layer * 17u) & 0xFFu);
                    p[1] = coverage;
                    p[2] = 0u;
                    p[3] = 255u;
                }
                else if (channel == ImpostorChannel::Material)
                {
                    p[0] = static_cast<uint8_t>(64u + (x * 5u + layer * 7u) % 160u); // roughness
                    p[1] = static_cast<uint8_t>(32u + (y * 4u + layer * 5u) % 180u); // metallic
                    p[2] = static_cast<uint8_t>(128u + (x * 3u + y * 3u) % 120u);    // AO
                    p[3] = 255u;
                }
                else if (channel == ImpostorChannel::Emissive)
                {
                    p[0] = static_cast<uint8_t>((x * 9u + layer * 13u + 20u) & 0xFFu);
                    p[1] = static_cast<uint8_t>((y * 5u + layer * 17u + 40u) & 0xFFu);
                    p[2] = static_cast<uint8_t>((x * 3u + y * 3u + layer * 19u) & 0xFFu);
                    p[3] = coverage;
                }
                else
                {
                    p[0] = static_cast<uint8_t>((static_cast<uint32_t>(channel) * 37u + layer * 29u
                                                + x * 7u + y * 13u + 5u) & 0xFFu);
                    p[1] = static_cast<uint8_t>((layer * 53u + x * 3u + y * 5u + 17u) & 0xFFu);
                    p[2] = static_cast<uint8_t>((static_cast<uint32_t>(channel) * 23u + x * 11u
                                                + y * 2u + layer * 31u + 91u) & 0xFFu);
                    p[3] = coverage;
                }
            }
        }
    }

    bool BuildCapture(ImpostorCaptureData &capture, ImpostorViewLayout &layout)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "TexConvExport";
        spec.model_uri = "pack(res):TexConv.model";
        spec.mode = ImpostorMaterialMode::PBRSurface;
        spec.depth = ImpostorDepthEncoding::Unorm8;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 2u;
        spec.width = 32u;
        spec.height = 32u;
        if (!InitializeImpostorCaptureData(spec, layout, capture))
            return false;
        capture.model_uri = spec.model_uri;
        capture.resolved_model_path = "res/TexConv.model";
        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
                return false;
            capture.framings.Add(framing);
        }
        for (ImpostorChannel ch : ImpostorViewChannels)
        {
            if (!capture.GetChannel(ch, 0u))
                continue;
            for (int layer = 0; layer < layout.views.GetCount(); ++layer)
            {
                ImpostorChannelImage *img = capture.GetChannel(ch, static_cast<uint32_t>(layer));
                if (!img)
                    return false;
                FillChannelImage(ch, static_cast<uint32_t>(layer), *img);
            }
        }
        return true;
    }

    bool DecodeTex2D(const OSString &path, TextureFileHeader &header, VkFormat &format,
                     uint32_t &zero_bytes, uint32_t &total_bytes, ValueArray<uint8_t> &bytes)
    {
        bytes.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis)
            return false;
        const int64 size = fis->GetSize();
        if (size <= 0 || size > 64ll * 1024ll * 1024ll)
            return false;
        bytes.Resize(static_cast<int>(size));
        if (fis->Read(bytes.GetData(), size) != size)
            return false;
        return DecodeTexture2DFromFileBytes(bytes.GetData(), bytes.GetCount(), header, format,
                                            zero_bytes, total_bytes);
    }

    bool CompareBytes(const ValueArray<uint8_t> &a, const ValueArray<uint8_t> &b)
    {
        return a.GetCount() == b.GetCount()
            && (a.GetCount() == 0 || memcmp(a.GetData(), b.GetData(), static_cast<size_t>(a.GetCount())) == 0);
    }

    bool RunChannelThroughTexConv(const OSString &source_png, const OSString &source_tga,
                                  const ImpostorChannelImage &expected,
                                  const ImpostorChannel channel, const char *label)
    {
        bool ok = true;
        ImpostorTexConvOptions options;
        for (int format_index = 0; format_index < 2; ++format_index)
        {
            const OSString &source = format_index == 0 ? source_png : source_tga;
            OSString out_base = TempPath("converted");
            out_base += OS_TEXT("/");
            out_base += ToOSString(label);
            out_base += format_index == 0 ? OS_TEXT("_png") : OS_TEXT("_tga");
            ImpostorTexConvRequest request;
            request.input_image = source;
            request.format = ImpostorTexConvFormat::RGBA8;
            request.output_base_path = out_base;
            request.expected_width = expected.width;
            request.expected_height = expected.height;
            ImpostorTexConvResult result;
            const bool converted = RunImpostorTexConv(request, options, result);
            if (!converted)
            {
                if (result.status == ImpostorTexConvStatus::TexConvNotFound
                 || result.status == ImpostorTexConvStatus::RuntimeMissing)
                {
                    GLogWarning("[ImpostorTexConvTest] TexConv unavailable: status=%s message=%s",
                                GetImpostorTexConvStatusName(result.status), result.message.c_str());
                    return true;
                }
                GLogError("[ImpostorTexConvTest] %s %s conversion failed: status=%s message=%s log=%s",
                          label, format_index == 0 ? "PNG" : "TGA",
                          GetImpostorTexConvStatusName(result.status), result.message.c_str(),
                          result.log.c_str());
                return false;
            }
            ok = Check(result.IsOk() && result.width == expected.width && result.height == expected.height
                    && result.mipmaps == 1u, "TexConv output metadata mismatch") && ok;
            ok = Check(result.level0_bytes.GetCount() == expected.rgba.GetCount()
                    && CompareBytes(result.level0_bytes, expected.rgba),
                       "TexConv level0 pixels differ from exported channel") && ok;
            const OSString decoded_path = ToOSString(result.output_path.c_str());
            TextureFileHeader header{};
            VkFormat format = VK_FORMAT_UNDEFINED;
            uint32_t zero_bytes = 0u, total_bytes = 0u;
            ValueArray<uint8_t> file_bytes;
            ok = Check(DecodeTex2D(decoded_path, header, format, zero_bytes, total_bytes, file_bytes),
                       "engine decode of TexConv Tex2D failed") && ok;
            ok = Check(format == PF_RGBA8UN && header.width == expected.width
                    && header.height == expected.height && header.mipmaps == 1u
                    && zero_bytes == expected.width * expected.height * 4u,
                       "engine decoded TexConv Tex2D format/metadata mismatch") && ok;
            if (channel == ImpostorChannel::Normal && expected.rgba.GetCount() >= 4)
                ok = Check(expected.rgba[2] < 128u, "normal fixture must contain negative Z byte") && ok;
        }
        return ok;
    }

    bool TestRealTexConvConversion(const ImpostorCaptureData &capture)
    {
        bool ok = true;
        ImpostorExportOptions export_options;
        export_options.output_directory = TempPath("export_png_tga");
        ImpostorExportResult export_result;
        ok = Check(ExportImpostorCapture(capture, export_options, export_result)
                && export_result.IsOk(), "export capture for TexConv failed") && ok;
        if (!export_result.IsOk())
            return false;
        const OSString export_root = ToOSString(export_result.output_directory.c_str());
        ok = Check(filesystem::MakePath(TempPath("converted")), "create converted directory") && ok;

        const ImpostorChannel channels[] = {
            ImpostorChannel::ShadedColor,
            ImpostorChannel::BaseColor,
            ImpostorChannel::Normal,
            ImpostorChannel::Material,
            ImpostorChannel::Emissive,
            ImpostorChannel::Depth,
        };
        for (ImpostorChannel channel : channels)
        {
            const ImpostorChannelImage *img = capture.GetChannel(channel, 0u);
            if (!img)
            {
                ok = Check(false, "expected capture channel missing") && ok;
                continue;
            }
            char stem[64];
            snprintf(stem, sizeof(stem), "%s_v0000", GetImpostorChannelName(channel));
            const OSString png_path = filesystem::JoinPathWithFilename(
                export_root, ToOSString((AnsiString(stem) + ".png").c_str()));
            const OSString tga_path = filesystem::JoinPathWithFilename(
                export_root, ToOSString((AnsiString(stem) + ".tga").c_str()));
            char label[64];
            snprintf(label, sizeof(label), "%s", GetImpostorChannelName(channel));
            ok = RunChannelThroughTexConv(png_path, tga_path, *img, channel, label) && ok;
        }

        // Depth offline R8 input chain (grayscale TGA -> TexConv /R:R8).
        ImpostorTexConvOptions options;
        for (int layer = 0; layer < capture.layout.views.GetCount(); ++layer)
        {
            const ImpostorChannelImage *depth = capture.GetChannel(
                ImpostorChannel::Depth, static_cast<uint32_t>(layer));
            if (!depth)
            {
                ok = Check(false, "depth channel missing") && ok;
                continue;
            }
            OSString base = TempPath("converted/depth_r8");
            base += ToOSString("_layer");
            base += OSString::numberOf(static_cast<uint32_t>(layer));
            ImpostorTexConvResult result;
            const bool converted = ConvertImpostorDepthToR8WithTexConv(*depth, base, options, result);
            if (!converted)
            {
                if (result.status == ImpostorTexConvStatus::TexConvNotFound
                 || result.status == ImpostorTexConvStatus::RuntimeMissing)
                    break;
                GLogError("[ImpostorTexConvTest] depth R8 conversion failed: status=%s message=%s log=%s",
                          GetImpostorTexConvStatusName(result.status), result.message.c_str(),
                          result.log.c_str());
                ok = false;
                continue;
            }
            ok = Check(result.mipmaps == 1u && result.format_name == "VK_FORMAT_R8_UNORM"
                    && result.level0_bytes.GetCount() == static_cast<int>(depth->width * depth->height),
                       "depth R8 result metadata mismatch") && ok;
            for (uint32_t i = 0u; i < depth->width * depth->height; ++i)
            {
                if (result.level0_bytes[static_cast<int>(i)] != depth->rgba[i * 4u + 0u])
                {
                    ok = Check(false, "depth R8 payload differs from depth R bytes") && ok;
                    break;
                }
            }
            TextureFileHeader header{};
            VkFormat format = VK_FORMAT_UNDEFINED;
            uint32_t zero_bytes = 0u, total_bytes = 0u;
            ValueArray<uint8_t> bytes;
            ok = Check(DecodeTex2D(ToOSString(result.output_path.c_str()), header, format,
                                   zero_bytes, total_bytes, bytes)
                    && format == PF_R8UN && header.mipmaps == 1u
                    && zero_bytes == depth->width * depth->height,
                       "engine decode of R8 depth Tex2D failed") && ok;
        }
        return ok;
    }

    bool TestDiagnostics()
    {
        bool ok = true;
        // Missing executable.
        ImpostorTexConvOptions options;
        ImpostorTexConvRequest request;
        request.input_image = TempPath("does_not_matter.png");
        request.output_base_path = TempPath("converted/diag_out");
        request.format = ImpostorTexConvFormat::RGBA8;

        // Create a valid input first so input check passes.
        {
            imgfmt::TGAHeader header;
            imgfmt::FillTGAHeader(&header, 4u, 4u, 3u, 8u);
            io::OpenFileOutputStream fos(TempPath("rgb8.tga"), io::FileOpenMode::CreateTrunc);
            uint8_t rgb[4 * 4 * 3] = {};
            for (int i = 0; i < 16; ++i) { rgb[i * 3] = 200; rgb[i * 3 + 1] = 100; rgb[i * 3 + 2] = 50; }
            ok = Check((bool)fos && fos->Write(&header, sizeof(header)) == sizeof(header)
                    && fos->Write(rgb, sizeof(rgb)) == sizeof(rgb), "write RGB diagnostic TGA failed") && ok;
        }
        request.input_image = TempPath("rgb8.tga");
        options.texconv_executable = TempPath("no_such_TexConv.exe");
        ImpostorTexConvResult result;
        ok = Check(!RunImpostorTexConv(request, options, result)
                && result.status == ImpostorTexConvStatus::TexConvNotFound
                && !result.message.IsEmpty(), "missing TexConv executable diagnostic") && ok;

        // Missing runtime DLLs next to a dummy exe.
        ok = Check(filesystem::MakePath(TempPath("fake_runtime")), "create fake runtime dir") && ok;
        {
            io::OpenFileOutputStream exe(TempPath("fake_runtime/TexConv.exe"), io::FileOpenMode::CreateTrunc);
            ok = Check((bool)exe && exe->Write("MZ", 2) == 2, "write dummy exe failed") && ok;
        }
        options.texconv_executable = TempPath("fake_runtime/TexConv.exe");
        ok = Check(!RunImpostorTexConv(request, options, result)
                && result.status == ImpostorTexConvStatus::RuntimeMissing
                && result.message.Contains("missing TexConv runtime dependency"),
                   "missing runtime dependency diagnostic") && ok;

        // Wrong channel format: 3-channel RGB source with forced RGBA8 request must fail with format diagnostic.
        options = ImpostorTexConvOptions();
        ok = Check(filesystem::MakePath(TempPath("converted")), "ensure converted dir") && ok;
        request.output_base_path = TempPath("converted/rgb_mismatch");
        ImpostorTexConvResult mismatch;
        const bool mismatch_run = RunImpostorTexConv(request, options, mismatch);
        if (mismatch.status == ImpostorTexConvStatus::TexConvNotFound
         || mismatch.status == ImpostorTexConvStatus::RuntimeMissing)
            return ok; // TexConv not deployed; diagnostics for missing executable/runtime still covered.
        ok = Check(!mismatch_run
                && (mismatch.status == ImpostorTexConvStatus::FormatMismatch
                 || mismatch.status == ImpostorTexConvStatus::ProcessFailed)
                && !mismatch.message.IsEmpty(),
                   "wrong format conversion diagnostic") && ok;
        ok = Check(!filesystem::FileExist(TempPath("converted/rgb_mismatch.Tex2D")),
                   "failed conversion left final Tex2D") && ok;
        return ok;
    }

    uint8_t RoundByte(const float value)
    {
        const int v = static_cast<int>(value + 0.5f);
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    }

    bool VerifyCoverageMip(const ImpostorChannelImage &base, const ManagedArray<ImpostorChannelImage> &levels,
                           const char *label)
    {
        bool ok = true;
        ok = Check(levels.GetCount() > 1 && levels[0]->width == base.width && levels[0]->height == base.height
                && CompareBytes(levels[0]->rgba, base.rgba), "semantic mip level0 mismatch") && ok;
        uint32_t w = base.width;
        uint32_t h = base.height;
        for (int l = 1; l < levels.GetCount(); ++l)
        {
            const ImpostorChannelImage *src = levels[l - 1];
            const ImpostorChannelImage *dst = levels[l];
            const uint32_t nw = w > 1u ? (w >> 1u) : 1u;
            const uint32_t nh = h > 1u ? (h >> 1u) : 1u;
            ok = Check(dst->width == nw && dst->height == nh, "semantic mip dimensions wrong") && ok;
            // Compare every output pixel to manual coverage-aware box average.
            const int tx = w > 1u ? 2 : 1;
            const int ty = h > 1u ? 2 : 1;
            for (uint32_t y = 0u; y < nh && ok; ++y)
            {
                for (uint32_t x = 0u; x < nw && ok; ++x)
                {
                    float wsum = 0.0f;
                    float color[3] = { 0.0f, 0.0f, 0.0f };
                    float cov_sum = 0.0f;
                    for (int sy = 0; sy < ty; ++sy)
                    {
                        for (int sx = 0; sx < tx; ++sx)
                        {
                            const uint32_t ix = x * 2u + sx;
                            const uint32_t iy = y * 2u + sy;
                            const uint8_t *sp = src->rgba.GetData()
                                + (static_cast<size_t>(iy) * w + ix) * 4u;
                            const float c = static_cast<float>(sp[3]) / 255.0f;
                            if (c <= 0.0f)
                                continue;
                            cov_sum += c;
                            wsum += c;
                            color[0] += sp[0] * c;
                            color[1] += sp[1] * c;
                            color[2] += sp[2] * c;
                        }
                    }
                    const uint8_t *dp = dst->rgba.GetData()
                        + (static_cast<size_t>(y) * nw + x) * 4u;
                    if (wsum <= 0.0f)
                    {
                        if (dp[0] || dp[1] || dp[2] || dp[3])
                            ok = false;
                    }
                    else
                    {
                        const float inv = 1.0f / wsum;
                        const float cov = cov_sum / static_cast<float>(tx * ty);
                        if (std::abs(int(dp[0]) - int(RoundByte(color[0] * inv))) > 1
                         || std::abs(int(dp[1]) - int(RoundByte(color[1] * inv))) > 1
                         || std::abs(int(dp[2]) - int(RoundByte(color[2] * inv))) > 1
                         || std::abs(int(dp[3]) - int(RoundByte(cov * 255.0f))) > 1)
                            ok = false;
                    }
                }
            }
            w = nw;
            h = nh;
        }
        if (!ok)
            GLogError("[ImpostorTexConvTest] %s coverage-aware mip mismatch", label);
        return ok;
    }

    bool VerifyNormalMip(const ImpostorChannelImage &base, const ManagedArray<ImpostorChannelImage> &levels)
    {
        bool ok = Check(levels.GetCount() == 6, "normal mip count mismatch");
        for (int l = 0; l < levels.GetCount() && ok; ++l)
        {
            const ImpostorChannelImage *img = levels[l];
            for (int i = 0; i < img->rgba.GetCount(); i += 4)
            {
                if (img->rgba.GetCount() <= 0)
                    continue;
                const uint8_t a = img->rgba.GetData()[i + 3];
                if (l > 0 && a == 0u)
                    continue;
                const glm::vec3 n(
                    img->rgba.GetData()[i + 0] / 127.5f - 1.0f,
                    img->rgba.GetData()[i + 1] / 127.5f - 1.0f,
                    img->rgba.GetData()[i + 2] / 127.5f - 1.0f);
                const float len = glm::length(n);
                if (std::fabs(len - 1.0f) > 0.03f || n.z >= 0.0f)
                {
                    ok = false;
                    break;
                }
            }
        }
        if (!ok)
            GLogError("[ImpostorTexConvTest] normal mip renormalization/negative-Z check failed");
        return ok;
    }

    bool VerifyDepthMip(const ImpostorChannelImage &base, const ManagedArray<ImpostorChannelImage> &levels,
                        const OSString &tex2d_path)
    {
        bool ok = Check(levels.GetCount() == 6, "depth mip count mismatch");
        // Check mip1 manually: R is covered-only average, G is coverage ratio.
        const ImpostorChannelImage *src = levels[0];
        const ImpostorChannelImage *dst = levels[1];
        for (uint32_t y = 0u; y < dst->height && ok; ++y)
        {
            for (uint32_t x = 0u; x < dst->width && ok; ++x)
            {
                float sum = 0.0f;
                float cov_sum = 0.0f;
                for (uint32_t sy = 0u; sy < 2u; ++sy)
                {
                    for (uint32_t sx = 0u; sx < 2u; ++sx)
                    {
                        const uint8_t *sp = src->rgba.GetData()
                            + (static_cast<size_t>(y * 2u + sy) * src->width + x * 2u + sx) * 4u;
                        const float c = static_cast<float>(sp[1]) / 255.0f;
                        if (c <= 0.0f)
                            continue;
                        cov_sum += c;
                        sum += sp[0] * c;
                    }
                }
                const uint8_t *dp = dst->rgba.GetData()
                    + (static_cast<size_t>(y) * dst->width + x) * 4u;
                if (cov_sum <= 0.0f)
                {
                    if (dp[0] || dp[1] || dp[2] || dp[3])
                        ok = false;
                }
                else
                {
                    if (std::abs(int(dp[0]) - int(RoundByte(sum / cov_sum))) > 1
                     || std::abs(int(dp[1]) - int(RoundByte(cov_sum / 4.0f * 255.0f))) > 1
                     || dp[2] != 0u || dp[3] != 255u)
                        ok = false;
                }
            }
        }

        TextureFileHeader header{};
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t zero_bytes = 0u, total_bytes = 0u;
        ValueArray<uint8_t> bytes;
        ok = Check(DecodeTex2D(tex2d_path, header, format, zero_bytes, total_bytes, bytes),
                   "semantic depth Tex2D decode failed") && ok;
        ok = Check(format == PF_R8UN && header.width == base.width && header.height == base.height
                && header.mipmaps == levels.GetCount(), "semantic depth Tex2D metadata mismatch") && ok;
        const uint32_t expected_total = ComputeTexture2DMipmapChainBytes(
            header.pixel_format, header.width, header.height, zero_bytes, header.mipmaps);
        ok = Check(expected_total == total_bytes
                && static_cast<uint64_t>(TextureFileHeaderLength) + total_bytes == static_cast<uint64_t>(bytes.GetCount()),
                   "semantic depth Tex2D mip layout mismatch") && ok;
        uint64_t offset = TextureFileHeaderLength;
        uint32_t w = base.width, h = base.height;
        for (int l = 0; l < levels.GetCount() && ok; ++l)
        {
            const ImpostorChannelImage *level = levels[l];
            const uint32_t count = w * h;
            if (offset + count > static_cast<uint64_t>(bytes.GetCount()))
            {
                ok = false;
                break;
            }
            for (uint32_t i = 0u; i < count; ++i)
            {
                if (bytes.GetData()[offset + i] != level->rgba[i * 4u + 0u])
                {
                    ok = false;
                    break;
                }
            }
            offset += count < 8u ? 8u : count;
            if (w > 1u) w >>= 1u;
            if (h > 1u) h >>= 1u;
        }
        if (!ok)
            GLogError("[ImpostorTexConvTest] semantic depth mip or Tex2D layout mismatch");
        return ok;
    }

    bool TestSemanticMips(const ImpostorCaptureData &capture)
    {
        bool ok = true;
        const ImpostorChannelImage *base = capture.GetChannel(ImpostorChannel::BaseColor, 0u);
        const ImpostorChannelImage *normal = capture.GetChannel(ImpostorChannel::Normal, 0u);
        const ImpostorChannelImage *material = capture.GetChannel(ImpostorChannel::Material, 0u);
        const ImpostorChannelImage *depth = capture.GetChannel(ImpostorChannel::Depth, 0u);
        ok = Check(base && normal && material && depth, "semantic mip source channels missing") && ok;
        if (!ok)
            return false;

        AnsiString message;
        ManagedArray<ImpostorChannelImage> base_levels;
        ok = Check(GenerateImpostorSemanticMipLevels(*base, ImpostorChannel::BaseColor, nullptr,
                                                     base_levels, message),
                   "generate BaseColor semantic mip levels") && ok;
        ok = VerifyCoverageMip(*base, base_levels, "BaseColor") && ok;
        // Coverage mip preserves transparent borders and nonzero interior coverage.
        const ImpostorChannelImage *base_mip1 = base_levels[1];
        ok = Check(base_mip1 && base_mip1->rgba.GetData()[3] == 0u, "transparent border mip not zero") && ok;

        ImpostorTexConvResult base_tex2d;
        ok = Check(WriteImpostorSemanticMipTex2D(TempPath("converted/semantic_base.Tex2D"),
                                                *base, ImpostorChannel::BaseColor, nullptr, base_tex2d)
                && base_tex2d.mipmaps == 6u && base_tex2d.format_name == "VK_FORMAT_R8G8B8A8_UNORM",
                   "write BaseColor semantic mip Tex2D") && ok;

        // Non-power-of-two source: box spans must cover every source pixel exactly once.
        {
            ImpostorChannelImage odd;
            odd.width = 5u;
            odd.height = 3u;
            odd.rgba.Resize(5 * 3 * 4);
            for (uint32_t y = 0u; y < 3u; ++y)
            {
                for (uint32_t x = 0u; x < 5u; ++x)
                {
                    uint8_t *p = odd.rgba.GetData() + (y * 5u + x) * 4u;
                    p[0] = static_cast<uint8_t>(x * 60u);
                    p[1] = 0u;
                    p[2] = 0u;
                    p[3] = (x == 4u && y == 2u) ? 0u : 255u;
                }
            }
            ManagedArray<ImpostorChannelImage> odd_levels;
            ok = Check(GenerateImpostorSemanticMipLevels(odd, ImpostorChannel::BaseColor, nullptr,
                                                         odd_levels, message)
                    && odd_levels.GetCount() == 3
                    && odd_levels[1]->width == 2u && odd_levels[1]->height == 1u
                    && odd_levels[2]->width == 1u && odd_levels[2]->height == 1u,
                       "odd-size semantic mip dimensions") && ok;
            const uint8_t *m1 = odd_levels[1]->rgba.GetData();
            // x0 covers 6/6 pixels -> R=(0+60)/2=30, A=255;
            // x1 covers 8/9 pixels -> R=(3*120+3*180+2*240)/8=173, A=227.
            ok = Check(m1[0] == 30u && m1[3] == 255u
                    && std::abs(int(m1[4]) - 173) <= 1 && std::abs(int(m1[7]) - 227) <= 1,
                       "odd-size semantic mip coverage/average") && ok;
            ImpostorTexConvResult odd_tex2d;
            ok = Check(!WriteImpostorSemanticMipTex2D(TempPath("converted/semantic_odd.Tex2D"),
                                                      odd, ImpostorChannel::BaseColor, nullptr, odd_tex2d)
                    && odd_tex2d.status == ImpostorTexConvStatus::InvalidInput
                    && !filesystem::FileExist(TempPath("converted/semantic_odd.Tex2D")),
                       "non-power-of-two semantic Tex2D rejection") && ok;
        }

        ManagedArray<ImpostorChannelImage> normal_levels;
        ok = Check(GenerateImpostorSemanticMipLevels(*normal, ImpostorChannel::Normal, nullptr,
                                                     normal_levels, message),
                   "generate Normal semantic mip levels") && ok;
        ok = VerifyNormalMip(*normal, normal_levels) && ok;

        ManagedArray<ImpostorChannelImage> material_levels;
        ok = Check(GenerateImpostorSemanticMipLevels(*material, ImpostorChannel::Material, base,
                                                     material_levels, message),
                   "generate Material semantic mip levels") && ok;
        // Material mip must exclude transparent pixels via BaseColor coverage: transparent
        // block outputs zero, and ORM channels are averaged only for covered pixels.
        {
            const ImpostorChannelImage *mip1 = material_levels[1];
            bool material_ok = Check(mip1 && material_levels.GetCount() == 6
                && mip1->width == material->width / 2u && mip1->height == material->height / 2u,
                "material semantic mip dimensions wrong");
            for (uint32_t y = 0u; y < mip1->height && material_ok; ++y)
            {
                for (uint32_t x = 0u; x < mip1->width && material_ok; ++x)
                {
                    float wsum = 0.0f;
                    float rgb[3] = { 0.0f, 0.0f, 0.0f };
                    for (uint32_t sy = 0u; sy < 2u; ++sy)
                    {
                        for (uint32_t sx = 0u; sx < 2u; ++sx)
                        {
                            const size_t off = (static_cast<size_t>(y * 2u + sy) * base->width
                                              + (x * 2u + sx)) * 4u;
                            const float cov = static_cast<float>(base->rgba[off + 3u]) / 255.0f;
                            if (cov <= 0.0f)
                                continue;
                            const uint8_t *mp = material->rgba.GetData() + off;
                            wsum += cov;
                            rgb[0] += mp[0] * cov;
                            rgb[1] += mp[1] * cov;
                            rgb[2] += mp[2] * cov;
                        }
                    }
                    const uint8_t *dp = mip1->rgba.GetData()
                        + (static_cast<size_t>(y) * mip1->width + x) * 4u;
                    if (wsum <= 0.0f)
                    {
                        if (dp[0] || dp[1] || dp[2] || dp[3])
                            material_ok = false;
                    }
                    else
                    {
                        const float inv = 1.0f / wsum;
                        if (std::abs(int(dp[0]) - int(RoundByte(rgb[0] * inv))) > 1
                         || std::abs(int(dp[1]) - int(RoundByte(rgb[1] * inv))) > 1
                         || std::abs(int(dp[2]) - int(RoundByte(rgb[2] * inv))) > 1
                         || dp[3] != 255u)
                            material_ok = false;
                    }
                }
            }
            ok = Check(material_ok, "material coverage-aware mip mismatch") && ok;
        }
        // Material mip levels beyond level 1 must keep using downsampled BaseColor coverage.
        {
            uint32_t mw = material->width;
            uint32_t mh = material->height;
            ValueArray<float> cov_prev;
            cov_prev.Resize(static_cast<int>(mw * mh));
            for (uint32_t i = 0u; i < mw * mh; ++i)
                cov_prev[static_cast<int>(i)] = static_cast<float>(base->rgba[static_cast<int>(i * 4u + 3u)]) / 255.0f;
            bool multi_ok = material_levels.GetCount() == 6;
            for (int l = 1; l < material_levels.GetCount() && multi_ok; ++l)
            {
                const ImpostorChannelImage *dst = material_levels[l];
                const uint32_t nw = mw >> 1u;
                const uint32_t nh = mh >> 1u;
                ValueArray<float> cov_next;
                cov_next.Resize(static_cast<int>(nw * nh));
                for (uint32_t y = 0u; y < nh && multi_ok; ++y)
                {
                    for (uint32_t x = 0u; x < nw && multi_ok; ++x)
                    {
                        float wsum = 0.0f, cov_sum = 0.0f, rgb[3] = { 0.0f, 0.0f, 0.0f };
                        for (uint32_t sy = 0u; sy < 2u; ++sy)
                        {
                            for (uint32_t sx = 0u; sx < 2u; ++sx)
                            {
                                const uint32_t p = (y * 2u + sy) * mw + (x * 2u + sx);
                                const float c = cov_prev[static_cast<int>(p)];
                                cov_sum += c;
                                if (c <= 0.0f)
                                    continue;
                                const uint8_t *mp = material_levels[l - 1]->rgba.GetData() + p * 4u;
                                wsum += c;
                                rgb[0] += mp[0] * c;
                                rgb[1] += mp[1] * c;
                                rgb[2] += mp[2] * c;
                            }
                        }
                        const uint8_t *dp = dst->rgba.GetData() + (y * nw + x) * 4u;
                        cov_next[static_cast<int>(y * nw + x)] = cov_sum * 0.25f;
                        if (wsum <= 0.0f)
                        {
                            if (dp[0] || dp[1] || dp[2] || dp[3])
                                multi_ok = false;
                        }
                        else
                        {
                            const float inv = 1.0f / wsum;
                            if (std::abs(int(dp[0]) - int(RoundByte(rgb[0] * inv))) > 1
                             || std::abs(int(dp[1]) - int(RoundByte(rgb[1] * inv))) > 1
                             || std::abs(int(dp[2]) - int(RoundByte(rgb[2] * inv))) > 1
                             || dp[3] != 255u)
                                multi_ok = false;
                        }
                    }
                }
                cov_prev = cov_next;
                mw = nw;
                mh = nh;
            }
            ok = Check(multi_ok, "material multi-level coverage propagation mismatch") && ok;
        }

        ManagedArray<ImpostorChannelImage> depth_levels;
        ok = Check(GenerateImpostorSemanticMipLevels(*depth, ImpostorChannel::Depth, nullptr,
                                                     depth_levels, message),
                   "generate Depth semantic mip levels") && ok;
        ImpostorTexConvResult depth_tex2d;
        ok = Check(WriteImpostorSemanticMipTex2D(TempPath("converted/semantic_depth.Tex2D"),
                                                *depth, ImpostorChannel::Depth, nullptr, depth_tex2d)
                && depth_tex2d.mipmaps == 6u && depth_tex2d.format_name == "VK_FORMAT_R8_UNORM",
                   "write Depth semantic mip Tex2D") && ok;
        ok = VerifyDepthMip(*depth, depth_levels, TempPath("converted/semantic_depth.Tex2D")) && ok;
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorTexConv"));
    RemoveTree(ToOSString(kTempRoot));
    if (!filesystem::MakePath(ToOSString(kTempRoot)))
    {
        GLogError("[ImpostorTexConvTest] cannot create temp root");
        return 1;
    }

    bool ok = true;
    ImpostorCaptureData capture;
    ImpostorViewLayout layout;
    ok = Check(BuildCapture(capture, layout), "build capture") && ok;
    ok = TestDiagnostics() && ok;
    ok = TestRealTexConvConversion(capture) && ok;
    ok = TestSemanticMips(capture) && ok;

    RemoveTree(ToOSString(kTempRoot));
    if (ok)
        GLogInfo(u8"=== TestImpostorTexConv passed ===");
    return ok ? 0 : 1;
}
