#include<hgl/scene/impostor/ImpostorAsset.h>

#include<hgl/asset/AssetID.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/asset/generated/ImpostorAssetSerialize.gen.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/serialize/FlatCodec.h>
#include<hgl/serialize/TomlCodec.h>
#include<hgl/serialize/Value.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/Hash.h>

#include<flatbuffers/flatbuffers.h>

#include<cmath>
#include<cstdio>
#include<cstring>

namespace hgl::scene::impostor
{
    namespace
    {
        struct ChannelDescText
        {
            ImpostorChannel channel;
            const char *semantic;
            const char *color_space;
            const char *encoding;
        };

        constexpr ChannelDescText kChannelDescTexts[] =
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

        void SetError(AnsiString *out, const AnsiString &text)
        {
            if (out)
                *out = text;
        }

        bool Fail(ImpostorAssetError &code, ImpostorAssetError wanted,
                  AnsiString *out, const char *text)
        {
            code = wanted;
            SetError(out, AnsiString(text));
            return false;
        }

        bool FailAt(ImpostorAssetError &code, ImpostorAssetError wanted,
                    AnsiString *out, const char *where, const AnsiString &why)
        {
            code = wanted;
            SetError(out, AnsiString(where) + ": " + why);
            return false;
        }

        enum class BakedVersionProbe : uint8_t
        {
            Ok = 0,
            UnsupportedSchema,
            InvalidBuffer,
        };

        /// 只检查固定文件标识、根表和首字段；不按当前完整结构解码旧文件。
        BakedVersionProbe ReadBakedSchema(const void *data, const size_t size, uint32_t &schema)
        {
            schema = 0u;
            if (!data || size < 8u)
                return BakedVersionProbe::InvalidBuffer;
            const auto *bytes = static_cast<const uint8_t *>(data);
            if (!flatbuffers::BufferHasIdentifier(bytes, kImpostorAssetFileIdentifier))
                return BakedVersionProbe::UnsupportedSchema;
            const flatbuffers::uoffset_t root_offset =
                flatbuffers::ReadScalar<flatbuffers::uoffset_t>(bytes);
            if (root_offset < sizeof(flatbuffers::uoffset_t)
             || root_offset > size - sizeof(flatbuffers::uoffset_t))
                return BakedVersionProbe::InvalidBuffer;
            const auto *root = reinterpret_cast<const flatbuffers::Table *>(bytes + root_offset);
            flatbuffers::Verifier verifier(bytes, size);
            if (!verifier.VerifyTableStart(reinterpret_cast<const uint8_t *>(root)))
                return BakedVersionProbe::InvalidBuffer;
            const flatbuffers::voffset_t vo =
                static_cast<flatbuffers::voffset_t>(kImpostorAssetSchemaVOffset);
            const bool field_ok = root->template VerifyField<uint32_t>(verifier, vo, 4u);
            const bool present = root->GetOptionalFieldOffset(vo) != 0u;
            verifier.EndTable();
            if (!field_ok)
                return BakedVersionProbe::InvalidBuffer;
            if (!present)
                return BakedVersionProbe::UnsupportedSchema;
            schema = root->GetField<uint32_t>(vo, 0u);
            if (schema != kImpostorAssetSchema)
                return BakedVersionProbe::UnsupportedSchema;
            return BakedVersionProbe::Ok;
        }

        bool IsFinite(const float v)
        {
            return std::isfinite(v);
        }

        bool IsValidChannel(const ImpostorChannel channel)
        {
            return static_cast<uint32_t>(channel) <= static_cast<uint32_t>(ImpostorChannel::Depth);
        }

        bool IsValidDependencyKind(const AnsiString &kind)
        {
            return kind == "model" || kind == "material_recipe"
                || kind == "material_data" || kind == "texture";
        }

        bool IsValidMipPolicy(const AnsiString &policy)
        {
            return policy == "source" || policy == "generate";
        }

        bool IsFinitePositive(const float v)
        {
            return IsFinite(v) && v > 0.0f;
        }

        bool IsHexNonEmpty(const AnsiString &text)
        {
            if (text.IsEmpty())
                return false;
            for (int i = 0; i < text.Length(); ++i)
                if (text[i] == '\0' || text[i] == '\n' || text[i] == '\r')
                    return false;
            return true;
        }

        bool IsValidGuidText(const AnsiString &text)
        {
            hgl::asset::AssetID id;
            return !text.IsEmpty() && hgl::asset::AssetID::Parse(text, id) && !id.IsZero();
        }

        bool BuildLayoutFromSource(const ImpostorSourceData &source,
                                   ImpostorViewLayout &out_layout,
                                   AnsiString *out_error)
        {
            ImpostorViewDistributionSpec spec;
            spec.distribution = source.view_distribution;
            spec.azimuth_count = source.azimuth_count;
            spec.elevation_count = source.elevation_count;
            spec.base_elevation_deg = source.base_elevation_deg;
            spec.min_elevation_deg = source.min_elevation_deg;
            spec.max_elevation_deg = source.max_elevation_deg;
            if (!BuildImpostorViewLayout(spec, out_layout))
            {
                SetError(out_error, "invalid impostor view distribution/sample counts");
                return false;
            }
            return true;
        }

        bool BuildLayoutFromBaked(const ImpostorBakedData &baked,
                                  ImpostorViewLayout &out_layout,
                                  AnsiString *out_error)
        {
            ImpostorViewDistributionSpec spec;
            spec.distribution = baked.view_distribution;
            spec.azimuth_count = baked.azimuth_count;
            spec.elevation_count = baked.elevation_count;
            spec.base_elevation_deg = baked.base_elevation_deg;
            spec.min_elevation_deg = baked.min_elevation_deg;
            spec.max_elevation_deg = baked.max_elevation_deg;
            if (!BuildImpostorViewLayout(spec, out_layout))
            {
                SetError(out_error, "invalid baked impostor view distribution");
                return false;
            }
            return true;
        }

        bool BoundsFromVectors(const hgl::math::Vector3f &min_v,
                               const hgl::math::Vector3f &max_v,
                               ImpostorBounds &out)
        {
            if (!IsFiniteVec3(min_v) || !IsFiniteVec3(max_v))
                return false;
            out.min = glm::vec3(min_v.x, min_v.y, min_v.z);
            out.max = glm::vec3(max_v.x, max_v.y, max_v.z);
            return ValidateImpostorBounds(out);
        }

        ImpostorViewRecord MakeViewRecord(const ImpostorCaptureView &view,
                                          const ImpostorViewFraming &framing)
        {
            ImpostorViewRecord r;
            r.layer = view.layer;
            r.azimuth_index = view.azimuth_index;
            r.elevation_index = view.elevation_index;
            r.pole = view.pole;
            r.azimuth_rad = view.azimuth_rad;
            r.elevation_rad = view.elevation_rad;
            r.direction = view.direction;
            r.right = view.right;
            r.up = view.up;
            r.center = framing.center;
            r.half_extent = framing.half_extent;
            r.depth_min = framing.depth_min;
            r.depth_max = framing.depth_max;
            return r;
        }

        bool AlmostEqual(const float a, const float b, const float eps = 2.0e-4f)
        {
            return std::fabs(a - b) <= eps * (1.0f + std::fabs(a) + std::fabs(b));
        }

        bool VecAlmostEqual(const hgl::math::Vector3f &a, const hgl::math::Vector3f &b)
        {
            return AlmostEqual(a.x, b.x) && AlmostEqual(a.y, b.y) && AlmostEqual(a.z, b.z);
        }

        bool ViewRecordsMatch(const ImpostorViewRecord &a, const ImpostorViewRecord &b)
        {
            return a.layer == b.layer && a.azimuth_index == b.azimuth_index
                && a.elevation_index == b.elevation_index && a.pole == b.pole
                && AlmostEqual(a.azimuth_rad, b.azimuth_rad)
                && AlmostEqual(a.elevation_rad, b.elevation_rad)
                && VecAlmostEqual(a.direction, b.direction)
                && VecAlmostEqual(a.right, b.right)
                && VecAlmostEqual(a.up, b.up)
                && VecAlmostEqual(a.center, b.center)
                && AlmostEqual(a.half_extent, b.half_extent)
                && AlmostEqual(a.depth_min, b.depth_min)
                && AlmostEqual(a.depth_max, b.depth_max);
        }

        bool ParseTomlArrayKeys(const serialize::Value *root, const char *key,
                                const char *const *allowed_keys, const int allowed_count,
                                AnsiString &error)
        {
            if (!root)
                return true;
            const serialize::Value *node = root->FindFieldExact(key);
            if (!node)
                return true;
            if (!node->IsArray())
            {
                error = AnsiString(key) + " must be an array of tables";
                return false;
            }
            for (int i = 0; i < node->GetElementCount(); ++i)
            {
                const serialize::Value *item = node->GetElement(i);
                if (!item || !item->IsTable())
                {
                    error = AnsiString(key) + "[" + AnsiString::numberOf(static_cast<uint>(i))
                          + "] must be a table";
                    return false;
                }
                for (int k = 0; k < item->GetFieldCount(); ++k)
                {
                    const char *name = item->GetFieldName(k);
                    if (!name)
                        continue;
                    bool found = false;
                    for (int j = 0; j < allowed_count; ++j)
                        if (strcmp(name, allowed_keys[j]) == 0)
                        {
                            found = true;
                            break;
                        }
                    if (!found)
                    {
                        error = AnsiString(key) + "[" + AnsiString::numberOf(static_cast<uint>(i))
                              + "] unknown key: " + AnsiString(name);
                        return false;
                    }
                }
                if (strcmp(key, "channels") == 0)
                {
                    const serialize::Value *layers = item->FindFieldExact("layers");
                    if (!layers)
                        continue;
                    if (!layers->IsArray())
                    {
                        error = "channels[" + AnsiString::numberOf(static_cast<uint>(i))
                              + "].layers must be an array of tables";
                        return false;
                    }
                    static const char *kLayerKeys[] = { "guid", "content_hash" };
                    for (int l = 0; l < layers->GetElementCount(); ++l)
                    {
                        const serialize::Value *layer = layers->GetElement(l);
                        if (!layer || !layer->IsTable())
                        {
                            error = "channels[" + AnsiString::numberOf(static_cast<uint>(i))
                                  + "].layers[" + AnsiString::numberOf(static_cast<uint>(l))
                                  + "] must be a table";
                            return false;
                        }
                        for (int k = 0; k < layer->GetFieldCount(); ++k)
                        {
                            const char *name = layer->GetFieldName(k);
                            if (!name)
                                continue;
                            bool found = false;
                            for (int j = 0; j < 2; ++j)
                                if (strcmp(name, kLayerKeys[j]) == 0)
                                {
                                    found = true;
                                    break;
                                }
                            if (!found)
                            {
                                error = "channels[" + AnsiString::numberOf(static_cast<uint>(i))
                                      + "].layers[" + AnsiString::numberOf(static_cast<uint>(l))
                                      + "] unknown key: " + AnsiString(name);
                                return false;
                            }
                        }
                    }
                }
            }
            return true;
        }

        bool ValidateSourceTables(const serialize::Value &root, AnsiString &error)
        {
            static const char *kRootKeys[] = {
                "schema", "id", "name", "mode", "depth", "view_distribution",
                "azimuth_count", "elevation_count", "base_elevation_deg",
                "min_elevation_deg", "max_elevation_deg", "ring_count",
                "width", "height", "alpha_cutoff", "material_policy", "unit", "anchor",
                "light_direction", "light_color", "ambient_color", "bounds_min", "bounds_max",
                "content_hash", "dependencies", "views", "channels"
            };
            for (int i = 0; i < root.GetFieldCount(); ++i)
            {
                const char *name = root.GetFieldName(i);
                if (!name)
                    continue;
                bool found = false;
                for (const char *key : kRootKeys)
                    if (strcmp(name, key) == 0)
                    {
                        found = true;
                        break;
                    }
                if (!found)
                {
                    error = AnsiString("unknown root key: ") + AnsiString(name);
                    return false;
                }
            }
            static const char *kDepKeys[] = { "kind", "uri", "guid", "content_hash" };
            if (!ParseTomlArrayKeys(&root, "dependencies", kDepKeys, 4, error))
                return false;
            static const char *kViewKeys[] = {
                "layer", "azimuth_index", "elevation_index", "pole",
                "azimuth_rad", "elevation_rad", "direction", "right", "up",
                "center", "half_extent", "depth_min", "depth_max"
            };
            if (!ParseTomlArrayKeys(&root, "views", kViewKeys, 13, error))
                return false;
            static const char *kChannelKeys[] = {
                "channel", "storage", "array_uri", "atlas_columns", "atlas_rows", "array_guid",
                "format", "width", "height", "mipmaps", "mip_policy", "layer_count",
                "content_hash", "layers"
            };
            if (!ParseTomlArrayKeys(&root, "channels", kChannelKeys, 14, error))
                return false;
            return true;
        }

        void AppendInt(AnsiString &out, const int64_t value)
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
            out += AnsiString(buf);
        }

        void AppendUInt(AnsiString &out, const uint64_t value)
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(value));
            out += AnsiString(buf);
        }

        void AppendFloat(AnsiString &out, const float value)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(value));
            out += AnsiString(buf);
        }

        void AppendKeyInt(AnsiString &out, const char *key, const int64_t value)
        {
            out += key; out += "="; AppendInt(out, value); out += "\n";
        }

        void AppendKeyUInt(AnsiString &out, const char *key, const uint64_t value)
        {
            out += key; out += "="; AppendUInt(out, value); out += "\n";
        }

        void AppendKeyFloat(AnsiString &out, const char *key, const float value)
        {
            out += key; out += "="; AppendFloat(out, value); out += "\n";
        }

        void AppendKeyString(AnsiString &out, const char *key, const AnsiString &value)
        {
            out += key; out += "=";
            AppendUInt(out, static_cast<uint64_t>(value.Length()));
            out += ":";
            out += value;
            out += "\n";
        }

        void AppendVector3(AnsiString &out, const char *key, const hgl::math::Vector3f &v)
        {
            out += key; out += "=";
            AppendFloat(out, v.x); out += ",";
            AppendFloat(out, v.y); out += ",";
            AppendFloat(out, v.z); out += "\n";
        }
    }

    const char *GetImpostorAssetErrorName(const ImpostorAssetError error) noexcept
    {
        switch (error)
        {
        case ImpostorAssetError::Ok: return "ok";
        case ImpostorAssetError::IoError: return "io_error";
        case ImpostorAssetError::ParseError: return "parse_error";
        case ImpostorAssetError::InvalidSchema: return "invalid_schema";
        case ImpostorAssetError::InvalidSpec: return "invalid_spec";
        case ImpostorAssetError::UnsupportedChannel: return "unsupported_channel";
        case ImpostorAssetError::MetadataMismatch: return "metadata_mismatch";
        case ImpostorAssetError::EncodeFailed: return "encode_failed";
        case ImpostorAssetError::DecodeFailed: return "decode_failed";
        default: return "unknown";
        }
    }

    bool GetImpostorChannelAssetDesc(const ImpostorChannel channel,
                                     ImpostorChannelAssetDesc &out) noexcept
    {
        for (const ChannelDescText &desc : kChannelDescTexts)
            if (desc.channel == channel)
            {
                out.semantic = desc.semantic;
                out.color_space = desc.color_space;
                out.encoding = desc.encoding;
                return true;
            }
        out = ImpostorChannelAssetDesc{};
        return false;
    }

    const char *GetImpostorChannelAssetFormat(const ImpostorChannel channel) noexcept
    {
        return IsValidChannel(channel) ? "RGBA8UN" : "";
    }

    int GetRequiredImpostorChannels(const ImpostorMaterialMode mode,
                                    const ImpostorDepthEncoding depth,
                                    ImpostorChannel *out_channels) noexcept
    {
        int count = 0;
        for (const ImpostorChannel channel : ImpostorViewChannels)
        {
            bool required = false;
            if (channel == ImpostorChannel::Depth)
                required = depth == ImpostorDepthEncoding::Unorm8;
            else
                required = ImpostorChannelRequired(mode, channel);
            if (required && out_channels)
                out_channels[count] = channel;
            if (required)
                ++count;
        }
        return count;
    }

    bool BuildImpostorViewRecords(const ImpostorSourceData &source,
                                  ValueArray<ImpostorViewRecord> &out_views,
                                  uint32_t &out_ring_count,
                                  AnsiString *out_error)
    {
        out_views.Clear();
        out_ring_count = 0u;
        ImpostorViewLayout layout;
        if (!BuildLayoutFromSource(source, layout, out_error))
            return false;
        ImpostorBounds bounds;
        if (!BoundsFromVectors(source.bounds_min, source.bounds_max, bounds))
        {
            SetError(out_error, "invalid impostor bounds");
            return false;
        }
        out_views.Reserve(layout.views.GetCount());
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
            {
                SetError(out_error, "cannot frame impostor view from bounds");
                out_views.Clear();
                return false;
            }
            const ImpostorViewRecord record = MakeViewRecord(layout.views[i], framing);
            out_views.Add(record);
        }
        out_ring_count = layout.ring_count;
        if (out_views.GetCount() == 0)
        {
            SetError(out_error, "impostor layout produced no views");
            return false;
        }
        return true;
    }

    bool ValidateImpostorSourceData(const ImpostorSourceData &source,
                                    const bool require_synced,
                                    AnsiString *out_error)
    {
        ImpostorAssetError code = ImpostorAssetError::Ok;
        if (source.schema != kImpostorAssetSchema)
            return Fail(code, ImpostorAssetError::InvalidSchema, out_error,
                        "unsupported source impostor schema (expected 3; author migration required)");
        if (source.unit.IsEmpty() && source.schema >= kImpostorAssetSchema)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "asset unit is empty");
        if (!IsFiniteVec3(source.anchor))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "asset anchor must be finite");
        if (source.material_policy != ImpostorMaterialPolicy::Strict
         && source.material_policy != ImpostorMaterialPolicy::ExplicitApproximate)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "unsupported material policy");
        if (source.name.IsEmpty())
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "impostor name is empty");
        if (source.mode != ImpostorMaterialMode::FixedColor
         && source.mode != ImpostorMaterialMode::PBRSurface)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "unsupported impostor material mode");
        if (source.depth != ImpostorDepthEncoding::None
         && source.depth != ImpostorDepthEncoding::Unorm8)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "unsupported impostor depth encoding");
        if (source.width == 0u || source.height == 0u || source.width > 4096u || source.height > 4096u)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "impostor dimensions must be in 1..4096");
        if (!IsFinite(source.alpha_cutoff) || source.alpha_cutoff < 0.0f || source.alpha_cutoff > 1.0f)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "alpha_cutoff must be in 0..1");
        if (!IsFiniteVec3(source.light_direction) || !IsFiniteVec3(source.light_color)
         || !IsFiniteVec3(source.ambient_color))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "lighting parameters must be finite");
        const float light_len = source.light_direction.x * source.light_direction.x
                              + source.light_direction.y * source.light_direction.y
                              + source.light_direction.z * source.light_direction.z;
        if (!IsFinitePositive(light_len))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "light_direction must be non-zero");

        ImpostorBounds bounds;
        if (!BoundsFromVectors(source.bounds_min, source.bounds_max, bounds))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "invalid or non-finite impostor bounds");

        ImpostorViewLayout layout;
        if (!BuildLayoutFromSource(source, layout, out_error))
            return false;
        ValueArray<ImpostorViewRecord> computed_views;
        uint32_t computed_rings = 0u;
        if (!BuildImpostorViewRecords(source, computed_views, computed_rings, out_error))
            return false;
        const int view_count = computed_views.GetCount();
        if (view_count > kTextureArrayMaxLayers)
        {
            SetError(out_error, "baked impostor view count exceeds texture array layer limit");
            return false;
        }

        if (source.dependencies.GetCount() <= 0)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "impostor asset requires at least one source dependency");
        bool has_model_dependency = false;
        for (int i = 0; i < source.dependencies.GetCount(); ++i)
        {
            const ImpostorSourceDependency *dep = source.dependencies[i];
            if (!dep)
                return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "dependency entry is null");
            const AnsiString where = AnsiString("dependencies[") + AnsiString::numberOf(static_cast<uint>(i)) + "]";
            if (!IsValidDependencyKind(dep->kind))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), AnsiString("unsupported dependency kind: ") + dep->kind);
            if (dep->kind == "model")
                has_model_dependency = true;
            if (dep->uri.IsEmpty())
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "uri is empty");
            if (!dep->guid.IsEmpty() && !IsValidGuidText(dep->guid))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "guid is not a valid AssetID");
            if (!dep->content_hash.IsEmpty() && !IsHexNonEmpty(dep->content_hash))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "content_hash is invalid");
            if (require_synced && (dep->guid.IsEmpty() || dep->content_hash.IsEmpty()))
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "dependency is not synchronized (run --sync-impostor)");
            for (int j = 0; j < i; ++j)
            {
                const ImpostorSourceDependency *prev = source.dependencies[j];
                if (prev && prev->kind == dep->kind && prev->uri == dep->uri)
                    return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                                  where.c_str(), "duplicate dependency");
            }
        }
        if (!has_model_dependency)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "impostor asset requires a model source dependency");

        ImpostorChannel required[kImpostorChannelCount];
        const int required_count = GetRequiredImpostorChannels(source.mode, source.depth, required);
        if (source.channels.GetCount() != required_count)
            return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                        "channel count does not match material mode/depth");
        bool seen[kImpostorChannelCount] = {};
        for (int i = 0; i < source.channels.GetCount(); ++i)
        {
            const ImpostorSourceChannel *ch = source.channels[i];
            if (!ch)
                return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "channel entry is null");
            const AnsiString where = AnsiString("channels[") + AnsiString::numberOf(static_cast<uint>(i)) + "]";
            if (!IsValidChannel(ch->channel))
                return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                              where.c_str(), "unsupported channel value");
            bool allowed_channel = false;
            for (int r = 0; r < required_count; ++r)
                if (required[r] == ch->channel)
                    allowed_channel = true;
            if (!allowed_channel)
                return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                              where.c_str(), "channel is not required by the selected mode/depth");
            const int ch_index = static_cast<int>(ch->channel);
            if (seen[ch_index])
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "duplicate channel");
            seen[ch_index] = true;
            if (ch->array_uri.IsEmpty())
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "array_uri is empty");
            if (ch->storage != ImpostorStorageKind::TextureArray && ch->storage != ImpostorStorageKind::Atlas2D)
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "unsupported texture storage kind");
            if (ch->storage == ImpostorStorageKind::Atlas2D)
            {
                if (ch->atlas_columns == 0u || ch->atlas_rows == 0u
                 || static_cast<uint64_t>(ch->atlas_columns) * ch->atlas_rows < static_cast<uint64_t>(view_count))
                    return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                                  where.c_str(), "atlas grid does not cover all views");
                if (ch->format == "r8un")
                    return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                                  where.c_str(), "atlas_2d requires RGBA8 UNORM cells");
                if (ch->mipmaps > 1u)
                    return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                                  where.c_str(), "atlas_2d cells must not use multiple mip levels");
                if (!ch->mip_policy.IsEmpty() && ch->mip_policy != "source")
                    return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                                  where.c_str(), "atlas_2d cells must use source mip policy");
            }
            else if (ch->atlas_columns != 0u || ch->atlas_rows != 0u)
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "texture_array must not declare atlas grid");
            if (!ch->format.IsEmpty() && ch->format != GetImpostorChannelAssetFormat(ch->channel))
                return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                              where.c_str(), AnsiString("unsupported channel format: ") + ch->format);
            if (ch->width != 0u && ch->width != source.width)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel width does not match impostor width");
            if (ch->height != 0u && ch->height != source.height)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel height does not match impostor height");
            if (ch->mipmaps != 0u && ch->mipmaps < 1u)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel mipmaps must be >= 1");
            if (!ch->mip_policy.IsEmpty() && !IsValidMipPolicy(ch->mip_policy))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "mip_policy must be source or generate");
            if (ch->layer_count != 0u && ch->layer_count != static_cast<uint32_t>(view_count))
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel layer_count does not match view count");
            if (ch->layers.GetCount() != 0 && ch->layers.GetCount() != view_count)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel layer GUID count does not match view count");
            if (!ch->array_guid.IsEmpty() && !IsValidGuidText(ch->array_guid))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "array_guid is not a valid AssetID");
            if (!ch->content_hash.IsEmpty() && !IsHexNonEmpty(ch->content_hash))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "content_hash is invalid");
            for (int l = 0; l < ch->layers.GetCount(); ++l)
            {
                const ImpostorSourceLayerRef *layer = ch->layers[l];
                if (!layer || !layer->guid.IsEmpty() && !IsValidGuidText(layer->guid))
                    return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                                  where.c_str(), "layer guid is not a valid AssetID");
                if (ch->storage == ImpostorStorageKind::Atlas2D && layer
                 && !layer->guid.IsEmpty() && !ch->array_guid.IsEmpty()
                 && layer->guid != ch->array_guid)
                    return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                  where.c_str(), "atlas layer must reference the channel atlas");
            }
            if (require_synced)
            {
                if (ch->array_guid.IsEmpty() || ch->format.IsEmpty()
                 || ch->width == 0u || ch->height == 0u || ch->mipmaps == 0u
                 || ch->mip_policy.IsEmpty() || ch->layer_count == 0u
                 || ch->content_hash.IsEmpty())
                    return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                  where.c_str(), "channel metadata is not synchronized (run --sync-impostor)");
                if (ch->format != GetImpostorChannelAssetFormat(ch->channel))
                    return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                                  where.c_str(), AnsiString("unsupported channel format: ") + ch->format);
                if (ch->mipmaps < 1u || !IsValidMipPolicy(ch->mip_policy))
                    return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                  where.c_str(), "invalid channel mip contract");
                if (ch->storage == ImpostorStorageKind::Atlas2D
                 && (ch->mipmaps != 1u || ch->mip_policy != "source"))
                    return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                  where.c_str(), "atlas_2d must be single-mip source cells");
                if (ch->layer_count != static_cast<uint32_t>(view_count)
                 || ch->layers.GetCount() != view_count)
                    return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                  where.c_str(), "channel layers do not match view count");
                for (int l = 0; l < ch->layers.GetCount(); ++l)
                {
                    const ImpostorSourceLayerRef *layer = ch->layers[l];
                    if (!layer || layer->guid.IsEmpty() || !IsValidGuidText(layer->guid)
                     || layer->content_hash.IsEmpty())
                        return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                      where.c_str(), "channel layer GUID/hash is not synchronized");
                    if (ch->storage == ImpostorStorageKind::Atlas2D
                     && layer->guid != ch->array_guid)
                        return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                      where.c_str(), "atlas layer must reference the channel atlas");
                    if (ch->storage != ImpostorStorageKind::Atlas2D)
                        for (int p = 0; p < l; ++p)
                            if (ch->layers[p] && ch->layers[p]->guid == layer->guid)
                                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                              where.c_str(), "duplicate layer GUID within channel");
                }
            }
        }
        if (require_synced)
        {
            if (source.id.IsEmpty() || !IsValidGuidText(source.id))
                return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                            "impostor id is not synchronized/valid");
            if (source.content_hash.IsEmpty() || !IsHexNonEmpty(source.content_hash))
                return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                            "impostor content_hash is not synchronized");
            if (source.ring_count != computed_rings)
                return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                            "impostor ring_count is stale (run --sync-impostor)");
            if (source.views.GetCount() != computed_views.GetCount())
                return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                            "impostor view record count is stale (run --sync-impostor)");
            for (int i = 0; i < computed_views.GetCount(); ++i)
                if (!ViewRecordsMatch(source.views[i], computed_views[i]))
                    return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                                "impostor view records are stale (run --sync-impostor)");
        }
        return true;
    }

    bool ComputeImpostorAssetContentHash(const ImpostorSourceData &source,
                                         const AnsiString &hash_algorithm,
                                         AnsiString &out_hash,
                                         AnsiString *out_error)
    {
        out_hash.Clear();
        util::hash::Algorithm algorithm;
        if (!util::hash::TryParseAlgorithm(hash_algorithm.c_str(), algorithm))
        {
            SetError(out_error, AnsiString("unsupported hash algorithm: ") + hash_algorithm);
            return false;
        }
        const size_t digest_size = util::hash::GetDigestSize(algorithm);
        if (digest_size == 0u)
        {
            SetError(out_error, "hash algorithm has zero digest size");
            return false;
        }

        AnsiString text;
        AppendKeyUInt(text, "schema", source.schema);
        AppendKeyString(text, "id", source.id);
        AppendKeyString(text, "name", source.name);
        AppendKeyInt(text, "mode", static_cast<int>(source.mode));
        AppendKeyInt(text, "depth", static_cast<int>(source.depth));
        AppendKeyInt(text, "view_distribution", static_cast<int>(source.view_distribution));
        AppendKeyUInt(text, "azimuth_count", source.azimuth_count);
        AppendKeyUInt(text, "elevation_count", source.elevation_count);
        AppendKeyFloat(text, "base_elevation_deg", source.base_elevation_deg);
        AppendKeyFloat(text, "min_elevation_deg", source.min_elevation_deg);
        AppendKeyFloat(text, "max_elevation_deg", source.max_elevation_deg);
        AppendKeyUInt(text, "ring_count", source.ring_count);
        AppendKeyUInt(text, "width", source.width);
        AppendKeyUInt(text, "height", source.height);
        AppendKeyFloat(text, "alpha_cutoff", source.alpha_cutoff);
        AppendKeyInt(text, "material_policy", static_cast<int>(source.material_policy));
        AppendKeyString(text, "unit", source.unit);
        AppendVector3(text, "anchor", source.anchor);
        AppendVector3(text, "light_direction", source.light_direction);
        AppendVector3(text, "light_color", source.light_color);
        AppendVector3(text, "ambient_color", source.ambient_color);
        AppendVector3(text, "bounds_min", source.bounds_min);
        AppendVector3(text, "bounds_max", source.bounds_max);

        AppendKeyUInt(text, "dependencies", source.dependencies.GetCount());
        for (int i = 0; i < source.dependencies.GetCount(); ++i)
        {
            const ImpostorSourceDependency *dep = source.dependencies[i];
            if (!dep)
                continue;
            AppendKeyString(text, "dep.kind", dep->kind);
            AppendKeyString(text, "dep.uri", dep->uri);
            AppendKeyString(text, "dep.guid", dep->guid);
            AppendKeyString(text, "dep.content_hash", dep->content_hash);
        }
        AppendKeyUInt(text, "channels", source.channels.GetCount());
        for (int i = 0; i < source.channels.GetCount(); ++i)
        {
            const ImpostorSourceChannel *ch = source.channels[i];
            if (!ch)
                continue;
            AppendKeyInt(text, "ch.channel", static_cast<int>(ch->channel));
            AppendKeyInt(text, "ch.storage", static_cast<int>(ch->storage));
            AppendKeyUInt(text, "ch.atlas_columns", ch->atlas_columns);
            AppendKeyUInt(text, "ch.atlas_rows", ch->atlas_rows);
            AppendKeyString(text, "ch.array_uri", ch->array_uri);
            AppendKeyString(text, "ch.array_guid", ch->array_guid);
            AppendKeyString(text, "ch.format", ch->format);
            AppendKeyUInt(text, "ch.width", ch->width);
            AppendKeyUInt(text, "ch.height", ch->height);
            AppendKeyUInt(text, "ch.mipmaps", ch->mipmaps);
            AppendKeyString(text, "ch.mip_policy", ch->mip_policy);
            AppendKeyUInt(text, "ch.layer_count", ch->layer_count);
            AppendKeyString(text, "ch.content_hash", ch->content_hash);
            AppendKeyUInt(text, "ch.layers", ch->layers.GetCount());
            for (int l = 0; l < ch->layers.GetCount(); ++l)
            {
                const ImpostorSourceLayerRef *layer = ch->layers[l];
                if (!layer)
                    continue;
                AppendKeyString(text, "layer.guid", layer->guid);
                AppendKeyString(text, "layer.content_hash", layer->content_hash);
            }
        }
        AppendKeyUInt(text, "views", source.views.GetCount());
        for (int i = 0; i < source.views.GetCount(); ++i)
        {
            const ImpostorViewRecord &v = source.views[i];
            AppendKeyUInt(text, "view.layer", v.layer);
            AppendKeyUInt(text, "view.azimuth_index", v.azimuth_index);
            AppendKeyUInt(text, "view.elevation_index", v.elevation_index);
            AppendKeyInt(text, "view.pole", v.pole ? 1 : 0);
            AppendKeyFloat(text, "view.azimuth_rad", v.azimuth_rad);
            AppendKeyFloat(text, "view.elevation_rad", v.elevation_rad);
            AppendVector3(text, "view.direction", v.direction);
            AppendVector3(text, "view.right", v.right);
            AppendVector3(text, "view.up", v.up);
            AppendVector3(text, "view.center", v.center);
            AppendKeyFloat(text, "view.half_extent", v.half_extent);
            AppendKeyFloat(text, "view.depth_min", v.depth_min);
            AppendKeyFloat(text, "view.depth_max", v.depth_max);
        }

        ValueArray<uint8_t> digest;
        digest.Resize(static_cast<int>(digest_size));
        if (!util::hash::Hash(algorithm, text.c_str(), static_cast<size_t>(text.Length()),
                              digest.GetData()))
        {
            SetError(out_error, "hash computation failed");
            return false;
        }
        ValueArray<char> hex;
        hex.Resize(static_cast<int>(digest_size * 2u + 1u));
        util::hash::DigestToLowerHex(digest.GetData(), digest_size, hex.GetData());
        hex[static_cast<int>(digest_size * 2u)] = 0;
        out_hash = AnsiString(hex.GetData(), static_cast<int>(digest_size * 2u));
        return true;
    }

    bool ParseImpostorAssetSourceText(const char *text, const int text_size,
                                      ImpostorSourceData &out,
                                      AnsiString *out_error)
    {
        out = ImpostorSourceData();
        if (!text || text_size <= 0)
        {
            SetError(out_error, "impostor source TOML is empty");
            return false;
        }
        serialize::Value root;
        serialize::TomlParseError toml_error;
        if (!serialize::FromTomlText(text, static_cast<size_t>(text_size), root, &toml_error))
        {
            AnsiString detail = toml_error.detail.IsEmpty() ? toml_error.title : toml_error.detail;
            if (detail.IsEmpty())
                detail = "invalid TOML syntax";
            if (out_error)
                *out_error = detail;
            return false;
        }
        if (!root.IsTable())
        {
            SetError(out_error, "impostor source root must be a table");
            return false;
        }
        const serialize::Value *schema_node = root.FindFieldExact("schema");
        uint64_t declared_schema = 0u;
        if (!schema_node)
        {
            SetError(out_error, "impostor source TOML is missing schema; author migration requires explicit "
                                "schema = 3, unit, bounds and anchor");
            return false;
        }
        if (!schema_node->IsInteger() || !schema_node->GetUInt(declared_schema))
        {
            SetError(out_error, "impostor source schema must be an unsigned integer");
            return false;
        }
        if (declared_schema != kImpostorAssetSchema)
        {
            SetError(out_error, declared_schema < kImpostorAssetSchema
                ? AnsiString("unsupported impostor asset schema ") + AnsiString::numberOf(declared_schema)
                  + AnsiString("; author migration to schema 3 is required: explicitly set unit, "
                               "bounds, anchor and verify views/channels, then rebake")
                : AnsiString("unsupported impostor asset schema ") + AnsiString::numberOf(declared_schema)
                  + AnsiString(" (expected 3)"));
            return false;
        }
        AnsiString key_error;
        if (!ValidateSourceTables(root, key_error))
        {
            SetError(out_error, key_error);
            return false;
        }
        serialize::Archive archive;
        serialize::TomlParseError generated_error;
        if (!serialize::LoadFromTomlText(text, static_cast<size_t>(text_size), out,
                                         &archive, &generated_error))
        {
            AnsiString detail = generated_error.Format();
            if (detail.IsEmpty())
                detail = AnsiString(archive.FailedPath()) + ": " + AnsiString(archive.ErrorMessage());
            if (detail.IsEmpty())
                detail = "impostor source TOML does not match schema";
            SetError(out_error, detail);
            out = ImpostorSourceData();
            return false;
        }
        AnsiString validate_error;
        if (!ValidateImpostorSourceData(out, false, &validate_error))
        {
            SetError(out_error, validate_error);
            out = ImpostorSourceData();
            return false;
        }
        if (out_error)
            out_error->Clear();
        return true;
    }

    bool ParseImpostorAssetSourceFile(const OSString &path,
                                      ImpostorSourceData &out,
                                      AnsiString *out_error)
    {
        out = ImpostorSourceData();
        io::OpenFileInputStream input(path);
        if (!input)
        {
            SetError(out_error, AnsiString("cannot open impostor source file"));
            return false;
        }
        const int64 size = input->GetSize();
        if (size <= 0 || size > 16ll * 1024ll * 1024ll)
        {
            SetError(out_error, "impostor source file has invalid size");
            return false;
        }
        ValueArray<char> bytes;
        bytes.Resize(static_cast<int>(size));
        if (input->Read(bytes.GetData(), size) != size)
        {
            SetError(out_error, "cannot read impostor source file");
            return false;
        }
        return ParseImpostorAssetSourceText(bytes.GetData(), static_cast<int>(size), out, out_error);
    }

    bool BuildImpostorBakedData(const ImpostorSourceData &source,
                                ImpostorBakedData &out,
                                AnsiString *out_error)
    {
        out = ImpostorBakedData();
        if (!ValidateImpostorSourceData(source, true, out_error))
            return false;
        ValueArray<ImpostorViewRecord> views;
        uint32_t ring_count = 0u;
        if (!BuildImpostorViewRecords(source, views, ring_count, out_error))
            return false;

        out.schema = kImpostorAssetSchema;
        out.id = source.id;
        out.name = source.name;
        out.mode = source.mode;
        out.depth = source.depth;
        out.material_policy = source.material_policy;
        out.unit = source.unit;
        out.anchor = source.anchor;
        out.view_distribution = source.view_distribution;
        out.azimuth_count = source.azimuth_count;
        out.elevation_count = source.elevation_count;
        out.base_elevation_deg = source.base_elevation_deg;
        out.min_elevation_deg = source.min_elevation_deg;
        out.max_elevation_deg = source.max_elevation_deg;
        out.ring_count = ring_count;
        out.width = source.width;
        out.height = source.height;
        out.alpha_cutoff = source.alpha_cutoff;
        out.light_direction = source.light_direction;
        out.light_color = source.light_color;
        out.ambient_color = source.ambient_color;
        out.bounds_min = source.bounds_min;
        out.bounds_max = source.bounds_max;
        out.views.Reserve(views.GetCount());
        for (int i = 0; i < views.GetCount(); ++i)
            out.views.Add(views[i]);

        ImpostorChannel required[kImpostorChannelCount];
        const int required_count = GetRequiredImpostorChannels(source.mode, source.depth, required);
        for (int r = 0; r < required_count; ++r)
        {
            const ImpostorSourceChannel *src = nullptr;
            for (int i = 0; i < source.channels.GetCount(); ++i)
            {
                if (source.channels[i] && source.channels[i]->channel == required[r])
                {
                    src = source.channels[i];
                    break;
                }
            }
            if (!src)
            {
                SetError(out_error, "required channel missing during bake");
                out = ImpostorBakedData();
                return false;
            }
            ImpostorChannelAssetDesc desc;
            if (!GetImpostorChannelAssetDesc(required[r], desc))
            {
                SetError(out_error, "required channel has no descriptor");
                out = ImpostorBakedData();
                return false;
            }
            ImpostorBakedChannel *dst = out.channels.Create();
            dst->channel = required[r];
            dst->storage = src->storage;
            dst->atlas_columns = src->atlas_columns;
            dst->atlas_rows = src->atlas_rows;
            dst->array_guid = src->array_guid;
            dst->format = src->format;
            dst->width = src->width;
            dst->height = src->height;
            dst->mipmaps = src->mipmaps;
            dst->mip_policy = src->mip_policy;
            dst->semantic = desc.semantic;
            dst->color_space = desc.color_space;
            dst->encoding = desc.encoding;
            dst->layer_count = static_cast<uint32_t>(views.GetCount());
            for (int l = 0; l < src->layers.GetCount(); ++l)
            {
                ImpostorBakedLayerRef *layer = dst->layers.Create();
                layer->guid = src->layers[l]->guid;
            }
        }
        if (!ValidateImpostorBakedData(out, out_error))
        {
            out = ImpostorBakedData();
            return false;
        }
        return true;
    }

    bool ValidateImpostorBakedData(const ImpostorBakedData &baked,
                                   AnsiString *out_error)
    {
        ImpostorAssetError code = ImpostorAssetError::Ok;
        if (baked.schema != kImpostorAssetSchema)
            return Fail(code, ImpostorAssetError::InvalidSchema, out_error,
                        "unsupported baked impostor schema (expected 3; rebake the asset)");
        if (baked.unit.IsEmpty() && baked.schema >= kImpostorAssetSchema)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "baked asset unit is empty");
        if (!IsFiniteVec3(baked.anchor))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "invalid baked anchor");
        if (baked.id.IsEmpty() || !IsValidGuidText(baked.id))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "baked impostor id is not a valid AssetID");
        if (baked.name.IsEmpty())
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "baked impostor name is empty");
        if (baked.mode != ImpostorMaterialMode::FixedColor
         && baked.mode != ImpostorMaterialMode::PBRSurface)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "unsupported baked material mode");
        if (baked.depth != ImpostorDepthEncoding::None
         && baked.depth != ImpostorDepthEncoding::Unorm8)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "unsupported baked depth encoding");
        if (baked.width == 0u || baked.height == 0u || baked.width > 4096u || baked.height > 4096u)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "invalid baked dimensions");
        if (!IsFinite(baked.alpha_cutoff) || baked.alpha_cutoff < 0.0f || baked.alpha_cutoff > 1.0f)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "invalid baked alpha_cutoff");
        if (!IsFiniteVec3(baked.light_direction) || !IsFiniteVec3(baked.light_color)
         || !IsFiniteVec3(baked.ambient_color))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "invalid baked lighting");
        ImpostorBounds bounds;
        if (!BoundsFromVectors(baked.bounds_min, baked.bounds_max, bounds))
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error, "invalid baked bounds");
        ImpostorViewLayout layout;
        if (!BuildLayoutFromBaked(baked, layout, out_error))
            return false;
        const int view_count = layout.views.GetCount();
        if (view_count <= 0 || view_count > kTextureArrayMaxLayers)
            return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                        "baked view count out of supported range");
        if (baked.ring_count != layout.ring_count)
            return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                        "baked ring_count does not match distribution");
        if (baked.views.GetCount() != view_count)
            return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                        "baked view record count mismatch");
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
                return Fail(code, ImpostorAssetError::InvalidSpec, out_error,
                            "cannot frame baked view from bounds");
            const ImpostorViewRecord expected = MakeViewRecord(layout.views[i], framing);
            if (!ViewRecordsMatch(baked.views[i], expected))
                return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                            "baked view record does not match distribution/bounds");
        }

        ImpostorChannel required[kImpostorChannelCount];
        const int required_count = GetRequiredImpostorChannels(baked.mode, baked.depth, required);
        if (baked.channels.GetCount() != required_count)
            return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                        "baked channel count does not match mode/depth");
        for (int r = 0; r < required_count; ++r)
        {
            const ImpostorBakedChannel *ch = baked.channels[r];
            if (!ch || ch->channel != required[r])
                return Fail(code, ImpostorAssetError::MetadataMismatch, out_error,
                            "baked channels are missing, reordered or unsupported");
            const AnsiString where = AnsiString("baked channel ") + GetImpostorChannelName(ch->channel);
            if (!IsValidChannel(ch->channel))
                return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                              where.c_str(), "unsupported channel value");
            if (ch->array_guid.IsEmpty() || !IsValidGuidText(ch->array_guid))
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "array_guid is not a valid AssetID");
            if (ch->format != GetImpostorChannelAssetFormat(ch->channel))
                return FailAt(code, ImpostorAssetError::UnsupportedChannel, out_error,
                              where.c_str(), AnsiString("unsupported format: ") + ch->format);
            if (ch->width != baked.width || ch->height != baked.height)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel dimensions do not match asset");
            if (ch->storage != ImpostorStorageKind::TextureArray && ch->storage != ImpostorStorageKind::Atlas2D)
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "unsupported texture storage kind");
            if (ch->storage == ImpostorStorageKind::Atlas2D)
            {
                if (ch->atlas_columns == 0u || ch->atlas_rows == 0u
                 || static_cast<uint64_t>(ch->atlas_columns) * ch->atlas_rows < static_cast<uint64_t>(view_count)
                 || ch->mipmaps != 1u || ch->mip_policy != "source")
                    return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                                  where.c_str(), "invalid atlas cell grid/mip contract");
            }
            else if (ch->atlas_columns != 0u || ch->atlas_rows != 0u)
                return FailAt(code, ImpostorAssetError::InvalidSpec, out_error,
                              where.c_str(), "texture_array must not declare atlas grid");
            if (ch->mipmaps < 1u || !IsValidMipPolicy(ch->mip_policy))
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "invalid mip contract");
            ImpostorChannelAssetDesc desc;
            if (!GetImpostorChannelAssetDesc(ch->channel, desc)
             || ch->semantic != desc.semantic || ch->color_space != desc.color_space
             || ch->encoding != desc.encoding)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "channel semantic descriptor mismatch");
            if (ch->layer_count != static_cast<uint32_t>(view_count)
             || ch->layers.GetCount() != view_count)
                return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                              where.c_str(), "layer count does not match views");
            for (int l = 0; l < ch->layers.GetCount(); ++l)
            {
                const ImpostorBakedLayerRef *layer = ch->layers[l];
                if (!layer || layer->guid.IsEmpty() || !IsValidGuidText(layer->guid))
                    return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                  where.c_str(), "invalid layer GUID");
                if (ch->storage == ImpostorStorageKind::Atlas2D)
                {
                    if (layer->guid != ch->array_guid)
                        return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                      where.c_str(), "atlas layer GUID must reference its atlas texture");
                    continue;
                }
                for (int p = 0; p < l; ++p)
                    if (ch->layers[p] && ch->layers[p]->guid == layer->guid)
                        return FailAt(code, ImpostorAssetError::MetadataMismatch, out_error,
                                      where.c_str(), "duplicate layer GUID");
            }
        }
        if (out_error)
            out_error->Clear();
        return true;
    }

    bool EncodeImpostorBakedData(const ImpostorBakedData &baked,
                                 ValueArray<uint8_t> &out_bytes,
                                 AnsiString *out_error)
    {
        out_bytes.Clear();
        if (!ValidateImpostorBakedData(baked, out_error))
            return false;
        AnsiString encode_error;
        if (!serialize::fb::EncodeToFlatBuffers<ImpostorBakedData>(
                out_bytes, baked, kImpostorAssetFileIdentifier, &encode_error))
        {
            if (out_error)
                *out_error = encode_error.IsEmpty() ? AnsiString("FlatBuffers encode failed") : encode_error;
            out_bytes.Clear();
            return false;
        }
        return true;
    }

    bool DecodeImpostorBakedData(const void *data, const size_t size,
                                 ImpostorBakedData &out,
                                 AnsiString *out_error)
    {
        out = ImpostorBakedData();
        if (!data || size == 0u)
        {
            SetError(out_error, "baked impostor data is empty");
            return false;
        }
        uint32_t encoded_schema = 0u;
        const BakedVersionProbe probe = ReadBakedSchema(data, size, encoded_schema);
        if (probe != BakedVersionProbe::Ok)
        {
            SetError(out_error, probe == BakedVersionProbe::UnsupportedSchema
                ? AnsiString("unsupported baked impostor schema (expected 3; rebake the asset)")
                : AnsiString("invalid baked impostor FlatBuffers header or version slot"));
            return false;
        }
        AnsiString decode_error;
        if (!serialize::fb::VerifyAndDecodeFlatBuffers<ImpostorBakedData>(
                data, size, out, kImpostorAssetFileIdentifier, &decode_error))
        {
            if (out_error)
                *out_error = decode_error.IsEmpty() ? AnsiString("FlatBuffers decode failed") : decode_error;
            out = ImpostorBakedData();
            return false;
        }
        AnsiString validate_error;
        if (!ValidateImpostorBakedData(out, &validate_error))
        {
            SetError(out_error, validate_error);
            out = ImpostorBakedData();
            return false;
        }
        if (out_error)
            out_error->Clear();
        return true;
    }

    bool LoadImpostorAsset(const AnsiString &uri,
                           ImpostorBakedData &out,
                           AnsiString *out_error)
    {
        out = ImpostorBakedData();
        AnsiString io_error;
        io::InputStream *stream = OpenAssetInputStream(
            ToOSString(uri.c_str()), hgl::asset::AssetType::Impostor, &io_error);
        if (!stream)
        {
            SetError(out_error, io_error.IsEmpty() ? AnsiString("cannot open impostor asset stream") : io_error);
            return false;
        }
        ValueArray<uint8_t> bytes;
        const int64 known_size = stream->CanSize() ? stream->GetSize() : -1;
        bool read_ok = true;
        if (known_size > 0 && known_size <= 64ll * 1024ll * 1024ll)
        {
            bytes.Resize(static_cast<int>(known_size));
            read_ok = stream->Read(bytes.GetData(), known_size) == known_size;
        }
        else if (known_size > 64ll * 1024ll * 1024ll)
        {
            read_ok = false;
        }
        else
        {
            uint8_t chunk[8192];
            for (;;)
            {
                const int64 got = stream->Read(chunk, static_cast<int64>(sizeof(chunk)));
                if (got < 0)
                {
                    read_ok = false;
                    break;
                }
                if (got == 0)
                    break;
                bytes.Add(chunk, static_cast<int>(got));
                if (bytes.GetCount() > 64 * 1024 * 1024)
                {
                    read_ok = false;
                    break;
                }
            }
        }
        delete stream;
        if (!read_ok || bytes.GetCount() == 0)
        {
            SetError(out_error, "cannot read impostor asset bytes");
            return false;
        }
        return DecodeImpostorBakedData(bytes.GetData(), static_cast<size_t>(bytes.GetCount()),
                                       out, out_error);
    }
}
