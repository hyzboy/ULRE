// AssetMetaTool —— 独立资产元信息索引库的构建/校验/查询 CLI。
//
// 索引文件：<mount root>/.asset_meta_index.toml
// 设计契约见 doc/asset-metadata-contract.md。

#include "AssetMetadata.h"

#include "MountTable.h"
#include "ManifestOps.h"

#include <hgl/asset/AssetManifest.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/serialize/Value.h>
#include <hgl/time/Time.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>

#include <climits>
#include <cstdlib>
#include <cstring>

DEFINE_LOGGER_MODULE(AssetMeta)
USE_MODULE_LOGGER(AssetMeta)

namespace
{
    using namespace hgl;
    using namespace hgl::asset;
    using namespace hgl::asset::tools;

    constexpr const char *kIndexFileName = ".asset_meta_index.toml";
    constexpr int kIndexVersion = 1;
    constexpr const char *kProcessorVersion = "assetmeta-v1";
    constexpr const char *kModelContract = "model-meta-v1";
    constexpr const char *kTextureContract = "texture-meta-v1";

    struct Options
    {
        OSString mount_file = OS_TEXT("asset_mount.toml");
        bool update = false;
        bool check = false;
        bool query = false;
        AnsiString type_filter;
        bool meshlet_only = false;
        bool has_min_mips = false;
        uint32 min_mips = 0;
        AnsiString format_filter;
        AnsiString path_filter;
    };

    void PrintUsage()
    {
        GLogInfo(u8"用法: AssetMetaTool [--mount asset_mount.toml] [--update|--check|--query]");
        GLogInfo(u8"  --update        扫描挂载并增量更新 <root>/.asset_meta_index.toml（默认）");
        GLogInfo(u8"  --check         只检查索引是否与当前资产/元信息一致，不写盘");
        GLogInfo(u8"  --query         读取索引并输出条目");
        GLogInfo(u8"  查询过滤: --type model|tex --meshlet --min-mips N --format FMT --path SUBSTR");
    }

    bool ParseOptions(const int argc, char **argv, Options &out)
    {
        for (int i = 1; i < argc; ++i)
        {
            const AnsiString arg(argv[i]);
            if (arg == "--mount")
            {
                if (++i >= argc) return false;
                out.mount_file = ToOSString(argv[i]);
            }
            else if (arg == "--update") out.update = true;
            else if (arg == "--check") out.check = true;
            else if (arg == "--query") out.query = true;
            else if (arg == "--type")
            {
                if (++i >= argc) return false;
                out.type_filter = argv[i];
            }
            else if (arg == "--meshlet") out.meshlet_only = true;
            else if (arg == "--min-mips")
            {
                if (++i >= argc) return false;
                out.has_min_mips = true;
                out.min_mips = static_cast<uint32>(strtoul(argv[i], nullptr, 10));
            }
            else if (arg == "--format")
            {
                if (++i >= argc) return false;
                out.format_filter = argv[i];
            }
            else if (arg == "--path")
            {
                if (++i >= argc) return false;
                out.path_filter = argv[i];
            }
            else if (arg == "--help" || arg == "-h")
                return false;
            else
            {
                GLogError(u8"未知参数: %s", arg.c_str());
                return false;
            }
        }
        if (!out.update && !out.check && !out.query)
            out.update = true;
        return true;
    }

    bool EndsWithNoCase(const AnsiString &text, const char *suffix)
    {
        const int len = static_cast<int>(strlen(suffix));
        if (len <= 0 || text.Length() < len) return false;
        return hgl::stricmp(text.c_str() + text.Length() - len, suffix) == 0;
    }

    AnsiString ToAnsi(const U8String &s)
    {
        return AnsiString(reinterpret_cast<const char *>(s.c_str()), s.Length());
    }

    bool ReadWholeFile(const OSString &path, ValueArray<uint8_t> &out, AnsiString &error)
    {
        out.Clear();
        hgl::io::OpenFileInputStream input(path);
        if (!input) { error = "cannot open file"; return false; }
        const int64 size = input->GetSize();
        if (size <= 0 || size > INT_MAX) { error = "invalid file size"; return false; }
        out.Resize(static_cast<int>(size));
        if (input->Read(out.GetData(), size) != size)
        {
            out.Clear();
            error = "failed to read file";
            return false;
        }
        return true;
    }

    bool WriteWholeFile(const OSString &path, const void *data, const uint32_t size, AnsiString &error)
    {
        const OSString temp = path + OS_TEXT(".tmp");
        hgl::io::OpenFileOutputStream output(temp, hgl::io::FileOpenMode::CreateTrunc);
        if (!output) { error = "cannot create temp index file"; return false; }
        if (output->Write(data, size) != size)
        {
            error = "failed to write temp index file";
            return false;
        }
        output->Close();
        hgl::filesystem::FileDelete(path);
        if (!hgl::filesystem::FileRename(path, temp))
        {
            hgl::filesystem::FileDelete(temp);
            error = "cannot replace index file";
            return false;
        }
        return true;
    }

    void AddStr(serialize::Value *table, const char *key, const AnsiString &value)
    {
        if (!value.IsEmpty())
            table->AddField(key, 0)->SetString(value);
    }

    void AddInt(serialize::Value *table, const char *key, const int64_t value)
    {
        table->AddField(key, 0)->SetInt(value);
    }

    void AddUInt(serialize::Value *table, const char *key, const uint64_t value)
    {
        table->AddField(key, 0)->SetUInt(value);
    }

    void AddDouble(serialize::Value *table, const char *key, const double value)
    {
        table->AddField(key, 0)->SetDouble(value);
    }

    void AddBool(serialize::Value *table, const char *key, const bool value)
    {
        table->AddField(key, 0)->SetBool(value);
    }

    bool GetStr(const serialize::Value *table, const char *key, AnsiString &out)
    {
        if (!table) return false;
        const serialize::Value *v = table->FindFieldExact(key);
        if (!v || !v->IsString()) return false;
        out = ToAnsi(v->GetString());
        return true;
    }

    bool GetUInt(const serialize::Value *table, const char *key, uint64 &out)
    {
        if (!table) return false;
        const serialize::Value *v = table->FindFieldExact(key);
        if (!v) return false;
        return v->GetUInt(out);
    }

    bool StatFile(const OSString &path, uint64 &size, uint64 &mtime)
    {
        size = 0;
        mtime = 0;
        if (!hgl::filesystem::FileExist(path)) return false;
        hgl::filesystem::FileInfo info{};
        if (!hgl::filesystem::GetFileInfo(path.c_str(), info)) return false;
        size = info.size;
        mtime = info.mtime;
        return true;
    }

    OSString JoinRel(const OSString &root, const U8String &rel)
    {
        return hgl::filesystem::JoinPathWithFilename(root, ToOSString(ToAnsi(rel)));
    }

    bool ReplaceSuffix(const OSString &path, const char *old_suffix, const char *new_suffix, OSString &out)
    {
        // OSString 的文本比较统一经 UTF-8；路径只含 ASCII 后缀。
        AnsiString a = ToAnsi(ToU8String(path));
        const int len = static_cast<int>(strlen(old_suffix));
        if (!EndsWithNoCase(a, old_suffix)) return false;
        const AnsiString replaced = a.GetSubString(0, a.Length() - len) + AnsiString(new_suffix);
        out = ToOSString(replaced.c_str());
        return true;
    }

    bool EntryIsModelToml(const AssetIndexEntry &entry, OSString &source_rel, OSString &observed_rel)
    {
        if (entry.is_baked && entry.HasSourceFile())
            source_rel = ToOSString(ToAnsi(entry.source_file));
        else
        {
            const AnsiString physical = ToAnsi(entry.physical_path);
            if (EndsWithNoCase(physical, ".model.toml"))
                source_rel = ToOSString(physical.c_str());
            else if (EndsWithNoCase(physical, ".model"))
            {
                OSString candidate;
                if (!ReplaceSuffix(ToOSString(physical.c_str()), ".model", ".model.toml", candidate))
                    return false;
                source_rel = candidate;
            }
            else
                return false;
        }
        if (!source_rel.IsEmpty() && EndsWithNoCase(ToAnsi(ToU8String(source_rel)), ".model.toml"))
        {
            if (!ReplaceSuffix(source_rel, ".model.toml", ".model", observed_rel))
                observed_rel.Clear();
        }
        return true;
    }

    bool EntryLooksLikeTexture(const AssetIndexEntry &entry)
    {
        return entry.type == AssetType::Texture
            && EndsWithNoCase(ToAnsi(entry.physical_path), ".Tex2D");
    }

    bool ExistingMatches(const serialize::Value *old_entry,
                         const char *step, const char *contract,
                         uint64 source_size, uint64 source_mtime,
                         uint64 observed_size, uint64 observed_mtime)
    {
        if (!old_entry) return false;
        AnsiString s_step, s_contract, s_proc;
        if (!GetStr(old_entry, "step", s_step) || s_step != step) return false;
        if (!GetStr(old_entry, "contract_fingerprint", s_contract) || s_contract != contract) return false;
        if (!GetStr(old_entry, "processor_version", s_proc) || s_proc != kProcessorVersion) return false;
        uint64 ss = 0, sm = 0, os = 0, om = 0;
        if (!GetUInt(old_entry, "source_size", ss) || ss != source_size) return false;
        if (!GetUInt(old_entry, "source_mtime", sm) || sm != source_mtime) return false;
        if (!GetUInt(old_entry, "observed_size", os) || os != observed_size) return false;
        if (!GetUInt(old_entry, "observed_mtime", om) || om != observed_mtime) return false;
        return true;
    }

    struct BuildStats
    {
        int total = 0;
        int reused = 0;
        int rebuilt = 0;
        int skipped = 0;
        int stale = 0;
        bool needs_write = false;
    };

    bool LoadExistingIndex(const OSString &index_path, serialize::Value &root,
                           UnorderedMap<AnsiString, const serialize::Value *> &by_id)
    {
        by_id.Clear();
        if (!hgl::filesystem::FileExist(index_path))
            return true;
        ValueArray<uint8_t> bytes;
        AnsiString error;
        if (!ReadWholeFile(index_path, bytes, error))
            return false;
        serialize::TomlParseError parse_error;
        if (!serialize::FromTomlText(reinterpret_cast<const char *>(bytes.GetData()),
                                     static_cast<size_t>(bytes.GetCount()), root, &parse_error))
            return false;
        const serialize::Value *entries = root.FindFieldExact("entries");
        if (!entries || !entries->IsArray()) return true;
        for (int i = 0; i < entries->GetElementCount(); ++i)
        {
            const serialize::Value *item = entries->GetElement(i);
            if (!item || !item->IsTable()) continue;
            AnsiString id_text;
            if (GetStr(item, "id", id_text))
                by_id.Add(id_text, item);
        }
        return true;
    }

    bool BuildIndexForMount(const Options &options, const MountRecord &record, BuildStats &stats, AnsiString &error)
    {
        const OSString root = record.entry.root;
        const OSString index_path = hgl::filesystem::JoinPathWithFilename(root, OS_TEXT(".asset_meta_index.toml"));

        AssetIndexTable table;
        AssetManifestInfo info;
        bool found = false;
        if (!LoadPackManifest(root, table, info, found, &error) || !found)
        {
            GLogWarning(u8"跳过无清单的挂载: %s", record.entry.name.c_str());
            return true;
        }

        serialize::Value old_root;
        UnorderedMap<AnsiString, const serialize::Value *> old_by_id;
        if (!LoadExistingIndex(index_path, old_root, old_by_id))
        {
            error = "existing index parse failed";
            return false;
        }
        int old_count = old_by_id.GetCount();
        bool mount_needs_write = false;

        serialize::Value new_root;
        new_root.SetTable();
        AddInt(&new_root, "index_version", kIndexVersion);
        AddStr(&new_root, "pack_name", record.entry.name);
        AddInt(&new_root, "updated_at", static_cast<int64>(hgl::GetUnixTimestampSec()));
        serialize::Value *entries = new_root.AddField("entries", 0);
        entries->SetArray();

        ManagedArray<AssetIndexEntry> all;
        table.GetAllEntries(all);
        for (int i = 0; i < all.GetCount(); ++i)
        {
            const AssetIndexEntry &entry = *all[i];
            const bool is_model = entry.type == AssetType::Model;
            const bool is_tex = EntryLooksLikeTexture(entry);
            if (!is_model && !is_tex)
                continue;

            ++stats.total;
            const AnsiString id_text = entry.id.ToString();
            OSString source_rel, observed_rel;
            if (is_model)
            {
                if (!EntryIsModelToml(entry, source_rel, observed_rel))
                {
                    ++stats.skipped;
                    continue;
                }
            }
            else
            {
                source_rel = ToOSString(ToAnsi(entry.physical_path));
                observed_rel = source_rel;
            }
            const OSString source_full = hgl::filesystem::JoinPathWithFilename(root, source_rel);
            const OSString observed_full = hgl::filesystem::JoinPathWithFilename(root, observed_rel);

            uint64 source_size = 0, source_mtime = 0, observed_size = 0, observed_mtime = 0;
            if (!StatFile(source_full, source_size, source_mtime))
            {
                GLogWarning(u8"跳过缺失源文件: %s", ToAnsi(entry.physical_path).c_str());
                ++stats.skipped;
                continue;
            }
            const bool has_observed_file = StatFile(observed_full, observed_size, observed_mtime);
            const char *step = is_model ? "extract_model_meta" : "extract_texture_meta";
            const char *contract = is_model ? kModelContract : kTextureContract;

            const serialize::Value *const *old_slot = old_by_id.GetValuePointerByKey(id_text);
            const serialize::Value *old_entry = old_slot ? *old_slot : nullptr;
            serialize::Value *new_entry = entries->AddElement();
            new_entry->SetTable();

            if (old_entry && ExistingMatches(old_entry, step, contract,
                                             source_size, source_mtime,
                                             has_observed_file ? observed_size : 0,
                                             has_observed_file ? observed_mtime : 0))
            {
                new_entry->CopyFrom(*old_entry);
                ++stats.reused;
                continue;
            }

            ++stats.rebuilt;
            ++stats.stale;
            stats.needs_write = true;
            mount_needs_write = true;
            AddStr(new_entry, "id", id_text);
            AddStr(new_entry, "type", AnsiString(GetAssetTypeName(entry.type)));
            AddStr(new_entry, "logical_path", ToAnsi(entry.logical_path));
            AddStr(new_entry, "physical_path", ToAnsi(entry.physical_path));
            AddStr(new_entry, "step", step);
            AddStr(new_entry, "contract_fingerprint", contract);
            AddStr(new_entry, "processor_version", kProcessorVersion);
            AddStr(new_entry, "source_file", ToAnsi(ToU8String(source_rel)));
            AddUInt(new_entry, "source_size", source_size);
            AddUInt(new_entry, "source_mtime", source_mtime);
            if (has_observed_file)
            {
                AddStr(new_entry, "observed_file", ToAnsi(ToU8String(observed_rel)));
                AddUInt(new_entry, "observed_size", observed_size);
                AddUInt(new_entry, "observed_mtime", observed_mtime);
            }

            if (is_model)
            {
                ModelMetadata meta;
                AnsiString extract_error;
                if (!ExtractModelMetadata(source_full, has_observed_file ? observed_full : OSString(),
                                          meta, extract_error))
                {
                    GLogError(u8"模型元信息提取失败 [%s]: %s", ToAnsi(entry.logical_path).c_str(), extract_error.c_str());
                    ++stats.skipped;
                    new_entry->SetTable();
                    AddStr(new_entry, "id", id_text);
                    AddStr(new_entry, "type", "model");
                    AddStr(new_entry, "extract_error", extract_error);
                    continue;
                }
                AddBool(new_entry, "has_authored", meta.has_authored);
                AddStr(new_entry, "source_gltf", meta.source_gltf);
                AddInt(new_entry, "scene_index", meta.scene_index);
                AddBool(new_entry, "meshlet_enabled", meta.meshlet_enabled);
                AddBool(new_entry, "cluster_lod", meta.cluster_lod);
                AddInt(new_entry, "lod_max_depth", meta.lod_max_depth);
                AddUInt(new_entry, "collision_primitive_count", meta.collision_primitive_count);
                AddUInt(new_entry, "collision_file_count", meta.collision_file_count);
                AddBool(new_entry, "has_observed", meta.has_observed);
                AddBool(new_entry, "has_bounds", meta.has_bounds);
                if (meta.has_bounds)
                {
                    AddDouble(new_entry, "aabb_min_x", meta.aabb_min[0]);
                    AddDouble(new_entry, "aabb_min_y", meta.aabb_min[1]);
                    AddDouble(new_entry, "aabb_min_z", meta.aabb_min[2]);
                    AddDouble(new_entry, "aabb_max_x", meta.aabb_max[0]);
                    AddDouble(new_entry, "aabb_max_y", meta.aabb_max[1]);
                    AddDouble(new_entry, "aabb_max_z", meta.aabb_max[2]);
                    AddDouble(new_entry, "sphere_center_x", meta.sphere_center[0]);
                    AddDouble(new_entry, "sphere_center_y", meta.sphere_center[1]);
                    AddDouble(new_entry, "sphere_center_z", meta.sphere_center[2]);
                    AddDouble(new_entry, "sphere_radius", meta.sphere_radius);
                }
                AddUInt(new_entry, "geometry_count", meta.geometry_count);
                AddUInt(new_entry, "material_count", meta.material_count);
                AddUInt(new_entry, "skeleton_count", meta.skeleton_count);
                AddUInt(new_entry, "anim_count", meta.anim_count);
                AddUInt(new_entry, "simple_collider_count", meta.simple_collider_count);
                AddUInt(new_entry, "collision_ref_count", meta.collision_ref_count);
            }
            else
            {
                TextureMetadata meta;
                AnsiString extract_error;
                if (!ExtractTextureMetadataAuto(source_full, meta, extract_error))
                {
                    GLogError(u8"纹理元信息提取失败 [%s]: %s", ToAnsi(entry.logical_path).c_str(), extract_error.c_str());
                    ++stats.skipped;
                    new_entry->SetTable();
                    AddStr(new_entry, "id", id_text);
                    AddStr(new_entry, "type", "tex");
                    AddStr(new_entry, "extract_error", extract_error);
                    continue;
                }
                AddBool(new_entry, "has_authored", meta.has_authored);
                AddBool(new_entry, "authored_has_format", meta.authored_has_format);
                AddStr(new_entry, "authored_format", meta.authored_format);
                AddBool(new_entry, "authored_has_width", meta.authored_has_width);
                AddUInt(new_entry, "authored_width", meta.authored_width);
                AddBool(new_entry, "authored_has_height", meta.authored_has_height);
                AddUInt(new_entry, "authored_height", meta.authored_height);
                AddBool(new_entry, "authored_has_mip_levels", meta.authored_has_mip_levels);
                AddUInt(new_entry, "authored_mip_levels", meta.authored_mip_levels);
                AddBool(new_entry, "has_observed", meta.has_observed);
                AddStr(new_entry, "format", meta.format);
                AddUInt(new_entry, "view_type", meta.view_type);
                AddUInt(new_entry, "width", meta.width);
                AddUInt(new_entry, "height", meta.height);
                AddUInt(new_entry, "depth_or_layers", meta.depth_or_layers);
                AddUInt(new_entry, "mip_levels", meta.mip_levels);
                AddUInt(new_entry, "payload_bytes", meta.payload_bytes);
                AddBool(new_entry, "format_mismatch", meta.format_mismatch);
                AddBool(new_entry, "width_mismatch", meta.width_mismatch);
                AddBool(new_entry, "height_mismatch", meta.height_mismatch);
                AddBool(new_entry, "mip_levels_mismatch", meta.mip_levels_mismatch);
            }
        }

        if (old_count != entries->GetElementCount())
        {
            mount_needs_write = true;
            ++stats.stale;
        }

        if (options.check)
            return true;

        if (!mount_needs_write && hgl::filesystem::FileExist(index_path))
            return true;

        const AnsiString text = serialize::ToTomlText(new_root);
        if (text.IsEmpty())
        {
            error = "index serialization failed";
            return false;
        }
        if (!WriteWholeFile(index_path, text.c_str(), static_cast<uint32_t>(text.Length()), error))
            return false;
        GLogInfo(u8"索引已写出: %s (entries=%d reused=%d rebuilt=%d)",
                 ToAnsi(ToU8String(index_path)).c_str(), entries->GetElementCount(),
                 stats.reused, stats.rebuilt);
        return true;
    }

    bool QueryOne(const serialize::Value *entry, const Options &options)
    {
        if (!entry || !entry->IsTable()) return false;
        AnsiString id, type, logical_path, format;
        GetStr(entry, "id", id);
        GetStr(entry, "type", type);
        GetStr(entry, "logical_path", logical_path);
        if (!options.type_filter.IsEmpty() && type != options.type_filter) return false;
        if (!options.path_filter.IsEmpty() && logical_path.FindSubStringPositionFromPosition(options.path_filter, 0) < 0) return false;
        if (options.meshlet_only)
        {
            bool meshlet = false;
            const serialize::Value *v = entry->FindFieldExact("meshlet_enabled");
            if (!v || !v->GetBool(meshlet) || !meshlet) return false;
        }
        uint64 mips = 0;
        if (options.has_min_mips)
        {
            if (!GetUInt(entry, "mip_levels", mips) || mips < options.min_mips) return false;
        }
        if (!options.format_filter.IsEmpty())
        {
            GetStr(entry, "format", format);
            if (hgl::stricmp(format.c_str(), options.format_filter.c_str()) != 0) return false;
        }
        GLogInfo(u8"%s %s %s", type.c_str(), id.c_str(), logical_path.c_str());
        return true;
    }

    bool QueryAll(const Options &options, const MountTable &mounts)
    {
        int total = 0;
        for (int i = 0; i < mounts.GetCount(); ++i)
        {
            const MountRecord *record = mounts.Get(i);
            if (!record) continue;
            const OSString index_path = hgl::filesystem::JoinPathWithFilename(
                record->entry.root, OS_TEXT(".asset_meta_index.toml"));
            if (!hgl::filesystem::FileExist(index_path)) continue;
            serialize::Value root;
            UnorderedMap<AnsiString, const serialize::Value *> by_id;
            if (!LoadExistingIndex(index_path, root, by_id)) continue;
            const serialize::Value *entries = root.FindFieldExact("entries");
            if (!entries || !entries->IsArray()) continue;
            for (int j = 0; j < entries->GetElementCount(); ++j)
            {
                if (QueryOne(entries->GetElement(j), options))
                    ++total;
            }
        }
        GLogInfo(u8"查询完成: %d 条", total);
        return true;
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("AssetMetaTool"));
    Options options;
    if (!ParseOptions(argc, argv, options))
    {
        PrintUsage();
        return 2;
    }

    MountTable mounts;
    AnsiString error;
    if (!mounts.Load(options.mount_file, &error))
    {
        GLogError(u8"挂载表读取失败: %s", error.c_str());
        return 1;
    }

    if (options.query)
    {
        return QueryAll(options, mounts) ? 0 : 1;
    }

    BuildStats stats;
    for (int i = 0; i < mounts.GetCount(); ++i)
    {
        const MountRecord *record = mounts.Get(i);
        if (!record || !record->entry.build_index || !record->entry.load_manifest)
            continue;
        if (!BuildIndexForMount(options, *record, stats, error))
        {
            GLogError(u8"索引失败 [%s]: %s", record->entry.name.c_str(), error.c_str());
            return 1;
        }
    }
    GLogInfo(u8"AssetMetaTool 完成: entries=%d reused=%d rebuilt=%d skipped=%d check=%d",
             stats.total, stats.reused, stats.rebuilt, stats.skipped, options.check ? 1 : 0);
    if (options.check && stats.stale > 0)
        return 1;
    return 0;
}
