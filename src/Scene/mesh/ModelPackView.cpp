#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/type/ValueArray.h>
#include <hgl/asset/AssetID.h>

#include <cstring>
#include <cstdlib>

namespace hgl::scene::modelpack
{
    namespace
    {
        bool FailDiag(ModelPackDiagnostic *diag, ModelPackError code,
                      uint32_t table_type = 0, uint32_t row = 0xFFFFFFFFu)
        {
            if (diag)
            {
                diag->code = code;
                diag->table_type = table_type;
                diag->row = row;
            }
            return false;
        }

        char LowerAscii(char c)
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
        }

        bool EndsWithNoCase(const char *s, uint32_t len, const char *suffix)
        {
            const uint32_t sl = static_cast<uint32_t>(std::strlen(suffix));
            if (!s || len < sl)
                return false;
            for (uint32_t i = 0; i < sl; ++i)
                if (LowerAscii(s[len - sl + i]) != LowerAscii(suffix[i]))
                    return false;
            return true;
        }

        struct ExtensionSpec
        {
            ModelTableType type;
            uint32_t row_bytes;
            bool has_fixed_stride;
            bool single_row;
        };

        const ExtensionSpec kExtensionSpecs[] = {
            { ModelTableType::ModelBoundsSummary, sizeof(PackedModelBoundsSummary), false, true },
            { ModelTableType::ShadowProxyDesc, sizeof(PackedShadowProxyDesc), false, false },
            { ModelTableType::SimpleColliderTable, sizeof(PackedSimpleCollider), true, false },
            { ModelTableType::ConvexHullLodTable, sizeof(PackedConvexHullLod), true, false },
            { ModelTableType::ConvexHullTable, sizeof(PackedConvexHull), true, false },
            { ModelTableType::ConvexHullVertexBlob, static_cast<uint32_t>(sizeof(float) * 3), false, false },
            { ModelTableType::ConvexHullIndexBlob, static_cast<uint32_t>(sizeof(uint32_t)), false, false },
            { ModelTableType::CollisionRefTable, sizeof(PackedCollisionRef), true, false },
            { ModelTableType::LightTable, sizeof(PackedModelLight), true, false },
            { ModelTableType::SocketTable, sizeof(PackedModelSocket), true, false },
            { ModelTableType::SkeletonTable, sizeof(PackedSkeleton), true, false },
            { ModelTableType::JointTable, sizeof(PackedJoint), true, false },
            { ModelTableType::AnimationClipTable, sizeof(PackedAnimClip), true, false },
            { ModelTableType::AnimChannelTable, sizeof(PackedAnimChannel), true, false },
            { ModelTableType::AnimKeyframeBlob, static_cast<uint32_t>(sizeof(float)), false, false },
            { ModelTableType::SkeletonAssetTable, sizeof(PackedSkeletonRef), true, false },
            { ModelTableType::AnimAssetTable, sizeof(PackedAnimRef), true, false },
        };

        const ExtensionSpec *FindExtensionSpec(uint32_t type)
        {
            for (const ExtensionSpec &s : kExtensionSpecs)
                if (static_cast<uint32_t>(s.type) == type)
                    return &s;
            return nullptr;
        }
    }

    const char *GetModelPackErrorName(ModelPackError code)
    {
        switch (code)
        {
            case ModelPackError::Ok: return "ok";
            case ModelPackError::InvalidArgument: return "invalid_argument";
            case ModelPackError::UnsupportedVersion: return "unsupported_model_pack_version";
            case ModelPackError::BadMagic: return "bad_magic";
            case ModelPackError::BadHeader: return "bad_header";
            case ModelPackError::BadDirectory: return "bad_directory";
            case ModelPackError::DuplicateTable: return "duplicate_table";
            case ModelPackError::MissingTable: return "missing_required_table";
            case ModelPackError::BadTableRange: return "table_range_out_of_payload";
            case ModelPackError::BadStride: return "bad_table_stride";
            case ModelPackError::BadTableSize: return "bad_table_size";
            case ModelPackError::BadNameTable: return "bad_name_table";
            case ModelPackError::BadStringRef: return "bad_string_reference";
            case ModelPackError::BadIndex: return "bad_cross_table_index";
            case ModelPackError::BadNode: return "bad_node_hierarchy";
            case ModelPackError::BadMaterial: return "bad_material_binding";
            case ModelPackError::BadGeometry: return "bad_geometry_reference";
            case ModelPackError::BadExtension: return "bad_extension_table";
            default: return "unknown_model_pack_error";
        }
    }

    bool IsModelPackRelativePath(const char *path, uint32_t length, const char *required_suffix)
    {
        if (!path || length == 0)
            return false;
        if (path[0] == '/' || path[0] == '\\' || path[length - 1] == '/')
            return false;
        if (required_suffix && !EndsWithNoCase(path, length, required_suffix))
            return false;

        uint32_t seg_begin = 0;
        for (uint32_t i = 0; i <= length; ++i)
        {
            const char c = (i < length) ? path[i] : '/';
            if (c == '\0' || c == '\\' || c == ':')
                return false;
            if (static_cast<unsigned char>(c) < 0x20)
                return false;
            if (c == '/')
            {
                const uint32_t seg_len = i - seg_begin;
                if (seg_len == 0)
                    return false;
                if (seg_len == 1 && path[seg_begin] == '.')
                    return false;
                if (seg_len == 2 && path[seg_begin] == '.' && path[seg_begin + 1] == '.')
                    return false;
                seg_begin = i + 1;
            }
        }
        return true;
    }

    bool GetModelPackString(const ModelPackView &view, uint32_t offset, uint32_t length, AnsiString &out)
    {
        out.Clear();
        if (length == 0)
            return offset <= view.string_pool_size;
        if (!view.string_pool || offset > view.string_pool_size || length > view.string_pool_size - offset)
            return false;
        out = AnsiString(reinterpret_cast<const char *>(view.string_pool + offset), static_cast<int>(length));
        return true;
    }

    bool GetModelPackName(const ModelPackView &view, int32_t name_index, AnsiString &out)
    {
        out.Clear();
        if (name_index < 0)
            return true;
        if (!view.name_table || static_cast<uint32_t>(name_index) >= view.name_count)
            return false;

        const uint8_t *p = view.name_table + 4;
        const uint8_t *lengths = p;
        p += view.name_count;

        for (int32_t i = 0; i < name_index; ++i)
            p += static_cast<uint32_t>(lengths[i]) + 1u;

        const uint32_t len = lengths[name_index];
        if (len > 0)
            out = AnsiString(reinterpret_cast<const char *>(p), static_cast<int>(len));
        return true;
    }

    bool ParseModelPack(const void *header_raw, uint32_t header_len,
                        const void *payload_raw, uint32_t payload_len,
                        ModelPackView &out, ModelPackDiagnostic *diag)
    {
        out = ModelPackView{};
        if (diag)
            *diag = ModelPackDiagnostic{};

        if (!header_raw || !payload_raw || header_len < sizeof(ModelPackHeader) || payload_len == 0)
            return FailDiag(diag, ModelPackError::InvalidArgument);

        ModelPackHeader h{};
        std::memcpy(&h, header_raw, sizeof(h));

        if (h.magic != kModelPackV4Magic)
            return FailDiag(diag, ModelPackError::BadMagic);
        if (h.version_major != kModelPackVersionMajor || h.version_minor != kModelPackVersionMinor)
            return FailDiag(diag, ModelPackError::UnsupportedVersion);
        if (h.flags != kModelPackFlagLittleEndian || h.reserved != 0)
            return FailDiag(diag, ModelPackError::BadHeader);
        if (h.payload_size == 0 || h.payload_size > payload_len || h.dir_count == 0)
            return FailDiag(diag, ModelPackError::BadHeader);
        if (h.payload_size > 0xFFFFFFFFu - 4u || h.payload_size < 4)
            return FailDiag(diag, ModelPackError::BadHeader);

        const uint64_t dir_bytes64 = static_cast<uint64_t>(h.dir_count) * sizeof(ModelTableDesc);
        if (dir_bytes64 > h.payload_size || h.dir_offset > h.payload_size - static_cast<uint32_t>(dir_bytes64))
            return FailDiag(diag, ModelPackError::BadDirectory);
        if ((h.dir_offset & 3u) != 0)
            return FailDiag(diag, ModelPackError::BadDirectory);

        const uint32_t dir_bytes = static_cast<uint32_t>(dir_bytes64);
        const uint32_t dir_end = h.dir_offset + dir_bytes;
        const uint8_t *payload = reinterpret_cast<const uint8_t *>(payload_raw);

        out.header = h;
        out.dir = reinterpret_cast<const ModelTableDesc *>(payload + h.dir_offset);
        out.dir_count = h.dir_count;

        bool seen[256] = {};
        for (uint32_t i = 0; i < h.dir_count; ++i)
        {
            const ModelTableDesc &td = out.dir[i];
            if (td.type < 256)
            {
                if (seen[td.type])
                    return FailDiag(diag, ModelPackError::DuplicateTable, td.type, i);
                seen[td.type] = true;
            }
            if (td.type > 11 && td.type < 20)
                return FailDiag(diag, ModelPackError::BadExtension, td.type, i);
            if (td.offset > h.payload_size || td.size > h.payload_size - td.offset)
                return FailDiag(diag, ModelPackError::BadTableRange, td.type, i);
            if (td.size > 0)
            {
                const uint32_t td_end = td.offset + td.size;
                if (td.offset < dir_end && td_end > h.dir_offset)
                    return FailDiag(diag, ModelPackError::BadDirectory, td.type, i);
            }
        }

        auto get_table = [&](ModelTableType type, const uint8_t *&ptr, uint32_t &size) -> const ModelTableDesc *
        {
            const ModelTableDesc *td = FindTableDesc(out.dir, out.dir_count, type);
            ptr = nullptr;
            size = 0;
            if (!td)
                return nullptr;
            if (!TryGetTableRange(payload, h.payload_size, td, ptr, size))
                return nullptr;
            return td;
        };

        // NameTable (required)
        {
            const uint8_t *p = nullptr;
            uint32_t sz = 0;
            const ModelTableDesc *td = get_table(ModelTableType::NameTable, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::NameTable));
            if (td->stride != 0)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            if (sz < 4)
                return FailDiag(diag, ModelPackError::BadNameTable, td->type);

            uint32_t count = 0;
            std::memcpy(&count, p, 4);
            if (static_cast<uint64_t>(count) + 4ull > sz)
                return FailDiag(diag, ModelPackError::BadNameTable, td->type);
            uint64_t pos = 4ull + count;
            for (uint32_t i = 0; i < count; ++i)
            {
                pos += static_cast<uint64_t>(p[4 + i]) + 1ull;
                if (pos > sz)
                    return FailDiag(diag, ModelPackError::BadNameTable, td->type, i);
            }
            if (pos != sz)
                return FailDiag(diag, ModelPackError::BadNameTable, td->type);
            out.name_table = p;
            out.name_table_size = sz;
            out.name_count = count;
        }

        auto expect_table = [&](ModelTableType type, uint32_t row_bytes,
                                const uint8_t *&ptr, uint32_t &count) -> bool
        {
            const uint8_t *p = nullptr;
            uint32_t sz = 0;
            const ModelTableDesc *td = get_table(type, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(type));
            if (td->stride != row_bytes)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            if (sz % row_bytes != 0)
                return FailDiag(diag, ModelPackError::BadTableSize, td->type);
            ptr = p;
            count = sz / row_bytes;
            return true;
        };

        {
            const uint8_t *p = nullptr;
            if (!expect_table(ModelTableType::NodeTable, sizeof(PackedNode), p, out.node_count))
                return false;
            out.nodes = reinterpret_cast<const PackedNode *>(p);

            if (!expect_table(ModelTableType::PrimitiveTable, sizeof(PackedPrimitive), p, out.primitive_count))
                return false;
            out.primitives = reinterpret_cast<const PackedPrimitive *>(p);

            if (!expect_table(ModelTableType::MaterialTable, sizeof(PackedMaterial), p, out.material_count))
                return false;
            out.materials = reinterpret_cast<const PackedMaterial *>(p);

            if (!expect_table(ModelTableType::GeometryTable, sizeof(PackedGeometry), p, out.geometry_count))
                return false;
            out.geometries = reinterpret_cast<const PackedGeometry *>(p);
        }

        if (out.node_count != h.node_count || out.primitive_count != h.primitive_count
         || out.material_count != h.material_count || out.geometry_count != h.geometry_count)
            return FailDiag(diag, ModelPackError::BadHeader);

        // Optional core tables
        {
            const uint8_t *p = nullptr;
            uint32_t sz = 0;
            const ModelTableDesc *td = get_table(ModelTableType::NodePrimIndex, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::NodePrimIndex));
            if (td->stride != sizeof(int32_t) || sz % sizeof(int32_t) != 0)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            out.node_prim_index = reinterpret_cast<const int32_t *>(p);
            out.node_prim_index_count = sz / sizeof(int32_t);
            td = get_table(ModelTableType::NodeChildIndex, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::NodeChildIndex));
            if (td->stride != sizeof(int32_t) || sz % sizeof(int32_t) != 0)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            out.node_child_index = reinterpret_cast<const int32_t *>(p);
            out.node_child_index_count = sz / sizeof(int32_t);
            td = get_table(ModelTableType::RootIndex, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::RootIndex));
            if (td->stride != sizeof(int32_t) || sz % sizeof(int32_t) != 0)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            out.roots = reinterpret_cast<const int32_t *>(p);
            out.root_count = sz / sizeof(int32_t);
            if (out.root_count != h.root_count)
                return FailDiag(diag, ModelPackError::BadHeader, static_cast<uint32_t>(ModelTableType::RootIndex));
            if (out.root_count > 0 && !out.roots)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::RootIndex));

            td = get_table(ModelTableType::TRSTable, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::TRSTable));
            if (td->stride != sizeof(PackedTRS) || sz % sizeof(PackedTRS) != 0)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            out.trs = reinterpret_cast<const PackedTRS *>(p);
            out.trs_count = sz / sizeof(PackedTRS);
            td = get_table(ModelTableType::BoundsTable, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::BoundsTable));
            const uint32_t rb = static_cast<uint32_t>(sizeof(math::BoundingVolumesData));
            if (td->stride != rb || sz % rb != 0)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            out.bounds = p;
            out.bounds_count = sz / rb;
            td = get_table(ModelTableType::StringPool, p, sz);
            if (!td)
                return FailDiag(diag, ModelPackError::MissingTable, static_cast<uint32_t>(ModelTableType::StringPool));
            if (td->stride != 1)
                return FailDiag(diag, ModelPackError::BadStride, td->type);
            out.string_pool = p;
            out.string_pool_size = sz;
        }

        // GeometryTable
        for (uint32_t i = 0; i < out.geometry_count; ++i)
        {
            const PackedGeometry &g = out.geometries[i];
            if (g.original_index < 0 || hgl::asset::AssetID::FromBytes(g.geometry_id.bytes).IsZero())
                return FailDiag(diag, ModelPackError::BadGeometry,
                                static_cast<uint32_t>(ModelTableType::GeometryTable), i);
        }

        // MaterialTable
        for (uint32_t i = 0; i < out.material_count; ++i)
        {
            const PackedMaterial &m = out.materials[i];
            if (m.original_index < 0
             || hgl::asset::AssetID::FromBytes(m.recipe_id.bytes).IsZero())
                return FailDiag(diag, ModelPackError::BadMaterial,
                                static_cast<uint32_t>(ModelTableType::MaterialTable), i);
            if (m.name_index < -1 || m.name_index >= static_cast<int32_t>(out.name_count))
                return FailDiag(diag, ModelPackError::BadIndex,
                                static_cast<uint32_t>(ModelTableType::MaterialTable), i);
            const bool has_data_id =
                !hgl::asset::AssetID::FromBytes(m.data_id.bytes).IsZero();
            if (!has_data_id)
            {
                if (m.data_row != -1)
                    return FailDiag(diag, ModelPackError::BadMaterial,
                                    static_cast<uint32_t>(ModelTableType::MaterialTable), i);
            }
            else
            {
                if (m.data_row < 0)
                    return FailDiag(diag, ModelPackError::BadMaterial,
                                    static_cast<uint32_t>(ModelTableType::MaterialTable), i);
            }
        }

        // PrimitiveTable
        for (uint32_t i = 0; i < out.primitive_count; ++i)
        {
            const PackedPrimitive &p = out.primitives[i];
            if (p.reserved != 0 || p.original_index < 0)
                return FailDiag(diag, ModelPackError::BadIndex,
                                static_cast<uint32_t>(ModelTableType::PrimitiveTable), i);
            if (p.geometry_index < 0 || static_cast<uint32_t>(p.geometry_index) >= out.geometry_count)
                return FailDiag(diag, ModelPackError::BadIndex,
                                static_cast<uint32_t>(ModelTableType::PrimitiveTable), i);
            if (p.material_index < -1 || (p.material_index >= 0
                && static_cast<uint32_t>(p.material_index) >= out.material_count))
                return FailDiag(diag, ModelPackError::BadIndex,
                                static_cast<uint32_t>(ModelTableType::PrimitiveTable), i);
        }

        if (h.model_name_index < -1 || h.model_name_index >= static_cast<int32_t>(out.name_count))
            return FailDiag(diag, ModelPackError::BadIndex, static_cast<uint32_t>(ModelTableType::NameTable));

        // Node hierarchy: ranges, indices, unique parents, acyclic, roots.
        ValueArray<int32_t> parent;
        parent.Resize(out.node_count);
        for (uint32_t i = 0; i < out.node_count; ++i)
            parent[i] = -1;

        uint32_t total_node_prims = 0;
        uint32_t total_node_children = 0;
        for (uint32_t i = 0; i < out.node_count; ++i)
        {
            const PackedNode &n = out.nodes[i];
            if (n.name_index < -1 || n.name_index >= static_cast<int32_t>(out.name_count))
                return FailDiag(diag, ModelPackError::BadIndex, static_cast<uint32_t>(ModelTableType::NodeTable), i);
            if (n.trs_index < -1 || (n.trs_index >= 0 && static_cast<uint32_t>(n.trs_index) >= out.trs_count))
                return FailDiag(diag, ModelPackError::BadIndex, static_cast<uint32_t>(ModelTableType::NodeTable), i);
            if (n.bounds_index < -1 || (n.bounds_index >= 0 && static_cast<uint32_t>(n.bounds_index) >= out.bounds_count))
                return FailDiag(diag, ModelPackError::BadIndex, static_cast<uint32_t>(ModelTableType::NodeTable), i);
            if (n.first_primitive < 0 || n.primitive_count < 0
             || static_cast<uint32_t>(n.first_primitive) > out.node_prim_index_count
             || static_cast<uint32_t>(n.primitive_count) > out.node_prim_index_count - static_cast<uint32_t>(n.first_primitive))
                return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::NodeTable), i);
            if (n.first_child < 0 || n.child_count < 0
             || static_cast<uint32_t>(n.first_child) > out.node_child_index_count
             || static_cast<uint32_t>(n.child_count) > out.node_child_index_count - static_cast<uint32_t>(n.first_child))
                return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::NodeTable), i);
            total_node_prims += static_cast<uint32_t>(n.primitive_count);
            total_node_children += static_cast<uint32_t>(n.child_count);
        }
        if (total_node_prims != out.node_prim_index_count || total_node_children != out.node_child_index_count)
            return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::NodeTable));

        for (uint32_t i = 0; i < out.node_count; ++i)
        {
            const PackedNode &n = out.nodes[i];
            for (uint32_t k = 0; k < static_cast<uint32_t>(n.primitive_count); ++k)
            {
                const int32_t pi = out.node_prim_index[n.first_primitive + k];
                if (pi < 0 || static_cast<uint32_t>(pi) >= out.primitive_count)
                    return FailDiag(diag, ModelPackError::BadIndex, static_cast<uint32_t>(ModelTableType::NodePrimIndex),
                                    n.first_primitive + k);
            }
            for (uint32_t k = 0; k < static_cast<uint32_t>(n.child_count); ++k)
            {
                const int32_t ci = out.node_child_index[n.first_child + k];
                if (ci < 0 || static_cast<uint32_t>(ci) >= out.node_count || static_cast<uint32_t>(ci) == i)
                    return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::NodeChildIndex),
                                    n.first_child + k);
                if (parent[ci] != -1)
                    return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::NodeChildIndex),
                                    n.first_child + k);
                parent[ci] = static_cast<int32_t>(i);
            }
        }

        // Parent chain cycle detection + root bookkeeping.
        ValueArray<uint8_t> color;
        color.Resize(out.node_count);
        for (uint32_t i = 0; i < out.node_count; ++i)
            color[i] = 0;
        for (uint32_t i = 0; i < out.node_count; ++i)
        {
            if (color[i] != 0)
                continue;
            int32_t cur = static_cast<int32_t>(i);
            while (cur >= 0 && color[static_cast<uint32_t>(cur)] == 0)
            {
                color[static_cast<uint32_t>(cur)] = 1;
                cur = parent[static_cast<uint32_t>(cur)];
            }
            if (cur >= 0 && color[static_cast<uint32_t>(cur)] == 1)
                return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::NodeTable), static_cast<uint32_t>(cur));
            cur = static_cast<int32_t>(i);
            while (cur >= 0 && color[static_cast<uint32_t>(cur)] == 1)
            {
                color[static_cast<uint32_t>(cur)] = 2;
                cur = parent[static_cast<uint32_t>(cur)];
            }
        }

        if (out.node_count == 0 && out.root_count != 0)
            return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::RootIndex));
        ValueArray<uint8_t> root_seen;
        root_seen.Resize(out.node_count);
        for (uint32_t i = 0; i < out.node_count; ++i)
            root_seen[i] = 0;
        for (uint32_t i = 0; i < out.root_count; ++i)
        {
            const int32_t r = out.roots[i];
            if (r < 0 || static_cast<uint32_t>(r) >= out.node_count || parent[static_cast<uint32_t>(r)] != -1
             || root_seen[static_cast<uint32_t>(r)] != 0)
                return FailDiag(diag, ModelPackError::BadNode, static_cast<uint32_t>(ModelTableType::RootIndex), i);
            root_seen[static_cast<uint32_t>(r)] = 1;
        }

        // Extensions: validate only tables that are present; unknown types are skipped.
        for (uint32_t i = 0; i < h.dir_count; ++i)
        {
            const ModelTableDesc &td = out.dir[i];
            const ExtensionSpec *spec = FindExtensionSpec(td.type);
            if (!spec)
                continue;

            if (td.size == 0 || td.size % spec->row_bytes != 0)
                return FailDiag(diag, ModelPackError::BadExtension, td.type, i);
            (void)spec->has_fixed_stride;
            if (td.stride != 0 && td.stride != spec->row_bytes)
                return FailDiag(diag, ModelPackError::BadStride, td.type, i);
            if (spec->single_row && td.size != spec->row_bytes)
                return FailDiag(diag, ModelPackError::BadTableSize, td.type, i);

            if (td.type == static_cast<uint32_t>(ModelTableType::ModelBoundsSummary)
                || td.type == static_cast<uint32_t>(ModelTableType::SimpleColliderTable)
                || td.type == static_cast<uint32_t>(ModelTableType::CollisionRefTable)
                || td.type == static_cast<uint32_t>(ModelTableType::SkeletonAssetTable)
                || td.type == static_cast<uint32_t>(ModelTableType::AnimAssetTable))
            {
                const uint8_t *p = nullptr;
                uint32_t sz = 0;
                if (!TryGetTableRange(payload, h.payload_size, &td, p, sz))
                    return FailDiag(diag, ModelPackError::BadTableRange, td.type, i);
                if (td.type == static_cast<uint32_t>(ModelTableType::ModelBoundsSummary))
                    out.bounds_summary = reinterpret_cast<const PackedModelBoundsSummary *>(p);
                else if (td.type == static_cast<uint32_t>(ModelTableType::SimpleColliderTable))
                {
                    out.simple_colliders = reinterpret_cast<const PackedSimpleCollider *>(p);
                    out.simple_collider_count = sz / sizeof(PackedSimpleCollider);
                }
                else if (td.type == static_cast<uint32_t>(ModelTableType::CollisionRefTable))
                {
                    out.collision_refs = reinterpret_cast<const PackedCollisionRef *>(p);
                    out.collision_ref_count = sz / sizeof(PackedCollisionRef);
                }
                else if (td.type == static_cast<uint32_t>(ModelTableType::SkeletonAssetTable))
                {
                    out.skeleton_refs = reinterpret_cast<const PackedSkeletonRef *>(p);
                    out.skeleton_ref_count = sz / sizeof(PackedSkeletonRef);
                    for (uint32_t r = 0; r < out.skeleton_ref_count; ++r)
                    {
                        const PackedSkeletonRef &ref = out.skeleton_refs[r];
                        if (ref.name_index < -1
                            || (ref.name_index >= 0 && static_cast<uint32_t>(ref.name_index) >= out.name_count))
                            return FailDiag(diag, ModelPackError::BadIndex, td.type, r);
                        if (ref.skeleton_root_node < -1
                            || (ref.skeleton_root_node >= 0 && static_cast<uint32_t>(ref.skeleton_root_node) >= out.node_count))
                            return FailDiag(diag, ModelPackError::BadIndex, td.type, r);
                        if (UnpackAssetID(ref.skeleton_id).IsZero())
                            return FailDiag(diag, ModelPackError::BadExtension, td.type, r);
                    }
                }
                else
                {
                    out.anim_refs = reinterpret_cast<const PackedAnimRef *>(p);
                    out.anim_ref_count = sz / sizeof(PackedAnimRef);
                    for (uint32_t r = 0; r < out.anim_ref_count; ++r)
                    {
                        const PackedAnimRef &ref = out.anim_refs[r];
                        if (ref.name_index < -1
                            || (ref.name_index >= 0 && static_cast<uint32_t>(ref.name_index) >= out.name_count))
                            return FailDiag(diag, ModelPackError::BadIndex, td.type, r);
                        if (ref.flags != 0u)
                            return FailDiag(diag, ModelPackError::BadExtension, td.type, r);
                        if (UnpackAssetID(ref.anim_id).IsZero())
                            return FailDiag(diag, ModelPackError::BadExtension, td.type, r);
                    }
                }
            }
        }

        if (diag)
            *diag = ModelPackDiagnostic{};
        return true;
    }
}
