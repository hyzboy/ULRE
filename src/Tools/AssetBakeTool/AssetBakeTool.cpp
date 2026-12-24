#include <hgl/asset/AssetID.h>
#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetManifest.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/asset/generated/MaterialDataBlockSerialize.gen.h>
#include <hgl/asset/generated/MaterialRecipeSerialize.gen.h>
#include <hgl/asset/generated/TextureArraySerialize.gen.h>
#include <hgl/scene/assets/TextureArraySpec.h>
#include <hgl/scene/vulkan/assets/TextureArrayLayout.h>
#include <hgl/scene/impostor/ImpostorAsset.h>
#include <hgl/scene/impostor/ImpostorAssetData.h>
#include <hgl/asset/generated/ImpostorAssetSerialize.gen.h>
#include <hgl/scene/assets/TextureURI.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/mtl/MaterialDataBlockFlat.h>
#include <hgl/mtl/MaterialDataBlockFile.h>
#include <hgl/mtl/MaterialRecipeFile.h>
#include <hgl/scene/assets/MaterialDataBlockSpec.h>
#include <hgl/scene/assets/PackSummaryFormat.h>
#include <hgl/scene/texture/TextureLoader.h>
#include <hgl/time/Time.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/scene/mesh/ModelPackWriter.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/serialize/Value.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>

#include <hgl/util/hash/FNV1a.h>
#include <hgl/util/hash/Hash.h>

#include <climits>
#include <cmath>
#include <cstring>

#include "ManifestOps.h"
#include "MountTable.h"

DEFINE_LOGGER_MODULE(AssetBake)
USE_MODULE_LOGGER(AssetBake)

namespace
{
    using namespace hgl;
    using namespace hgl::asset;
    using namespace hgl::asset::tools;
    using namespace hgl::mtl;
    using namespace hgl::scene;
    using namespace hgl::scene::impostor;
    using namespace hgl::scene::modelpack;
    using namespace hgl::scene::pack_summary;

    char LowerAscii(const char c)
    {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    }

    bool EqualNoCase(const char *left, const char *right, const int length)
    {
        for (int i = 0; i < length; ++i)
            if (LowerAscii(left[i]) != LowerAscii(right[i]))
                return false;
        return true;
    }

    struct Options
    {
        OSString mount_file = OS_TEXT("asset_mount.toml");
        bool force = false;
        bool verify_hash = false;
        bool dry_run = false;
        bool sync_texarray = false;
        bool check_texarray = false;
        bool only_texarray = false;
        bool sync_impostor = false;
        bool check_impostor = false;
        bool only_impostor = false;
    };

    struct MountWork
    {
        AnsiString name;
        OSString root;
        AnsiString hash_algorithm;
        AssetIndexTable index;
    };

    struct BakeSummary
    {
        int considered = 0;
        int baked = 0;
        int skipped = 0;
        int failed = 0;
    };

    // 手写 MDL4 烘焙契约版本：模型 TOML -> .model 的字段/规则变化时递增。
    constexpr const char *kModelBakeSchemaFingerprint = "model-mdl4-v1";
    // 烘焙实现整体版本：解析/写出逻辑变化时递增。
    constexpr const char *kAssetBakeProcessorVersion = "assetbake-v3";

    AnsiString CurrentSchemaFingerprint(const AssetType type)
    {
        switch (type)
        {
            case AssetType::Model:
                return AnsiString(kModelBakeSchemaFingerprint);
            case AssetType::MaterialRecipe:
                return AnsiString(hgl::asset::generated::kSchemaFingerprint_MaterialRecipeSpec);
            case AssetType::MaterialData:
                return AnsiString(hgl::asset::generated::kSchemaFingerprint_MaterialDataBlockSpec);
            case AssetType::TextureArray:
                return AnsiString(hgl::asset::generated::kSchemaFingerprint_TextureArraySourceData)
                     + AnsiString(":")
                     + AnsiString(hgl::asset::generated::kSchemaFingerprint_TextureArrayBakedData);
            case AssetType::Impostor:
                return AnsiString(hgl::asset::generated::kSchemaFingerprint_ImpostorSourceData)
                     + AnsiString(":")
                     + AnsiString(hgl::asset::generated::kSchemaFingerprint_ImpostorBakedData);
            default:
                return AnsiString();
        }
    }

    const char *CurrentBakeStep(const AssetType type)
    {
        switch (type)
        {
            case AssetType::Model: return "bake_model";
            case AssetType::MaterialRecipe: return "bake_recipe";
            case AssetType::MaterialData: return "bake_material_data";
            case AssetType::TextureArray: return "bake_texarray";
            case AssetType::Impostor: return "bake_impostor";
            default: return "";
        }
    }

    using MountWorkArray = ManagedArray<MountWork>;

    bool StartsWithNoCase(const AnsiString &text, const char *prefix)
    {
        const int length = AnsiString(prefix).Length();
        return text.Length() >= length && EqualNoCase(text.c_str(), prefix, length);
    }

    bool HasPathSeparator(const AnsiString &text)
    {
        for (int i = 0; i < text.Length(); ++i)
            if (text[i] == '/' || text[i] == '\\')
                return true;
        return false;
    }

    bool ContainsNoCase(const AnsiString &text, const char *needle)
    {
        const int needle_length = AnsiString(needle).Length();
        if (needle_length <= 0 || text.Length() < needle_length)
            return false;
        for (int i = 0; i <= text.Length() - needle_length; ++i)
            if (EqualNoCase(text.c_str() + i, needle, needle_length))
                return true;
        return false;
    }

    AnsiString ToAnsi(const U8String &text)
    {
        return AnsiString(reinterpret_cast<const char *>(text.c_str()), text.Length());
    }

    AnsiString ToAnsi(const OSString &text)
    {
        return ToAnsi(ToU8String(text));
    }

    OSString ToOS(const U8String &text)
    {
        return ToOSString(ToAnsi(text).c_str());
    }

    AnsiString FieldString(const serialize::Value *table, const char *field)
    {
        if (!table)
            return AnsiString();
        const serialize::Value *value = table->FindFieldExact(field);
        if (!value || !value->IsString())
            return AnsiString();
        return ToAnsi(value->GetString());
    }

    bool FieldInt(const serialize::Value *table, const char *field, int32_t &out)
    {
        if (!table)
            return false;
        const serialize::Value *value = table->FindFieldExact(field);
        int64_t number = 0;
        if (!value || !value->GetInt(number)
            || number < INT32_MIN || number > INT32_MAX)
            return false;
        out = static_cast<int32_t>(number);
        return true;
    }

    bool FieldFloat(const serialize::Value *table, const char *field, float &out)
    {
        if (!table)
            return false;
        const serialize::Value *value = table->FindFieldExact(field);
        double number = 0;
        if (!value || !value->GetDouble(number))
            return false;
        out = static_cast<float>(number);
        return true;
    }

    bool FieldArray(const serialize::Value *table, const char *field,
                    const serialize::Value *&out)
    {
        out = table ? table->FindFieldExact(field) : nullptr;
        return out && out->IsArray();
    }

    bool ReadFloatArray(const serialize::Value *table, const char *field,
                        float *out, const int expected_count)
    {
        const serialize::Value *array = nullptr;
        if (!out || !FieldArray(table, field, array)
            || array->GetElementCount() != expected_count)
            return false;
        for (int i = 0; i < expected_count; ++i)
        {
            double number = 0;
            const serialize::Value *item = array->GetElement(i);
            if (!item || !item->GetDouble(number))
                return false;
            out[i] = static_cast<float>(number);
        }
        return true;
    }

    bool ReadIntArray(const serialize::Value *array, ValueArray<int32_t> &out)
    {
        out.Clear();
        if (!array || !array->IsArray())
            return false;
        for (int i = 0; i < array->GetElementCount(); ++i)
        {
            int64_t number = 0;
            const serialize::Value *item = array->GetElement(i);
            if (!item || !item->GetInt(number)
                || number < INT32_MIN || number > INT32_MAX)
                return false;
            out.Add(static_cast<int32_t>(number));
        }
        return true;
    }

    // Jolt Quat::sEulerAngles rotates X then Y then Z (R = Rz * Ry * Rx).
    // Output quaternion is [w, x, y, z] to match PackedTRS.rotation.
    void EulerXYZToQuat(const float rx, const float ry, const float rz, float out[4])
    {
        const float hx = rx * 0.5f, hy = ry * 0.5f, hz = rz * 0.5f;
        const float cx = std::cos(hx), sx = std::sin(hx);
        const float cy = std::cos(hy), sy = std::sin(hy);
        const float cz = std::cos(hz), sz = std::sin(hz);
        // q = qz * qy * qx
        const float w = cz * cy * cx + sz * sy * sx;
        const float x = cz * cy * sx - sz * sy * cx;
        const float y = cz * sy * cx + sz * cy * sx;
        const float z = sz * cy * cx - cz * sy * sx;
        out[0] = w; out[1] = x; out[2] = y; out[3] = z;
    }

    bool ReadWholeFile(const OSString &path, ValueArray<uint8_t> &out, AnsiString &error);

    uint64 HashFileFNV1a(const OSString &path, bool &ok)
    {
        ValueArray<uint8_t> bytes;
        AnsiString err;
        ok = ReadWholeFile(path, bytes, err);
        if (!ok)
            return 0;
        uint64 h = hgl::hash::FNV1aInit<uint64>();
        if (bytes.GetCount() > 0)
            h = hgl::hash::FNV1aAppendBytes(h, bytes.GetData(), static_cast<size_t>(bytes.GetCount()));
        return h;
    }

    UnorderedMap<uint64, AnsiString> &CollisionHashOwners()
    {
        static UnorderedMap<uint64, AnsiString> owners;
        return owners;
    }

    bool ReadWholeFile(const OSString &path, ValueArray<uint8_t> &out,
                       AnsiString &error)
    {
        out.Clear();
        hgl::io::OpenFileInputStream input(path);
        if (!input)
        {
            error = AnsiString("cannot open file: ") + ToAnsi(path);
            return false;
        }
        const int64 size = input->GetSize();
        if (size <= 0 || size > INT_MAX)
        {
            error = AnsiString("invalid file size: ") + ToAnsi(path);
            return false;
        }
        out.Resize(static_cast<int>(size));
        if (input->Read(out.GetData(), size) != size)
        {
            out.Clear();
            error = AnsiString("failed to read file: ") + ToAnsi(path);
            return false;
        }
        return true;
    }

    bool ResolveHashAlgorithm(const AnsiString &name, util::hash::Algorithm &out,
                              AnsiString &error)
    {
        if (util::hash::TryParseAlgorithm(name.c_str(), out))
            return true;
        error = AnsiString("unsupported manifest hash algorithm: ") + name;
        return false;
    }

    bool WriteWholeFile(const OSString &path, const void *data, const uint32_t size,
                        AnsiString &error)
    {
        const OSString temp_path = path + OS_TEXT(".tmp");
        hgl::io::OpenFileOutputStream output(temp_path, hgl::io::FileOpenMode::CreateTrunc);
        if (!output)
        {
            error = AnsiString("cannot create file: ") + ToAnsi(temp_path);
            return false;
        }
        if (output->Write(data, size) != size)
        {
            error = AnsiString("failed to write file: ") + ToAnsi(temp_path);
            return false;
        }
        output->Close();
        hgl::filesystem::FileDelete(path);
        if (!hgl::filesystem::FileRename(path, temp_path))
        {
            hgl::filesystem::FileDelete(temp_path);
            error = AnsiString("cannot replace file: ") + ToAnsi(path);
            return false;
        }
        return true;
    }

    bool ParseOptions(const int argc, char **argv, Options &out)
    {
        for (int i = 1; i < argc; ++i)
        {
            const AnsiString arg(argv[i]);
            if (arg == "--force")
                out.force = true;
            else if (arg == "--verify-hash")
                out.verify_hash = true;
            else if (arg == "--dry-run")
                out.dry_run = true;
            else if (arg == "--sync-texarray")
                out.sync_texarray = true;
            else if (arg == "--check-texarray")
                out.check_texarray = true;
            else if (arg == "--only-texarray")
                out.only_texarray = true;
            else if (arg == "--sync-impostor")
                out.sync_impostor = true;
            else if (arg == "--check-impostor")
                out.check_impostor = true;
            else if (arg == "--only-impostor")
                out.only_impostor = true;
            else if (arg == "--mount")
            {
                if (++i >= argc)
                    return false;
                out.mount_file = ToOSString(argv[i]);
            }
            else if (arg == "--help" || arg == "-h")
                return false;
            else
            {
                GLogError(u8"未知参数: %s", arg.c_str());
                return false;
            }
        }
        return true;
    }

    void PrintUsage()
    {
        GLogInfo(u8"用法: AssetBakeTool [--mount asset_mount.toml] [--force] [--verify-hash] [--dry-run] [--sync-texarray|--check-texarray]");
        GLogInfo(u8"  --sync-texarray  仅校验数组契约并写回工具维护的 id/guid/content_hash");
        GLogInfo(u8"  --check-texarray 仅检查作者态数组工具字段是否与权威索引和内容一致，不写盘");
        GLogInfo(u8"  --only-texarray  仅烘焙纹理数组资产，用于局部验收");
        GLogInfo(u8"  --sync-impostor  校验 Impostor 依赖/数组并写回工具维护字段");
        GLogInfo(u8"  --check-impostor 仅检查 Impostor 工具字段是否与权威索引和内容一致，不写盘");
        GLogInfo(u8"  --only-impostor  仅烘焙 Impostor 资产，用于局部验收");
    }

    MountWork *FindMount(MountWorkArray &mounts, const AnsiString &name)
    {
        for (int i = 0; i < mounts.GetCount(); ++i)
        {
            MountWork *mount = mounts[i];
            if (mount && hgl::stricmp(mount->name.c_str(), name.c_str()) == 0)
                return mount;
        }
        return nullptr;
    }

    bool LoadMountIndexes(const Options &options, MountWorkArray &mounts,
                          AnsiString &error)
    {
        MountTable table;
        if (!table.Load(options.mount_file, &error))
            return false;

        for (int i = 0; i < table.GetCount(); ++i)
        {
            const MountRecord *record = table.Get(i);
            if (!record)
                continue;
            const MountEntry &entry = record->entry;
            if (!entry.build_index)
            {
                GLogInfo(u8"跳过未启用索引的挂载: %s", entry.name.c_str());
                continue;
            }
            if (!entry.load_manifest)
            {
                GLogInfo(u8"跳过无清单的纯文本挂载: %s", entry.name.c_str());
                continue;
            }

            UpdatePackOptions update;
            update.root = entry.root;
            update.compute_hash = options.verify_hash;
            update.write_id = false;
            update.check_only = options.dry_run || options.check_texarray;

            UpdatePackResult result;
            AnsiString update_error;
            if (!UpdatePack(update, result, nullptr, &update_error))
            {
                error = AnsiString("index update failed for mount ")
                      + entry.name + ": " + update_error;
                return false;
            }

            MountWork *work = mounts.Create();
            if (!work)
            {
                error = "unable to allocate mount state";
                return false;
            }
            work->name = entry.name;
            work->root = entry.root;
            work->hash_algorithm = result.canonical_algo;
            if (!work->index.CopyFrom(result.new_table))
            {
                error = AnsiString("unable to retain asset index for mount ")
                      + entry.name;
                return false;
            }

            GLogInfo(u8"挂载索引就绪: %s assets=%d added=%d changed=%d",
                     entry.name.c_str(), work->index.GetCount(),
                     result.diff.added, result.diff.hash_changed + result.diff.meta_changed);
        }
        return true;
    }

    U8String DirectoryOf(const U8String &path)
    {
        const int sep = path.FindRightChar(u8char('/'));
        if (sep < 0)
            return U8String();
        return path.GetSubString(0, sep);
    }

    bool PathContainsParentTraversal(const U8String &path)
    {
        int begin = 0;
        for (int i = 0; i <= path.Length(); ++i)
        {
            const u8char c = i < path.Length() ? path[i] : u8char('/');
            if (c == u8char('\\'))
                return true;
            if (c == u8char('/'))
            {
                const int length = i - begin;
                if (length == 2 && path[begin] == u8char('.') && path[begin + 1] == u8char('.'))
                    return true;
                begin = i + 1;
            }
        }
        return false;
    }

    bool JoinRelative(const U8String &owner_file, const U8String &reference,
                      U8String &out)
    {
        if (reference.IsEmpty() || reference[0] == u8char('/')
            || PathContainsParentTraversal(reference))
            return false;
        const U8String base = DirectoryOf(owner_file);
        out = base.IsEmpty() ? reference : base + U8String(u8"/") + reference;
        return true;
    }

    bool FindAssetByLogicalPath(MountWork &mount, const AssetType type,
                                const U8String &logical_path,
                                const AnsiString &reference,
                                AssetIndexEntry &out)
    {
        if (mount.index.FindByPath(type, logical_path, out))
            return true;

        if (type != AssetType::Texture)
            return false;

        const TextureURI texture_uri = TextureURI::Parse(ToOSString(reference.c_str()));
        OSString suffix;
        switch (texture_uri.kind)
        {
            case TextureURIKind::CubeFile:
                suffix = OS_TEXT(".TexCube");
                break;
            case TextureURIKind::OctaFile:
                suffix = OS_TEXT(".TexOct");
                break;
            case TextureURIKind::File:
                suffix = OS_TEXT(".Tex2D");
                break;
            default:
                return false;
        }

        const U8String candidate = logical_path + ToU8String(suffix);
        return mount.index.FindByPath(type, candidate, out);
    }

    bool ResolveAssetID(const AnsiString &reference, const AssetType expected_type,
                       const U8String &owner_file, MountWork &default_mount,
                       MountWorkArray &mounts, AssetID &out_id, AnsiString &error,
                       AnsiString *out_mount_name = nullptr)
    {
        out_id.Clear();
        if (out_mount_name)
            out_mount_name->Clear();
        if (reference.IsEmpty())
        {
            error = "asset reference is empty";
            return false;
        }

        if (expected_type == AssetType::TextureArray && reference[0] == '@')
        {
            const U8String logical = U8String(u8"image/texarray/")
                + U8String(reinterpret_cast<const u8char *>(reference.c_str() + 1),
                           reference.Length() - 1);
            for (int m = 0; m < mounts.GetCount(); ++m)
            {
                MountWork *candidate = mounts[m];
                if (!candidate)
                    continue;
                AssetIndexEntry entry;
                if (candidate->index.FindByPath(AssetType::TextureArray, logical, entry))
                {
                    out_id = entry.id;
                    if (out_mount_name)
                        *out_mount_name = candidate->name;
                    return !out_id.IsZero();
                }
            }
            error = AnsiString("named texture array is absent from enabled mount indexes: ")
                  + reference;
            return false;
        }

        OSString uri_text = ToOSString(reference.c_str());
        AssetURI uri = AssetURI::Parse(uri_text, expected_type);
        MountWork *target_mount = &default_mount;
        U8String target;

        if (uri.IsMounted())
        {
            target_mount = FindMount(mounts, uri.pack_name);
            if (!target_mount)
            {
                error = AnsiString("referenced mount is not enabled: ") + uri.pack_name;
                return false;
            }
            if (uri.GetIDTarget(out_id))
            {
                AssetIndexEntry indexed;
                if (target_mount->index.FindByID(out_id, indexed)
                    && indexed.type == expected_type)
                {
                    if (out_mount_name)
                        *out_mount_name = target_mount->name;
                    return true;
                }
                error = AnsiString("AssetID is not present in referenced mount: ") + reference;
                return false;
            }
            target = ToU8String(uri.target);
        }
        else
        {
            if (uri.GetIDTarget(out_id))
            {
                AssetIndexEntry indexed;
                if (default_mount.index.FindByID(out_id, indexed)
                    && indexed.type == expected_type)
                {
                    if (out_mount_name)
                        *out_mount_name = default_mount.name;
                    return true;
                }
                error = AnsiString("AssetID is not present in mount: ") + reference;
                return false;
            }

            if (uri.source != AssetSourceKind::Unknown
                && uri.source != AssetSourceKind::File)
            {
                error = AnsiString("reference is not a disk asset: ") + reference;
                return false;
            }

            target = ToU8String(uri.target);
            if (target == ToU8String(uri.raw)
                || uri.source == AssetSourceKind::File
                || (uri.source == AssetSourceKind::Unknown
                    && uri.type == expected_type))
            {
                if (!JoinRelative(owner_file, target, target))
                {
                    error = AnsiString("asset reference escapes its mount: ") + reference;
                    return false;
                }
            }
        }

        AssetType actual_type = AssetType::Unknown;
        U8String logical_path;
        if (!DeriveLogical(target, expected_type, actual_type, logical_path)
            || actual_type != expected_type)
        {
            error = AnsiString("cannot derive asset identity from reference: ") + reference;
            return false;
        }
        AssetIndexEntry entry;
        if (!FindAssetByLogicalPath(*target_mount, expected_type, logical_path,
                                    reference, entry))
        {
            error = AnsiString("asset is missing from mount index: ") + reference;
            return false;
        }
        out_id = entry.id;
        if (!out_id.IsZero() && out_mount_name)
            *out_mount_name = target_mount->name;
        return !out_id.IsZero();
    }

    AnsiString MakePackIDURI(const AnsiString &mount_name, const AssetID &id)
    {
        return AnsiString("pack(") + mount_name + "):id:" + id.ToString();
    }

    bool IsExternalTextureReference(const AnsiString &reference)
    {
        return StartsWithNoCase(reference, "rt:")
            || StartsWithNoCase(reference, "builtin:")
            || StartsWithNoCase(reference, "rtex:");
    }

    bool ReadRecipeSpec(const OSString &path, MaterialRecipeSpec &spec,
                        ValueArray<uint8_t> &file_bytes, AnsiString &error)
    {
        if (!ReadWholeFile(path, file_bytes, error))
            return false;
        MaterialRecipeFileData data;
        const auto result = ParseMaterialRecipeFile(
            reinterpret_cast<const char *>(file_bytes.GetData()),
            file_bytes.GetCount(), data, &spec);
        if (result != MaterialRecipeFileParseResult::OK)
        {
            error = AnsiString("recipe TOML parse failed: ")
                  + GetMaterialRecipeFileParseResultName(result);
            if (!data.parse_error.detail.IsEmpty())
                error += AnsiString(" (") + data.parse_error.detail + ")";
            return false;
        }
        return true;
    }

    bool BuildRecipeNameIndex(MountWorkArray &mounts,
                              UnorderedMap<AnsiString, AnsiString> &names,
                              AnsiString &error)
    {
        for (int mi = 0; mi < mounts.GetCount(); ++mi)
        {
            MountWork *mount = mounts[mi];
            ManagedArray<AssetIndexEntry> entries;
            mount->index.GetEntriesByType(AssetType::MaterialRecipe, entries);
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const AssetIndexEntry &entry = *entries[i];
                const U8String source_rel =
                    entry.is_baked && entry.HasSourceFile()
                        ? entry.source_file : entry.physical_path;
                const OSString rel = ToOS(source_rel);
                if (!rel.EndsWith(OS_TEXT(".recipe.toml")))
                    continue;
                ValueArray<uint8_t> bytes;
                MaterialRecipeSpec spec;
                AnsiString parse_error;
                if (!ReadRecipeSpec(hgl::filesystem::JoinPathWithFilename(mount->root, rel),
                                    spec, bytes, parse_error))
                {
                    GLogWarning(u8"跳过无法索引名称的配方: %ls (%s)", rel.c_str(), parse_error.c_str());
                    continue;
                }
                if (spec.name.IsEmpty())
                    continue;
                const AnsiString uri = MakePackIDURI(mount->name, entry.id);
                AnsiString *existing = names.GetValuePointerByKey(spec.name);
                if (existing && *existing != uri)
                {
                    error = AnsiString("duplicate recipe name is ambiguous: ") + spec.name;
                    return false;
                }
                if (!existing && !names.Add(spec.name, uri))
                {
                    error = AnsiString("failed to index recipe name: ") + spec.name;
                    return false;
                }
            }
        }
        return true;
    }

    bool BakeRecipe(MountWork &mount, MountWorkArray &mounts,
                    UnorderedMap<AnsiString, AnsiString> &recipe_names,
                    const U8String &source_rel, const OSString &output_path,
                    AnsiString &error)
    {
        MaterialRecipeSpec spec;
        ValueArray<uint8_t> file_bytes;
        const OSString source_path = hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(source_rel));
        if (!ReadRecipeSpec(source_path, spec, file_bytes, error))
            return false;

        if (!spec.parent.IsEmpty())
        {
            AnsiString parent = spec.parent;
            if (StartsWithNoCase(parent, "rcp:pack("))
            {
                AssetURI parent_uri = AssetURI::Parse(ToOSString(parent.c_str()), AssetType::MaterialRecipe);
                AssetID parent_id;
                if (!parent_uri.IsMounted() || !parent_uri.GetIDTarget(parent_id)
                    || !FindMount(mounts, parent_uri.pack_name))
                {
                    error = AnsiString("invalid baked parent recipe reference: ") + parent;
                    return false;
                }
                spec.parent = AnsiString("rcp:") + parent;
            }
            else
            {
                AnsiString parent_name = parent;
                bool path_ref = false;
                if (StartsWithNoCase(parent_name, "rcp:file:"))
                    parent_name = parent_name.GetSubString(9);
                else if (StartsWithNoCase(parent_name, "rcp:@"))
                    parent_name = parent_name.GetSubString(5);
                else if (StartsWithNoCase(parent_name, "rcp:"))
                    parent_name = parent_name.GetSubString(4);
                else if (StartsWithNoCase(parent_name, "file:"))
                    parent_name = parent_name.GetSubString(5);

                path_ref = HasPathSeparator(parent_name)
                        || parent_name.EndsWith(".toml");
                AnsiString parent_uri;
                if (path_ref)
                {
                    AssetID parent_id;
                    AnsiString parent_owner;
                    if (!ResolveAssetID(parent_name, AssetType::MaterialRecipe,
                                        source_rel, mount, mounts, parent_id, error,
                                        &parent_owner))
                        return false;
                    parent_uri = MakePackIDURI(parent_owner, parent_id);
                }
                else
                {
                    const AnsiString lookup_name =
                        (!parent_name.IsEmpty() && parent_name[0] == '@')
                            ? parent_name.GetSubString(1)
                            : parent_name;
                    AnsiString *found = recipe_names.GetValuePointerByKey(lookup_name);
                    if (!found)
                    {
                        error = AnsiString("parent recipe name is not indexed: ") + lookup_name;
                        return false;
                    }
                    parent_uri = *found;
                }
                spec.parent = AnsiString("rcp:") + parent_uri;
            }
        }

        for (int i = 0; i < spec.textures.GetCount(); ++i)
        {
            RecipeTextureSpec *texture = spec.textures[i];
            if (!texture || !texture->resource_id.present
                || texture->resource_id.value.IsEmpty()
                || IsExternalTextureReference(texture->resource_id.value))
                continue;

            AnsiString raw_ref = texture->resource_id.value;
            if (StartsWithNoCase(raw_ref, "texarray:"))
            {
                AnsiString inner = raw_ref.GetSubString(9);
                if (!(StartsWithNoCase(inner, "pack(") && ContainsNoCase(inner, "):id:")))
                {
                    AssetID array_id;
                    AnsiString array_owner;
                    if (!ResolveAssetID(inner, AssetType::TextureArray, source_rel,
                                        mount, mounts, array_id, error, &array_owner))
                        return false;
                    texture->resource_id.value =
                        AnsiString("texarray:") + MakePackIDURI(array_owner, array_id);
                }
                continue;
            }
            AnsiString texture_scheme;
            const char *schemes[] = { "texcube:", "cubefile:", "texoct:", "tex2d:" };
            for (const char *scheme : schemes)
            {
                if (StartsWithNoCase(raw_ref, scheme))
                {
                    texture_scheme = AnsiString(scheme);
                    raw_ref = raw_ref.GetSubString(texture_scheme.Length());
                    break;
                }
            }
            if (StartsWithNoCase(raw_ref, "pack(")
                && ContainsNoCase(raw_ref, "):id:"))
                continue;

            AssetID texture_id;
            AnsiString texture_owner;
            if (!ResolveAssetID(raw_ref, AssetType::Texture, source_rel,
                                mount, mounts, texture_id, error, &texture_owner))
                return false;
            texture->resource_id.value =
                texture_scheme + MakePackIDURI(texture_owner, texture_id);
        }

        ValueArray<uint8_t> encoded;
        if (!serialize::fb::EncodeToFlatBuffers<MaterialRecipeSpec>(
                encoded, spec, nullptr, &error))
        {
            if (error.IsEmpty())
                error = "failed to encode MaterialRecipeSpec";
            return false;
        }
        MaterialRecipeSpec verified;
        if (!serialize::fb::VerifyAndDecodeFlatBuffers<MaterialRecipeSpec>(
                encoded.GetData(), static_cast<size_t>(encoded.GetCount()),
                verified, nullptr, &error))
        {
            if (error.IsEmpty())
                error = "encoded MaterialRecipeSpec did not verify";
            return false;
        }
        return WriteWholeFile(output_path, encoded.GetData(),
                              static_cast<uint32_t>(encoded.GetCount()), error);
    }

    bool BakeMaterialData(MountWork &mount, const U8String &source_rel,
                          const OSString &output_path, const AssetID &asset_id,
                          AnsiString &error)
    {
        const OSString source_path = hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(source_rel));
        ValueArray<uint8_t> source_bytes;
        if (!ReadWholeFile(source_path, source_bytes, error))
            return false;

        MaterialDataBlockFileData file_data;
        MaterialDataBlockSpec spec;
        const auto result = ParseMaterialDataBlockFile(
            reinterpret_cast<const char *>(source_bytes.GetData()),
            source_bytes.GetCount(), file_data, &spec);
        if (result != MaterialDataBlockParseResult::OK)
        {
            error = AnsiString("material data TOML parse failed: ")
                  + GetMaterialDataBlockParseResultName(result);
            if (!file_data.parse_error.detail.IsEmpty())
                error += AnsiString(" (") + file_data.parse_error.detail + ")";
            return false;
        }

        spec.id = asset_id.ToString();
        ValueArray<uint8_t> encoded;
        if (!EncodeMaterialDataBlockFlat(spec, encoded, &error))
        {
            if (error.IsEmpty())
                error = "failed to encode material data block";
            return false;
        }
        return WriteWholeFile(output_path, encoded.GetData(),
                              static_cast<uint32_t>(encoded.GetCount()), error);
    }

    bool ParseModelToml(const OSString &path, serialize::Value &root, ValueArray<uint8_t> &bytes,
                        AnsiString &error)
    {
        if (!ReadWholeFile(path, bytes, error))
            return false;
        serialize::TomlParseError parse_error;
        if (!serialize::FromTomlText(reinterpret_cast<const char *>(bytes.GetData()),
                                     static_cast<size_t>(bytes.GetCount()), root,
                                     &parse_error))
        {
            error = AnsiString("model TOML parse failed: ") + parse_error.Format();
            return false;
        }
        if (!root.IsTable())
        {
            error = "model TOML root must be a table";
            return false;
        }
        int32_t schema = 0;
        if (!FieldInt(&root, "schema", schema) || schema != 1
            || FieldString(&root, "kind") != "model")
        {
            error = "unsupported model TOML schema or kind";
            return false;
        }
        return true;
    }

    bool BuildNameTable(const serialize::Value *array, ValueArray<uint8_t> &out,
                        AnsiString &error,
                        const ManagedArray<AnsiString> *extra_names = nullptr)
    {
        ValueArray<uint8_t> lengths;
        ValueArray<uint8_t> text;
        const int count = array && array->IsArray() ? array->GetElementCount() : 0;
        if (count < 0 || static_cast<uint64_t>(count) > UINT32_MAX)
        {
            error = "invalid model name count";
            return false;
        }
        for (int i = 0; i < count; ++i)
        {
            const serialize::Value *item = array->GetElement(i);
            const AnsiString name = FieldString(item, "name");
            if (!item || !item->IsTable() || name.Length() > 255)
            {
                error = "invalid or overlong model name";
                return false;
            }
            lengths.Add(static_cast<uint8_t>(name.Length()));
            if (name.Length() > 0)
                text.Add(reinterpret_cast<const uint8_t *>(name.c_str()), name.Length());
            text.Add(uint8_t(0));
        }
        if (extra_names)
        {
            for (int i = 0; i < extra_names->GetCount(); ++i)
            {
                const AnsiString *slot = (*extra_names)[i];
                const AnsiString name = slot ? *slot : AnsiString();
                if (name.Length() > 255)
                {
                    error = "overlong skeleton/animation name";
                    return false;
                }
                lengths.Add(static_cast<uint8_t>(name.Length()));
                if (name.Length() > 0)
                    text.Add(reinterpret_cast<const uint8_t *>(name.c_str()), name.Length());
                text.Add(uint8_t(0));
            }
        }
        const uint32_t name_count = static_cast<uint32_t>(count + (extra_names ? extra_names->GetCount() : 0));
        out.Clear();
        out.Add(reinterpret_cast<const uint8_t *>(&name_count), sizeof(name_count));
        if (lengths.GetCount() > 0)
            out.Add(lengths.GetData(), lengths.GetCount());
        if (text.GetCount() > 0)
            out.Add(text.GetData(), text.GetCount());
        return true;
    }

    bool BuildModelPackPayload(const serialize::Value &root, const U8String &source_rel,
                               MountWork &mount,
                               MountWorkArray &mounts, ModelPackHeader &header,
                               ValueArray<uint8_t> &payload, AnsiString &error)
    {
        const serialize::Value *model = root.FindFieldExact("model");
        const serialize::Value *names = root.FindFieldExact("names");
        const serialize::Value *trs = root.FindFieldExact("trs");
        const serialize::Value *bounds = root.FindFieldExact("bounds");
        const serialize::Value *nodes = root.FindFieldExact("nodes");
        const serialize::Value *geometries = root.FindFieldExact("geometries");
        const serialize::Value *materials = root.FindFieldExact("materials");
        const serialize::Value *primitives = root.FindFieldExact("primitives");

        if (!model || !model->IsTable())
        {
            error = "model TOML is missing [model]";
            return false;
        }

        ValueArray<uint8_t> name_table;
        ValueArray<PackedTRS> trs_table;
        ValueArray<hgl::math::BoundingVolumesData> bounds_table;
        ValueArray<PackedNode> node_table;
        ValueArray<int32_t> node_primitive_indices;
        ValueArray<int32_t> node_child_indices;
        ValueArray<int32_t> root_indices;
        ValueArray<PackedGeometry> geometry_table;
        ValueArray<PackedMaterial> material_table;
        ValueArray<PackedPrimitive> primitive_table;
        ValueArray<uint8_t> string_pool;
        ValueArray<PackedSkeletonRef> skeleton_refs;
        ValueArray<PackedAnimRef> anim_refs;
        ManagedArray<AnsiString> extra_names;

        const int base_name_count = names && names->IsArray() ? names->GetElementCount() : 0;

        const serialize::Value *skeleton_rows = root.FindFieldExact("skeletons");
        const int skeleton_count = skeleton_rows && skeleton_rows->IsArray()
            ? skeleton_rows->GetElementCount() : 0;
        for (int i = 0; i < skeleton_count; ++i)
        {
            const serialize::Value *item = skeleton_rows->GetElement(i);
            PackedSkeletonRef row{};
            if (!item || !item->IsTable()
                || !FieldInt(item, "skeleton_root", row.skeleton_root_node))
            {
                error = "invalid skeletons table row";
                return false;
            }
            const AnsiString ref_name = FieldString(item, "name");
            const AnsiString file = FieldString(item, "file");
            if (file.IsEmpty())
            {
                error = "skeletons table row requires file";
                return false;
            }
            AssetID id;
            if (!ResolveAssetID(file, AssetType::Skeleton, source_rel,
                                mount, mounts, id, error))
                return false;
            row.skeleton_id = PackAssetID(id);
            row.name_index = -1;
            if (!ref_name.IsEmpty())
            {
                if (base_name_count + extra_names.GetCount() > INT32_MAX)
                {
                    error = "too many skeleton names";
                    return false;
                }
                row.name_index = base_name_count + extra_names.GetCount();
                AnsiString *slot = extra_names.Create();
                if (!slot) { error = "out of memory for skeleton names"; return false; }
                *slot = ref_name;
            }
            skeleton_refs.Add(row);
        }

        const serialize::Value *anim_rows = root.FindFieldExact("animations");
        const int anim_count = anim_rows && anim_rows->IsArray()
            ? anim_rows->GetElementCount() : 0;
        for (int i = 0; i < anim_count; ++i)
        {
            const serialize::Value *item = anim_rows->GetElement(i);
            PackedAnimRef row{};
            row.flags = 0;
            if (!item || !item->IsTable())
            {
                error = "invalid animations table row";
                return false;
            }
            const AnsiString ref_name = FieldString(item, "name");
            const AnsiString file = FieldString(item, "file");
            if (file.IsEmpty())
            {
                error = "animations table row requires file";
                return false;
            }
            AssetID id;
            if (!ResolveAssetID(file, AssetType::Animation, source_rel,
                                mount, mounts, id, error))
                return false;
            row.anim_id = PackAssetID(id);
            row.name_index = -1;
            if (!ref_name.IsEmpty())
            {
                if (base_name_count + extra_names.GetCount() > INT32_MAX)
                {
                    error = "too many animation names";
                    return false;
                }
                row.name_index = base_name_count + extra_names.GetCount();
                AnsiString *slot = extra_names.Create();
                if (!slot) { error = "out of memory for animation names"; return false; }
                *slot = ref_name;
            }
            anim_refs.Add(row);
        }

        if (!BuildNameTable(names, name_table, error,
                            extra_names.GetCount() > 0 ? &extra_names : nullptr))
            return false;

        const int trs_count = trs && trs->IsArray() ? trs->GetElementCount() : 0;
        for (int i = 0; i < trs_count; ++i)
        {
            const serialize::Value *item = trs->GetElement(i);
            PackedTRS row{};
            if (!item || !ReadFloatArray(item, "translation", row.translation, 3)
                || !ReadFloatArray(item, "rotation", row.rotation, 4)
                || !ReadFloatArray(item, "scale", row.scale, 3))
            {
                error = "invalid TRS table row";
                return false;
            }
            trs_table.Add(row);
        }

        const int bounds_count = bounds && bounds->IsArray() ? bounds->GetElementCount() : 0;
        for (int i = 0; i < bounds_count; ++i)
        {
            const serialize::Value *item = bounds->GetElement(i);
            hgl::math::BoundingVolumesData row{};
            if (!item
                || !ReadFloatArray(item, "aabb_min", row.aabbMin, 3)
                || !ReadFloatArray(item, "aabb_max", row.aabbMax, 3)
                || !ReadFloatArray(item, "obb_center", row.obbCenter, 3)
                || !ReadFloatArray(item, "obb_axis_x", row.obbAxisX, 3)
                || !ReadFloatArray(item, "obb_axis_y", row.obbAxisY, 3)
                || !ReadFloatArray(item, "obb_axis_z", row.obbAxisZ, 3)
                || !ReadFloatArray(item, "obb_half_size", row.obbHalfSize, 3)
                || !ReadFloatArray(item, "sphere_center", row.sphereCenter, 3)
                || !FieldFloat(item, "sphere_radius", row.sphereRadius))
            {
                error = "invalid bounds table row";
                return false;
            }
            bounds_table.Add(row);
        }

        const int node_count = nodes && nodes->IsArray() ? nodes->GetElementCount() : 0;
        for (int i = 0; i < node_count; ++i)
        {
            const serialize::Value *item = nodes->GetElement(i);
            PackedNode row{};
            if (!item
                || !FieldInt(item, "original_index", row.original_index)
                || !FieldInt(item, "name_index", row.name_index)
                || !FieldInt(item, "trs_index", row.trs_index)
                || !FieldInt(item, "bounds_index", row.bounds_index))
            {
                error = "invalid node table row";
                return false;
            }
            row.first_primitive = node_primitive_indices.GetCount();
            ValueArray<int32_t> row_primitives;
            const serialize::Value *primitive_array = item->FindFieldExact("primitives");
            if (primitive_array && !ReadIntArray(primitive_array, row_primitives))
            {
                error = "invalid node primitive index array";
                return false;
            }
            row.primitive_count = row_primitives.GetCount();
            if (row.primitive_count > 0)
                node_primitive_indices.Add(row_primitives.GetData(), row.primitive_count);

            row.first_child = node_child_indices.GetCount();
            ValueArray<int32_t> row_children;
            const serialize::Value *child_array = item->FindFieldExact("children");
            if (child_array && !ReadIntArray(child_array, row_children))
            {
                error = "invalid node child index array";
                return false;
            }
            row.child_count = row_children.GetCount();
            if (row.child_count > 0)
                node_child_indices.Add(row_children.GetData(), row.child_count);
            node_table.Add(row);
        }

        const serialize::Value *model_roots = model->FindFieldExact("roots");
        if (model_roots && !ReadIntArray(model_roots, root_indices))
        {
            error = "invalid root node index array";
            return false;
        }

        const int geometry_count = geometries && geometries->IsArray()
            ? geometries->GetElementCount() : 0;
        for (int i = 0; i < geometry_count; ++i)
        {
            const serialize::Value *item = geometries->GetElement(i);
            PackedGeometry row{};
            AnsiString file = FieldString(item, "file");
            if (!item || !FieldInt(item, "original_index", row.original_index)
                || file.IsEmpty())
            {
                error = "invalid geometry table row";
                return false;
            }
            AssetID id;
            if (!ResolveAssetID(file, AssetType::Geometry, source_rel,
                                mount, mounts, id, error))
                return false;
            row.geometry_id = PackAssetID(id);
            geometry_table.Add(row);
        }

        const int material_count = materials && materials->IsArray()
            ? materials->GetElementCount() : 0;
        for (int i = 0; i < material_count; ++i)
        {
            const serialize::Value *item = materials->GetElement(i);
            PackedMaterial row{};
            const AnsiString recipe = FieldString(item, "recipe");
            const AnsiString data = FieldString(item, "data");
            if (!item
                || !FieldInt(item, "original_index", row.original_index)
                || !FieldInt(item, "name_index", row.name_index)
                || !FieldInt(item, "data_row", row.data_row)
                || recipe.IsEmpty())
            {
                error = "invalid material table row";
                return false;
            }
            AssetID recipe_id;
            if (!ResolveAssetID(recipe, AssetType::MaterialRecipe,
                                source_rel, mount, mounts,
                                recipe_id, error))
                return false;
            row.recipe_id = PackAssetID(recipe_id);
            if (!data.IsEmpty())
            {
                AssetID data_id;
                if (!ResolveAssetID(data, AssetType::MaterialData,
                                    source_rel, mount, mounts,
                                    data_id, error))
                    return false;
                row.data_id = PackAssetID(data_id);
            }
            else
                row.data_row = -1;
            material_table.Add(row);
        }

        const int primitive_count = primitives && primitives->IsArray()
            ? primitives->GetElementCount() : 0;
        for (int i = 0; i < primitive_count; ++i)
        {
            const serialize::Value *item = primitives->GetElement(i);
            PackedPrimitive row{};
            if (!item
                || !FieldInt(item, "original_index", row.original_index)
                || !FieldInt(item, "geometry_index", row.geometry_index)
                || !FieldInt(item, "material_index", row.material_index))
            {
                error = "invalid primitive table row";
                return false;
            }
            primitive_table.Add(row);
        }

        // Simple colliders from [[collision_primitives]] -> SimpleColliderTable(30)
        ValueArray<PackedSimpleCollider> simple_colliders;
        const serialize::Value *collider_rows = root.FindFieldExact("collision_primitives");
        const int collider_count = collider_rows && collider_rows->IsArray()
            ? collider_rows->GetElementCount() : 0;
        for (int i = 0; i < collider_count; ++i)
        {
            const serialize::Value *item = collider_rows->GetElement(i);
            if (!item || !item->IsTable())
            {
                error = "invalid collision_primitives row";
                return false;
            }
            const AnsiString shape = FieldString(item, "shape");
            PackedSimpleCollider row{};
            row.node_index = -1;
            row.flags = 0;
            row.material_tag = 0;
            float center[3] = { 0, 0, 0 };
            float rotation[3] = { 0, 0, 0 };
            if (!ReadFloatArray(item, "center", center, 3))
            {
                error = "collision_primitives row requires center[3]";
                return false;
            }
            if (item->FindFieldExact("rotation"))
                if (!ReadFloatArray(item, "rotation", rotation, 3))
                {
                    error = "invalid collision_primitives rotation[3]";
                    return false;
                }
            row.local_trs.translation[0] = center[0];
            row.local_trs.translation[1] = center[1];
            row.local_trs.translation[2] = center[2];
            EulerXYZToQuat(rotation[0], rotation[1], rotation[2], row.local_trs.rotation);
            row.local_trs.scale[0] = 1.0f;
            row.local_trs.scale[1] = 1.0f;
            row.local_trs.scale[2] = 1.0f;
            for (int k = 0; k < 4; ++k) row.params[k] = 0.0f;

            if (shape == "box")
            {
                float he[3] = { 0, 0, 0 };
                if (!ReadFloatArray(item, "half_extents", he, 3))
                {
                    error = "box collider requires half_extents[3]";
                    return false;
                }
                row.shape_type = static_cast<uint8_t>(ModelColliderShape::Box);
                row.params[0] = he[0]; row.params[1] = he[1]; row.params[2] = he[2];
            }
            else if (shape == "sphere")
            {
                float radius = 0.0f;
                if (!FieldFloat(item, "radius", radius) || radius <= 0.0f)
                {
                    error = "sphere collider requires positive radius";
                    return false;
                }
                row.shape_type = static_cast<uint8_t>(ModelColliderShape::Sphere);
                row.params[0] = radius;
            }
            else if (shape == "capsule")
            {
                float radius = 0.0f, half_height = 0.0f;
                if (!FieldFloat(item, "radius", radius) || radius <= 0.0f
                    || !FieldFloat(item, "half_height", half_height) || half_height < 0.0f)
                {
                    error = "capsule collider requires radius > 0 and half_height >= 0";
                    return false;
                }
                row.shape_type = static_cast<uint8_t>(ModelColliderShape::Capsule);
                row.params[0] = radius;
                row.params[1] = half_height;
            }
            else
            {
                error = "unknown collision_primitives shape: " + shape;
                return false;
            }
            simple_colliders.Add(row);
        }

        // External complex collision reference: [collision] file = "..." (or files = [...])
        // -> CollisionRefTable(35), FNV1a-64 of the .collision file content for dedup.
        ValueArray<PackedCollisionRef> collision_refs;
        {
            const serialize::Value *collision = root.FindFieldExact("collision");
            ManagedArray<AnsiString> collision_files;
            if (collision && collision->IsTable())
            {
                const AnsiString single = FieldString(collision, "file");
                if (!single.IsEmpty())
                    collision_files.Create(single);
                const serialize::Value *files = collision->FindFieldExact("files");
                if (files && files->IsArray())
                {
                    for (int i = 0; i < files->GetElementCount(); ++i)
                    {
                        const serialize::Value *v = files->GetElement(i);
                        if (v && v->IsString())
                            collision_files.Create(ToAnsi(v->GetString()));
                    }
                }
            }
            for (int i = 0; i < collision_files.GetCount(); ++i)
            {
                const AnsiString &file_name = *collision_files[i];
                if (PathContainsParentTraversal(ToU8String(file_name)))
                {
                    error = "collision file path cannot traverse parent directories";
                    return false;
                }
                U8String rel;
                if (!JoinRelative(source_rel, ToU8String(file_name), rel))
                {
                    error = "invalid collision file reference";
                    return false;
                }
                const OSString full = hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(rel));
                bool hash_ok = false;
                const uint64 hash = HashFileFNV1a(full, hash_ok);
                if (!hash_ok)
                {
                    error = AnsiString("collision file missing or unreadable: ") + file_name;
                    return false;
                }
                PackedCollisionRef ref{};
                ref.content_hash = hash;
                ref.flags = 0;
                ref.reserved = 0;
                collision_refs.Add(ref);

                UnorderedMap<uint64, AnsiString> &owners = CollisionHashOwners();
                AnsiString *owner = owners.GetValuePointerByKey(hash);
                if (owner && *owner != file_name)
                {
                    GLogInfo(u8"碰撞哈希去重: %s 与 %s 共享哈希 %016llx",
                             file_name.c_str(), owner->c_str(),
                             static_cast<unsigned long long>(hash));
                }
                else if (!owner)
                {
                    owners.Add(hash, file_name);
                }
            }
        }

        int32_t model_name_index = -1;
        int32_t model_bounds_index = -1;
        if (!FieldInt(model, "name_index", model_name_index)
            || !FieldInt(model, "bounds_index", model_bounds_index))
        {
            error = "[model] requires name_index and bounds_index";
            return false;
        }

        ModelPackWriter writer;
        if (!writer.AddTable(ModelTableType::NameTable, name_table.GetData(),
                             static_cast<uint32_t>(name_table.GetCount()), 0, &error)
            || !writer.AddTable(ModelTableType::NodeTable, node_table.GetData(),
                                static_cast<uint32_t>(node_table.GetCount() * sizeof(PackedNode)),
                                sizeof(PackedNode), &error)
            || !writer.AddTable(ModelTableType::NodePrimIndex, node_primitive_indices.GetData(),
                                static_cast<uint32_t>(node_primitive_indices.GetCount() * sizeof(int32_t)),
                                sizeof(int32_t), &error)
            || !writer.AddTable(ModelTableType::NodeChildIndex, node_child_indices.GetData(),
                                static_cast<uint32_t>(node_child_indices.GetCount() * sizeof(int32_t)),
                                sizeof(int32_t), &error)
            || !writer.AddTable(ModelTableType::RootIndex, root_indices.GetData(),
                                static_cast<uint32_t>(root_indices.GetCount() * sizeof(int32_t)),
                                sizeof(int32_t), &error)
            || !writer.AddTable(ModelTableType::TRSTable, trs_table.GetData(),
                                static_cast<uint32_t>(trs_table.GetCount() * sizeof(PackedTRS)),
                                sizeof(PackedTRS), &error)
            || !writer.AddTable(ModelTableType::BoundsTable, bounds_table.GetData(),
                                static_cast<uint32_t>(bounds_table.GetCount() * sizeof(hgl::math::BoundingVolumesData)),
                                sizeof(hgl::math::BoundingVolumesData), &error)
            || !writer.AddTable(ModelTableType::PrimitiveTable, primitive_table.GetData(),
                                static_cast<uint32_t>(primitive_table.GetCount() * sizeof(PackedPrimitive)),
                                sizeof(PackedPrimitive), &error)
            || !writer.AddTable(ModelTableType::MaterialTable, material_table.GetData(),
                                static_cast<uint32_t>(material_table.GetCount() * sizeof(PackedMaterial)),
                                sizeof(PackedMaterial), &error)
            || !writer.AddTable(ModelTableType::GeometryTable, geometry_table.GetData(),
                                static_cast<uint32_t>(geometry_table.GetCount() * sizeof(PackedGeometry)),
                                sizeof(PackedGeometry), &error)
            || !writer.AddTable(ModelTableType::StringPool, string_pool.GetData(), 0, 1, &error))
            return false;

        if (model_bounds_index >= 0)
        {
            if (static_cast<uint32_t>(model_bounds_index) >= static_cast<uint32_t>(bounds_table.GetCount()))
            {
                error = "model bounds index is out of range";
                return false;
            }
            const hgl::math::BoundingVolumesData &source = bounds_table[model_bounds_index];
            PackedModelBoundsSummary summary{};
            for (int axis = 0; axis < 3; ++axis)
            {
                summary.aabb_min[axis] = source.aabbMin[axis];
                summary.aabb_max[axis] = source.aabbMax[axis];
                summary.sphere_center[axis] = source.sphereCenter[axis];
            }
            summary.sphere_radius = source.sphereRadius;
            if (!writer.AddTable(ModelTableType::ModelBoundsSummary, &summary, sizeof(summary), 0, &error))
                return false;
        }

        if (simple_colliders.GetCount() > 0)
        {
            if (!writer.AddTable(ModelTableType::SimpleColliderTable, simple_colliders.GetData(),
                                 static_cast<uint32_t>(simple_colliders.GetCount() * sizeof(PackedSimpleCollider)),
                                 sizeof(PackedSimpleCollider), &error))
                return false;
        }
        if (collision_refs.GetCount() > 0)
        {
            if (!writer.AddTable(ModelTableType::CollisionRefTable, collision_refs.GetData(),
                                 static_cast<uint32_t>(collision_refs.GetCount() * sizeof(PackedCollisionRef)),
                                 sizeof(PackedCollisionRef), &error))
                return false;
        }
        if (skeleton_refs.GetCount() > 0)
        {
            if (!writer.AddTable(ModelTableType::SkeletonAssetTable, skeleton_refs.GetData(),
                                 static_cast<uint32_t>(skeleton_refs.GetCount() * sizeof(PackedSkeletonRef)),
                                 sizeof(PackedSkeletonRef), &error))
                return false;
        }
        if (anim_refs.GetCount() > 0)
        {
            if (!writer.AddTable(ModelTableType::AnimAssetTable, anim_refs.GetData(),
                                 static_cast<uint32_t>(anim_refs.GetCount() * sizeof(PackedAnimRef)),
                                 sizeof(PackedAnimRef), &error))
                return false;
        }

        ModelPackWriteInfo info;
        info.model_name_index = model_name_index;
        info.node_count = static_cast<uint32_t>(node_table.GetCount());
        info.root_count = static_cast<uint32_t>(root_indices.GetCount());
        info.primitive_count = static_cast<uint32_t>(primitive_table.GetCount());
        info.material_count = static_cast<uint32_t>(material_table.GetCount());
        info.geometry_count = static_cast<uint32_t>(geometry_table.GetCount());
        if (!writer.Build(info, header, payload, &error))
            return false;

        ModelPackView view;
        ModelPackDiagnostic diagnostic;
        if (!ParseModelPack(&header, sizeof(header), payload.GetData(),
                            static_cast<uint32_t>(payload.GetCount()), view, &diagnostic))
        {
            error = AnsiString("generated MDL4 failed validation: ")
                  + GetModelPackErrorName(diagnostic.code)
                  + " table=" + AnsiString::numberOf(diagnostic.table_type)
                  + " row=" + AnsiString::numberOf(diagnostic.row);
            return false;
        }
        return true;
    }

    bool WriteModelMiniPack(const OSString &path, const ModelPackHeader &header,
                            const ValueArray<uint8_t> &payload, AnsiString &error)
    {
        constexpr char magic[] = "MiniPack";
        constexpr char name_header[] = "ModelPackHeader";
        constexpr char name_payload[] = "ModelPayload";
        constexpr uint32_t version = 1;
        constexpr uint32_t count = 2;
        const uint32_t name_header_len = static_cast<uint32_t>(sizeof(name_header));
        const uint32_t name_payload_len = static_cast<uint32_t>(sizeof(name_payload));
        const uint32_t info_size = 8 + 1 + name_header_len + 1 + name_payload_len + 16;
        const uint32_t header_bytes = sizeof(header);
        const uint32_t payload_bytes = static_cast<uint32_t>(payload.GetCount());
        ValueArray<uint8_t> out;
        out.Add(reinterpret_cast<const uint8_t *>(magic), 8);
        out.Add(reinterpret_cast<const uint8_t *>(&info_size), sizeof(info_size));
        out.Add(reinterpret_cast<const uint8_t *>(&version), sizeof(version));
        out.Add(reinterpret_cast<const uint8_t *>(&count), sizeof(count));
        const uint8_t name_lengths[2] = {
            static_cast<uint8_t>(name_header_len - 1),
            static_cast<uint8_t>(name_payload_len - 1)
        };
        out.Add(name_lengths, 2);
        out.Add(reinterpret_cast<const uint8_t *>(name_header), static_cast<int>(name_header_len));
        out.Add(reinterpret_cast<const uint8_t *>(name_payload), static_cast<int>(name_payload_len));
        uint32_t offsets[2] = { 0, header_bytes };
        out.Add(reinterpret_cast<const uint8_t *>(offsets), sizeof(offsets));
        uint32_t lengths[2] = { header_bytes, payload_bytes };
        out.Add(reinterpret_cast<const uint8_t *>(lengths), sizeof(lengths));
        out.Add(reinterpret_cast<const uint8_t *>(&header), sizeof(header));
        if (payload_bytes > 0)
            out.Add(payload.GetData(), static_cast<int>(payload_bytes));
        if (out.GetCount() < 0 || out.GetCount() > INT_MAX)
        {
            error = "minipack exceeds supported size";
            return false;
        }
        return WriteWholeFile(path, out.GetData(),
                              static_cast<uint32_t>(out.GetCount()), error);
    }

    bool ReplaceSuffix(const U8String &source, const char *expected_suffix,
                       const os_char *replacement, OSString &out)
    {
        const OSString path = ToOS(source);
        const OSString suffix = ToOSString(expected_suffix);
        if (!path.EndsWith(suffix))
            return false;
        out = path.GetSubString(0, path.Length() - suffix.Length()) + replacement;
        return true;
    }

    bool GetBakePaths(const AssetIndexEntry &entry, OSString &source_rel,
                      OSString &output_rel, AssetType &type)
    {
        source_rel = entry.is_baked && entry.HasSourceFile()
            ? ToOS(entry.source_file)
            : ToOS(entry.physical_path);
        type = entry.type;
        if (type == AssetType::Model)
            return ReplaceSuffix(ToU8String(source_rel), ".model.toml", OS_TEXT(".model"), output_rel);
        if (type == AssetType::MaterialRecipe)
            return ReplaceSuffix(ToU8String(source_rel), ".recipe.toml", OS_TEXT(".recipe.fb"), output_rel);
        if (type == AssetType::MaterialData)
            return ReplaceSuffix(ToU8String(source_rel), ".material_data.toml",
                                 OS_TEXT(".material_data.fb"), output_rel);
        if (type == AssetType::TextureArray)
            return ReplaceSuffix(ToU8String(source_rel), ".texarray.toml",
                                 OS_TEXT(".texarray.fb"), output_rel);
        if (type == AssetType::Impostor)
            return ReplaceSuffix(ToU8String(source_rel), ".impostor.toml",
                                 OS_TEXT(".imp.fb"), output_rel);
        return false;
    }

    struct PreparedTextureArray
    {
        TextureArraySourceData source;
        TextureArrayBakedData baked;
        bool changed = false;
    };

    bool PrepareTextureArray(MountWork &mount, MountWorkArray &mounts,
                             const AssetIndexEntry &entry,
                             const U8String &source_rel,
                             PreparedTextureArray &out, AnsiString &error)
    {
        out = PreparedTextureArray{};
        const OSString spec_path =
            hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(source_rel));
        TextureArraySpec spec;
        TextureArraySpecParseError parse_error;
        if (ParseTextureArraySpecFile(spec_path, spec, &parse_error)
            != TextureArraySpecParseResult::OK)
        {
            error = AnsiString("array spec parse failed: ") + parse_error.Format();
            return false;
        }

        TextureArrayLayout layout;
        if (!MakeTextureArrayLayout(spec, layout, &error))
            return false;

        util::hash::Algorithm algorithm;
        if (!ResolveHashAlgorithm(mount.hash_algorithm, algorithm, error))
            return false;

        const AnsiString array_id = entry.id.ToString();
        if (!spec.id.IsEmpty() && spec.id != array_id)
        {
            error = AnsiString("array id does not match authoritative index: ") + spec.id;
            return false;
        }

        TextureArraySourceData &src = out.source;
        src.schema = 2;
        src.id = array_id;
        src.name = spec.name;
        src.width = layout.width;
        src.height = layout.height;
        src.format = spec.format;
        src.mipmaps = layout.mipmaps;
        src.mip_policy = spec.mip_policy;
        out.changed = spec.id != array_id;

        TextureArrayBakedData &baked = out.baked;
        baked.schema = 2;
        baked.id = array_id;
        baked.name = spec.name;
        baked.width = layout.width;
        baked.height = layout.height;
        baked.format = spec.format;
        baked.mipmaps = layout.mipmaps;
        baked.mip_policy = spec.mip_policy;

        const U8String &owner_file = source_rel;
        for (int i = 0; i < spec.layers.GetCount(); ++i)
        {
            const TextureArrayLayerSpec &layer = *spec.layers[i];
            AssetID layer_id;
            if (!ResolveAssetID(ToAnsi(layer.uri), AssetType::Texture, owner_file,
                                mount, mounts, layer_id, error))
            {
                error = AnsiString("layer[") + AnsiString::numberOf(static_cast<uint>(i))
                      + "] cannot resolve source GUID: " + error;
                return false;
            }

            AssetIndexEntry layer_entry;
            MountWork *layer_mount = nullptr;
            for (int m = 0; m < mounts.GetCount() && !layer_mount; ++m)
            {
                MountWork *candidate = mounts[m];
                if (candidate && candidate->index.FindByID(layer_id, layer_entry)
                    && layer_entry.type == AssetType::Texture)
                    layer_mount = candidate;
            }
            if (!layer_mount)
            {
                error = AnsiString("layer[") + AnsiString::numberOf(static_cast<uint>(i))
                      + "] GUID is absent from index";
                return false;
            }

            const OSString layer_path = hgl::filesystem::JoinPathWithFilename(
                layer_mount->root, ToOS(layer_entry.physical_path));
            hgl::io::OpenFileInputStream input(layer_path);
            if (!input || input->GetSize() < static_cast<int64>(TextureFileHeaderLength))
            {
                error = AnsiString("layer source unreadable: ") + ToAnsi(layer_path);
                return false;
            }
            TextureFileHeader header{};
            if (input->Read(&header, sizeof(header)) != sizeof(header))
            {
                error = AnsiString("layer header read failed: ") + ToAnsi(layer_path);
                return false;
            }
            VkFormat file_format = VK_FORMAT_UNDEFINED;
            uint32 zero_bytes = 0, total_bytes = 0;
            if (!DecodeTexture2DFromHeaderBytes(header, file_format, zero_bytes, total_bytes)
                || input->GetSize() < static_cast<int64>(TextureFileHeaderLength + total_bytes))
            {
                error = AnsiString("invalid texture header or truncated payload: ") + ToAnsi(layer_path);
                return false;
            }

            TextureArrayLayerPlan plan;
            TextureArrayLayerError layer_error = TextureArrayLayerError::None;
            if (!PlanTextureArrayLayer(layout, header.width, header.height, file_format,
                                       header.mipmaps, true, &plan, &layer_error))
            {
                error = AnsiString("layer[") + AnsiString::numberOf(static_cast<uint>(i))
                      + "] contract mismatch: " + GetTextureArrayLayerErrorName(layer_error);
                return false;
            }

            AnsiString digest;
            if (!ComputeFileContentHash(layer_path, algorithm, digest, &error))
                return false;

            const AnsiString guid = layer_id.ToString();
            if (!layer.guid.IsEmpty() && layer.guid != guid)
            {
                error = AnsiString("layer[") + AnsiString::numberOf(static_cast<uint>(i))
                      + "] GUID does not match authoritative index";
                return false;
            }
            if (layer.guid != guid || layer.content_hash != digest)
                out.changed = true;

            src.layers.Add(new TextureArraySourceLayer{layer.name, ToAnsi(layer.uri), guid, digest});
            baked.layers.Add(new TextureArrayBakedLayer{layer.name, guid});
        }
        return true;
    }

    bool SyncTextureArrays(const Options &options, MountWorkArray &mounts, AnsiString &error)
    {
        int checked = 0, written = 0, failed = 0;
        for (int m = 0; m < mounts.GetCount(); ++m)
        {
            MountWork *mount = mounts[m];
            if (!mount)
                continue;
            ManagedArray<AssetIndexEntry> entries;
            mount->index.GetEntriesByType(AssetType::TextureArray, entries);
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const AssetIndexEntry &entry = *entries[i];
                const U8String source_rel = entry.is_baked && entry.HasSourceFile()
                    ? entry.source_file : entry.physical_path;
                if (!ToAnsi(source_rel).EndsWith(".texarray.toml"))
                    continue;
                ++checked;
                PreparedTextureArray prepared;
                AnsiString item_error;
                if (!PrepareTextureArray(*mount, mounts, entry, source_rel, prepared, item_error))
                {
                    GLogError(u8"数组同步失败 [%s/%s]: %s",
                              mount->name.c_str(), ToAnsi(source_rel).c_str(), item_error.c_str());
                    ++failed;
                    continue;
                }
                if (!prepared.changed)
                    continue;
                if (options.check_texarray)
                {
                    GLogError(u8"数组工具字段过期 [%s]: %s", mount->name.c_str(), ToAnsi(source_rel).c_str());
                    ++failed;
                    continue;
                }
                if (options.dry_run)
                {
                    GLogInfo(u8"[dry-run] 将同步数组工具字段: %s", ToAnsi(source_rel).c_str());
                    ++written;
                    continue;
                }
                const AnsiString text = serialize::SaveToTomlText(prepared.source);
                if (text.IsEmpty() || !WriteWholeFile(
                        hgl::filesystem::JoinPathWithFilename(mount->root, ToOS(source_rel)),
                        text.c_str(), static_cast<uint32_t>(text.Length()), item_error))
                {
                    GLogError(u8"数组规格写回失败: %s (%s)", ToAnsi(source_rel).c_str(), item_error.c_str());
                    ++failed;
                    continue;
                }
                ++written;
            }
        }
        GLogInfo(u8"纹理数组同步完成: checked=%d written=%d failed=%d check_only=%d",
                 checked, written, failed, options.check_texarray ? 1 : 0);
        if (failed > 0)
            error = "texture array synchronization failed";
        return failed == 0;
    }

    struct PreparedImpostor
    {
        ImpostorSourceData source;
        bool changed = false;
    };

    bool HashTextHex(const util::hash::Algorithm algorithm, const AnsiString &text,
                     AnsiString &out_hex, AnsiString &error)
    {
        const size_t digest_size = util::hash::GetDigestSize(algorithm);
        if (digest_size == 0u)
        {
            error = "hash algorithm has zero digest size";
            return false;
        }
        ValueArray<uint8_t> digest;
        digest.Resize(static_cast<int>(digest_size));
        if (!util::hash::Hash(algorithm, text.c_str(), static_cast<size_t>(text.Length()),
                              digest.GetData()))
        {
            error = "hash computation failed";
            return false;
        }
        ValueArray<char> hex;
        hex.Resize(static_cast<int>(digest_size * 2u + 1u));
        util::hash::DigestToLowerHex(digest.GetData(), digest_size, hex.GetData());
        hex[static_cast<int>(digest_size * 2u)] = 0;
        out_hex = AnsiString(hex.GetData(), static_cast<int>(digest_size * 2u));
        return true;
    }

    void AppendCanonicalInt(AnsiString &text, const char *key, const int64_t value)
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
        text += key; text += "="; text += AnsiString(buf); text += "\n";
    }

    void AppendCanonicalString(AnsiString &text, const char *key, const AnsiString &value)
    {
        text += key; text += "=";
        char len[32];
        snprintf(len, sizeof(len), "%d", value.Length());
        text += AnsiString(len); text += ":"; text += value; text += "\n";
    }

    bool ComputeImpostorChannelHash(const ImpostorSourceChannel &channel,
                                    const util::hash::Algorithm algorithm,
                                    AnsiString &out_hash, AnsiString &error)
    {
        AnsiString text;
        AppendCanonicalString(text, "array_guid", channel.array_guid);
        AppendCanonicalInt(text, "storage", static_cast<int64_t>(channel.storage));
        AppendCanonicalInt(text, "atlas_columns", channel.atlas_columns);
        AppendCanonicalInt(text, "atlas_rows", channel.atlas_rows);
        AppendCanonicalString(text, "format", channel.format);
        AppendCanonicalInt(text, "width", channel.width);
        AppendCanonicalInt(text, "height", channel.height);
        AppendCanonicalInt(text, "mipmaps", channel.mipmaps);
        AppendCanonicalString(text, "mip_policy", channel.mip_policy);
        AppendCanonicalInt(text, "layer_count", channel.layer_count);
        for (int l = 0; l < channel.layers.GetCount(); ++l)
        {
            const ImpostorSourceLayerRef *layer = channel.layers[l];
            if (!layer)
                continue;
            AppendCanonicalString(text, "layer.guid", layer->guid);
            AppendCanonicalString(text, "layer.content_hash", layer->content_hash);
        }
        return HashTextHex(algorithm, text, out_hash, error);
    }

    bool FindAssetEntryByID(MountWorkArray &mounts, const AssetID &id,
                            const AssetType expected, AssetIndexEntry &out_entry,
                            MountWork *&out_mount)
    {
        for (int m = 0; m < mounts.GetCount(); ++m)
        {
            MountWork *candidate = mounts[m];
            if (!candidate)
                continue;
            if (candidate->index.FindByID(id, out_entry) && out_entry.type == expected)
            {
                out_mount = candidate;
                return true;
            }
        }
        return false;
    }

    bool LoadImpostorArraySpec(MountWork &owner_mount, const AssetIndexEntry &array_entry,
                               TextureArraySpec &out_spec, AnsiString &error)
    {
        const U8String rel = array_entry.HasSourceFile()
            ? array_entry.source_file : array_entry.physical_path;
        const OSString path = hgl::filesystem::JoinPathWithFilename(
            owner_mount.root, ToOS(rel));
        if (ToAnsi(rel).EndsWith(".texarray.toml"))
        {
            TextureArraySpecParseError parse_error;
            if (ParseTextureArraySpecFile(path, out_spec, &parse_error)
                != TextureArraySpecParseResult::OK)
            {
                error = AnsiString("impostor channel array parse failed: ") + parse_error.Format();
                return false;
            }
        }
        else
        {
            ValueArray<uint8_t> bytes;
            if (!ReadWholeFile(path, bytes, error))
                return false;
            TextureArrayBakedData baked;
            AnsiString decode_error;
            if (!serialize::fb::VerifyAndDecodeFlatBuffers(
                    bytes.GetData(), static_cast<size_t>(bytes.GetCount()),
                    baked, nullptr, &decode_error))
            {
                error = AnsiString("impostor channel array decode failed: ") + decode_error;
                return false;
            }
            out_spec = TextureArraySpec{};
            out_spec.schema = static_cast<int>(baked.schema);
            out_spec.id = baked.id;
            out_spec.name = baked.name;
            out_spec.width = baked.width;
            out_spec.height = baked.height;
            out_spec.format = baked.format;
            out_spec.mipmaps = baked.mipmaps;
            out_spec.mip_policy = baked.mip_policy;
            for (int i = 0; i < baked.layers.GetCount(); ++i)
            {
                const TextureArrayBakedLayer *src = baked.layers[i];
                if (!src)
                    continue;
                TextureArrayLayerSpec *dst = new TextureArrayLayerSpec;
                dst->name = src->name;
                dst->guid = src->guid;
                out_spec.layers.Add(dst);
            }
        }
        const AnsiString array_id_text = array_entry.id.ToString();
        if (out_spec.id.IsEmpty() || out_spec.id != array_id_text)
        {
            error = "impostor channel array id is not synchronized or mismatched; run AssetBakeTool --sync-texarray first";
            return false;
        }
        TextureArrayLayout layout;
        if (!MakeTextureArrayLayout(out_spec, layout, &error))
        {
            error = AnsiString("impostor channel array contract invalid: ") + error;
            return false;
        }
        return true;
    }

    bool PrepareImpostorAsset(MountWork &mount, MountWorkArray &mounts,
                              const AssetIndexEntry &entry, const U8String &source_rel,
                              PreparedImpostor &out, AnsiString &error)
    {
        out = PreparedImpostor{};
        const OSString spec_path =
            hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(source_rel));
        if (!ParseImpostorAssetSourceFile(spec_path, out.source, &error))
            return false;

        const AnsiString authoritative_id = entry.id.ToString();
        if (!out.source.id.IsEmpty() && out.source.id != authoritative_id)
        {
            error = AnsiString("impostor id does not match authoritative index: ") + out.source.id;
            return false;
        }
        if (out.source.id != authoritative_id)
        {
            out.source.id = authoritative_id;
            out.changed = true;
        }

        util::hash::Algorithm algorithm;
        if (!ResolveHashAlgorithm(mount.hash_algorithm, algorithm, error))
            return false;

        ValueArray<ImpostorViewRecord> computed_views;
        uint32_t computed_ring_count = 0u;
        if (!BuildImpostorViewRecords(out.source, computed_views, computed_ring_count, &error))
            return false;
        if (out.source.ring_count != computed_ring_count
         || out.source.views.GetCount() != computed_views.GetCount())
            out.changed = true;
        else
        {
            for (int i = 0; i < computed_views.GetCount(); ++i)
            {
                const ImpostorViewRecord &a = out.source.views[i];
                const ImpostorViewRecord &b = computed_views[i];
                const bool same = a.layer == b.layer && a.azimuth_index == b.azimuth_index
                    && a.elevation_index == b.elevation_index && a.pole == b.pole
                    && std::fabs(a.azimuth_rad - b.azimuth_rad) <= 2.0e-4f
                    && std::fabs(a.elevation_rad - b.elevation_rad) <= 2.0e-4f
                    && std::fabs(a.half_extent - b.half_extent) <= 2.0e-4f
                    && std::fabs(a.depth_min - b.depth_min) <= 2.0e-4f
                    && std::fabs(a.depth_max - b.depth_max) <= 2.0e-4f
                    && glm::length(a.direction - b.direction) <= 2.0e-4f
                    && glm::length(a.right - b.right) <= 2.0e-4f
                    && glm::length(a.up - b.up) <= 2.0e-4f
                    && glm::length(a.center - b.center) <= 2.0e-4f;
                if (!same)
                {
                    out.changed = true;
                    break;
                }
            }
        }
        out.source.ring_count = computed_ring_count;
        out.source.views.Clear();
        out.source.views.Reserve(computed_views.GetCount());
        for (int i = 0; i < computed_views.GetCount(); ++i)
            out.source.views.Add(computed_views[i]);
        const int view_count = computed_views.GetCount();

        for (int i = 0; i < out.source.dependencies.GetCount(); ++i)
        {
            ImpostorSourceDependency *dep = out.source.dependencies[i];
            if (!dep)
                continue;
            AssetType dep_type = AssetType::Unknown;
            if (dep->kind == "model") dep_type = AssetType::Model;
            else if (dep->kind == "material_recipe") dep_type = AssetType::MaterialRecipe;
            else if (dep->kind == "material_data") dep_type = AssetType::MaterialData;
            else if (dep->kind == "texture") dep_type = AssetType::Texture;
            if (dep_type == AssetType::Unknown)
            {
                error = AnsiString("unsupported impostor dependency kind: ") + dep->kind;
                return false;
            }
            AssetID dep_id;
            AnsiString dep_owner_name;
            if (!ResolveAssetID(dep->uri, dep_type, source_rel, mount, mounts, dep_id,
                                error, &dep_owner_name))
            {
                error = AnsiString("impostor dependency[") + AnsiString::numberOf(static_cast<uint>(i))
                      + "] cannot resolve: " + error;
                return false;
            }
            MountWork *dep_mount = FindMount(mounts, dep_owner_name);
            if (!dep_mount)
                dep_mount = &mount;
            AssetIndexEntry dep_entry;
            if (!dep_mount->index.FindByID(dep_id, dep_entry) || dep_entry.type != dep_type)
            {
                error = AnsiString("impostor dependency is absent from index: ") + dep->uri;
                return false;
            }
            const U8String dep_rel = dep_entry.HasSourceFile()
                ? dep_entry.source_file : dep_entry.physical_path;
            const OSString dep_path = hgl::filesystem::JoinPathWithFilename(
                dep_mount->root, ToOS(dep_rel));
            AnsiString digest;
            if (!ComputeFileContentHash(dep_path, algorithm, digest, &error))
                return false;
            const AnsiString guid = dep_id.ToString();
            if (dep->guid != guid || dep->content_hash != digest)
                out.changed = true;
            dep->guid = guid;
            dep->content_hash = digest;
        }

        ImpostorChannel required[kImpostorChannelCount];
        const int required_count = GetRequiredImpostorChannels(out.source.mode, out.source.depth, required);
        if (out.source.channels.GetCount() != required_count)
        {
            error = "impostor channel count does not match mode/depth";
            return false;
        }
        for (int i = 0; i < out.source.channels.GetCount(); ++i)
        {
            ImpostorSourceChannel *ch = out.source.channels[i];
            if (!ch || !ImpostorChannelRequired(out.source.mode, ch->channel)
                && !(ch->channel == ImpostorChannel::Depth
                     && out.source.depth == ImpostorDepthEncoding::Unorm8))
            {
                error = "impostor channel entry is invalid";
                return false;
            }
            if (ch->storage == ImpostorStorageKind::Atlas2D)
            {
                if (ch->atlas_columns == 0u || ch->atlas_rows == 0u
                 || static_cast<uint64_t>(ch->atlas_columns) * ch->atlas_rows
                        < static_cast<uint64_t>(view_count))
                {
                    error = "impostor atlas grid does not cover all views";
                    return false;
                }
                AnsiString ref = ch->array_uri;
                if (StartsWithNoCase(ref, "tex2d:"))
                    ref = ref.GetSubString(6);
                AssetID atlas_id;
                AnsiString atlas_owner_name;
                if (!ResolveAssetID(ref, AssetType::Texture, source_rel, mount, mounts,
                                    atlas_id, error, &atlas_owner_name))
                {
                    error = AnsiString("impostor channel[") + AnsiString::numberOf(static_cast<uint>(i))
                          + "] atlas texture cannot resolve: " + error;
                    return false;
                }
                MountWork *atlas_mount = FindMount(mounts, atlas_owner_name);
                if (!atlas_mount)
                {
                    error = "impostor atlas texture owner mount is absent";
                    return false;
                }
                AssetIndexEntry atlas_entry;
                if (!atlas_mount->index.FindByID(atlas_id, atlas_entry)
                 || atlas_entry.type != AssetType::Texture)
                {
                    error = "impostor atlas texture is absent from index";
                    return false;
                }
                const OSString atlas_path = hgl::filesystem::JoinPathWithFilename(
                    atlas_mount->root, ToOS(atlas_entry.physical_path));
                ValueArray<uint8_t> atlas_bytes;
                if (!ReadWholeFile(atlas_path, atlas_bytes, error))
                    return false;
                TextureFileHeader atlas_header{};
                VkFormat atlas_format = VK_FORMAT_UNDEFINED;
                uint32 atlas_zero = 0u, atlas_total = 0u;
                const uint64_t expected_atlas_width = static_cast<uint64_t>(out.source.width)
                    * ch->atlas_columns;
                const uint64_t expected_atlas_height = static_cast<uint64_t>(out.source.height)
                    * ch->atlas_rows;
                if (!DecodeTexture2DFromFileBytes(atlas_bytes.GetData(), atlas_bytes.GetCount(),
                        atlas_header, atlas_format, atlas_zero, atlas_total)
                 || atlas_header.layers != 1u || atlas_header.mipmaps != 1u
                 || atlas_header.width != expected_atlas_width
                 || atlas_header.height != expected_atlas_height
                 || atlas_format != PF_RGBA8UN
                 || atlas_zero < expected_atlas_width * expected_atlas_height * 4u
                 || static_cast<uint64_t>(atlas_bytes.GetCount()) <
                    static_cast<uint64_t>(TextureFileHeaderLength) + atlas_zero)
                {
                    error = "impostor atlas texture must be single-layer single-mip RGBA8UN with "
                            "complete grid dimensions cell size * atlas_columns/rows";
                    return false;
                }
                AnsiString atlas_digest;
                if (!ComputeFileContentHash(atlas_path, algorithm, atlas_digest, &error))
                {
                    error = AnsiString("impostor atlas texture hash failed: ") + error;
                    return false;
                }
                const AnsiString atlas_guid = atlas_entry.id.ToString();
                const bool metadata_changed = ch->array_guid != atlas_guid
                    || ch->format != "RGBA8UN"
                    || ch->width != out.source.width || ch->height != out.source.height
                    || ch->mipmaps != 1u || ch->mip_policy != "source"
                    || ch->layer_count != static_cast<uint32_t>(view_count)
                    || ch->layers.GetCount() != view_count;
                if (metadata_changed)
                    out.changed = true;
                ch->array_guid = atlas_guid;
                ch->format = "RGBA8UN";
                ch->width = out.source.width;
                ch->height = out.source.height;
                ch->mipmaps = 1u;
                ch->mip_policy = "source";
                ch->layer_count = static_cast<uint32_t>(view_count);
                for (int l = 0; l < ch->layers.GetCount(); ++l)
                    if (ch->layers[l]
                     && (ch->layers[l]->guid != atlas_guid
                      || ch->layers[l]->content_hash != atlas_digest))
                        out.changed = true;
                ch->layers.Clear();
                for (int l = 0; l < view_count; ++l)
                {
                    ImpostorSourceLayerRef *dst = ch->layers.Create();
                    dst->guid = atlas_guid;
                    dst->content_hash = atlas_digest;
                }
            }
            else
            {
                AnsiString ref = ch->array_uri;
                if (StartsWithNoCase(ref, "texarray:"))
                    ref = ref.GetSubString(9);
                AssetID array_id;
                AnsiString array_owner_name;
                if (!ResolveAssetID(ref, AssetType::TextureArray, source_rel, mount, mounts,
                                    array_id, error, &array_owner_name))
                {
                    error = AnsiString("impostor channel[") + AnsiString::numberOf(static_cast<uint>(i))
                          + "] array cannot resolve: " + error;
                    return false;
                }
                MountWork *array_mount = FindMount(mounts, array_owner_name);
                if (!array_mount)
                {
                    error = "impostor channel array owner mount is absent";
                    return false;
                }
                AssetIndexEntry array_entry;
                if (!array_mount->index.FindByID(array_id, array_entry)
                    || array_entry.type != AssetType::TextureArray)
                {
                    error = "impostor channel array is absent from index";
                    return false;
                }
                TextureArraySpec array_spec;
                if (!LoadImpostorArraySpec(*array_mount, array_entry, array_spec, error))
                    return false;
                const AnsiString array_guid = array_entry.id.ToString();
                const AnsiString expected_format = GetImpostorChannelAssetFormat(ch->channel);
                if (array_spec.width != out.source.width || array_spec.height != out.source.height)
                {
                    error = "impostor channel array dimensions do not match asset dimensions";
                    return false;
                }
                if (array_spec.format != expected_format)
                {
                    error = AnsiString("impostor channel array format mismatch: expected ")
                          + expected_format + ", got " + array_spec.format;
                    return false;
                }
                if (array_spec.layers.GetCount() != view_count)
                {
                    error = "impostor channel array layer count does not match view count";
                    return false;
                }

                const bool metadata_changed = ch->array_guid != array_guid
                    || ch->format != array_spec.format
                    || ch->width != array_spec.width || ch->height != array_spec.height
                    || ch->mipmaps != array_spec.mipmaps
                    || ch->mip_policy != array_spec.mip_policy
                    || ch->layer_count != static_cast<uint32_t>(view_count)
                    || ch->layers.GetCount() != view_count;
                if (metadata_changed)
                    out.changed = true;
                ch->array_guid = array_guid;
                ch->format = array_spec.format;
                ch->width = array_spec.width;
                ch->height = array_spec.height;
                ch->mipmaps = array_spec.mipmaps;
                ch->mip_policy = array_spec.mip_policy;
                ch->layer_count = static_cast<uint32_t>(view_count);

                ManagedArray<ImpostorSourceLayerRef> new_layers;
                for (int l = 0; l < array_spec.layers.GetCount(); ++l)
                {
                    const TextureArrayLayerSpec *layer = array_spec.layers[l];
                    AssetID layer_id;
                    if (!layer || layer->guid.IsEmpty()
                     || !hgl::asset::AssetID::Parse(layer->guid, layer_id))
                    {
                        error = "impostor channel array layer GUID is missing/invalid; run AssetBakeTool --sync-texarray first";
                        return false;
                    }
                    AssetIndexEntry texture_entry;
                    MountWork *texture_mount = nullptr;
                    if (!FindAssetEntryByID(mounts, layer_id, AssetType::Texture,
                                            texture_entry, texture_mount))
                    {
                        error = "impostor channel array layer texture is absent from index";
                        return false;
                    }
                    const OSString texture_path = hgl::filesystem::JoinPathWithFilename(
                        texture_mount->root, ToOS(texture_entry.physical_path));
                    AnsiString layer_digest;
                    if (!ComputeFileContentHash(texture_path, algorithm, layer_digest, &error))
                    {
                        error = AnsiString("impostor channel array layer hash failed: ") + error;
                        return false;
                    }
                    if (!layer->content_hash.IsEmpty() && layer->content_hash != layer_digest)
                    {
                        error = "texture array layer content hash is stale; run AssetBakeTool --sync-texarray first";
                        return false;
                    }
                    if (l < ch->layers.GetCount()
                     && (ch->layers[l]->guid != layer->guid
                      || ch->layers[l]->content_hash != layer_digest))
                        out.changed = true;
                    ImpostorSourceLayerRef *dst = new_layers.Create();
                    dst->guid = layer->guid;
                    dst->content_hash = layer_digest;
                }
                ch->layers.Clear();
                for (int l = 0; l < new_layers.GetCount(); ++l)
                {
                    ImpostorSourceLayerRef *dst = ch->layers.Create();
                    dst->guid = new_layers[l]->guid;
                    dst->content_hash = new_layers[l]->content_hash;
                }
            }
            AnsiString channel_hash;
            if (!ComputeImpostorChannelHash(*ch, algorithm, channel_hash, error))
                return false;
            if (ch->content_hash != channel_hash)
                out.changed = true;
            ch->content_hash = channel_hash;
        }

        const AnsiString old_source_hash = out.source.content_hash;
        AnsiString computed_hash;
        if (!hgl::scene::impostor::ComputeImpostorAssetContentHash(
                out.source, mount.hash_algorithm, computed_hash, &error))
            return false;
        out.source.content_hash = computed_hash;
        if (old_source_hash != computed_hash)
            out.changed = true;
        AnsiString validate_error;
        if (!ValidateImpostorSourceData(out.source, true, &validate_error))
        {
            error = AnsiString("impostor source validation failed: ") + validate_error;
            return false;
        }
        return true;
    }

    bool SyncImpostorAssets(const Options &options, MountWorkArray &mounts, AnsiString &error)
    {
        int checked = 0, written = 0, failed = 0;
        for (int m = 0; m < mounts.GetCount(); ++m)
        {
            MountWork *mount = mounts[m];
            if (!mount)
                continue;
            ManagedArray<AssetIndexEntry> entries;
            mount->index.GetEntriesByType(AssetType::Impostor, entries);
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const AssetIndexEntry &entry = *entries[i];
                const U8String source_rel = entry.is_baked && entry.HasSourceFile()
                    ? entry.source_file : entry.physical_path;
                if (!ToAnsi(source_rel).EndsWith(".impostor.toml"))
                    continue;
                ++checked;
                PreparedImpostor prepared;
                AnsiString item_error;
                if (!PrepareImpostorAsset(*mount, mounts, entry, source_rel, prepared, item_error))
                {
                    GLogError(u8"Impostor 同步失败 [%s/%s]: %s",
                              mount->name.c_str(), ToAnsi(source_rel).c_str(), item_error.c_str());
                    ++failed;
                    continue;
                }
                if (!prepared.changed)
                    continue;
                if (options.check_impostor)
                {
                    GLogError(u8"Impostor 工具字段过期 [%s]: %s",
                              mount->name.c_str(), ToAnsi(source_rel).c_str());
                    ++failed;
                    continue;
                }
                if (options.dry_run)
                {
                    GLogInfo(u8"[dry-run] 将同步 Impostor 工具字段: %s", ToAnsi(source_rel).c_str());
                    ++written;
                    continue;
                }
                const AnsiString text = serialize::SaveToTomlText(prepared.source);
                if (text.IsEmpty() || !WriteWholeFile(
                        hgl::filesystem::JoinPathWithFilename(mount->root, ToOS(source_rel)),
                        text.c_str(), static_cast<uint32_t>(text.Length()), item_error))
                {
                    GLogError(u8"Impostor 规约写回失败: %s (%s)", ToAnsi(source_rel).c_str(), item_error.c_str());
                    ++failed;
                    continue;
                }
                ++written;
            }
        }
        GLogInfo(u8"Impostor 同步完成: checked=%d written=%d failed=%d check_only=%d",
                 checked, written, failed, options.check_impostor ? 1 : 0);
        if (failed > 0)
            error = "impostor asset synchronization failed";
        return failed == 0;
    }

    bool BakeOne(const Options &options, MountWork &mount, MountWorkArray &mounts,
                 UnorderedMap<AnsiString, AnsiString> &recipe_names,
                 const AssetIndexEntry &entry, BakeSummary &summary,
                 ValueArray<AssetID> &baked_ids)
    {
        OSString source_rel;
        OSString output_rel;
        AssetType type = AssetType::Unknown;
        if (!GetBakePaths(entry, source_rel, output_rel, type))
            return true;

        ++summary.considered;
        const OSString source_path =
            hgl::filesystem::JoinPathWithFilename(mount.root, source_rel);
        const OSString output_path =
            hgl::filesystem::JoinPathWithFilename(mount.root, output_rel);

        if (!hgl::filesystem::FileCanRead(source_path))
        {
            GLogError(u8"源文件不存在: %ls", source_path.c_str());
            ++summary.failed;
            return false;
        }
        const uint64 source_size = entry.is_baked
            ? entry.observed_source_size : entry.size;
        const uint64 source_mtime = entry.is_baked
            ? entry.observed_source_mtime : entry.mtime;

        AnsiString error;
        const AnsiString current_fingerprint = CurrentSchemaFingerprint(type);
        const AnsiString current_step(CurrentBakeStep(type));
        const AnsiString current_version(kAssetBakeProcessorVersion);
        bool stale = options.force || !entry.is_baked || !entry.HasSourceFile()
                  || !hgl::filesystem::FileExist(output_path)
                  || entry.source_size != source_size
                  || entry.source_mtime != source_mtime
                  || entry.bake_time < source_mtime
                  || !entry.HasSchemaFingerprint()
                  || entry.schema_fingerprint != current_fingerprint
                  || !entry.HasProcessorVersion()
                  || entry.processor_version != current_version
                  || !entry.HasBakeStep()
                  || entry.bake_step != current_step;

        AnsiString source_hash;
        if (options.verify_hash)
        {
            util::hash::Algorithm algorithm;
            if (!ResolveHashAlgorithm(mount.hash_algorithm, algorithm, error)
                || !ComputeFileContentHash(source_path, algorithm, source_hash, &error))
            {
                GLogError(u8"源文件哈希失败: %ls (%s)", source_path.c_str(), error.c_str());
                ++summary.failed;
                return false;
            }
            if (!entry.HasSourceHash() || entry.source_hash != source_hash)
                stale = true;
        }

        PreparedTextureArray array_prepared;
        if (type == AssetType::TextureArray)
        {
            const U8String array_source_rel = ToU8String(source_rel);
            if (!PrepareTextureArray(mount, mounts, entry, array_source_rel, array_prepared, error))
            {
                GLogError(u8"数组依赖校验失败: %ls (%s)", source_path.c_str(), error.c_str());
                ++summary.failed;
                return false;
            }
            if (array_prepared.changed)
            {
                error = "texture array tool fields are stale; run AssetBakeTool --sync-texarray first";
                GLogError(u8"数组烘焙源过期: %ls (%s)", source_path.c_str(), error.c_str());
                ++summary.failed;
                return false;
            }
        }
        PreparedImpostor impostor_prepared;
        if (type == AssetType::Impostor)
        {
            const U8String impostor_source_rel = ToU8String(source_rel);
            if (!PrepareImpostorAsset(mount, mounts, entry, impostor_source_rel,
                                      impostor_prepared, error))
            {
                GLogError(u8"Impostor 依赖校验失败: %ls (%s)", source_path.c_str(), error.c_str());
                ++summary.failed;
                return false;
            }
            if (impostor_prepared.changed)
            {
                error = "impostor asset tool fields are stale; run AssetBakeTool --sync-impostor first";
                GLogError(u8"Impostor 烘焙源过期: %ls (%s)", source_path.c_str(), error.c_str());
                ++summary.failed;
                return false;
            }
        }

        if (!stale)
        {
            ++summary.skipped;
            return true;
        }

        if (entry.is_baked && !options.force)
            GLogInfo(u8"烘焙源已变化: %ls source_size=%llu/%llu source_mtime=%llu/%llu bake_time=%llu",
                     source_rel.c_str(),
                     static_cast<unsigned long long>(source_size),
                     static_cast<unsigned long long>(entry.source_size),
                     static_cast<unsigned long long>(source_mtime),
                     static_cast<unsigned long long>(entry.source_mtime),
                     static_cast<unsigned long long>(entry.bake_time));

        if (options.dry_run)
        {
            GLogInfo(u8"[dry-run] 将烘焙 %ls -> %ls", source_path.c_str(), output_path.c_str());
            ++summary.baked;
            return true;
        }

        bool ok = false;
        if (type == AssetType::Model)
        {
            serialize::Value root;
            ValueArray<uint8_t> bytes;
            ModelPackHeader header{};
            ValueArray<uint8_t> payload;
            if (ParseModelToml(source_path, root, bytes, error)
                && BuildModelPackPayload(root, ToU8String(source_rel), mount,
                                         mounts, header, payload, error))
                ok = WriteModelMiniPack(output_path, header, payload, error);
        }
        else if (type == AssetType::MaterialRecipe)
        {
            ok = BakeRecipe(mount, mounts, recipe_names, ToU8String(source_rel),
                            output_path, error);
        }
        else if (type == AssetType::MaterialData)
        {
            ok = BakeMaterialData(mount, ToU8String(source_rel), output_path,
                                  entry.id, error);
        }
        else if (type == AssetType::TextureArray)
        {
            ValueArray<uint8_t> bytes;
            TextureArrayBakedData decoded;
            AnsiString encode_error;
            if (!serialize::fb::EncodeToFlatBuffers(bytes, array_prepared.baked)
                || !serialize::fb::VerifyAndDecodeFlatBuffers(
                       bytes.GetData(), static_cast<size_t>(bytes.GetCount()), decoded)
                || decoded.id != array_prepared.baked.id
                || decoded.layers.GetCount() != array_prepared.baked.layers.GetCount())
            {
                error = "texture array FlatBuffers verification failed";
            }
            else if (WriteWholeFile(output_path, bytes.GetData(),
                                    static_cast<uint32_t>(bytes.GetCount()), error))
            {
                ok = true;
            }
        }
        else if (type == AssetType::Impostor)
        {
            ImpostorBakedData baked;
            ValueArray<uint8_t> bytes;
            if (!BuildImpostorBakedData(impostor_prepared.source, baked, &error)
                || !EncodeImpostorBakedData(baked, bytes, &error))
            {
                error = AnsiString("impostor bake failed: ") + error;
            }
            else if (WriteWholeFile(output_path, bytes.GetData(),
                                    static_cast<uint32_t>(bytes.GetCount()), error))
            {
                ok = true;
            }
        }

        if (!ok)
        {
            GLogError(u8"烘焙失败: %ls (%s)", source_path.c_str(), error.c_str());
            ++summary.failed;
            return false;
        }

        ++summary.baked;
        baked_ids.Add(entry.id);
        GLogInfo(u8"已烘焙: %ls -> %ls", source_path.c_str(), output_path.c_str());
        return true;
    }

    bool RefreshManifest(const Options &options, MountWork &mount,
                         const ValueArray<AssetID> &baked_ids, AnsiString &error)
    {
        UpdatePackOptions update;
        update.root = mount.root;
        update.compute_hash = options.verify_hash;
        update.write_id = false;
        update.check_only = false;
        UpdatePackResult result;
        if (!UpdatePack(update, result, nullptr, &error))
            return false;

        {
            ManagedArray<AssetIndexEntry> entries;
            result.new_table.GetAllEntries(entries);
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                AssetIndexEntry entry = *entries[i];
                if (!entry.is_baked || !entry.HasSourceFile())
                    continue;

                // 只有本轮真正成功写出产物的资产才能提交 stamp；
                // 失败、--dry-run 或被 --only-* 排除的条目保持原状。
                bool succeeded = false;
                for (int k = 0; k < baked_ids.GetCount(); ++k)
                {
                    if (entry.id == baked_ids[k])
                    {
                        succeeded = true;
                        break;
                    }
                }
                if (!succeeded)
                    continue;

                const OSString source_path =
                    hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(entry.source_file));
                if (!hgl::filesystem::FileCanRead(source_path))
                {
                    error = AnsiString("bake source disappeared: ") + ToAnsi(source_path);
                    return false;
                }
                entry.source_size = entry.observed_source_size;
                entry.source_mtime = entry.observed_source_mtime;
                entry.bake_time = entry.mtime;
                entry.schema_fingerprint = CurrentSchemaFingerprint(entry.type);
                entry.processor_version = kAssetBakeProcessorVersion;
                entry.bake_step = CurrentBakeStep(entry.type);
                if (options.verify_hash)
                {
                    util::hash::Algorithm algorithm;
                    if (!ResolveHashAlgorithm(result.canonical_algo, algorithm, error)
                        || !ComputeFileContentHash(source_path, algorithm,
                                                  entry.source_hash, &error))
                        return false;
                }
                else
                    entry.source_hash.Clear();
                result.new_table.AddOrUpdate(entry);
            }
        }

        AssetManifestInfo info = result.old_manifest;
        return WritePackManifest(mount.root, result.new_table, info,
                                 result.canonical_algo, &error);
    }

    bool AnsiEndsWithNoCase(const AnsiString &text, const char *suffix)
    {
        const int suffix_len = static_cast<int>(strlen(suffix));
        if (suffix_len <= 0 || text.Length() < suffix_len)
            return false;
        return EqualNoCase(text.c_str() + text.Length() - suffix_len, suffix, suffix_len);
    }

    uint16_t ClampU16(uint32_t value)
    {
        return value > 0xFFFFu ? static_cast<uint16_t>(0xFFFFu) : static_cast<uint16_t>(value);
    }

    bool ReadTextureSummaryEntry(const OSString &path, const AssetID &id,
                                 TextureSummaryEntry &out, AnsiString &error)
    {
        out = TextureSummaryEntry{};
        hgl::io::OpenFileInputStream input(path);
        if (!input)
        {
            error = "cannot open texture file";
            return false;
        }
        const int64 file_size = input->GetSize();
        if (file_size < static_cast<int64>(TextureFileHeaderLength))
        {
            error = "texture file smaller than header";
            return false;
        }
        uint8_t raw_header[TextureFileHeaderLength] = {};
        if (input->Read(raw_header, TextureFileHeaderLength) != TextureFileHeaderLength)
        {
            error = "cannot read texture header";
            return false;
        }
        TextureFileHeader header{};
        memcpy(&header, raw_header, sizeof(header));

        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32 zero_bytes = 0;
        uint32 total_bytes = 0;
        if (!DecodeTexture2DFromHeaderBytes(header, format, zero_bytes, total_bytes)
            || total_bytes == 0)
        {
            error = "invalid texture header";
            return false;
        }
        if (file_size < static_cast<int64>(TextureFileHeaderLength)
                       + static_cast<int64>(total_bytes))
        {
            error = "texture pixel data truncated";
            return false;
        }

        uint32 tail_offset = 0;
        uint32 tail_size = 0;
        if (!ComputeTexture2DTailMip(header.pixel_format, header.width, header.height,
                                     zero_bytes, total_bytes, header.mipmaps,
                                     tail_offset, tail_size))
        {
            error = "texture mip chain size inconsistent";
            return false;
        }

        out.id = id;
        out.view_type = header.type;
        out.mipmaps = header.mipmaps;
        out.reserved = 0;
        out.width = header.width;
        out.height = header.height;
        out.depth_or_layers = header.layers;
        out.pixel_format = header.pixel_format;
        out.payload_bytes = total_bytes;
        out.tail_mip_offset = tail_offset;
        out.tail_mip_size = tail_size;
        return true;
    }

    bool ReadModelSummaryEntry(const ValueArray<uint8_t> &bytes, const AssetID &id,
                               ModelSummaryEntry &out, AnsiString &error)
    {
        out = ModelSummaryEntry{};
        const uint8_t *b = bytes.GetData();
        const int64 total = bytes.GetCount();
        if (!b || total < 20 || memcmp(b, "MiniPack", 8) != 0)
        {
            error = "bad MiniPack magic";
            return false;
        }
        const uint32 info_size = static_cast<uint32>(b[8]) | (static_cast<uint32>(b[9]) << 8)
            | (static_cast<uint32>(b[10]) << 16) | (static_cast<uint32>(b[11]) << 24);
        const uint32 count = static_cast<uint32>(b[16]) | (static_cast<uint32>(b[17]) << 8)
            | (static_cast<uint32>(b[18]) << 16) | (static_cast<uint32>(b[19]) << 24);
        if (count < 2 || count > 32)
        {
            error = "unexpected MiniPack entry count";
            return false;
        }
        const int64 data_start = 12 + static_cast<int64>(info_size);
        if (data_start < 20 || data_start > total)
        {
            error = "MiniPack info range invalid";
            return false;
        }

        if (20 + static_cast<int64>(count) > total)
        {
            error = "MiniPack name table truncated";
            return false;
        }
        int name_offsets[32] = {};
        int64 pos = 20 + count;
        const uint8_t *header_ptr = nullptr;
        uint32 header_len = 0;
        const uint8_t *payload_ptr = nullptr;
        uint32 payload_len = 0;
        for (uint32 i = 0; i < count; ++i)
        {
            const int name_len = b[20 + i];
            if (pos + name_len + 1 > total)
            {
                error = "MiniPack names truncated";
                return false;
            }
            const char *name = reinterpret_cast<const char *>(b + pos);
            if (name_len == 15 && memcmp(name, "ModelPackHeader", 15) == 0)
                name_offsets[i] = 1;
            else if (name_len == 12 && memcmp(name, "ModelPayload", 12) == 0)
                name_offsets[i] = 2;
            else
                name_offsets[i] = 0;
            pos += name_len + 1;
        }
        if (pos + static_cast<int64>(count) * 8 > total)
        {
            error = "MiniPack directory truncated";
            return false;
        }
        const uint8_t *dir = b + pos;
        for (uint32 i = 0; i < count; ++i)
        {
            if (name_offsets[i] == 0)
                continue;
            const uint32 offset = static_cast<uint32>(dir[i * 4]) | (static_cast<uint32>(dir[i * 4 + 1]) << 8)
                | (static_cast<uint32>(dir[i * 4 + 2]) << 16) | (static_cast<uint32>(dir[i * 4 + 3]) << 24);
            const uint32 length = static_cast<uint32>(dir[count * 4 + i * 4])
                | (static_cast<uint32>(dir[count * 4 + i * 4 + 1]) << 8)
                | (static_cast<uint32>(dir[count * 4 + i * 4 + 2]) << 16)
                | (static_cast<uint32>(dir[count * 4 + i * 4 + 3]) << 24);
            const int64 begin = data_start + offset;
            if (begin < 0 || begin + length > total)
            {
                error = "MiniPack entry range invalid";
                return false;
            }
            if (name_offsets[i] == 1) { header_ptr = b + begin; header_len = length; }
            else { payload_ptr = b + begin; payload_len = length; }
        }
        if (!header_ptr || !payload_ptr || header_len < sizeof(ModelPackHeader) || payload_len == 0)
        {
            error = "MiniPack missing ModelPackHeader/ModelPayload";
            return false;
        }

        ModelPackView view;
        ModelPackDiagnostic diag;
        if (!ParseModelPack(header_ptr, header_len, payload_ptr, payload_len, view, &diag))
        {
            error = AnsiString("model pack invalid: ") + GetModelPackErrorName(diag.code);
            return false;
        }

        out.id = id;
        if (view.bounds_summary)
        {
            const PackedModelBoundsSummary &bnd = *view.bounds_summary;
            for (int k = 0; k < 3; ++k)
            {
                out.local_aabb_min[k] = bnd.aabb_min[k];
                out.local_aabb_max[k] = bnd.aabb_max[k];
                out.sphere_center[k] = bnd.sphere_center[k];
            }
            out.sphere_radius = bnd.sphere_radius;
            out.flags |= kModelSummaryFlagHasBounds;
        }
        out.geometry_count = ClampU16(view.geometry_count);
        out.material_count = ClampU16(view.material_count);
        out.skeleton_count = ClampU16(view.skeleton_ref_count);
        out.anim_count = ClampU16(view.anim_ref_count);
        if (out.skeleton_count > 0) out.flags |= kModelSummaryFlagHasSkeleton;
        if (out.anim_count > 0) out.flags |= kModelSummaryFlagHasAnimation;
        return true;
    }

    OSString ResolveModelSummaryPath(const MountWork &mount, const AssetIndexEntry &entry)
    {
        OSString source_rel, output_rel;
        AssetType type = AssetType::Unknown;
        if (GetBakePaths(entry, source_rel, output_rel, type) && type == AssetType::Model)
        {
            const OSString candidate =
                hgl::filesystem::JoinPathWithFilename(mount.root, output_rel);
            if (hgl::filesystem::FileCanRead(candidate))
                return candidate;
        }
        const OSString physical_candidate =
            hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(entry.physical_path));
        if (hgl::filesystem::FileCanRead(physical_candidate))
            return physical_candidate;
        return OSString();
    }

    bool BuildPackSummary(const Options &options, MountWork &mount, AnsiString &error)
    {
        ManagedArray<AssetIndexEntry> entries;
        mount.index.GetAllEntries(entries);

        ValueArray<TextureSummaryEntry> textures;
        ValueArray<ModelSummaryEntry> models;
        int skipped_textures = 0;
        int skipped_models = 0;
        uint64 total_pixels = 0;
        uint64 total_payload_bytes = 0;

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            const AssetIndexEntry &entry = *entries[i];
            if (entry.id.IsZero())
                continue;

            if (entry.type == AssetType::Texture)
            {
                const AnsiString relative = ToAnsi(entry.physical_path);
                if (!AnsiEndsWithNoCase(relative, ".Tex2D"))
                    continue;
                const OSString path =
                    hgl::filesystem::JoinPathWithFilename(mount.root, ToOS(entry.physical_path));
                TextureSummaryEntry row{};
                AnsiString row_error;
                if (!ReadTextureSummaryEntry(path, entry.id, row, row_error))
                {
                    GLogWarning(u8"摘要跳过纹理 %s: %s", relative.c_str(), row_error.c_str());
                    ++skipped_textures;
                    continue;
                }
                total_pixels += static_cast<uint64>(row.width) * row.height;
                total_payload_bytes += row.payload_bytes;
                textures.Add(row);
            }
            else if (entry.type == AssetType::Model)
            {
                const OSString path = ResolveModelSummaryPath(mount, entry);
                if (path.IsEmpty())
                {
                    GLogWarning(u8"摘要跳过模型（未找到已烘焙 .model）: %s",
                                ToAnsi(entry.physical_path).c_str());
                    ++skipped_models;
                    continue;
                }
                ValueArray<uint8_t> bytes;
                AnsiString read_error;
                if (!ReadWholeFile(path, bytes, read_error))
                {
                    GLogWarning(u8"摘要跳过模型 %ls: %s", path.c_str(), read_error.c_str());
                    ++skipped_models;
                    continue;
                }
                ModelSummaryEntry row{};
                AnsiString row_error;
                if (!ReadModelSummaryEntry(bytes, entry.id, row, row_error))
                {
                    GLogWarning(u8"摘要跳过模型 %ls: %s", path.c_str(), row_error.c_str());
                    ++skipped_models;
                    continue;
                }
                models.Add(row);
            }
        }

        SortTextureSummaryEntries(textures);
        SortModelSummaryEntries(models);

        GLogInfo(u8"摘要索引统计 [%s]: textures=%d models=%d skipped_tex=%d skipped_model=%d total_pixels=%llu payload_bytes=%llu",
                 mount.name.c_str(), textures.GetCount(), models.GetCount(),
                 skipped_textures, skipped_models,
                 static_cast<unsigned long long>(total_pixels),
                 static_cast<unsigned long long>(total_payload_bytes));

        if (options.dry_run)
            return true;

        ValueArray<uint8_t> bytes;
        PackSummaryError pack_error = PackSummaryError::Ok;
        if (!BuildPackSummaryBytes(textures, models, hgl::GetUnixTimestampSec(),
                                   bytes, &pack_error))
        {
            error = AnsiString("pack summary build failed: ") + GetPackSummaryErrorName(pack_error);
            return false;
        }

        const OSString output =
            hgl::filesystem::JoinPathWithFilename(mount.root, OS_TEXT(".asset_summary.bin"));
        if (!WriteWholeFile(output, bytes.GetData(),
                            static_cast<uint32_t>(bytes.GetCount()), error))
            return false;

        GLogInfo(u8"摘要索引已写出: %ls (%d bytes)",
                 output.c_str(), bytes.GetCount());
        return true;
    }

    bool BakeMount(const Options &options, MountWorkArray &mounts,
                   MountWork &mount, BakeSummary &summary, AnsiString &error)
    {
        UnorderedMap<AnsiString, AnsiString> recipe_names;
        if (!BuildRecipeNameIndex(mounts, recipe_names, error))
            return false;

        ManagedArray<AssetIndexEntry> entries;
        mount.index.GetAllEntries(entries);
        const int baked_before = summary.baked;
        ValueArray<AssetID> baked_ids;
        bool success = true;
        for (int i = 0; i < entries.GetCount(); ++i)
        {
            if (options.only_texarray && entries[i]->type != AssetType::TextureArray)
                continue;
            if (options.only_impostor && entries[i]->type != AssetType::Impostor)
                continue;
            if (!BakeOne(options, mount, mounts, recipe_names, *entries[i], summary, baked_ids))
                success = false;
        }

        // 即便同一挂载里有别的资产失败，本轮已成功写出的资产也必须提交自己的 stamp，
        // 否则下次会把它们无谓地重烘一遍。
        if (!options.dry_run && summary.baked > baked_before)
        {
            if (!RefreshManifest(options, mount, baked_ids, error))
                return false;
            AssetIndexTable refreshed;
            AssetManifestInfo manifest;
            bool found = false;
            if (!LoadPackManifest(mount.root, refreshed, manifest, found, &error) || !found)
                return false;
            mount.index.CopyFrom(refreshed);
        }
        if (success)
        {
            if (!BuildPackSummary(options, mount, error))
                success = false;
        }
        return success;
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("AssetBakeTool"));
    Options options;
    if (!ParseOptions(argc, argv, options))
    {
        PrintUsage();
        const AnsiString first_arg = argc > 1 ? AnsiString(argv[1]) : AnsiString();
        return first_arg == "--help" || first_arg == "-h" ? 0 : 2;
    }

    MountWorkArray mounts;
    AnsiString error;
    if (!LoadMountIndexes(options, mounts, error))
    {
        GLogError(u8"资产挂载准备失败: %s", error.c_str());
        return 1;
    }

    if (options.sync_texarray || options.check_texarray)
    {
        const bool synced = SyncTextureArrays(options, mounts, error);
        if (!synced)
            GLogError(u8"纹理数组同步失败: %s", error.c_str());
        return synced ? 0 : 1;
    }
    if (options.sync_impostor || options.check_impostor)
    {
        const bool synced = SyncImpostorAssets(options, mounts, error);
        if (!synced)
            GLogError(u8"Impostor 同步失败: %s", error.c_str());
        return synced ? 0 : 1;
    }

    BakeSummary summary;
    bool success = true;
    for (int i = 0; i < mounts.GetCount(); ++i)
    {
        MountWork *mount = mounts[i];
        if (!mount)
            continue;
        if (!BakeMount(options, mounts, *mount, summary, error))
        {
            GLogError(u8"挂载烘焙失败: %s (%s)", mount->name.c_str(), error.c_str());
            success = false;
        }
    }

    GLogInfo(u8"AssetBakeTool 完成: assets=%d baked=%d skipped=%d failed=%d dry_run=%d",
             summary.considered, summary.baked, summary.skipped, summary.failed,
             options.dry_run ? 1 : 0);
    return success && summary.failed == 0 ? 0 : 1;
}
