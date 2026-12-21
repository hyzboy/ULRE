#include<hgl/scene/impostor/ImpostorAsset.h>
#include<hgl/scene/impostor/ImpostorAssetData.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/asset/generated/ImpostorAssetSerialize.gen.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/serialize/FlatCodec.h>
#include<hgl/serialize/TomlCodec.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/Hash.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cstdio>
#include<cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include<windows.h>
#endif

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::scene::impostor;

namespace
{
    constexpr const char *kRoot = "build/test_impostor_asset";
    constexpr const char *kMountFile = "build/test_impostor_asset_mount.toml";

    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError("[ImpostorAssetTest] %s", what);
        }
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

    OSString RootPath(const char *rel = nullptr)
    {
        OSString path = ToOSString(kRoot);
        if (rel && rel[0])
        {
            path += OS_TEXT("/");
            path += ToOSString(rel);
        }
        return path;
    }

    bool WriteBytes(const OSString &path, const void *data, const int size)
    {
        io::OpenFileOutputStream os(path, io::FileOpenMode::CreateTrunc);
        if (!os)
            return false;
        return size == 0 || os->Write(data, size) == size;
    }

    bool WriteText(const OSString &path, const char *text)
    {
        return WriteBytes(path, text, static_cast<int>(strlen(text)));
    }

    bool ReadBytes(const OSString &path, ValueArray<uint8_t> &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis)
            return false;
        const int64 size = fis->GetSize();
        if (size <= 0 || size > 32ll * 1024ll * 1024ll)
            return false;
        out.Resize(static_cast<int>(size));
        return fis->Read(out.GetData(), size) == size;
    }

    AnsiString ReadTextAnsi(const OSString &path)
    {
        ValueArray<uint8_t> bytes;
        if (!ReadBytes(path, bytes))
            return AnsiString();
        return AnsiString(reinterpret_cast<const char *>(bytes.GetData()), bytes.GetCount());
    }

    bool ContainsBytes(const ValueArray<uint8_t> &bytes, const char *needle)
    {
        const int nlen = static_cast<int>(strlen(needle));
        if (nlen <= 0 || bytes.GetCount() < nlen)
            return false;
        for (int i = 0; i <= bytes.GetCount() - nlen; ++i)
            if (memcmp(bytes.GetData() + i, needle, static_cast<size_t>(nlen)) == 0)
                return true;
        return false;
    }

    uint16_t ReadLe16(const uint8_t *p)
    {
        return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(p[1] << 8);
    }

    uint32_t ReadLe32(const uint8_t *p)
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8)
             | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    void WriteLe16(uint8_t *p, const uint16_t v)
    {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    }

    void WriteLe32(uint8_t *p, const uint32_t v)
    {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
        p[2] = static_cast<uint8_t>(v >> 16);
        p[3] = static_cast<uint8_t>(v >> 24);
    }

    bool CopyBytes(const ValueArray<uint8_t> &src, ValueArray<uint8_t> &dst)
    {
        dst.Clear();
        dst.Resize(src.GetCount());
        memcpy(dst.GetData(), src.GetData(), static_cast<size_t>(src.GetCount()));
        return true;
    }

    uint8_t *RootTable(ValueArray<uint8_t> &bytes)
    {
        uint8_t *base = bytes.GetData();
        return base + ReadLe32(base);
    }

    uint8_t *RootVTable(ValueArray<uint8_t> &bytes)
    {
        uint8_t *root = RootTable(bytes);
        return root - static_cast<int32_t>(ReadLe32(root));
    }

    bool ManifestBakedBlockHas(const AnsiString &manifest, const char *field_value)
    {
        const char *begin = strstr(manifest.c_str(), "file = \"Probe.imp.fb\"");
        if (!begin)
            return false;
        const char *next = strstr(begin, "[[assets]]");
        const char *found = strstr(begin, field_value);
        return found && (!next || found < next);
    }

    AnsiString TamperManifestStamp(const AnsiString &manifest, const char *field,
                                   const char *replacement)
    {
        const char *begin = strstr(manifest.c_str(), "file = \"Probe.imp.fb\"");
        if (!begin)
            return AnsiString();
        const char *next = strstr(begin, "[[assets]]");
        AnsiString pattern(field);
        pattern += " = \"";
        const char *fp = strstr(begin, pattern.c_str());
        if (!fp || (next && fp >= next))
            return AnsiString();
        const char *value_start = fp + pattern.Length();
        const char *value_end = strstr(value_start, "\"");
        if (!value_end)
            return AnsiString();
        AnsiString out;
        out += AnsiString(manifest.c_str(), static_cast<int>(fp - manifest.c_str()));
        out += pattern;
        out += replacement;
        out += "\"";
        out += AnsiString(value_end + 1);
        return out;
    }

    bool MakeLegacyBakedFixture(const uint32_t schema, ValueArray<uint8_t> &out)
    {
        // Pre-schema-3 writer had no file identifier and placed schema at root first slot.
        out.Clear();
        out.Resize(20);
        uint8_t *p = out.GetData();
        memset(p, 0, static_cast<size_t>(out.GetCount()));
        WriteLe32(p + 0, 12u);
        WriteLe16(p + 4, 6u);
        WriteLe16(p + 6, 8u);
        WriteLe16(p + 8, 4u);
        WriteLe32(p + 12, 8u);
        WriteLe32(p + 16, schema);
        return true;
    }

    bool MakeTinyTex2D(const OSString &path, const uint32_t width = 4u,
                       const uint32_t height = 4u, const uint32_t mipmaps = 1u)
    {
        TextureFileHeader header{};
        mem_copy(header.id_str, reinterpret_cast<const uint8_t *>("Texture"), 7u);
        header.version = 0u;
        header.type = static_cast<uint8_t>(VK_IMAGE_VIEW_TYPE_2D);
        header.width = width;
        header.height = height;
        header.layers = 1u;
        header.mipmaps = mipmaps;
        header.pixel_format.channels = 4u;
        header.pixel_format.colors[0] = 'R';
        header.pixel_format.colors[1] = 'G';
        header.pixel_format.colors[2] = 'B';
        header.pixel_format.colors[3] = 'A';
        header.pixel_format.bits[0] = 8u;
        header.pixel_format.bits[1] = 8u;
        header.pixel_format.bits[2] = 8u;
        header.pixel_format.bits[3] = 8u;
        header.pixel_format.datatype = static_cast<uint8_t>(hgl::render::vulkan::VulkanBaseType::UNORM);
        uint64_t total_pixels = 0u;
        uint32_t mw = width, mh = height;
        for (uint32_t level = 0u; level < mipmaps; ++level)
        {
            total_pixels += static_cast<uint64_t>(mw) * mh;
            if (mw > 1u) mw >>= 1;
            if (mh > 1u) mh >>= 1;
        }
        ValueArray<uint8_t> pixels;
        pixels.Resize(static_cast<int>(total_pixels * 4u));
        uint8_t *dst = pixels.GetData();
        for (uint64_t i = 0u; i < total_pixels; ++i)
        {
            dst[i * 4u + 0u] = static_cast<uint8_t>(i * 7u + 1u);
            dst[i * 4u + 1u] = static_cast<uint8_t>(i * 3u + 2u);
            dst[i * 4u + 2u] = static_cast<uint8_t>(i * 5u + 3u);
            dst[i * 4u + 3u] = 255u;
        }
        io::OpenFileOutputStream os(path, io::FileOpenMode::CreateTrunc);
        if (!os)
            return false;
        return os->Write(&header, sizeof(header)) == sizeof(header)
            && os->Write(pixels.GetData(), pixels.GetCount()) == pixels.GetCount();
    }

#if defined(_WIN32)
    OSString QuoteArg(const OSString &arg)
    {
        OSString out;
        out += OSString(OS_TEXT("\""));
        for (int i = 0; i < arg.Length(); ++i)
        {
            const os_char ch = arg.c_str()[i];
            if (ch == OS_TEXT('"'))
                out += OSString(OS_TEXT("\\\""));
            else
            {
                const os_char piece[2] = { ch, 0 };
                out += OSString(piece);
            }
        }
        out += OSString(OS_TEXT("\""));
        return out;
    }

    bool RunAssetBakeTool(const char *args, int &exit_code)
    {
        exit_code = -1;
        OSString program_dir;
        if (!filesystem::GetCurrentProgramPath(program_dir))
            return false;
        const OSString exe = filesystem::JoinPathWithFilename(
            program_dir, OS_TEXT("AssetBakeTool.exe"));
        if (!filesystem::FileExist(exe))
        {
            GLogError("[ImpostorAssetTest] AssetBakeTool.exe not found: %ls", exe.c_str());
            return false;
        }
        OSString command = QuoteArg(exe);
        command += OSString(OS_TEXT(" "));
        command += ToOSString(args);
        ValueArray<os_char> command_line;
        command_line.Resize(command.Length() + 1);
        mem_copy(command_line.GetData(), command.c_str(), static_cast<size_t>(command.Length()));
        command_line[command.Length()] = 0;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        const HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = nul;
        si.hStdError = nul;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        PROCESS_INFORMATION pi{};
        const BOOL created = CreateProcessW(exe.c_str(), command_line.GetData(),
                                            nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                            nullptr, &si, &pi);
        if (nul != INVALID_HANDLE_VALUE)
            CloseHandle(nul);
        if (!created)
        {
            GLogError("[ImpostorAssetTest] CreateProcessW failed: %lu",
                      static_cast<unsigned long>(GetLastError()));
            return false;
        }
        CloseHandle(pi.hThread);
        const DWORD wait = WaitForSingleObject(pi.hProcess, 60000u);
        if (wait == WAIT_TIMEOUT)
        {
            TerminateProcess(pi.hProcess, 124u);
            WaitForSingleObject(pi.hProcess, 2000u);
            GLogError("[ImpostorAssetTest] AssetBakeTool timed out");
        }
        DWORD code = 1u;
        if (wait == WAIT_OBJECT_0)
            GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        exit_code = static_cast<int>(code);
        return wait == WAIT_OBJECT_0;
    }
#else
    bool RunAssetBakeTool(const char *, int &exit_code)
    {
        exit_code = 127;
        return false;
    }
#endif

    const char *kAuthorSource = R"toml(schema = 3
name = "Probe"
mode = "fixed_color"
depth = "none"
view_distribution = "horizontal_ring"
azimuth_count = 1
elevation_count = 4
base_elevation_deg = 0.0
min_elevation_deg = 0.0
max_elevation_deg = 0.0
width = 4
height = 4
alpha_cutoff = 0.5
unit = "meter"
anchor = [0.0, 0.0, 0.0]
light_direction = [0.2, 0.7, 0.68]
light_color = [1.0, 0.98, 0.94]
ambient_color = [0.22, 0.24, 0.28]
bounds_min = [-1.0, -1.0, -1.0]
bounds_max = [1.0, 1.0, 1.0]

[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"

[[channels]]
channel = "shaded_color"
array_uri = "texarray:pack(testimp):image/ChannelShaded"
)toml";

    const char *kArraySource = R"toml(name = "ChannelShaded"
schema = 2
width = 4
height = 4
mipmaps = 1
format = "RGBA8UN"
mip_policy = "source"

[[layers]]
name = "view_0000"
uri = "pack(testimp):image/baseColor.Tex2D"
)toml";

    bool PreparePackage()
    {
        RemoveTree(RootPath());
        RemoveTree(ToOSString(kMountFile));
        if (!filesystem::MakePath(RootPath()))
            return false;
        if (!filesystem::MakePath(RootPath("image")))
            return false;
        if (!MakeTinyTex2D(RootPath("image/baseColor.Tex2D")))
            return false;
        if (!WriteText(RootPath("Dummy.model.toml"), "schema = 1\nname = \"Dummy\"\n"))
            return false;
        if (!WriteText(RootPath("image/ChannelShaded.texarray.toml"), kArraySource))
            return false;
        if (!WriteText(RootPath("Probe.impostor.toml"), kAuthorSource))
            return false;
        const char *mount_text =
            "[[mount]]\nname = \"testimp\"\nroot = \"build/test_impostor_asset\"\n";
        return WriteText(ToOSString(kMountFile), mount_text);
    }

    bool TestParseNegatives()
    {
        bool ok = true;
        ImpostorSourceData source;
        AnsiString error;
        const char *wrong_schema = R"toml(schema = 4
name = "Bad"
mode = "fixed_color"
view_distribution = "horizontal_ring"
azimuth_count = 1
width = 4
height = 4
[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"
[[channels]]
channel = "shaded_color"
array_uri = "texarray:pack(testimp):image/ChannelShaded"
)toml";
        ok = Check(!ParseImpostorAssetSourceText(wrong_schema,
                    static_cast<int>(strlen(wrong_schema)), source, &error)
                && !error.IsEmpty(), "wrong schema rejected") && ok;

        const char *missing_schema = R"toml(name = "NoVersion"
mode = "fixed_color"
)toml";
        error.Clear();
        ok = Check(!ParseImpostorAssetSourceText(missing_schema,
                    static_cast<int>(strlen(missing_schema)), source, &error)
                && error.Contains("missing schema") && error.Contains("migration"),
                   "missing TOML schema rejected with migration guidance") && ok;

        for (const int legacy_schema : { 1, 2 })
        {
            char legacy_text[256];
            snprintf(legacy_text, sizeof(legacy_text),
                     "schema = %d\nname = \"Legacy\"\nunit = \"legacy\"\n", legacy_schema);
            error.Clear();
            ok = Check(!ParseImpostorAssetSourceText(legacy_text,
                        static_cast<int>(strlen(legacy_text)), source, &error)
                    && error.Contains("migration"),
                       "legacy TOML schema requires explicit author migration") && ok;
        }

        const char *schema3_atlas = R"toml(schema = 3
name = "AtlasOak"
mode = "fixed_color"
view_distribution = "horizontal_ring"
azimuth_count = 4
elevation_count = 1
base_elevation_deg = 0.0
width = 32
height = 32
alpha_cutoff = 0.5
unit = "meter"
anchor = [0.0, 0.0, -0.5]
bounds_min = [-1.0, -1.0, -0.5]
bounds_max = [1.0, 1.0, 3.5]

[[dependencies]]
kind = "model"
uri = "res/oak.model"

[[channels]]
channel = "shaded_color"
storage = "atlas_2d"
array_uri = "tex2d:res/oak_atlas"
atlas_columns = 2
atlas_rows = 2
)toml";
        {
            ImpostorSourceData parsed_atlas;
            AnsiString parse_error;
            const bool parsed = ParseImpostorAssetSourceText(schema3_atlas, static_cast<int>(strlen(schema3_atlas)),
                                                            parsed_atlas, &parse_error);
            ok = Check(parsed && parsed_atlas.schema == 3u
                    && parsed_atlas.unit == "meter" && parsed_atlas.anchor.z == -0.5f
                    && parsed_atlas.channels.GetCount() == 1
                    && parsed_atlas.channels[0]->storage == ImpostorStorageKind::Atlas2D
                    && parsed_atlas.channels[0]->atlas_columns == 2u
                    && parsed_atlas.channels[0]->atlas_rows == 2u,
                       "schema 3 hand-authored atlas, bounds, unit and anchor parsed") && ok;
            if (!parsed)
                GLogInfo("atlas parse error: %s", parse_error.c_str());
            if (parsed)
            {
                AnsiString strict_hash, approx_hash, hash_error;
                const bool strict_hash_ok = ComputeImpostorAssetContentHash(
                    parsed_atlas, "XXH3-128", strict_hash, &hash_error);
                parsed_atlas.material_policy = ImpostorMaterialPolicy::ExplicitApproximate;
                const AnsiString toml = serialize::SaveToTomlText(parsed_atlas);
                ImpostorSourceData reparsed;
                AnsiString round_error;
                const bool round_ok = !toml.IsEmpty()
                    && toml.Contains("material_policy = \"explicit_approximate\"")
                    && ParseImpostorAssetSourceText(toml.c_str(), toml.Length(), reparsed, &round_error)
                    && reparsed.material_policy == ImpostorMaterialPolicy::ExplicitApproximate;
                const bool hash_ok = strict_hash_ok
                    && ComputeImpostorAssetContentHash(
                        parsed_atlas, "XXH3-128", approx_hash, &hash_error)
                    && !strict_hash.IsEmpty() && strict_hash != approx_hash;
                ok = Check(round_ok, "explicit_approximate policy round-trips through schema 3 TOML") && ok;
                ok = Check(hash_ok, "material policy participates in asset content fingerprint") && ok;
            }
        }

        const char *unknown_key = R"toml(schema = 3
name = "Bad"
mode = "fixed_color"
view_distribution = "horizontal_ring"
azimuth_count = 1
width = 4
height = 4
bogus_key = 1
[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"
[[channels]]
channel = "shaded_color"
array_uri = "texarray:pack(testimp):image/ChannelShaded"
)toml";
        ok = Check(!ParseImpostorAssetSourceText(unknown_key,
                    static_cast<int>(strlen(unknown_key)), source, &error)
                && error.Contains("unknown root key"), "unknown root key rejected") && ok;

        const char *bad_channel = R"toml(schema = 3
name = "Bad"
mode = "fixed_color"
view_distribution = "horizontal_ring"
azimuth_count = 1
width = 4
height = 4
[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"
[[channels]]
channel = "not_a_channel"
array_uri = "texarray:pack(testimp):image/ChannelShaded"
)toml";
        ok = Check(!ParseImpostorAssetSourceText(bad_channel,
                    static_cast<int>(strlen(bad_channel)), source, &error),
                "unsupported channel rejected") && ok;

        const char *missing_pbr = R"toml(schema = 3
name = "Bad"
mode = "pbr_surface"
view_distribution = "horizontal_ring"
azimuth_count = 1
width = 4
height = 4
[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"
[[channels]]
channel = "shaded_color"
array_uri = "texarray:pack(testimp):image/ChannelShaded"
)toml";
        ok = Check(!ParseImpostorAssetSourceText(missing_pbr,
                    static_cast<int>(strlen(missing_pbr)), source, &error)
                && error.Contains("channel count"), "missing required PBR channels rejected") && ok;

        ImpostorChannel required[kImpostorChannelCount] = {};
        ok = Check(GetRequiredImpostorChannels(ImpostorMaterialMode::FixedColor,
                    ImpostorDepthEncoding::None, required) == 1
                && required[0] == ImpostorChannel::ShadedColor,
                "FixedColor required channel set") && ok;
        ok = Check(GetRequiredImpostorChannels(ImpostorMaterialMode::PBRSurface,
                    ImpostorDepthEncoding::Unorm8, required) == 6
                && required[5] == ImpostorChannel::Depth,
                "PBR+depth required channel set") && ok;
        return ok;
    }

    bool TestBakeNegativesAndMetadata()
    {
        bool ok = true;
        ImpostorSourceData source;
        AnsiString error;
        ok = Check(ParseImpostorAssetSourceFile(RootPath("Probe.impostor.toml"), source, &error),
                   "parse synced author source") && ok;
        if (!ok)
            return false;

        const AnsiString original_hash = source.content_hash;
        ok = Check(!original_hash.IsEmpty() && ValidateImpostorSourceData(source, true, &error),
                   "synced source validates") && ok;

        ImpostorBakedData baked;
        ok = Check(BuildImpostorBakedData(source, baked, &error), "build baked data") && ok;
        ValueArray<uint8_t> encoded;
        ok = Check(EncodeImpostorBakedData(baked, encoded, &error), "encode baked data") && ok;
        ok = Check(encoded.GetCount() > 0
                && !ContainsBytes(encoded, "Probe.impostor.toml")
                && !ContainsBytes(encoded, "pack(testimp)")
                && !ContainsBytes(encoded, "image/ChannelShaded")
                && !ContainsBytes(encoded, "Dummy.model")
                && !ContainsBytes(encoded, "view_0000")
                && !ContainsBytes(encoded, "texarray:"),
                "release binary carries no author path/URI/layer name") && ok;

        ImpostorBakedData decoded;
        ok = Check(DecodeImpostorBakedData(encoded.GetData(), encoded.GetCount(), decoded, &error),
                   "decode baked data") && ok;
        ok = Check(decoded.id == source.id && decoded.name == "Probe"
                && decoded.mode == ImpostorMaterialMode::FixedColor
                && decoded.depth == ImpostorDepthEncoding::None
                && decoded.width == 4u && decoded.height == 4u
                && decoded.views.GetCount() == 1 && decoded.channels.GetCount() == 1
                && decoded.channels[0] && decoded.channels[0]->channel == ImpostorChannel::ShadedColor
                && decoded.channels[0]->format == "RGBA8UN"
                && decoded.channels[0]->layer_count == 1u
                && decoded.channels[0]->layers.GetCount() == 1
                && decoded.channels[0]->semantic == "fixed_light_rgba8",
                "baked metadata roundtrip") && ok;

        ok = Check(encoded.GetCount() >= 8
                && memcmp(encoded.GetData() + 4, kImpostorAssetFileIdentifier, 4) == 0,
                "baked binary has IMPF file identifier") && ok;
        ok = Check(!DecodeImpostorBakedData(encoded.GetData(), encoded.GetCount() / 2,
                    decoded, &error), "truncated baked binary rejected") && ok;

        {
            ImpostorBakedData probe;
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(encoded.GetData(), 4u, probe, &error)
                    && error.Contains("invalid"), "short FB header rejected") && ok;

            for (uint32_t old_schema : { 1u, 2u })
            {
                ValueArray<uint8_t> legacy;
                ok = Check(MakeLegacyBakedFixture(old_schema, legacy), "legacy fixture build") && ok;
                error.Clear();
                ok = Check(!DecodeImpostorBakedData(legacy.GetData(), legacy.GetCount(), probe, &error)
                        && error.Contains("rebake"), "legacy FB without IMPF rejected for rebake") && ok;
            }

            ValueArray<uint8_t> tampered;
            CopyBytes(encoded, tampered);
            tampered[4] = 'X';
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(tampered.GetData(), tampered.GetCount(), probe, &error)
                    && error.Contains("schema"), "wrong FB file identifier rejected") && ok;

            CopyBytes(encoded, tampered);
            uint8_t *root = RootTable(tampered);
            const uint16_t schema_off = ReadLe16(RootVTable(tampered) + 4);
            WriteLe32(root + schema_off, 4u);
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(tampered.GetData(), tampered.GetCount(), probe, &error)
                    && error.Contains("schema"), "unknown FB schema rejected") && ok;

            CopyBytes(encoded, tampered);
            root = RootTable(tampered);
            WriteLe16(RootVTable(tampered) + 4, 0u);
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(tampered.GetData(), tampered.GetCount(), probe, &error)
                    && error.Contains("schema"), "missing FB schema slot rejected") && ok;

            CopyBytes(encoded, tampered);
            WriteLe32(tampered.GetData(), 0xFFFFFFF0u);
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(tampered.GetData(), tampered.GetCount(), probe, &error)
                    && error.Contains("invalid"), "invalid FB root offset rejected") && ok;

            CopyBytes(encoded, tampered);
            root = RootTable(tampered);
            WriteLe32(root, 0x7FFFFFFFu);
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(tampered.GetData(), tampered.GetCount(), probe, &error)
                    && error.Contains("invalid"), "invalid FB vtable offset rejected") && ok;

            uint8_t junk[12] = { 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F,
                                 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F };
            error.Clear();
            ok = Check(!DecodeImpostorBakedData(junk, sizeof(junk), probe, &error),
                       "malformed FB rejected") && ok;
        }

        // Tampered source metadata.
        ImpostorSourceData bad;
        ok = Check(ParseImpostorAssetSourceFile(RootPath("Probe.impostor.toml"), bad, &error),
                   "parse source for negative case") && ok;
        if (ok)
        {
            bad.channels[0]->format = "BC7UN";
            ok = Check(!ValidateImpostorSourceData(bad, true, &error),
                       "unsupported channel format rejected") && ok;
        }
        ok = Check(ParseImpostorAssetSourceFile(RootPath("Probe.impostor.toml"), bad, &error)
                && ValidateImpostorSourceData(bad, true, &error), "reparse source for negative case") && ok;
        if (ok)
        {
            bad.channels[0]->array_guid = "not-a-guid";
            ok = Check(!ValidateImpostorSourceData(bad, true, &error),
                       "invalid array GUID rejected") && ok;
        }
        ok = Check(ParseImpostorAssetSourceFile(RootPath("Probe.impostor.toml"), bad, &error)
                && ValidateImpostorSourceData(bad, true, &error), "reparse source for layer case") && ok;
        if (ok)
        {
            bad.channels[0]->layers.Clear();
            ok = Check(!ValidateImpostorSourceData(bad, true, &error),
                       "missing channel layers rejected") && ok;
        }
        ok = Check(ParseImpostorAssetSourceFile(RootPath("Probe.impostor.toml"), bad, &error)
                && ValidateImpostorSourceData(bad, true, &error), "reparse source for stale hash") && ok;
        if (ok)
        {
            bad.channels[0]->layers[0]->content_hash = "deadbeef";
            AnsiString changed_hash;
            ok = Check(ComputeImpostorAssetContentHash(bad, "XXH3-128", changed_hash, &error)
                    && changed_hash != original_hash,
                       "layer content hash invalidates source fingerprint") && ok;
        }

        // Baked-data validation negatives.
        ImpostorBakedData bad_baked;
        ok = Check(DecodeImpostorBakedData(encoded.GetData(), encoded.GetCount(),
                    bad_baked, &error), "decode baked for negative cases") && ok;
        if (ok)
        {
            bad_baked.channels[0]->format = "BC7UN";
            ok = Check(!ValidateImpostorBakedData(bad_baked, &error),
                       "baked unsupported format rejected") && ok;
        }
        ok = Check(DecodeImpostorBakedData(encoded.GetData(), encoded.GetCount(),
                    bad_baked, &error), "decode baked for GUID case") && ok;
        if (ok)
        {
            bad_baked.channels[0]->layers[0]->guid = "missing-guid";
            ok = Check(!ValidateImpostorBakedData(bad_baked, &error),
                       "baked invalid layer GUID rejected") && ok;
        }
        ok = Check(DecodeImpostorBakedData(encoded.GetData(), encoded.GetCount(),
                    bad_baked, &error), "decode baked for schema case") && ok;
        if (ok)
        {
            bad_baked.schema = 2u;
            ok = Check(!ValidateImpostorBakedData(bad_baked, &error),
                       "baked wrong schema rejected") && ok;
        }
        ok = Check(DecodeImpostorBakedData(encoded.GetData(), encoded.GetCount(),
                    bad_baked, &error), "decode baked for channel case") && ok;
        if (ok)
        {
            bad_baked.channels.Clear();
            ok = Check(!ValidateImpostorBakedData(bad_baked, &error),
                       "baked missing channel rejected") && ok;
        }
        return ok;
    }

    bool TestToolChain()
    {
        bool ok = PreparePackage();
        if (!ok)
            return false;

        int exit_code = 0;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-texarray", exit_code)
                && exit_code == 0, "sync texture array") && ok;

        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code != 0, "unsynced impostor check fails") && ok;

        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code == 0, "sync impostor source") && ok;
        const AnsiString synced = ReadTextAnsi(RootPath("Probe.impostor.toml"));
        ok = Check(synced.Contains("id = \"") && synced.Contains("array_guid = \"")
                && synced.Contains("content_hash = \"") && synced.Contains("[[views]]")
                && synced.Contains("[[channels.layers]]")
                && synced.Contains("content_hash = "),
                "synced author TOML carries tool fields, views and layers") && ok;

        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code == 0, "synced impostor check passes") && ok;

        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --force", exit_code)
                && exit_code == 0, "bake impostor") && ok;
        const OSString baked_path = RootPath("Probe.imp.fb");
        ok = Check(filesystem::FileExist(baked_path), "baked .imp.fb exists") && ok;

        ImpostorBakedData baked;
        AnsiString error;
        ValueArray<uint8_t> built_bytes;
        ok = Check(ReadBytes(baked_path, built_bytes), "read baked binary") && ok;
        ok = Check(DecodeImpostorBakedData(built_bytes.GetData(), built_bytes.GetCount(),
                    baked, &error), "decode baked .imp.fb") && ok;
        if (ok)
            ok = Check(baked.name == "Probe" && baked.views.GetCount() == 1
                    && baked.channels.GetCount() == 1
                    && baked.channels[0]->channel == ImpostorChannel::ShadedColor
                    && baked.channels[0]->format == "RGBA8UN"
                    && baked.channels[0]->layer_count == 1u,
                       "baked .imp.fb contract fields") && ok;

        // Load through the real mounted asset index (not a direct file read).
        AssetSourceMountConfig mount_cfg;
        mount_cfg.name = "testimp";
        mount_cfg.root = RootPath();
        mount_cfg.build_index = true;
        mount_cfg.load_manifest = true;
        ok = Check(MountAssetSource(mount_cfg, &error), "mount test asset source") && ok;
        if (ok)
        {
            ImpostorBakedData loaded;
            ok = Check(LoadImpostorAsset("imp:pack(testimp):Probe", loaded, &error),
                       "load baked impostor via asset index") && ok;
            if (ok)
                ok = Check(loaded.id == baked.id && loaded.name == baked.name
                        && loaded.channels.GetCount() == baked.channels.GetCount(),
                           "loaded impostor identity/metadata") && ok;
            UnmountAssetSource("testimp");
        }

        // Source dependency change invalidates tool fields and blocks bake until resynced.
        ok = Check(WriteText(RootPath("Dummy.model.toml"), "schema = 1\nname = \"DummyV2\"\n"),
                   "modify model dependency") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code != 0, "dependency change fails check") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --force", exit_code)
                && exit_code != 0, "dependency change blocks bake as stale") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code == 0, "resync after dependency change") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --force", exit_code)
                && exit_code == 0, "bake after dependency resync") && ok;

        // Layer content hash change invalidates array/impostor fingerprints.
        {
            ValueArray<uint8_t> tex;
            ok = Check(ReadBytes(RootPath("image/baseColor.Tex2D"), tex)
                    && tex.GetCount() > 40, "read tiny texture") && ok;
            if (ok)
            {
                tex[40] = static_cast<uint8_t>(tex[40] ^ 0x5Au);
                ok = Check(WriteBytes(RootPath("image/baseColor.Tex2D"),
                            tex.GetData(), tex.GetCount()), "modify layer content") && ok;
            }
        }
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code != 0, "stale texture array layer hash fails impostor sync") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-texarray", exit_code)
                && exit_code == 0, "resync texture array layer hash") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code == 0, "resync impostor after layer change") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --force", exit_code)
                && exit_code == 0, "bake after layer resync") && ok;

        // Stamp-based incremental bake: fresh skip, schema/processor invalidation, failure/dry-run no commit.
        {
            const OSString manifest_path = RootPath(".asset_manifest.toml");
            AnsiString manifest = ReadTextAnsi(manifest_path);
            ok = Check(ManifestBakedBlockHas(manifest, "schema_fingerprint")
                    && ManifestBakedBlockHas(manifest, "processor_version = \"assetbake-v3\"")
                    && ManifestBakedBlockHas(manifest, "bake_step = \"bake_impostor\""),
                       "successful bake records schema/processor/step stamps") && ok;

            const char *sentinel = "skip-sentinel";
            const int sentinel_size = static_cast<int>(strlen(sentinel));
            ok = Check(WriteBytes(baked_path, sentinel, sentinel_size),
                       "write output sentinel for fresh skip") && ok;
            ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor", exit_code)
                    && exit_code == 0, "fresh stamp bake succeeds") && ok;
            ValueArray<uint8_t> after;
            ok = Check(ReadBytes(baked_path, after) && after.GetCount() == sentinel_size
                    && memcmp(after.GetData(), sentinel, static_cast<size_t>(sentinel_size)) == 0,
                       "fresh stamps skip rebuilding output") && ok;

            manifest = ReadTextAnsi(manifest_path);
            AnsiString tampered = TamperManifestStamp(manifest, "schema_fingerprint", "old-stamp");
            ok = Check(!tampered.IsEmpty() && WriteText(manifest_path, tampered.c_str()),
                       "tamper schema fingerprint stamp") && ok;
            ok = Check(WriteBytes(baked_path, sentinel, sentinel_size),
                       "write output sentinel for stale schema") && ok;
            ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor", exit_code)
                    && exit_code == 0, "stale schema fingerprint triggers bake") && ok;
            ImpostorBakedData probe;
            AnsiString probe_error;
            ok = Check(ReadBytes(baked_path, after)
                    && DecodeImpostorBakedData(after.GetData(), after.GetCount(), probe, &probe_error),
                       "stale schema fingerprint rebuilds valid FB") && ok;

            manifest = ReadTextAnsi(manifest_path);
            tampered = TamperManifestStamp(manifest, "processor_version", "assetbake-v2");
            ok = Check(!tampered.IsEmpty() && WriteText(manifest_path, tampered.c_str()),
                       "tamper processor stamp") && ok;
            ok = Check(WriteBytes(baked_path, sentinel, sentinel_size),
                       "write output sentinel for stale processor") && ok;
            ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor", exit_code)
                    && exit_code == 0, "stale processor version triggers bake") && ok;
            ok = Check(ReadBytes(baked_path, after)
                    && DecodeImpostorBakedData(after.GetData(), after.GetCount(), probe, &probe_error),
                       "stale processor version rebuilds valid FB") && ok;

            const AnsiString author_before_failure = ReadTextAnsi(RootPath("Probe.impostor.toml"));
            manifest = ReadTextAnsi(manifest_path);
            tampered = TamperManifestStamp(manifest, "schema_fingerprint", "old-failure-stamp");
            ok = Check(!tampered.IsEmpty() && WriteText(manifest_path, tampered.c_str()),
                       "tamper stamp before failed bake") && ok;
            ok = Check(WriteBytes(baked_path, sentinel, sentinel_size)
                    && WriteText(RootPath("Probe.impostor.toml"), "schema = 3\nunknown_key = 1\n"),
                       "prepare failing author source") && ok;
            ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor", exit_code)
                    && exit_code != 0, "invalid author source fails bake") && ok;
            ok = Check(ManifestBakedBlockHas(ReadTextAnsi(manifest_path), "old-failure-stamp"),
                       "failed bake preserves stale stamp") && ok;
            ok = Check(ReadBytes(baked_path, after) && after.GetCount() == sentinel_size
                    && memcmp(after.GetData(), sentinel, static_cast<size_t>(sentinel_size)) == 0,
                       "failed bake does not replace output") && ok;
            ok = Check(WriteText(RootPath("Probe.impostor.toml"), author_before_failure.c_str()),
                       "restore author after failed bake") && ok;

            ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --dry-run", exit_code)
                    && exit_code == 0, "dry-run stale bake succeeds") && ok;
            ok = Check(ManifestBakedBlockHas(ReadTextAnsi(manifest_path), "old-failure-stamp")
                    && ReadBytes(baked_path, after) && after.GetCount() == sentinel_size,
                       "dry-run preserves stamp and output") && ok;
            ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor", exit_code)
                    && exit_code == 0, "retry stale bake after dry-run") && ok;
            ok = Check(ReadBytes(baked_path, after)
                    && DecodeImpostorBakedData(after.GetData(), after.GetCount(), probe, &probe_error),
                       "retry after dry-run rebuilds valid FB") && ok;
        }

        // Legacy/missing author versions fail before writing TOML or committing stamps.
        const AnsiString current_author = ReadTextAnsi(RootPath("Probe.impostor.toml"));
        const char *legacy_author = "schema = 2\nname = \"LegacyProbe\"\nunit = \"legacy\"\n";
        ok = Check(WriteText(RootPath("Probe.impostor.toml"), legacy_author),
                   "write legacy TOML fixture") && ok;
        const char *legacy_checks[] = {
            "--sync-impostor", "--check-impostor", "--only-impostor --force"
        };
        for (const char *check_args : legacy_checks)
        {
            char command[160];
            snprintf(command, sizeof(command),
                     "--mount build/test_impostor_asset_mount.toml %s", check_args);
            ok = Check(RunAssetBakeTool(command, exit_code) && exit_code != 0,
                       "legacy TOML rejected by sync/check/bake") && ok;
            ok = Check(ReadTextAnsi(RootPath("Probe.impostor.toml")) == AnsiString(legacy_author),
                       "rejected legacy TOML is not rewritten") && ok;
        }
        ok = Check(WriteText(RootPath("Probe.impostor.toml"), current_author.c_str())
                && ReadTextAnsi(RootPath("Probe.impostor.toml")) == current_author,
                   "restore migrated TOML fixture") && ok;
        return ok;
    }

    const char *kAtlasAuthor = R"toml(schema = 3
name = "AtlasProbe"
mode = "fixed_color"
depth = "none"
view_distribution = "horizontal_ring"
azimuth_count = 4
elevation_count = 1
base_elevation_deg = 0.0
min_elevation_deg = 0.0
max_elevation_deg = 0.0
width = 4
height = 4
alpha_cutoff = 0.5
unit = "meter"
anchor = [0.0, 0.0, 0.0]
light_direction = [0.2, 0.7, 0.68]
light_color = [1.0, 0.98, 0.94]
ambient_color = [0.22, 0.24, 0.28]
bounds_min = [-1.0, -1.0, -1.0]
bounds_max = [1.0, 1.0, 1.0]

[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"

[[channels]]
channel = "shaded_color"
storage = "atlas_2d"
array_uri = "tex2d:pack(testimp):image/atlas"
atlas_columns = 2
atlas_rows = 2
)toml";

    const char *kAtlasBadGridAuthor = R"toml(schema = 3
name = "AtlasProbe"
mode = "fixed_color"
depth = "none"
view_distribution = "horizontal_ring"
azimuth_count = 4
elevation_count = 1
base_elevation_deg = 0.0
min_elevation_deg = 0.0
max_elevation_deg = 0.0
width = 4
height = 4
alpha_cutoff = 0.5
unit = "meter"
anchor = [0.0, 0.0, 0.0]
light_direction = [0.2, 0.7, 0.68]
light_color = [1.0, 0.98, 0.94]
ambient_color = [0.22, 0.24, 0.28]
bounds_min = [-1.0, -1.0, -1.0]
bounds_max = [1.0, 1.0, 1.0]

[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"

[[channels]]
channel = "shaded_color"
storage = "atlas_2d"
array_uri = "tex2d:pack(testimp):image/atlas"
atlas_columns = 1
atlas_rows = 4
)toml";

    const char *kAtlasMultiMipAuthor = R"toml(schema = 3
name = "AtlasProbe"
mode = "fixed_color"
depth = "none"
view_distribution = "horizontal_ring"
azimuth_count = 4
elevation_count = 1
base_elevation_deg = 0.0
min_elevation_deg = 0.0
max_elevation_deg = 0.0
width = 4
height = 4
alpha_cutoff = 0.5
unit = "meter"
anchor = [0.0, 0.0, 0.0]
light_direction = [0.2, 0.7, 0.68]
light_color = [1.0, 0.98, 0.94]
ambient_color = [0.22, 0.24, 0.28]
bounds_min = [-1.0, -1.0, -1.0]
bounds_max = [1.0, 1.0, 1.0]

[[dependencies]]
kind = "model"
uri = "model:pack(testimp):Dummy"

[[channels]]
channel = "shaded_color"
storage = "atlas_2d"
array_uri = "tex2d:pack(testimp):image/atlas_mips"
atlas_columns = 2
atlas_rows = 2
)toml";

    bool TestAtlasToolChain()
    {
        bool ok = true;
        const OSString author_path = RootPath("AtlasProbe.impostor.toml");
        const OSString baked_path = RootPath("AtlasProbe.imp.fb");
        const OSString atlas_path = RootPath("image/atlas.Tex2D");
        int exit_code = 0;

        ok = Check(MakeTinyTex2D(atlas_path, 8u, 8u, 1u)
                && WriteText(author_path, kAtlasAuthor), "prepare hand-authored atlas fixture") && ok;

        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code == 0, "sync hand-authored atlas source") && ok;
        const AnsiString synced = ReadTextAnsi(author_path);
        ImpostorSourceData synced_source;
        AnsiString error;
        ok = Check(!synced.IsEmpty() && synced.Contains("atlas_2d")
                && synced.Contains("atlas_columns = 2") && synced.Contains("atlas_rows = 2")
                && ParseImpostorAssetSourceFile(author_path, synced_source, &error)
                && ValidateImpostorSourceData(synced_source, true, &error)
                && synced_source.channels.GetCount() == 1,
                   "synced atlas TOML retains authored grid and validates") && ok;
        if (ok)
        {
            const ImpostorSourceChannel *ch = synced_source.channels[0];
            bool same_guid = ch->storage == ImpostorStorageKind::Atlas2D
                          && ch->atlas_columns == 2u && ch->atlas_rows == 2u
                          && ch->layer_count == 4u && ch->layers.GetCount() == 4
                          && !ch->array_guid.IsEmpty() && ch->format == "RGBA8UN"
                          && ch->mipmaps == 1u && ch->mip_policy == "source"
                          && !ch->content_hash.IsEmpty();
            for (int l = 0; l < ch->layers.GetCount() && same_guid; ++l)
                same_guid = ch->layers[l] && ch->layers[l]->guid == ch->array_guid
                         && !ch->layers[l]->content_hash.IsEmpty();
            ok = Check(same_guid, "synced atlas records shared atlas GUID and per-view layer refs") && ok;
        }
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code == 0, "fresh atlas source passes check") && ok;

        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --force", exit_code)
                && exit_code == 0 && filesystem::FileExist(baked_path), "bake atlas impostor") && ok;
        ValueArray<uint8_t> baked_bytes;
        ImpostorBakedData atlas_baked;
        ok = Check(ReadBytes(baked_path, baked_bytes)
                && DecodeImpostorBakedData(baked_bytes.GetData(), baked_bytes.GetCount(),
                                           atlas_baked, &error)
                && atlas_baked.name == "AtlasProbe" && atlas_baked.views.GetCount() == 4
                && atlas_baked.channels.GetCount() == 1,
                   "decode baked atlas impostor") && ok;
        if (ok)
        {
            const ImpostorBakedChannel *ch = atlas_baked.channels[0];
            bool valid = ch->storage == ImpostorStorageKind::Atlas2D
                      && ch->atlas_columns == 2u && ch->atlas_rows == 2u
                      && ch->layer_count == 4u && ch->layers.GetCount() == 4
                      && ch->format == "RGBA8UN" && ch->mipmaps == 1u && ch->mip_policy == "source";
            for (int l = 0; l < ch->layers.GetCount() && valid; ++l)
                valid = ch->layers[l] && ch->layers[l]->guid == ch->array_guid;
            ok = Check(valid, "baked atlas keeps single-mip grid and shared texture reference") && ok;

            ImpostorBakedData bad_atlas;
            ok = Check(DecodeImpostorBakedData(baked_bytes.GetData(), baked_bytes.GetCount(),
                        bad_atlas, &error), "decode atlas for negative mip case") && ok;
            if (ok)
            {
                bad_atlas.channels[0]->mipmaps = 2u;
                ok = Check(!ValidateImpostorBakedData(bad_atlas, &error),
                           "baked multi-mip atlas rejected") && ok;
            }
            ok = Check(DecodeImpostorBakedData(baked_bytes.GetData(), baked_bytes.GetCount(),
                        bad_atlas, &error), "decode atlas for negative ref case") && ok;
            if (ok)
            {
                bad_atlas.channels[0]->layers[1]->guid = "00000000000000000000beef00000000";
                ok = Check(!ValidateImpostorBakedData(bad_atlas, &error),
                           "baked atlas layer referencing another texture rejected") && ok;
            }
        }

        // Atlas bytes change: check/bake reject stale source, sync refreshes hashes, bake succeeds.
        ValueArray<uint8_t> atlas_bytes;
        ok = Check(ReadBytes(atlas_path, atlas_bytes) && atlas_bytes.GetCount() > 40,
                   "read atlas fixture") && ok;
        if (ok)
        {
            atlas_bytes[40] = static_cast<uint8_t>(atlas_bytes[40] ^ 0x3Cu);
            ok = Check(WriteBytes(atlas_path, atlas_bytes.GetData(), atlas_bytes.GetCount()),
                       "modify atlas pixel bytes") && ok;
        }
        ValueArray<uint8_t> baked_before;
        ok = Check(ReadBytes(baked_path, baked_before), "save atlas baked baseline") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code != 0, "changed atlas pixels fail check before sync") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor", exit_code)
                && exit_code != 0, "changed atlas pixels block non-forced bake as stale") && ok;
        ValueArray<uint8_t> baked_after_stale;
        ok = Check(ReadBytes(baked_path, baked_after_stale)
                && baked_after_stale.GetCount() == baked_before.GetCount()
                && memcmp(baked_after_stale.GetData(), baked_before.GetData(),
                          static_cast<size_t>(baked_before.GetCount())) == 0,
                   "stale atlas bake leaves existing output untouched") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code == 0, "sync atlas after pixel change") && ok;
        ImpostorSourceData changed_source;
        ok = Check(ParseImpostorAssetSourceFile(author_path, changed_source, &error)
                && changed_source.channels[0]->content_hash != synced_source.channels[0]->content_hash
                && changed_source.channels[0]->layers[0]->content_hash
                    != synced_source.channels[0]->layers[0]->content_hash,
                   "atlas pixel change refreshes channel and layer hashes") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code == 0, "re-synced atlas passes check") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --only-impostor --force", exit_code)
                && exit_code == 0, "rebake atlas after sync") && ok;

        // Invalid grid dimensions: sync fails and must not rewrite the authored TOML.
        const AnsiString valid_author = ReadTextAnsi(author_path);
        ok = Check(WriteText(author_path, kAtlasBadGridAuthor)
                && RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code != 0 && ReadTextAnsi(author_path) == AnsiString(kAtlasBadGridAuthor),
                   "mismatched atlas grid fails sync without rewriting TOML") && ok;

        // Multi-mip atlas violates the single-cell-base-mip contract.
        ok = Check(MakeTinyTex2D(RootPath("image/atlas_mips.Tex2D"), 8u, 8u, 2u)
                && WriteText(author_path, kAtlasMultiMipAuthor)
                && RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --sync-impostor", exit_code)
                && exit_code != 0 && ReadTextAnsi(author_path) == AnsiString(kAtlasMultiMipAuthor),
                   "multi-mip atlas fails sync without rewriting TOML") && ok;

        ok = Check(WriteText(author_path, valid_author.c_str())
                && RunAssetBakeTool("--mount build/test_impostor_asset_mount.toml --check-impostor", exit_code)
                && exit_code == 0, "restore valid synced atlas source") && ok;
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorAsset"));
    bool ok = true;
    ok = TestParseNegatives() && ok;
    ok = TestToolChain() && ok;
    ok = TestAtlasToolChain() && ok;
    ok = TestBakeNegativesAndMetadata() && ok;
    RemoveTree(RootPath());
    RemoveTree(ToOSString(kMountFile));
    if (ok)
        GLogInfo(u8"=== TestImpostorAsset passed ===");
    return ok && g_failed == 0 ? 0 : 1;
}
