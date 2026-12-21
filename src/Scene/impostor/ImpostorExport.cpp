#include<hgl/scene/impostor/ImpostorExport.h>

#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/2d/TGA.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/Hash.h>
#include<hgl/sync/Atomic.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<cstdio>
#include<cstring>
#include<cmath>

DEFINE_LOGGER_MODULE(ImpostorExport)
USE_MODULE_LOGGER(ImpostorExport)

namespace hgl::scene::impostor
{
    const char *GetImpostorExportReasonName(const ImpostorExportReason reason) noexcept
    {
        switch (reason)
        {
        case ImpostorExportReason::Ok: return "ok";
        case ImpostorExportReason::InvalidInput: return "invalid_input";
        case ImpostorExportReason::InvalidPath: return "invalid_path";
        case ImpostorExportReason::AlreadyExists: return "already_exists";
        case ImpostorExportReason::IoFailed: return "io_failed";
        case ImpostorExportReason::Cancelled: return "cancelled";
        default: return "unknown";
        }
    }

    namespace
    {
        constexpr uint32_t kMaxExportDimension = 4096u;
        constexpr uint32_t kMaxRawBytes = 128u * 1024u * 1024u;

        struct ExportEntry
        {
            OSString staging_path;
            OSString final_path;
            AnsiString relative_name;
            ImpostorChannel channel = ImpostorChannel::ShadedColor;
            uint32_t layer = 0u;
            bool is_png = true;
            bool is_image = true;
            bool moved = false;
        };

        struct ChannelDesc
        {
            ImpostorChannel channel;
            const char *semantic;
            const char *color_space;
            const char *encoding;
        };

        constexpr ChannelDesc kChannelDescs[] =
        {
            { ImpostorChannel::ShadedColor, "fixed_light_rgba8", "linear_unlit",
              "rgb = fixed capture lighting; a = coverage" },
            { ImpostorChannel::BaseColor, "linear_base_color_rgba8", "linear",
              "rgb = unlit linear base color; a = coverage" },
            { ImpostorChannel::Normal, "model_space_normal_rgba8", "encoded_normal",
              "rgb = model-space unit normal * 0.5 + 0.5; a = coverage" },
            { ImpostorChannel::Material, "roughness_metallic_ao_rgba8", "linear_material",
              "r = roughness; g = metallic; b = ao; a = 255" },
            { ImpostorChannel::Emissive, "emissive_fresnel_rgba8", "linear_emissive",
              "rgb = linear emissive; a = quantized fresnel" },
            { ImpostorChannel::Depth, "unorm8_depth_coverage_rgba8", "quantized_depth",
              "r = rounded axial depth unorm8; g = coverage; b = 0; a = 255" },
        };

        const ChannelDesc *FindChannelDesc(const ImpostorChannel channel) noexcept
        {
            for (const ChannelDesc &desc : kChannelDescs)
                if (desc.channel == channel)
                    return &desc;
            return nullptr;
        }

        AnsiString ToAnsiUtf8(const OSString &str)
        {
            const U8String u = ToU8String(str);
            return AnsiString(reinterpret_cast<const char *>(u.c_str()), static_cast<int>(u.Length()));
        }

        AnsiString SanitizeFileStem(const AnsiString &name)
        {
            AnsiString out;
            out.Reserve(name.Length() + 1);
            const char *src = name.c_str();
            for (int i = 0; i < name.Length(); ++i)
            {
                const unsigned char c = static_cast<unsigned char>(src[i]);
                const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                               || (c >= '0' && c <= '9') || c == '_' || c == '-';
                const char ch = keep ? static_cast<char>(c) : '_';
                AnsiString piece(&ch, 1);
                out += piece;
            }
            if (out.IsEmpty())
                out = "impostor";
            return out;
        }

        void AppendFloat(AnsiString &out, const float value)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(value));
            out += buf;
        }

        void AppendUInt(AnsiString &out, const uint32_t value)
        {
            out += AnsiString::numberOf(value);
        }

        void AppendTomlString(AnsiString &out, const AnsiString &value)
        {
            out += "\"";
            const char *src = value.c_str();
            for (int i = 0; i < value.Length(); ++i)
            {
                const char c = src[i];
                switch (c)
                {
                case '\\': out += "\\\\"; break;
                case '"': out += "\\\""; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20u)
                    {
                        char esc[8];
                        snprintf(esc, sizeof(esc), "\\u%04X", static_cast<unsigned int>(static_cast<unsigned char>(c)));
                        out += esc;
                    }
                    else
                    {
                        AnsiString piece(&c, 1);
                        out += piece;
                    }
                    break;
                }
            }
            out += "\"";
        }

        void AppendKeyString(AnsiString &out, const char *key, const AnsiString &value)
        {
            out += key;
            out += " = ";
            AppendTomlString(out, value);
            out += "\n";
        }

        void AppendKeyUInt(AnsiString &out, const char *key, const uint32_t value)
        {
            out += key;
            out += " = ";
            AppendUInt(out, value);
            out += "\n";
        }

        void AppendKeyFloat(AnsiString &out, const char *key, const float value)
        {
            out += key;
            out += " = ";
            AppendFloat(out, value);
            out += "\n";
        }

        void AppendKeyBool(AnsiString &out, const char *key, const bool value)
        {
            out += key;
            out += value ? " = true\n" : " = false\n";
        }

        void AppendVec3(AnsiString &out, const glm::vec3 &v)
        {
            out += "[";
            AppendFloat(out, v.x);
            out += ", ";
            AppendFloat(out, v.y);
            out += ", ";
            AppendFloat(out, v.z);
            out += "]";
        }

        void AppendKeyVec3(AnsiString &out, const char *key, const glm::vec3 &v)
        {
            out += key;
            out += " = ";
            AppendVec3(out, v);
            out += "\n";
        }

        void AppendKeyMat4ColumnMajor(AnsiString &out, const char *key, const glm::mat4 &m)
        {
            out += key;
            out += " = [";
            bool first = true;
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 4; ++row)
                {
                    if (!first)
                        out += ", ";
                    first = false;
                    AppendFloat(out, m[col][row]);
                }
            out += "]\n";
        }

        void AppendKeyFloat4(AnsiString &out, const char *key, const float *v)
        {
            out += key;
            out += " = [";
            for (int i = 0; i < 4; ++i)
            {
                if (i > 0)
                    out += ", ";
                AppendFloat(out, v[i]);
            }
            out += "]\n";
        }

        bool WriteAll(io::FileOutputStream *os, const void *data, const size_t size)
        {
            if (!os)
                return false;
            if (size == 0u)
                return true;
            return os->Write(data, static_cast<int64>(size)) == static_cast<int64>(size);
        }

        bool WriteAll(io::OpenFileOutputStream &os, const void *data, const size_t size)
        {
            return WriteAll(static_cast<io::FileOutputStream *>(os), data, size);
        }

        void AppendBE32(ValueArray<uint8_t> &out, const uint32_t value)
        {
            out.Add(static_cast<uint8_t>((value >> 24) & 0xFFu));
            out.Add(static_cast<uint8_t>((value >> 16) & 0xFFu));
            out.Add(static_cast<uint8_t>((value >> 8) & 0xFFu));
            out.Add(static_cast<uint8_t>(value & 0xFFu));
        }

        void AppendBE32(io::FileOutputStream *os, const uint32_t value)
        {
            uint8_t bytes[4] = {
                static_cast<uint8_t>((value >> 24) & 0xFFu),
                static_cast<uint8_t>((value >> 16) & 0xFFu),
                static_cast<uint8_t>((value >> 8) & 0xFFu),
                static_cast<uint8_t>(value & 0xFFu),
            };
            WriteAll(os, bytes, sizeof(bytes));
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

        bool WritePngChunk(io::FileOutputStream *os, const char type[4], const uint8_t *data, const uint32_t size)
        {
            ValueArray<uint8_t> body;
            body.Reserve(static_cast<int>(size + 4u));
            for (int i = 0; i < 4; ++i)
                body.Add(static_cast<uint8_t>(type[i]));
            if (size > 0u && data)
                body.Add(data, static_cast<int>(size));
            const uint32_t crc = Hash32(util::hash::Algorithm::CRC32, body.GetData(), body.GetCount());
            const uint8_t size_bytes[4] = {
                static_cast<uint8_t>((size >> 24) & 0xFFu),
                static_cast<uint8_t>((size >> 16) & 0xFFu),
                static_cast<uint8_t>((size >> 8) & 0xFFu),
                static_cast<uint8_t>(size & 0xFFu),
            };
            if (!WriteAll(os, size_bytes, 4u))
                return false;
            if (!WriteAll(os, body.GetData(), body.GetCount()))
                return false;
            uint8_t crc_bytes[4] = {
                static_cast<uint8_t>((crc >> 24) & 0xFFu),
                static_cast<uint8_t>((crc >> 16) & 0xFFu),
                static_cast<uint8_t>((crc >> 8) & 0xFFu),
                static_cast<uint8_t>(crc & 0xFFu),
            };
            return WriteAll(os, crc_bytes, sizeof(crc_bytes));
        }

        uint32_t PngZlibAdler32(const uint8_t *data, const int size)
        {
            // CMHash 的通用 Hash32(Adler32) 以 0 播种；zlib/PNG 要求标准初值 1。
            // Adler-32 对初值线性，可在 HGL 结果上换算：A+1、B+len (mod 65521)。
            const uint32_t seeded_zero = Hash32(util::hash::Algorithm::Adler32, data, size);
            uint32_t a = (seeded_zero & 0xFFFFu) + 1u;
            if (a >= 65521u)
                a -= 65521u;
            uint64_t b = static_cast<uint64_t>(seeded_zero >> 16) + static_cast<uint64_t>(size);
            b %= 65521ull;
            return (static_cast<uint32_t>(b) << 16) | a;
        }

        bool WritePng(const OSString &path, const ImpostorChannelImage &image,
                      AnsiString &message)
        {
            const uint32_t width = image.width;
            const uint32_t height = image.height;
            const size_t raw_size = static_cast<size_t>(height) * (1u + static_cast<size_t>(width) * 4u);
            if (width == 0u || height == 0u || raw_size > kMaxRawBytes
             || image.rgba.GetCount() != static_cast<int>(width * height * 4u))
            {
                message = "PNG image dimensions/bytes invalid";
                return false;
            }

            ValueArray<uint8_t> raw;
            raw.Reserve(static_cast<int>(raw_size));
            for (uint32_t y = 0u; y < height; ++y)
            {
                raw.Add(0u);
                raw.Add(image.rgba.GetData() + static_cast<size_t>(y) * width * 4u,
                        static_cast<int>(width * 4u));
            }

            ValueArray<uint8_t> zstream;
            zstream.Reserve(static_cast<int>(raw.GetCount() + (raw.GetCount() / 65535u + 2u) * 5u + 8u));
            zstream.Add(0x78);
            zstream.Add(0x01);
            size_t offset = 0u;
            while (offset < static_cast<size_t>(raw.GetCount()))
            {
                const uint16_t block = static_cast<uint16_t>(
                    (static_cast<size_t>(raw.GetCount()) - offset) > 65535u
                        ? 65535u : (static_cast<size_t>(raw.GetCount()) - offset));
                const bool final_block = (offset + block) >= static_cast<size_t>(raw.GetCount());
                zstream.Add(final_block ? 0x01u : 0x00u);
                zstream.Add(static_cast<uint8_t>(block & 0xFFu));
                zstream.Add(static_cast<uint8_t>((block >> 8) & 0xFFu));
                const uint16_t nlen = static_cast<uint16_t>(~block);
                zstream.Add(static_cast<uint8_t>(nlen & 0xFFu));
                zstream.Add(static_cast<uint8_t>((nlen >> 8) & 0xFFu));
                zstream.Add(raw.GetData() + offset, static_cast<int>(block));
                offset += block;
            }
            const uint32_t adler = PngZlibAdler32(raw.GetData(), raw.GetCount());
            AppendBE32(zstream, adler);

            io::OpenFileOutputStream fos(path, io::FileOpenMode::CreateTrunc);
            if (!fos)
            {
                message = "cannot open PNG output file";
                return false;
            }
            static const uint8_t kSignature[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
            if (!WriteAll(fos, kSignature, sizeof(kSignature)))
            {
                message = "PNG signature write failed";
                return false;
            }

            uint8_t ihdr[13] = {
                static_cast<uint8_t>((width >> 24) & 0xFFu),
                static_cast<uint8_t>((width >> 16) & 0xFFu),
                static_cast<uint8_t>((width >> 8) & 0xFFu),
                static_cast<uint8_t>(width & 0xFFu),
                static_cast<uint8_t>((height >> 24) & 0xFFu),
                static_cast<uint8_t>((height >> 16) & 0xFFu),
                static_cast<uint8_t>((height >> 8) & 0xFFu),
                static_cast<uint8_t>(height & 0xFFu),
                8u, 6u, 0u, 0u, 0u,
            };
            if (!WritePngChunk(static_cast<io::FileOutputStream *>(fos), "IHDR", ihdr, sizeof(ihdr))
             || !WritePngChunk(static_cast<io::FileOutputStream *>(fos), "IDAT",
                               zstream.GetData(), static_cast<uint32_t>(zstream.GetCount()))
             || !WritePngChunk(static_cast<io::FileOutputStream *>(fos), "IEND", nullptr, 0u))
            {
                message = "PNG chunk write failed";
                return false;
            }
            return true;
        }

        bool WriteTga(const OSString &path, const ImpostorChannelImage &image,
                      AnsiString &message)
        {
            const uint32_t width = image.width;
            const uint32_t height = image.height;
            if (width == 0u || height == 0u || width > 65535u || height > 65535u
             || image.rgba.GetCount() != static_cast<int>(width * height * 4u))
            {
                message = "TGA image dimensions/bytes invalid";
                return false;
            }
            imgfmt::TGAHeader header;
            if (!imgfmt::FillTGAHeader(&header, static_cast<uint16_t>(width), static_cast<uint16_t>(height), 4u, 8u))
            {
                message = "TGA header build failed";
                return false;
            }
            io::OpenFileOutputStream fos(path, io::FileOpenMode::CreateTrunc);
            if (!fos)
            {
                message = "cannot open TGA output file";
                return false;
            }
            if (!WriteAll(fos, &header, sizeof(header)))
            {
                message = "TGA header write failed";
                return false;
            }
            ValueArray<uint8_t> row;
            row.Resize(static_cast<int>(width * 4u));
            const uint8_t *src_base = image.rgba.GetData();
            for (uint32_t y = 0u; y < height; ++y)
            {
                const uint8_t *src = src_base + static_cast<size_t>(y) * width * 4u;
                uint8_t *dst = row.GetData();
                for (uint32_t x = 0u; x < width; ++x)
                {
                    const uint8_t *s = src + x * 4u;
                    // TGA 32-bit true-color is stored B,G,R,A; PNG/logical layout is R,G,B,A.
                    dst[x * 4u + 0u] = s[2];
                    dst[x * 4u + 1u] = s[1];
                    dst[x * 4u + 2u] = s[0];
                    dst[x * 4u + 3u] = s[3];
                }
                if (!WriteAll(fos, dst, static_cast<size_t>(width) * 4u))
                {
                    message = "TGA pixel write failed";
                    return false;
                }
            }
            return true;
        }

        bool IsFiniteVec3(const glm::vec3 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        bool ValidateCapture(const ImpostorCaptureData &capture, AnsiString &message)
        {
            const ImpostorGenerateSpec &spec = capture.spec;
            if (spec.schema != kImpostorSpecSchema || spec.width == 0u || spec.height == 0u
             || spec.width > kMaxExportDimension || spec.height > kMaxExportDimension
             || static_cast<uint64_t>(spec.width) * spec.height * 4ull > kMaxRawBytes
             || !std::isfinite(spec.alpha_cutoff)
             || (spec.mode != ImpostorMaterialMode::FixedColor && spec.mode != ImpostorMaterialMode::PBRSurface)
             || (spec.depth != ImpostorDepthEncoding::None && spec.depth != ImpostorDepthEncoding::Unorm8))
            {
                message = "invalid capture spec";
                return false;
            }
            const int view_count = capture.layout.views.GetCount();
            if (view_count <= 0 || capture.framings.GetCount() != view_count
             || capture.layout.views.GetCount() != view_count)
            {
                message = "invalid capture layout/framings";
                return false;
            }
            for (int i = 0; i < view_count; ++i)
            {
                const ImpostorCaptureView &view = capture.layout.views[i];
                const ImpostorViewFraming &framing = capture.framings[i];
                if (!IsFiniteVec3(view.direction) || !IsFiniteVec3(view.right) || !IsFiniteVec3(view.up)
                 || !IsFiniteVec3(framing.center)
                 || !std::isfinite(framing.half_extent) || !std::isfinite(framing.depth_min)
                 || !std::isfinite(framing.depth_max)
                 || framing.half_extent <= 0.0f || !(framing.depth_min < framing.depth_max))
                {
                    message = "non-finite or degenerate view/framing";
                    return false;
                }
            }

            const ImpostorChannel required[6] = {
                ImpostorChannel::ShadedColor,
                ImpostorChannel::BaseColor,
                ImpostorChannel::Normal,
                ImpostorChannel::Material,
                ImpostorChannel::Emissive,
                ImpostorChannel::Depth,
            };
            const uint32_t required_count = (spec.mode == ImpostorMaterialMode::PBRSurface ? 5u : 1u)
                                           + (spec.depth == ImpostorDepthEncoding::Unorm8 ? 1u : 0u);
            for (uint32_t c = 0u; c < required_count; ++c)
            {
                const ImpostorChannel channel = required[spec.mode == ImpostorMaterialMode::PBRSurface
                    ? c : (spec.depth == ImpostorDepthEncoding::Unorm8 && c == 1u ? 5u : 0u)];
                if (!capture.HasChannel(channel))
                {
                    message = "required capture channel missing";
                    return false;
                }
                for (int layer = 0; layer < view_count; ++layer)
                {
                    const ImpostorChannelImage *img = capture.GetChannel(channel, static_cast<uint32_t>(layer));
                    if (!img || img->width != spec.width || img->height != spec.height)
                    {
                        message = "capture channel image invalid/mismatched dimensions";
                        return false;
                    }
                }
            }
            return true;
        }

        bool ValidateSnapshotMetadata(const ImpostorSnapshot &metadata, const ImpostorCaptureData &capture,
                                      AnsiString &message)
        {
            const ImpostorGenerateSpec &spec = capture.spec;
            if (metadata.spec.schema != spec.schema || metadata.spec.width != spec.width
             || metadata.spec.height != spec.height || metadata.spec.mode != spec.mode
             || metadata.spec.depth != spec.depth
             || metadata.layout.views.GetCount() != capture.layout.views.GetCount()
             || metadata.framings.GetCount() != capture.framings.GetCount())
            {
                message = "snapshot metadata spec/layout does not match capture";
                return false;
            }
            const int view_count = capture.layout.views.GetCount();
            for (int i = 0; i < view_count; ++i)
            {
                const ImpostorCaptureView &a = metadata.layout.views[i];
                const ImpostorCaptureView &b = capture.layout.views[i];
                const ImpostorViewFraming &fa = metadata.framings[i];
                const ImpostorViewFraming &fb = capture.framings[i];
                const float view_eps = 1.0e-4f;
                if (a.layer != b.layer
                 || !IsFiniteVec3(a.direction) || !IsFiniteVec3(a.right) || !IsFiniteVec3(a.up)
                 || glm::length(a.direction - b.direction) > view_eps
                 || glm::length(a.right - b.right) > view_eps
                 || glm::length(a.up - b.up) > view_eps
                 || !IsFiniteVec3(fa.center)
                 || glm::length(fa.center - fb.center) > view_eps
                 || std::fabs(fa.half_extent - fb.half_extent) > view_eps
                 || std::fabs(fa.depth_min - fb.depth_min) > view_eps
                 || std::fabs(fa.depth_max - fb.depth_max) > view_eps)
                {
                    message = "snapshot metadata view/framing does not match capture";
                    return false;
                }
            }
            if (metadata.bounds.min.x > metadata.bounds.max.x
             || metadata.bounds.min.y > metadata.bounds.max.y
             || metadata.bounds.min.z > metadata.bounds.max.z
             || !IsFiniteVec3(metadata.bounds.min) || !IsFiniteVec3(metadata.bounds.max))
            {
                message = "snapshot metadata bounds invalid";
                return false;
            }
            return true;
        }

        bool Cancelled(const ImpostorExportOptions &options)
        {
            return options.should_cancel && options.should_cancel(options.cancel_context);
        }

        void SetFailure(ImpostorExportResult &out, const ImpostorExportReason reason,
                        const AnsiString &message)
        {
            out.reason = reason;
            out.message = message;
            out.metadata_path.Clear();
            out.output_directory.Clear();
            out.image_count = 0u;
            out.png_count = 0u;
            out.tga_count = 0u;
        }

        void BuildMetadata(const ImpostorCaptureData &capture,
                           const ImpostorSnapshot *snapshot_metadata,
                           const AnsiString &sanitized_stem,
                           const ImpostorChannel *channels,
                           const uint32_t channel_count,
                           const ManagedArray<ExportEntry> &entries,
                           AnsiString &out)
        {
            const ImpostorGenerateSpec &spec = snapshot_metadata ? snapshot_metadata->spec : capture.spec;
            const ImpostorViewLayout &layout = snapshot_metadata ? snapshot_metadata->layout : capture.layout;
            const ValueArray<ImpostorViewFraming> &framings = snapshot_metadata ? snapshot_metadata->framings : capture.framings;
            const AnsiString model_uri = !spec.model_uri.IsEmpty()
                ? spec.model_uri
                : (!capture.model_uri.IsEmpty() ? capture.model_uri : AnsiString());
            const AnsiString resolved_path = snapshot_metadata
                ? snapshot_metadata->resolved_model_path
                : capture.resolved_model_path;

            out.Clear();
            out.Reserve(16 * 1024);
            out += "# Impostor explicit export metadata (schema 1)\n";
            out += "schema = 1\n";
            out += "export_complete = true\n";
            out += "format_version = \"impostor-export-1\"\n";
            AppendKeyString(out, "name", spec.name);
            AppendKeyString(out, "file_stem", sanitized_stem);
            AppendKeyString(out, "mode", GetImpostorMaterialModeName(spec.mode));
            AppendKeyString(out, "depth_encoding",
                            spec.depth == ImpostorDepthEncoding::Unorm8 ? AnsiString("unorm8") : AnsiString("none"));
            AppendKeyString(out, "distribution", GetImpostorDistributionName(spec.views.distribution));
            AppendKeyUInt(out, "width", spec.width);
            AppendKeyUInt(out, "height", spec.height);
            AppendKeyUInt(out, "view_count", static_cast<uint32_t>(layout.views.GetCount()));
            AppendKeyUInt(out, "azimuth_count", spec.views.azimuth_count);
            AppendKeyUInt(out, "elevation_count", spec.views.elevation_count);
            AppendKeyFloat(out, "base_elevation_deg", spec.views.base_elevation_deg);
            AppendKeyFloat(out, "min_elevation_deg", spec.views.min_elevation_deg);
            AppendKeyFloat(out, "max_elevation_deg", spec.views.max_elevation_deg);
            AppendKeyFloat(out, "alpha_cutoff", spec.alpha_cutoff);
            out += "light_direction = [";
            for (int i = 0; i < 3; ++i)
            {
                if (i > 0) out += ", ";
                AppendFloat(out, spec.light_direction[i]);
            }
            out += "]\n";
            out += "light_color = [";
            for (int i = 0; i < 3; ++i)
            {
                if (i > 0) out += ", ";
                AppendFloat(out, spec.light_color[i]);
            }
            out += "]\n";
            out += "ambient_color = [";
            for (int i = 0; i < 3; ++i)
            {
                if (i > 0) out += ", ";
                AppendFloat(out, spec.ambient_color[i]);
            }
            out += "]\n";
            out += "coordinate_system = \"rh_z_up_vulkan_zo\"\n";
            out += "view_direction_convention = \"from_model_center_to_observer\"\n";
            out += "capture_projection = \"orthographic\"\n";
            out += "capture_matrix_layout = \"column_major_local_to_clip\"\n";
            out += "image_row_order = \"top_to_bottom\"\n";
            out += "png_pixel_layout = \"rgba8\"\n";
            out += "tga_pixel_layout = \"bgra8_top_left_origin\"\n";

            if (snapshot_metadata)
            {
                AppendKeyVec3(out, "bounds_min", snapshot_metadata->bounds.min);
                AppendKeyVec3(out, "bounds_max", snapshot_metadata->bounds.max);
            }
            if (!model_uri.IsEmpty())
                AppendKeyString(out, "model_uri", model_uri);
            if (!resolved_path.IsEmpty())
                AppendKeyString(out, "resolved_model_path", resolved_path);

            for (int i = 0; i < layout.views.GetCount(); ++i)
            {
                const ImpostorCaptureView &view = layout.views[i];
                const ImpostorViewFraming &framing = framings[i];
                out += "\n[[views]]\n";
                AppendKeyUInt(out, "layer", view.layer);
                AppendKeyUInt(out, "azimuth_index", view.azimuth_index);
                AppendKeyUInt(out, "elevation_index", view.elevation_index);
                AppendKeyBool(out, "pole", view.pole);
                AppendKeyFloat(out, "azimuth_rad", view.azimuth_rad);
                AppendKeyFloat(out, "elevation_rad", view.elevation_rad);
                AppendKeyVec3(out, "direction", view.direction);
                AppendKeyVec3(out, "right", view.right);
                AppendKeyVec3(out, "up", view.up);
                AppendKeyVec3(out, "center", framing.center);
                AppendKeyFloat(out, "half_extent", framing.half_extent);
                AppendKeyFloat(out, "depth_min", framing.depth_min);
                AppendKeyFloat(out, "depth_max", framing.depth_max);
                AppendKeyMat4ColumnMajor(out, "capture_matrix", BuildImpostorCaptureMatrix(view, framing));
            }

            for (uint32_t c = 0u; c < channel_count; ++c)
            {
                const ImpostorChannel channel = channels[c];
                const ChannelDesc *desc = FindChannelDesc(channel);
                out += "\n[[channels]]\n";
                AppendKeyUInt(out, "index", static_cast<uint32_t>(channel));
                AppendKeyString(out, "name", AnsiString(GetImpostorChannelName(channel)));
                AppendKeyString(out, "semantic", AnsiString(desc ? desc->semantic : "unknown"));
                AppendKeyString(out, "color_space", AnsiString(desc ? desc->color_space : "unknown"));
                AppendKeyString(out, "encoding", AnsiString(desc ? desc->encoding : "unknown"));
                AppendKeyString(out, "format", AnsiString("rgba8_unorm"));
                AppendKeyBool(out, "required", true);
            }

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const ExportEntry *entry = entries[i];
                if (!entry || !entry->is_image)
                    continue;
                out += "\n[[files]]\n";
                AppendKeyString(out, "channel", AnsiString(GetImpostorChannelName(entry->channel)));
                AppendKeyUInt(out, "layer", entry->layer);
                AppendKeyString(out, "format", entry->is_png ? AnsiString("png") : AnsiString("tga"));
                AppendKeyString(out, "path", entry->relative_name);
                AppendKeyString(out, "pixel_layout", entry->is_png ? AnsiString("rgba8") : AnsiString("bgra8"));
                AppendKeyUInt(out, "width", spec.width);
                AppendKeyUInt(out, "height", spec.height);
            }

            out += "\n[dependencies]\n";
            AppendKeyString(out, "model_uri", model_uri);
            AppendKeyString(out, "resolved_model_path", resolved_path);
            AppendKeyString(out, "source_spec_name", spec.name);
            AppendKeyBool(out, "snapshot_metadata_attached", snapshot_metadata != nullptr);
        }
    }

    namespace
    {
        AnsiString MakeLayerBaseName(const ImpostorChannel channel, const uint32_t layer, const bool png)
        {
            char buf[96];
            snprintf(buf, sizeof(buf), "%s_v%04u.%s",
                     GetImpostorChannelName(channel), layer, png ? "png" : "tga");
            return AnsiString(buf);
        }

        bool ExportImpostorCaptureInternal(const ImpostorSnapshot *snapshot_metadata,
                                           const ImpostorCaptureData &capture,
                                           const ImpostorExportOptions &options,
                                           ImpostorExportResult &out)
        {
            out = ImpostorExportResult();
            AnsiString message;
            if (!options.write_png && !options.write_tga)
            {
                SetFailure(out, ImpostorExportReason::InvalidInput, "no export image format enabled");
                return false;
            }
            if (!ValidateCapture(capture, message))
            {
                SetFailure(out, ImpostorExportReason::InvalidInput, message);
                return false;
            }
            if (snapshot_metadata && !ValidateSnapshotMetadata(*snapshot_metadata, capture, message))
            {
                SetFailure(out, ImpostorExportReason::InvalidInput, message);
                return false;
            }
            if (options.output_directory.IsEmpty())
            {
                SetFailure(out, ImpostorExportReason::InvalidPath, "output directory is empty");
                return false;
            }
            if (Cancelled(options))
            {
                SetFailure(out, ImpostorExportReason::Cancelled, "export cancelled");
                return false;
            }

            const ImpostorGenerateSpec &spec = snapshot_metadata ? snapshot_metadata->spec : capture.spec;
            const int view_count = capture.layout.views.GetCount();
            const AnsiString stem = SanitizeFileStem(spec.name);

            if (!filesystem::IsDirectory(options.output_directory))
            {
                if (filesystem::FileExist(options.output_directory))
                {
                    SetFailure(out, ImpostorExportReason::InvalidPath, "output parent path is a file");
                    return false;
                }
                if (!filesystem::MakePath(options.output_directory))
                {
                    SetFailure(out, ImpostorExportReason::InvalidPath, "cannot create output parent directory");
                    return false;
                }
            }

            const OSString root_dir = filesystem::JoinPathWithFilename(
                options.output_directory, ToOSString(stem.c_str()));
            bool root_created = false;
            if (filesystem::IsDirectory(root_dir))
            {
                // existing snapshot export directory: files are checked individually below.
            }
            else if (filesystem::FileExist(root_dir))
            {
                SetFailure(out, ImpostorExportReason::InvalidPath, "export target path is a file");
                return false;
            }
            else
            {
                if (!filesystem::MakePath(root_dir))
                {
                    SetFailure(out, ImpostorExportReason::InvalidPath, "cannot create snapshot export directory");
                    return false;
                }
                root_created = true;
            }

            ImpostorChannel channels[6] = {};
            uint32_t channel_count = 0u;
            channels[channel_count++] = ImpostorChannel::ShadedColor;
            if (spec.mode == ImpostorMaterialMode::PBRSurface)
            {
                channels[channel_count++] = ImpostorChannel::BaseColor;
                channels[channel_count++] = ImpostorChannel::Normal;
                channels[channel_count++] = ImpostorChannel::Material;
                channels[channel_count++] = ImpostorChannel::Emissive;
            }
            if (spec.depth == ImpostorDepthEncoding::Unorm8)
                channels[channel_count++] = ImpostorChannel::Depth;

            ManagedArray<ExportEntry> entries;
            for (uint32_t c = 0u; c < channel_count; ++c)
            {
                const ImpostorChannel channel = channels[c];
                for (int layer = 0; layer < view_count; ++layer)
                {
                    if (options.write_png)
                    {
                        ExportEntry *entry = entries.Create();
                        entry->relative_name = MakeLayerBaseName(channel, static_cast<uint32_t>(layer), true);
                        entry->final_path = filesystem::JoinPathWithFilename(
                            root_dir, ToOSString(entry->relative_name.c_str()));
                        entry->channel = channel;
                        entry->layer = static_cast<uint32_t>(layer);
                        entry->is_png = true;
                        entry->is_image = true;
                        if (filesystem::FileExist(entry->final_path) || filesystem::IsDirectory(entry->final_path))
                        {
                            if (!options.overwrite_existing)
                            {
                                if (root_created) filesystem::DeletePath(root_dir);
                                SetFailure(out, ImpostorExportReason::AlreadyExists,
                                           AnsiString("output file already exists: ") + entry->relative_name);
                                return false;
                            }
                        }
                    }
                    if (options.write_tga)
                    {
                        ExportEntry *entry = entries.Create();
                        entry->relative_name = MakeLayerBaseName(channel, static_cast<uint32_t>(layer), false);
                        entry->final_path = filesystem::JoinPathWithFilename(
                            root_dir, ToOSString(entry->relative_name.c_str()));
                        entry->channel = channel;
                        entry->layer = static_cast<uint32_t>(layer);
                        entry->is_png = false;
                        entry->is_image = true;
                        if (filesystem::FileExist(entry->final_path) || filesystem::IsDirectory(entry->final_path))
                        {
                            if (!options.overwrite_existing)
                            {
                                if (root_created) filesystem::DeletePath(root_dir);
                                SetFailure(out, ImpostorExportReason::AlreadyExists,
                                           AnsiString("output file already exists: ") + entry->relative_name);
                                return false;
                            }
                        }
                    }
                }
            }

            ExportEntry *metadata_entry = entries.Create();
            metadata_entry->relative_name = stem + ".impostor_export.toml";
            metadata_entry->final_path = filesystem::JoinPathWithFilename(
                root_dir, ToOSString(metadata_entry->relative_name.c_str()));
            metadata_entry->is_image = false;
            if (filesystem::FileExist(metadata_entry->final_path)
             || filesystem::IsDirectory(metadata_entry->final_path))
            {
                if (!options.overwrite_existing)
                {
                    if (root_created) filesystem::DeletePath(root_dir);
                    SetFailure(out, ImpostorExportReason::AlreadyExists,
                               AnsiString("metadata file already exists: ") + metadata_entry->relative_name);
                    return false;
                }
            }

            if (Cancelled(options))
            {
                if (root_created) filesystem::DeletePath(root_dir);
                SetFailure(out, ImpostorExportReason::Cancelled, "export cancelled");
                return false;
            }

            static hgl::atom<uint32_t> g_staging_seq{ 1u };
            uint32_t seq = g_staging_seq.fetch_add(1u);
            AnsiString staging_name = ".staging_";
            staging_name += AnsiString::numberOf(seq);
            OSString staging_dir = filesystem::JoinPathWithFilename(
                root_dir, ToOSString(staging_name.c_str()));
            while (filesystem::FileExist(staging_dir) || filesystem::IsDirectory(staging_dir))
            {
                ++seq;
                staging_name = ".staging_";
                staging_name += AnsiString::numberOf(seq);
                staging_dir = filesystem::JoinPathWithFilename(
                    root_dir, ToOSString(staging_name.c_str()));
            }
            if (!filesystem::MakePath(staging_dir))
            {
                if (root_created) filesystem::DeletePath(root_dir);
                SetFailure(out, ImpostorExportReason::IoFailed, "cannot create export staging directory");
                return false;
            }

            auto remove_staging = [&]()
            {
                for (int i = 0; i < entries.GetCount(); ++i)
                {
                    ExportEntry *e = entries[i];
                    if (e && !e->staging_path.IsEmpty() && filesystem::FileExist(e->staging_path))
                        filesystem::FileDelete(e->staging_path);
                }
                if (filesystem::IsDirectory(staging_dir))
                    filesystem::DeletePath(staging_dir);
            };
            auto cleanup = [&]()
            {
                for (int i = 0; i < entries.GetCount(); ++i)
                {
                    ExportEntry *e = entries[i];
                    if (e && e->moved)
                    {
                        filesystem::FileDelete(e->final_path);
                        e->moved = false;
                    }
                }
                remove_staging();
                if (root_created && filesystem::IsDirectory(root_dir))
                    filesystem::DeletePath(root_dir);
            };

            uint32_t png_count = 0u;
            uint32_t tga_count = 0u;
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                ExportEntry *entry = entries[i];
                if (!entry || !entry->is_image)
                    continue;
                if (Cancelled(options))
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::Cancelled, "export cancelled");
                    return false;
                }
                const ImpostorChannelImage *img = capture.GetChannel(entry->channel, entry->layer);
                if (!img || !img->IsValid())
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::InvalidInput, "capture image missing during export");
                    return false;
                }
                entry->staging_path = filesystem::JoinPathWithFilename(
                    staging_dir, ToOSString(entry->relative_name.c_str()));
                message.Clear();
                const bool written = entry->is_png
                    ? WritePng(entry->staging_path, *img, message)
                    : WriteTga(entry->staging_path, *img, message);
                if (!written)
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::IoFailed, message);
                    return false;
                }
                if (entry->is_png) ++png_count; else ++tga_count;
            }

            if (Cancelled(options))
            {
                cleanup();
                SetFailure(out, ImpostorExportReason::Cancelled, "export cancelled");
                return false;
            }
            AnsiString metadata_text;
            BuildMetadata(capture, snapshot_metadata, stem, channels, channel_count, entries, metadata_text);
            metadata_entry->staging_path = filesystem::JoinPathWithFilename(
                staging_dir, ToOSString(metadata_entry->relative_name.c_str()));
            {
                io::OpenFileOutputStream fos(metadata_entry->staging_path, io::FileOpenMode::CreateTrunc);
                if (!fos || !WriteAll(fos, metadata_text.c_str(),
                                      static_cast<size_t>(metadata_text.Length())))
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::IoFailed, "metadata write failed");
                    return false;
                }
            }
            if (Cancelled(options))
            {
                cleanup();
                SetFailure(out, ImpostorExportReason::Cancelled, "export cancelled");
                return false;
            }

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                ExportEntry *entry = entries[i];
                if (!entry)
                    continue;
                if (Cancelled(options))
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::Cancelled, "export cancelled during commit");
                    return false;
                }
                if (filesystem::IsDirectory(entry->final_path))
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::IoFailed,
                               AnsiString("final output path is a directory: ") + entry->relative_name);
                    return false;
                }
                if (filesystem::FileExist(entry->final_path))
                {
                    if (!options.overwrite_existing)
                    {
                        cleanup();
                        SetFailure(out, ImpostorExportReason::AlreadyExists,
                                   AnsiString("output file appeared during export: ") + entry->relative_name);
                        return false;
                    }
                    if (!filesystem::FileDelete(entry->final_path))
                    {
                        cleanup();
                        SetFailure(out, ImpostorExportReason::IoFailed,
                                   AnsiString("cannot replace existing output: ") + entry->relative_name);
                        return false;
                    }
                }
                if (!filesystem::FileRename(entry->final_path, entry->staging_path))
                {
                    cleanup();
                    SetFailure(out, ImpostorExportReason::IoFailed,
                               AnsiString("cannot commit output file: ") + entry->relative_name);
                    return false;
                }
                entry->moved = true;
            }

            if (filesystem::IsDirectory(staging_dir))
                filesystem::DeletePath(staging_dir);

            out.reason = ImpostorExportReason::Ok;
            out.message.Clear();
            out.metadata_path = ToAnsiUtf8(metadata_entry->final_path);
            out.output_directory = ToAnsiUtf8(root_dir);
            out.image_count = png_count + tga_count;
            out.png_count = png_count;
            out.tga_count = tga_count;
            return true;
        }
    }

    bool ExportImpostorCapture(const ImpostorCaptureData &capture,
                               const ImpostorExportOptions &options,
                               ImpostorExportResult &out)
    {
        return ExportImpostorCaptureInternal(nullptr, capture, options, out);
    }

    bool ExportImpostorCapture(const ImpostorSnapshot &metadata,
                               const ImpostorCaptureData &capture,
                               const ImpostorExportOptions &options,
                               ImpostorExportResult &out)
    {
        return ExportImpostorCaptureInternal(&metadata, capture, options, out);
    }

    bool ExportImpostorSnapshot(GraphicsContext *gc,
                                const ImpostorSnapshot &snapshot,
                                const ImpostorExportOptions &options,
                                ImpostorExportResult &out)
    {
        out = ImpostorExportResult();
        if (!gc || !gc->GetDevice() || !snapshot.IsValid())
        {
            out.reason = ImpostorExportReason::InvalidInput;
            out.message = "invalid graphics context or impostor snapshot";
            return false;
        }
        if (options.should_cancel && options.should_cancel(options.cancel_context))
        {
            out.reason = ImpostorExportReason::Cancelled;
            out.message = "export cancelled";
            return false;
        }

        ImpostorViewLayout layout_copy;
        ImpostorCaptureData capture;
        if (!InitializeImpostorCaptureData(snapshot.spec, layout_copy, capture))
        {
            out.reason = ImpostorExportReason::InvalidInput;
            out.message = "cannot initialize capture data from snapshot spec";
            return false;
        }
        capture.layout = snapshot.layout;
        capture.framings = snapshot.framings;
        capture.model_uri = snapshot.spec.model_uri;
        capture.resolved_model_path = snapshot.resolved_model_path;

        ::hgl::render::vulkan::Device *device = gc->GetDevice();
        AutoDelete<::hgl::render::vulkan::ComputeCmdBuffer> cmd(
            device->CreateComputeCommandBuffer(::hgl::render::vulkan::ObjectNameBuilder("ImpostorSnapshotExportCmd")));
        AutoDelete<::hgl::render::vulkan::Queue> queue(
            device->CreateQueue(::hgl::render::vulkan::ObjectNameBuilder("ImpostorSnapshotExportQueue"), 1u));
        if (!cmd || !queue)
        {
            out.reason = ImpostorExportReason::IoFailed;
            out.message = "cannot create GPU readback command buffer or queue";
            return false;
        }

        const uint32_t w = snapshot.spec.width;
        const uint32_t h = snapshot.spec.height;
        const uint32_t view_count = static_cast<uint32_t>(snapshot.layout.views.GetCount());
        const uint32_t ready_count = snapshot.GetReadyViewCount();
        if (ready_count < view_count)
        {
            out.reason = ImpostorExportReason::InvalidInput;
            out.message = AnsiString("impostor snapshot incomplete for full export: ready=")
                        + AnsiString::numberOf(ready_count)
                        + "/" + AnsiString::numberOf(view_count);
            return false;
        }
        const VkDeviceSize max_layer_bytes = static_cast<VkDeviceSize>(w) * h * 4ull;
        ::hgl::render::vulkan::BufferAutoDelete<::hgl::render::vulkan::Buffer> staging(device->CreateBuffer(
            ::hgl::render::vulkan::ObjectNameBuilder("ImpostorSnapshotExportStaging"),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            max_layer_bytes,
            max_layer_bytes,
            nullptr,
            ::hgl::render::vulkan::BufferAllocPolicy::Readback));
        if (!staging)
        {
            out.reason = ImpostorExportReason::IoFailed;
            out.message = "cannot allocate GPU readback staging buffer";
            return false;
        }

        const ImpostorChannel channels[] = {
            ImpostorChannel::ShadedColor,
            ImpostorChannel::BaseColor,
            ImpostorChannel::Normal,
            ImpostorChannel::Material,
            ImpostorChannel::Emissive,
            ImpostorChannel::Depth,
        };

        for (ImpostorChannel ch : channels)
        {
            if (!snapshot.HasChannel(ch))
                continue;
            ::hgl::render::vulkan::Texture2DArray *tex = snapshot.GetChannelTexture(ch);
            if (!tex || (tex->GetUsage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0u)
            {
                out.reason = ImpostorExportReason::InvalidInput;
                out.message = "snapshot texture lacks TRANSFER_SRC usage for readback";
                return false;
            }
            const VkFormat fmt = tex->GetFormat();
            const uint32_t bpp = (fmt == PF_RGB5A1) ? 2u : (fmt == PF_R8UN ? 1u : 4u);
            const VkDeviceSize layer_bytes = static_cast<VkDeviceSize>(w) * h * bpp;

            for (uint32_t layer = 0u; layer < view_count; ++layer)
            {
                if (options.should_cancel && options.should_cancel(options.cancel_context))
                {
                    out.reason = ImpostorExportReason::Cancelled;
                    out.message = "export cancelled";
                    return false;
                }
                ImpostorChannelImage *dst_img = capture.GetChannel(ch, layer);
                if (!dst_img)
                {
                    out.reason = ImpostorExportReason::InvalidInput;
                    out.message = "capture channel image missing";
                    return false;
                }

                if (!cmd->Begin())
                {
                    out.reason = ImpostorExportReason::IoFailed;
                    out.message = "failed to begin readback command buffer";
                    return false;
                }
                const VkImageLayout old_layout = tex->GetImageLayout();
                const VkImageSubresourceRange range{ tex->GetAspect(), 0u, 1u, layer, 1u };
                cmd->ImageMemoryBarrier2(
                    tex->GetImage(),
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT,
                    old_layout,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    range);

                VkBufferImageCopy region{};
                region.bufferOffset = 0u;
                region.bufferRowLength = 0u;
                region.bufferImageHeight = 0u;
                region.imageSubresource.aspectMask = tex->GetAspect();
                region.imageSubresource.mipLevel = 0u;
                region.imageSubresource.baseArrayLayer = layer;
                region.imageSubresource.layerCount = 1u;
                region.imageExtent = VkExtent3D{ w, h, 1u };
                vkCmdCopyImageToBuffer(static_cast<VkCommandBuffer>(*cmd),
                                       tex->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       staging->GetBuffer(), 1u, &region);

                cmd->ImageMemoryBarrier2(
                    tex->GetImage(),
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    old_layout,
                    range);

                if (!cmd->End())
                {
                    out.reason = ImpostorExportReason::IoFailed;
                    out.message = "failed to end readback command buffer";
                    return false;
                }
                ::hgl::render::vulkan::GpuSubmissionToken token{};
                if (!queue->Submit(cmd, nullptr, 0, nullptr, 0, &token)
                 || !queue->WaitLastSubmitFence())
                {
                    out.reason = ImpostorExportReason::IoFailed;
                    out.message = "GPU readback submission failed";
                    return false;
                }

                const void *mapped = staging->Map(0u, layer_bytes);
                if (!mapped)
                {
                    out.reason = ImpostorExportReason::IoFailed;
                    out.message = "failed to map readback staging buffer";
                    return false;
                }
                const uint8_t *src = static_cast<const uint8_t *>(mapped);
                uint8_t *dst = dst_img->rgba.GetData();
                const uint32_t pixel_count = w * h;
                if (fmt == PF_RGB5A1)
                {
                    for (uint32_t p = 0u; p < pixel_count; ++p)
                    {
                        const uint16_t packed = static_cast<uint16_t>(src[p * 2u])
                                              | (static_cast<uint16_t>(src[p * 2u + 1u]) << 8u);
                        const uint32_t r5 = (packed >> 11u) & 31u;
                        const uint32_t g5 = (packed >> 6u) & 31u;
                        const uint32_t b5 = (packed >> 1u) & 31u;
                        const uint32_t a1 = packed & 1u;
                        dst[p * 4u + 0u] = static_cast<uint8_t>((r5 * 255u + 15u) / 31u);
                        dst[p * 4u + 1u] = static_cast<uint8_t>((g5 * 255u + 15u) / 31u);
                        dst[p * 4u + 2u] = static_cast<uint8_t>((b5 * 255u + 15u) / 31u);
                        dst[p * 4u + 3u] = a1 ? 255u : 0u;
                    }
                }
                else if (fmt == PF_R8UN)
                {
                    for (uint32_t p = 0u; p < pixel_count; ++p)
                    {
                        dst[p * 4u + 0u] = src[p];
                        dst[p * 4u + 1u] = 255u;
                        dst[p * 4u + 2u] = 0u;
                        dst[p * 4u + 3u] = 255u;
                    }
                }
                else
                {
                    memcpy(dst, src, static_cast<size_t>(layer_bytes));
                }
                staging->Unmap();
            }
        }

        return ExportImpostorCaptureInternal(&snapshot, capture, options, out);
    }
}
