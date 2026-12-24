#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/Hash.h>
#include<hgl/utf.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include<glm/gtc/constants.hpp>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<algorithm>
#include<cstdio>
#include<cstring>
#include<cmath>

using namespace hgl;
using namespace hgl::scene::impostor;

namespace
{
    constexpr const char *kTempRoot = "build/test_impostor_export";

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorExportTest] %s", what);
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
        {
            if (infos[i].is_file)
                filesystem::FileDelete(OSString(infos[i].fullname));
        }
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

    bool ReadFileBytes(const OSString &path, ValueArray<uint8_t> &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis)
            return false;
        const int64 size = fis->GetSize();
        if (size <= 0 || size > 64ll * 1024ll * 1024ll)
            return false;
        out.Resize(static_cast<int>(size));
        return fis->Read(out.GetData(), size) == size;
    }

    AnsiString ReadText(const OSString &path)
    {
        ValueArray<uint8_t> bytes;
        if (!ReadFileBytes(path, bytes))
            return AnsiString();
        ValueArray<uint8_t> terminated;
        terminated.Reserve(bytes.GetCount() + 1);
        if (bytes.GetCount() > 0)
            terminated.Add(bytes.GetData(), bytes.GetCount());
        terminated.Add(0u);
        return AnsiString(reinterpret_cast<const char *>(terminated.GetData()), bytes.GetCount());
    }

    uint32_t ReadBE32(const uint8_t *p)
    {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16)
             | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }

    uint32_t ReadLE16(const uint8_t *p)
    {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8);
    }

    uint32_t Hash32(const util::hash::Algorithm algo, const void *data, const size_t size)
    {
        uint8_t digest[4] = {};
        if (!util::hash::Hash(algo, data, size, digest))
            return 0u;
        uint32_t value = 0u;
        memcpy(&value, digest, sizeof(value));
        return value;
    }

    bool DecodePng(const OSString &path, const uint32_t expected_w, const uint32_t expected_h,
                   ValueArray<uint8_t> &out_rgba, AnsiString &why)
    {
        ValueArray<uint8_t> file;
        if (!ReadFileBytes(path, file))
        {
            why = "cannot read PNG file";
            return false;
        }
        static const uint8_t sig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
        if (file.GetCount() < 8 + 12 + 12 || memcmp(file.GetData(), sig, 8) != 0)
        {
            why = "bad PNG signature";
            return false;
        }
        uint32_t width = 0u, height = 0u;
        bool got_ihdr = false, got_iend = false;
        ValueArray<uint8_t> idat;
        size_t pos = 8u;
        while (pos + 12u <= static_cast<size_t>(file.GetCount()))
        {
            const uint8_t *p = file.GetData() + pos;
            const uint32_t len = ReadBE32(p);
            if (pos + 12u + len > static_cast<size_t>(file.GetCount()))
            {
                why = "PNG chunk truncated";
                return false;
            }
            const uint8_t *type = p + 4;
            const uint8_t *data = p + 8;
            const uint32_t stored_crc = ReadBE32(p + 8 + len);
            const uint32_t actual_crc = Hash32(util::hash::Algorithm::CRC32, type, 4u + len);
            if (stored_crc != actual_crc)
            {
                why = "PNG chunk CRC mismatch";
                return false;
            }
            if (memcmp(type, "IHDR", 4) == 0)
            {
                if (len != 13u)
                {
                    why = "bad IHDR length";
                    return false;
                }
                width = ReadBE32(data);
                height = ReadBE32(data + 4);
                if (data[8] != 8u || data[9] != 6u || data[10] != 0u || data[11] != 0u || data[12] != 0u)
                {
                    why = "unsupported PNG IHDR fields";
                    return false;
                }
                got_ihdr = true;
            }
            else if (memcmp(type, "IDAT", 4) == 0)
            {
                if (len > 0u)
                    idat.Add(data, static_cast<int>(len));
            }
            else if (memcmp(type, "IEND", 4) == 0)
            {
                if (len != 0u || stored_crc != 0xAE426082u)
                {
                    why = "bad IEND chunk";
                    return false;
                }
                got_iend = true;
                pos += 12u;
                break;
            }
            pos += 12u + len;
        }
        if (!got_ihdr || !got_iend || width != expected_w || height != expected_h)
        {
            why = "PNG IHDR/IEND content mismatch";
            return false;
        }
        if (idat.GetCount() < 8 || idat.GetData()[0] != 0x78 || (idat.GetData()[1] & 0x20u) != 0u)
        {
            why = "bad zlib header";
            return false;
        }
        const size_t zsize = static_cast<size_t>(idat.GetCount());
        if (((uint32_t(idat.GetData()[0]) << 8) | idat.GetData()[1]) % 31u != 0u)
        {
            why = "bad zlib header checksum";
            return false;
        }

        ValueArray<uint8_t> raw;
        size_t zpos = 2u;
        const size_t zend = zsize - 4u;
        bool final_block = false;
        while (!final_block)
        {
            if (zpos + 5u > zend)
            {
                why = "stored deflate block truncated";
                return false;
            }
            const uint8_t header = idat.GetData()[zpos++];
            final_block = (header & 0x01u) != 0u;
            const uint32_t btype = (header >> 1) & 0x03u;
            if (btype != 0u || (header & 0xFEu) > 0x01u)
            {
                why = "unexpected deflate block type";
                return false;
            }
            const uint32_t blen = ReadLE16(idat.GetData() + zpos);
            const uint32_t nlen = ReadLE16(idat.GetData() + zpos + 2u);
            zpos += 4u;
            if ((blen ^ 0xFFFFu) != nlen || zpos + blen > zend)
            {
                why = "bad stored deflate length";
                return false;
            }
            if (blen > 0u)
                raw.Add(idat.GetData() + zpos, static_cast<int>(blen));
            zpos += blen;
        }
        if (zpos != zend)
        {
            why = "trailing zlib bytes";
            return false;
        }
        const uint32_t stored_adler = ReadBE32(idat.GetData() + zend);
        const uint32_t seeded_zero = Hash32(util::hash::Algorithm::Adler32, raw.GetData(), raw.GetCount());
        uint32_t a = (seeded_zero & 0xFFFFu) + 1u;
        if (a >= 65521u)
            a -= 65521u;
        uint64_t b = (static_cast<uint64_t>(seeded_zero >> 16) + static_cast<uint64_t>(raw.GetCount())) % 65521ull;
        const uint32_t actual_adler = (static_cast<uint32_t>(b) << 16) | a;
        if (stored_adler != actual_adler)
        {
            why = "zlib adler32 mismatch";
            return false;
        }
        const size_t row_bytes = static_cast<size_t>(width) * 4u;
        if (static_cast<size_t>(raw.GetCount()) != static_cast<size_t>(height) * (1u + row_bytes))
        {
            why = "decoded raw PNG size mismatch";
            return false;
        }
        out_rgba.Clear();
        out_rgba.Reserve(static_cast<int>(height * row_bytes));
        for (uint32_t y = 0u; y < height; ++y)
        {
            const uint8_t *row = raw.GetData() + static_cast<size_t>(y) * (1u + row_bytes);
            if (row[0] != 0u)
            {
                why = "unexpected PNG filter byte";
                return false;
            }
            out_rgba.Add(row + 1u, static_cast<int>(row_bytes));
        }
        return true;
    }

    bool DecodeTga(const OSString &path, const uint32_t expected_w, const uint32_t expected_h,
                   ValueArray<uint8_t> &out_rgba, AnsiString &why)
    {
        ValueArray<uint8_t> file;
        if (!ReadFileBytes(path, file))
        {
            why = "cannot read TGA file";
            return false;
        }
        if (file.GetCount() < 18)
        {
            why = "TGA header truncated";
            return false;
        }
        const uint8_t *h = file.GetData();
        if (h[0] != 0u || h[1] != 0u || h[2] != 2u
         || ReadLE16(h + 12) != expected_w || ReadLE16(h + 14) != expected_h
         || h[16] != 32u || (h[17] & 0x0Fu) != 8u || (h[17] & 0x20u) == 0u)
        {
            why = "unexpected TGA header";
            return false;
        }
        const uint32_t id_len = h[0];
        const size_t offset = 18u + id_len;
        const size_t payload = static_cast<size_t>(expected_w) * expected_h * 4u;
        if (static_cast<size_t>(file.GetCount()) != offset + payload)
        {
            why = "TGA payload size mismatch";
            return false;
        }
        out_rgba.Resize(static_cast<int>(payload));
        const uint8_t *src = file.GetData() + offset;
        uint8_t *dst = out_rgba.GetData();
        for (size_t i = 0u; i < static_cast<size_t>(expected_w) * expected_h; ++i)
        {
            dst[i * 4u + 0u] = src[i * 4u + 2u];
            dst[i * 4u + 1u] = src[i * 4u + 1u];
            dst[i * 4u + 2u] = src[i * 4u + 0u];
            dst[i * 4u + 3u] = src[i * 4u + 3u];
        }
        return true;
    }

    void FillChannelImage(ImpostorCaptureData &capture, const ImpostorChannel channel,
                          const uint32_t layer, ImpostorChannelImage &img)
    {
        const uint32_t w = img.width;
        const uint32_t h = img.height;
        uint8_t *dst = img.rgba.GetData();
        for (uint32_t y = 0u; y < h; ++y)
        {
            for (uint32_t x = 0u; x < w; ++x)
            {
                uint8_t *p = dst + (static_cast<size_t>(y) * w + x) * 4u;
                const uint8_t coverage = ((x + y + layer + static_cast<uint32_t>(channel)) % 5u == 0u) ? 0u : 255u;
                if (channel == ImpostorChannel::Normal)
                {
                    glm::vec3 n((x >= w / 2u) ? 0.5f : -0.5f,
                                (y >= h / 2u) ? 0.4f : -0.4f,
                                ((x + y) % 2u == 0u) ? 0.75f : -0.75f);
                    n = glm::normalize(n);
                    p[0] = static_cast<uint8_t>(std::clamp(n.x * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    p[1] = static_cast<uint8_t>(std::clamp(n.y * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    p[2] = static_cast<uint8_t>(std::clamp(n.z * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                    p[3] = coverage;
                }
                else if (channel == ImpostorChannel::Depth)
                {
                    p[0] = static_cast<uint8_t>((layer * 29u + x * 7u + y * 3u) & 0xFFu);
                    p[1] = coverage;
                    p[2] = 0u;
                    p[3] = 255u;
                }
                else if (channel == ImpostorChannel::Material)
                {
                    p[0] = static_cast<uint8_t>((layer * 19u + x * 5u + y * 2u + 16u) & 0xFFu);
                    p[1] = static_cast<uint8_t>((layer * 31u + x * 2u + y * 7u + 48u) & 0xFFu);
                    p[2] = static_cast<uint8_t>((x * 11u + y * 13u + 200u) & 0xFFu);
                    p[3] = 255u;
                }
                else if (channel == ImpostorChannel::Emissive)
                {
                    p[0] = static_cast<uint8_t>((x * 9u + layer * 7u + 12u) & 0xFFu);
                    p[1] = static_cast<uint8_t>((y * 5u + layer * 11u + 34u) & 0xFFu);
                    p[2] = static_cast<uint8_t>((x * 3u + y * 3u + layer * 13u) & 0xFFu);
                    p[3] = static_cast<uint8_t>((10u + layer * 20u + x + y) & 0xFFu);
                }
                else
                {
                    p[0] = static_cast<uint8_t>((static_cast<uint32_t>(channel) * 41u + layer * 37u
                                                + x * 7u + y * 13u + 3u) & 0xFFu);
                    p[1] = static_cast<uint8_t>((layer * 53u + x * 3u + y * 5u
                                                + static_cast<uint32_t>(channel) * 17u + 11u) & 0xFFu);
                    p[2] = static_cast<uint8_t>((static_cast<uint32_t>(channel) * 29u + x * 11u
                                                + y * 2u + layer * 23u + 91u) & 0xFFu);
                    p[3] = coverage;
                }
            }
        }
        (void)capture;
    }

    bool BuildCapture(ImpostorGenerateSpec spec, const uint32_t variant,
                      ImpostorCaptureData &capture, ImpostorViewLayout &layout)
    {
        spec.schema = kImpostorSpecSchema;
        spec.width = 32u + variant * 4u;
        spec.height = 20u + variant * 2u;
        if (!InitializeImpostorCaptureData(spec, layout, capture))
            return false;
        capture.model_uri = spec.model_uri;
        capture.resolved_model_path = "res/TestModel.model";
        const int layers = layout.views.GetCount();
        capture.framings.Reserve(layers);
        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.5f, -1.0f, -2.0f);
        bounds.max = glm::vec3(1.5f, 1.0f, 2.0f);
        for (int i = 0; i < layers; ++i)
        {
            ImpostorViewFraming f;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, f))
                return false;
            capture.framings.Add(f);
        }
        for (ImpostorChannel ch : ImpostorViewChannels)
        {
            if (!capture.GetChannel(ch, 0u))
                continue;
            for (int layer = 0; layer < layers; ++layer)
            {
                ImpostorChannelImage *img = capture.GetChannel(ch, static_cast<uint32_t>(layer));
                if (!img)
                    return false;
                FillChannelImage(capture, ch, static_cast<uint32_t>(layer), *img);
            }
        }
        return true;
    }

    bool VerifyImage(const OSString &path, const bool png, const uint32_t w, const uint32_t h,
                     const ImpostorChannelImage &expected, const char *label)
    {
        ValueArray<uint8_t> decoded;
        AnsiString why;
        const bool ok = png ? DecodePng(path, w, h, decoded, why)
                            : DecodeTga(path, w, h, decoded, why);
        if (!ok)
        {
            GLogError("[ImpostorExportTest] %s decode failed: %s", label, why.c_str());
            return false;
        }
        if (decoded.GetCount() != expected.rgba.GetCount()
         || memcmp(decoded.GetData(), expected.rgba.GetData(),
                   static_cast<size_t>(expected.rgba.GetCount())) != 0)
        {
            GLogError("[ImpostorExportTest] %s pixel mismatch", label);
            return false;
        }
        return true;
    }

    bool VerifyPbrExport(const OSString &parent, const AnsiString &snapshot_name,
                         const ImpostorCaptureData &capture, const bool use_snapshot_metadata)
    {
        bool ok = true;
        ImpostorExportOptions options;
        options.output_directory = parent;
        options.write_png = true;
        options.write_tga = true;
        options.overwrite_existing = false;

        ImpostorSnapshot metadata;
        metadata.snapshot_id = 41u;
        metadata.job_id = 7u;
        metadata.spec = capture.spec;
        metadata.layout = capture.layout;
        metadata.framings = capture.framings;
        metadata.bounds.min = glm::vec3(-1.5f, -1.0f, -2.0f);
        metadata.bounds.max = glm::vec3(1.5f, 1.0f, 2.0f);
        metadata.resolved_model_path = "res/TestModel.model";

        ImpostorExportResult result;
        const bool exported = use_snapshot_metadata
            ? ExportImpostorCapture(metadata, capture, options, result)
            : ExportImpostorCapture(capture, options, result);
        ok = Check(exported && result.IsOk(), "PBR export failed") && ok;
        if (!exported)
        {
            GLogError("[ImpostorExportTest] PBR export reason=%s message=%s",
                      GetImpostorExportReasonName(result.reason), result.message.c_str());
            return false;
        }
        const int layers = capture.layout.views.GetCount();
        const uint32_t channels = 6u; // ShadedColor + PBR 4 + Depth
        const uint32_t expected_images = channels * static_cast<uint32_t>(layers) * 2u;
        ok = Check(result.image_count == expected_images
                && result.png_count == channels * static_cast<uint32_t>(layers)
                && result.tga_count == channels * static_cast<uint32_t>(layers),
                   "PBR export counts mismatch") && ok;

        const OSString root = ToOSString(result.output_directory.c_str());
        for (ImpostorChannel ch : ImpostorViewChannels)
        {
            for (int layer = 0; layer < layers; ++layer)
            {
                const ImpostorChannelImage *img = capture.GetChannel(ch, static_cast<uint32_t>(layer));
                if (!img)
                {
                    ok = Check(false, "expected capture channel missing") && ok;
                    continue;
                }
                char stem[64];
                snprintf(stem, sizeof(stem), "%s_v%04d", GetImpostorChannelName(ch), layer);
                OSString png_path = filesystem::JoinPathWithFilename(
                    root, ToOSString((AnsiString(stem) + ".png").c_str()));
                OSString tga_path = filesystem::JoinPathWithFilename(
                    root, ToOSString((AnsiString(stem) + ".tga").c_str()));
                char label[96];
                snprintf(label, sizeof(label), "%s layer=%d png", GetImpostorChannelName(ch), layer);
                ok = VerifyImage(png_path, true, capture.spec.width, capture.spec.height, *img, label) && ok;
                snprintf(label, sizeof(label), "%s layer=%d tga", GetImpostorChannelName(ch), layer);
                ok = VerifyImage(tga_path, false, capture.spec.width, capture.spec.height, *img, label) && ok;
            }
        }

        const OSString metadata_path = ToOSString(result.metadata_path.c_str());
        ok = Check(filesystem::FileExist(metadata_path), "metadata file missing") && ok;
        const AnsiString text = ReadText(metadata_path);
        ok = Check(text.Contains("schema = 1") && text.Contains("export_complete = true")
                && text.Contains("mode = \"pbr_surface\"")
                && text.Contains("depth_encoding = \"unorm8\"")
                && text.Contains("view_count = 4")
                && text.Contains("capture_matrix = [")
                && text.Contains("semantic = \"model_space_normal_rgba8\"")
                && text.Contains("semantic = \"unorm8_depth_coverage_rgba8\"")
                && text.Contains("encoding = \"rgb = model-space unit normal * 0.5 + 0.5; a = coverage\"")
                && text.Contains("pixel_layout = \"bgra8\"")
                && text.Contains("model_uri = \"pack(res):TestPbr.model\"")
                && text.Contains(use_snapshot_metadata
                    ? "resolved_model_path = \"res/TestModel.model\""
                    : "snapshot_metadata_attached = false")
                && text.Contains("export_complete = true"),
                   "metadata content missing required fields") && ok;

        // 统计文件数：图像 + metadata，且不留 staging。
        ValueArray<filesystem::FileInfo> infos;
        const int info_count = filesystem::GetFileInfoList(infos, root, true, true, false);
        int files = 0, staging_dirs = 0;
        for (int i = 0; i < info_count; ++i)
        {
            if (infos[i].is_file)
                ++files;
            if (infos[i].is_directory && OSString(infos[i].name).FindSubStringPosition(OS_TEXT(".staging")) >= 0)
                ++staging_dirs;
        }
        ok = Check(files == static_cast<int>(expected_images) + 1 && staging_dirs == 0,
                   "unexpected output file set or staging leftovers") && ok;
        return ok;
    }

    struct CancelState
    {
        uint32_t calls = 0u;
        uint32_t cancel_at = 0u;
    };

    bool ShouldCancel(void *context)
    {
        CancelState *state = static_cast<CancelState *>(context);
        ++state->calls;
        return state->calls >= state->cancel_at;
    }

    bool DirectoryHasNoFiles(const OSString &dir)
    {
        if (!filesystem::IsDirectory(dir))
            return true;
        ValueArray<filesystem::FileInfo> infos;
        const int count = filesystem::GetFileInfoList(infos, dir, true, true, true);
        for (int i = 0; i < count; ++i)
            if (infos[i].is_file)
                return false;
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorExport"));
    RemoveTree(ToOSString(kTempRoot));
    if (!filesystem::MakePath(ToOSString(kTempRoot)))
    {
        GLogError("[ImpostorExportTest] cannot create temp root");
        return 1;
    }

    bool ok = true;
    ImpostorGenerateSpec pbr_spec;
    pbr_spec.name = "LifeExport";
    pbr_spec.model_uri = "pack(res):TestPbr.model";
    pbr_spec.mode = ImpostorMaterialMode::PBRSurface;
    pbr_spec.depth = ImpostorDepthEncoding::Unorm8;
    pbr_spec.views.distribution = ImpostorViewDistribution::UpperHemisphere;
    pbr_spec.views.azimuth_count = 2u;
    pbr_spec.views.elevation_count = 2u; // 3 views: 0°, 90° poles
    ImpostorCaptureData pbr_capture;
    ImpostorViewLayout pbr_layout;
    ok = Check(BuildCapture(pbr_spec, 0u, pbr_capture, pbr_layout), "build PBR capture") && ok;
    // 使用 4 视角水平环以覆盖四层顺序。
    pbr_spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
    pbr_spec.views.azimuth_count = 4u;
    ok = Check(BuildCapture(pbr_spec, 0u, pbr_capture, pbr_layout), "build PBR ring capture") && ok;
    ok = VerifyPbrExport(TempPath("out_pbr"), "LifeExport", pbr_capture, true) && ok;

    // FixedColor 仅导出 ShadedColor，且 capture-only 元数据不声称附加 snapshot。
    ImpostorGenerateSpec fixed_spec = pbr_spec;
    fixed_spec.name = "FixedExport";
    fixed_spec.model_uri = "pack(res):TestFixed.model";
    fixed_spec.mode = ImpostorMaterialMode::FixedColor;
    fixed_spec.depth = ImpostorDepthEncoding::None;
    fixed_spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
    fixed_spec.views.azimuth_count = 2u;
    ImpostorCaptureData fixed_capture;
    ImpostorViewLayout fixed_layout;
    ok = Check(BuildCapture(fixed_spec, 1u, fixed_capture, fixed_layout), "build FixedColor capture") && ok;
    {
        ImpostorExportOptions options;
        options.output_directory = TempPath("out_fixed");
        ImpostorExportResult result;
        ok = Check(ExportImpostorCapture(fixed_capture, options, result) && result.IsOk(),
                   "FixedColor export failed") && ok;
        if (result.IsOk())
        {
            ok = Check(result.image_count == 4u && result.png_count == 2u && result.tga_count == 2u,
                       "FixedColor export counts mismatch") && ok;
            const OSString meta_path = ToOSString(result.metadata_path.c_str());
            const AnsiString text = ReadText(meta_path);
            ok = Check(text.Contains("mode = \"fixed_color\"")
                    && text.Contains("depth_encoding = \"none\"")
                    && text.Contains("snapshot_metadata_attached = false")
                    && !text.Contains("name = \"normal\""),
                       "FixedColor metadata mismatch") && ok;
            const OSString root = ToOSString(result.output_directory.c_str());
            for (int layer = 0; layer < 2; ++layer)
            {
                const ImpostorChannelImage *img = fixed_capture.GetChannel(
                    ImpostorChannel::ShadedColor, static_cast<uint32_t>(layer));
                char stem[64];
                snprintf(stem, sizeof(stem), "shaded_color_v%04d", layer);
                ok = Check(filesystem::FileExist(filesystem::JoinPathWithFilename(
                    root, ToOSString((AnsiString(stem) + ".png").c_str())))
                         && filesystem::FileExist(filesystem::JoinPathWithFilename(
                    root, ToOSString((AnsiString(stem) + ".tga").c_str()))),
                           "FixedColor image files missing") && ok;
                if (img)
                {
                    char label[64];
                    snprintf(label, sizeof(label), "fixed layer=%d png", layer);
                    ok = VerifyImage(filesystem::JoinPathWithFilename(
                        root, ToOSString((AnsiString(stem) + ".png").c_str())),
                        true, fixed_capture.spec.width, fixed_capture.spec.height, *img, label) && ok;
                    snprintf(label, sizeof(label), "fixed layer=%d tga", layer);
                    ok = VerifyImage(filesystem::JoinPathWithFilename(
                        root, ToOSString((AnsiString(stem) + ".tga").c_str())),
                        false, fixed_capture.spec.width, fixed_capture.spec.height, *img, label) && ok;
                }
            }
        }
    }

    // 无效路径、无格式、缺通道。
    {
        OSString not_dir = TempPath("not_a_directory");
        {
            io::OpenFileOutputStream fos(not_dir, io::FileOpenMode::CreateTrunc);
            ok = Check((bool)fos && fos->Write("USERFILE", 8) == 8, "marker write failed") && ok;
        }
        ImpostorExportOptions options;
        options.output_directory = not_dir;
        ImpostorExportResult result;
        ok = Check(!ExportImpostorCapture(pbr_capture, options, result)
                && result.reason == ImpostorExportReason::InvalidPath, "file parent was not rejected") && ok;
        options.output_directory.Clear();
        ok = Check(!ExportImpostorCapture(pbr_capture, options, result)
                && result.reason == ImpostorExportReason::InvalidPath, "empty path was not rejected") && ok;
        options.output_directory = TempPath("no_format");
        options.write_png = false;
        options.write_tga = false;
        ok = Check(!ExportImpostorCapture(pbr_capture, options, result)
                && result.reason == ImpostorExportReason::InvalidInput, "no-format export was not rejected") && ok;
        options.output_directory = TempPath("broken_channel");
        options.write_png = true;
        options.write_tga = true;
        ImpostorCaptureData pbr_only;
        ImpostorViewLayout ignored_layout;
        pbr_spec.mode = ImpostorMaterialMode::PBRSurface;
        pbr_spec.depth = ImpostorDepthEncoding::None;
        ok = Check(BuildCapture(pbr_spec, 2u, pbr_only, ignored_layout), "build broken PBR capture") && ok;
        pbr_only.spec.mode = ImpostorMaterialMode::FixedColor;
        pbr_only.spec.depth = ImpostorDepthEncoding::Unorm8;
        ok = Check(!ExportImpostorCapture(pbr_only, options, result)
                && result.reason == ImpostorExportReason::InvalidInput, "missing required channel not rejected") && ok;
        // 原有用户文件保持不变。
        ValueArray<uint8_t> marker;
        ok = Check(ReadFileBytes(not_dir, marker) && marker.GetCount() == 8
                && memcmp(marker.GetData(), "USERFILE", 8) == 0, "user file was modified") && ok;
    }

    // 已有输出拒绝覆盖；显式 overwrite 才替换。
    {
        ImpostorExportOptions options;
        options.output_directory = TempPath("out_exists");
        ImpostorExportResult result;
        ok = Check(ExportImpostorCapture(fixed_capture, options, result) && result.IsOk(),
                   "first exists export failed") && ok;
        const OSString meta_path = ToOSString(result.metadata_path.c_str());
        ValueArray<uint8_t> meta_before;
        ok = Check(ReadFileBytes(meta_path, meta_before), "read first metadata failed") && ok;
        ImpostorCaptureData modified;
        ImpostorViewLayout modified_layout;
        ok = Check(BuildCapture(fixed_spec, 1u, modified, modified_layout), "build modified capture") && ok;
        for (int layer = 0; layer < modified.layout.views.GetCount(); ++layer)
        {
            ImpostorChannelImage *img = modified.GetChannel(
                ImpostorChannel::ShadedColor, static_cast<uint32_t>(layer));
            if (img && img->rgba.GetCount() >= 4)
            {
                img->rgba.GetData()[0] ^= 0xFFu;
                img->rgba.GetData()[1] ^= 0x55u;
            }
        }
        ImpostorExportResult second;
        ok = Check(!ExportImpostorCapture(modified, options, second)
                && second.reason == ImpostorExportReason::AlreadyExists,
                   "existing output overwritten without opt-in") && ok;
        ValueArray<uint8_t> meta_after;
        ok = Check(ReadFileBytes(meta_path, meta_after) && meta_after.GetCount() == meta_before.GetCount()
                && memcmp(meta_after.GetData(), meta_before.GetData(), meta_before.GetCount()) == 0,
                   "existing metadata changed on refused overwrite") && ok;
        options.overwrite_existing = true;
        ok = Check(ExportImpostorCapture(modified, options, second) && second.IsOk(),
                   "explicit overwrite export failed") && ok;
        const OSString png_path = filesystem::JoinPathWithFilename(
            ToOSString(second.output_directory.c_str()), OS_TEXT("shaded_color_v0000.png"));
        const ImpostorChannelImage *changed_img = modified.GetChannel(ImpostorChannel::ShadedColor, 0u);
        ok = Check(changed_img != nullptr, "changed image missing") && ok;
        if (changed_img)
            ok = VerifyImage(png_path, true, modified.spec.width, modified.spec.height,
                             *changed_img, "overwrite png") && ok;
    }

    // 取消：不留下任何文件或 staging。
    {
        ImpostorExportOptions options;
        options.output_directory = TempPath("out_cancel");
        CancelState state;
        state.cancel_at = 3u;
        options.should_cancel = ShouldCancel;
        options.cancel_context = &state;
        ImpostorExportResult result;
        ok = Check(!ExportImpostorCapture(pbr_capture, options, result)
                && result.reason == ImpostorExportReason::Cancelled, "cancel was not reported") && ok;
        const OSString root = filesystem::JoinPathWithFilename(options.output_directory, OS_TEXT("LifeExport"));
        ok = Check(DirectoryHasNoFiles(root), "cancel left image files") && ok;
        ok = Check(!filesystem::FileExist(filesystem::JoinPathWithFilename(
            root, OS_TEXT("LifeExport.impostor_export.toml"))), "cancel left complete metadata") && ok;
        CancelState immediate;
        immediate.cancel_at = 0u;
        options.should_cancel = ShouldCancel;
        options.cancel_context = &immediate;
        ok = Check(!ExportImpostorCapture(pbr_capture, options, result)
                && result.reason == ImpostorExportReason::Cancelled, "immediate cancel not reported") && ok;
    }

    // 提交期失败（目标路径是目录）：清理已提交图像，不落 metadata。
    {
        ImpostorExportOptions options;
        options.output_directory = TempPath("out_commit_fail");
        options.overwrite_existing = true;
        const OSString root = filesystem::JoinPathWithFilename(options.output_directory, OS_TEXT("LifeExport"));
        ok = Check(filesystem::MakePath(root), "create commit-fail root") && ok;
        const OSString conflict = filesystem::JoinPathWithFilename(root, OS_TEXT("shaded_color_v0000.tga"));
        ok = Check(filesystem::MakePath(conflict), "create conflict directory") && ok;
        ImpostorExportResult result;
        ok = Check(!ExportImpostorCapture(pbr_capture, options, result)
                && result.reason == ImpostorExportReason::IoFailed, "commit failure not reported") && ok;
        ok = Check(!filesystem::FileExist(filesystem::JoinPathWithFilename(
            root, OS_TEXT("LifeExport.impostor_export.toml"))), "commit failure left metadata") && ok;
        ok = Check(!filesystem::FileExist(filesystem::JoinPathWithFilename(
            root, OS_TEXT("shaded_color_v0000.png"))), "commit failure left committed image") && ok;
        ok = Check(DirectoryHasNoFiles(root), "commit failure left extra files") && ok;
    }

    RemoveTree(ToOSString(kTempRoot));
    if (ok)
        GLogInfo(u8"=== TestImpostorExport passed ===");
    return ok ? 0 : 1;
}
