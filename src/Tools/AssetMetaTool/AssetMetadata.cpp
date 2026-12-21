#include "AssetMetadata.h"

#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/scene/texture/TextureLoader.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/serialize/Value.h>
#include <hgl/type/ValueArray.h>

#include <climits>
#include <cstring>

namespace hgl::asset::tools
{
    namespace
    {
        using namespace hgl::serialize;

        bool ReadWholeFile(const OSString &path, ValueArray<uint8_t> &out, AnsiString &error)
        {
            out.Clear();
            hgl::io::OpenFileInputStream input(path);
            if (!input)
            {
                error = "cannot open file";
                return false;
            }
            const int64 size = input->GetSize();
            if (size <= 0 || size > INT_MAX)
            {
                error = "invalid file size";
                return false;
            }
            out.Resize(static_cast<int>(size));
            if (input->Read(out.GetData(), size) != size)
            {
                out.Clear();
                error = "failed to read file";
                return false;
            }
            return true;
        }

        bool ParseTomlFile(const OSString &path, Value &root, AnsiString &error)
        {
            ValueArray<uint8_t> bytes;
            if (!ReadWholeFile(path, bytes, error))
                return false;
            TomlParseError parse_error;
            if (!FromTomlText(reinterpret_cast<const char *>(bytes.GetData()),
                              static_cast<size_t>(bytes.GetCount()), root, &parse_error))
            {
                error = AnsiString("TOML parse failed: ") + parse_error.Format();
                return false;
            }
            if (!root.IsTable())
            {
                error = "TOML root must be a table";
                return false;
            }
            return true;
        }

        bool FieldBool(const Value *table, const char *name, bool &out)
        {
            if (!table) return false;
            const Value *field = table->FindFieldExact(name);
            if (!field || !field->IsBool()) return false;
            return field->GetBool(out);
        }

        bool FieldInt(const Value *table, const char *name, int64_t &out)
        {
            if (!table) return false;
            const Value *field = table->FindFieldExact(name);
            if (!field) return false;
            return field->GetInt(out);
        }

        bool FieldString(const Value *table, const char *name, AnsiString &out)
        {
            if (!table) return false;
            const Value *field = table->FindFieldExact(name);
            if (!field || !field->IsString()) return false;
            const U8String &s = field->GetString();
            out = AnsiString(reinterpret_cast<const char *>(s.c_str()), s.Length());
            return true;
        }

        bool ReadModelMiniPack(const ValueArray<uint8_t> &bytes,
                               ModelMetadata &meta, AnsiString &error)
        {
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
            if (data_start < 20 || data_start > total || 20 + static_cast<int64>(count) > total)
            {
                error = "MiniPack header range invalid";
                return false;
            }
            int name_offsets[32] = {};
            int64 pos = 20 + count;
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
                pos += name_len + 1;
            }
            if (pos + static_cast<int64>(count) * 8 > total)
            {
                error = "MiniPack directory truncated";
                return false;
            }
            const uint8_t *dir = b + pos;
            const uint8_t *header_ptr = nullptr;
            uint32 header_len = 0;
            const uint8_t *payload_ptr = nullptr;
            uint32 payload_len = 0;
            for (uint32 i = 0; i < count; ++i)
            {
                if (name_offsets[i] == 0) continue;
                const uint32 offset = static_cast<uint32>(dir[i * 4])
                    | (static_cast<uint32>(dir[i * 4 + 1]) << 8)
                    | (static_cast<uint32>(dir[i * 4 + 2]) << 16)
                    | (static_cast<uint32>(dir[i * 4 + 3]) << 24);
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
            if (!header_ptr || !payload_ptr
                || header_len < sizeof(hgl::scene::modelpack::ModelPackHeader)
                || payload_len == 0)
            {
                error = "MiniPack missing ModelPackHeader/ModelPayload";
                return false;
            }

            hgl::scene::modelpack::ModelPackView view;
            hgl::scene::modelpack::ModelPackDiagnostic diag;
            if (!hgl::scene::modelpack::ParseModelPack(header_ptr, header_len,
                                                       payload_ptr, payload_len, view, &diag))
            {
                error = AnsiString("model pack invalid: ")
                    + hgl::scene::modelpack::GetModelPackErrorName(diag.code);
                return false;
            }

            meta.has_observed = true;
            if (view.bounds_summary)
            {
                const hgl::scene::modelpack::PackedModelBoundsSummary &bnd = *view.bounds_summary;
                meta.has_bounds = true;
                for (int k = 0; k < 3; ++k)
                {
                    meta.aabb_min[k] = bnd.aabb_min[k];
                    meta.aabb_max[k] = bnd.aabb_max[k];
                    meta.sphere_center[k] = bnd.sphere_center[k];
                }
                meta.sphere_radius = bnd.sphere_radius;
            }
            meta.geometry_count = view.geometry_count;
            meta.material_count = view.material_count;
            meta.skeleton_count = view.skeleton_ref_count;
            meta.anim_count = view.anim_ref_count;
            meta.simple_collider_count = view.simple_collider_count;
            meta.collision_ref_count = view.collision_ref_count;
            return true;
        }
    }//namespace

    OSString GetTextureMetadataSidecarPath(const OSString &texture_path)
    {
        return texture_path + OS_TEXT(".texmeta.toml");
    }

    bool ExtractModelMetadata(const OSString &toml_path,
                              const OSString &model_path,
                              ModelMetadata &out,
                              AnsiString &error)
    {
        out = ModelMetadata{};
        error.Clear();

        Value root;
        if (!ParseTomlFile(toml_path, root, error))
            return false;

        const Value *imp = root.FindFieldExact("import");
        const Value *options = imp && imp->IsTable() ? imp->FindFieldExact("options") : nullptr;
        out.has_authored = imp != nullptr || options != nullptr || root.FindFieldExact("model") != nullptr;
        FieldString(imp, "source", out.source_gltf);
        int64 scene = 0;
        if (FieldInt(imp, "scene_index", scene))
            out.scene_index = static_cast<int32>(scene);
        FieldBool(options, "build_meshlets", out.meshlet_enabled);
        FieldBool(options, "cluster_lod", out.cluster_lod);
        int64 depth = 0;
        if (FieldInt(options, "lod_max_depth", depth))
            out.lod_max_depth = static_cast<int32>(depth);

        const Value *colliders = root.FindFieldExact("collision_primitives");
        if (colliders && colliders->IsArray())
            out.collision_primitive_count = static_cast<uint32>(colliders->GetElementCount());
        const Value *collision = root.FindFieldExact("collision");
        if (collision && collision->IsTable())
        {
            AnsiString one;
            if (FieldString(collision, "file", one) && !one.IsEmpty())
                ++out.collision_file_count;
            const Value *files = collision->FindFieldExact("files");
            if (files && files->IsArray())
                out.collision_file_count += static_cast<uint32>(files->GetElementCount());
        }

        if (!model_path.IsEmpty() && hgl::filesystem::FileExist(model_path))
        {
            ValueArray<uint8_t> bytes;
            AnsiString read_error;
            if (!ReadWholeFile(model_path, bytes, read_error))
            {
                error = read_error;
                return false;
            }
            AnsiString pack_error;
            if (!ReadModelMiniPack(bytes, out, pack_error))
            {
                error = pack_error;
                return false;
            }
        }
        return true;
    }

    bool ExtractTextureMetadata(const OSString &texture_path,
                                const OSString &sidecar_path,
                                TextureMetadata &out,
                                AnsiString &error)
    {
        out = TextureMetadata{};
        error.Clear();

        hgl::io::OpenFileInputStream input(texture_path);
        if (!input || input->GetSize() < static_cast<int64>(hgl::scene::TextureFileHeaderLength))
        {
            error = "texture file unreadable or truncated";
            return false;
        }
        hgl::scene::TextureFileHeader header{};
        if (input->Read(&header, sizeof(header)) != sizeof(header))
        {
            error = "texture header read failed";
            return false;
        }
        VkFormat file_format = VK_FORMAT_UNDEFINED;
        uint32 zero_bytes = 0, total_bytes = 0;
        if (!hgl::scene::DecodeTexture2DFromHeaderBytes(header, file_format, zero_bytes, total_bytes)
            || input->GetSize() < static_cast<int64>(hgl::scene::TextureFileHeaderLength + total_bytes))
        {
            error = "invalid texture header or truncated payload";
            return false;
        }
        out.has_observed = true;
        const char *fmt_name = hgl::render::vulkan::GetVulkanFormatName(file_format);
        out.format = fmt_name ? fmt_name : "unknown";
        out.view_type = header.type;
        out.width = header.width;
        out.height = header.height;
        out.depth_or_layers = header.layers;
        out.mip_levels = header.mipmaps;
        out.payload_bytes = total_bytes;

        if (!sidecar_path.IsEmpty() && hgl::filesystem::FileExist(sidecar_path))
        {
            Value root;
            if (!ParseTomlFile(sidecar_path, root, error))
                return false;
            out.has_authored = true;
            if (FieldString(&root, "format", out.authored_format))
                out.authored_has_format = true;
            int64 value = 0;
            if (FieldInt(&root, "width", value)) { out.authored_width = static_cast<uint32>(value); out.authored_has_width = true; }
            if (FieldInt(&root, "height", value)) { out.authored_height = static_cast<uint32>(value); out.authored_has_height = true; }
            if (FieldInt(&root, "mip_levels", value)) { out.authored_mip_levels = static_cast<uint32>(value); out.authored_has_mip_levels = true; }

            out.format_mismatch = out.authored_has_format
                && hgl::stricmp(out.authored_format.c_str(), out.format.c_str()) != 0;
            out.width_mismatch = out.authored_has_width && out.authored_width != out.width;
            out.height_mismatch = out.authored_has_height && out.authored_height != out.height;
            out.mip_levels_mismatch = out.authored_has_mip_levels
                && out.authored_mip_levels != out.mip_levels;
        }
        return true;
    }

    bool ExtractTextureMetadataAuto(const OSString &texture_path,
                                    TextureMetadata &out,
                                    AnsiString &error)
    {
        return ExtractTextureMetadata(texture_path, GetTextureMetadataSidecarPath(texture_path), out, error);
    }
}//namespace hgl::asset::tools
