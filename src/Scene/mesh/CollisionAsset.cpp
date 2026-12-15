#include <hgl/scene/mesh/CollisionAsset.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/io/FileInputStream.h>

namespace hgl::scene::collision
{
    namespace
    {
        using namespace hgl::scene::modelpack;

        uint32_t ReadU32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0])
                 | (static_cast<uint32_t>(p[1]) << 8)
                 | (static_cast<uint32_t>(p[2]) << 16)
                 | (static_cast<uint32_t>(p[3]) << 24);
        }

        float ReadF32(const uint8_t *p)
        {
            union { uint32_t u; float f; } v;
            v.u = ReadU32(p);
            return v.f;
        }

        void SetError(AnsiString *error, const char *msg)
        {
            if (error)
                *error = msg;
        }

        struct MiniPackView
        {
            ValueArray<uint8_t> bytes;
            uint32_t count = 0;
            ValueArray<uint32_t> offsets; // absolute file offsets
            ValueArray<uint32_t> lengths;
            ValueArray<int32_t> name_offsets;
            ValueArray<int32_t> name_lengths;
        };

        bool LoadMiniPack(const OSString &path, MiniPackView &pack, AnsiString *error)
        {
            pack.bytes.Clear();
            pack.offsets.Clear();
            pack.lengths.Clear();
            pack.name_offsets.Clear();
            pack.name_lengths.Clear();
            pack.count = 0;

            hgl::io::OpenFileInputStream in(path);
            if (!in)
            {
                SetError(error, "cannot open MiniPack file");
                return false;
            }
            const int64_t size = in->GetSize();
            if (size < 20)
            {
                SetError(error, "MiniPack too small");
                return false;
            }
            pack.bytes.Resize(static_cast<int>(size));
            if (in->Read(pack.bytes.GetData(), static_cast<int>(size)) != size)
            {
                SetError(error, "failed to read MiniPack file");
                return false;
            }
            const uint8_t *b = pack.bytes.GetData();
            const int64_t total = size;
            if (b[0] != 'M' || b[1] != 'i' || b[2] != 'n' || b[3] != 'i'
                || b[4] != 'P' || b[5] != 'a' || b[6] != 'c' || b[7] != 'k')
            {
                SetError(error, "bad MiniPack magic");
                return false;
            }
            const uint32_t info_size = ReadU32(b + 8);
            const uint32_t count = ReadU32(b + 16);
            if (count > 1024)
            {
                SetError(error, "MiniPack entry count too large");
                return false;
            }
            const int64_t data_start = 12 + static_cast<int64_t>(info_size);
            if (data_start > total)
            {
                SetError(error, "MiniPack info size out of range");
                return false;
            }
            int64_t pos = 20;
            if (pos + count > total)
            {
                SetError(error, "MiniPack name table truncated");
                return false;
            }
            pack.name_lengths.Resize(static_cast<int>(count));
            pack.name_offsets.Resize(static_cast<int>(count));
            for (uint32_t i = 0; i < count; ++i)
                pack.name_lengths[static_cast<int>(i)] = static_cast<int32_t>(b[pos + i]);
            pos += count;
            for (uint32_t i = 0; i < count; ++i)
            {
                pack.name_offsets[static_cast<int>(i)] = static_cast<int32_t>(pos);
                const int64_t len = pack.name_lengths[static_cast<int>(i)];
                if (pos + len + 1 > total)
                {
                    SetError(error, "MiniPack names truncated");
                    return false;
                }
                pos += len + 1;
            }
            if (pos + static_cast<int64_t>(count) * 8 > total)
            {
                SetError(error, "MiniPack directory truncated");
                return false;
            }
            pack.offsets.Resize(static_cast<int>(count));
            pack.lengths.Resize(static_cast<int>(count));
            for (uint32_t i = 0; i < count; ++i)
                pack.offsets[static_cast<int>(i)] = ReadU32(b + pos + i * 4);
            pos += count * 4;
            for (uint32_t i = 0; i < count; ++i)
                pack.lengths[static_cast<int>(i)] = ReadU32(b + pos + i * 4);
            pos += count * 4;
            for (uint32_t i = 0; i < count; ++i)
            {
                const int64_t begin = data_start + pack.offsets[static_cast<int>(i)];
                const int64_t len = pack.lengths[static_cast<int>(i)];
                if (begin < 0 || begin + len > total)
                {
                    SetError(error, "MiniPack entry data out of range");
                    return false;
                }
                pack.offsets[static_cast<int>(i)] = static_cast<uint32_t>(begin);
            }
            pack.count = count;
            return true;
        }

        const uint8_t *FindEntry(const MiniPackView &pack, const char *name, uint32_t &size)
        {
            const int name_len = static_cast<int>(AnsiString(name).Length());
            for (uint32_t i = 0; i < pack.count; ++i)
            {
                if (pack.name_lengths[static_cast<int>(i)] != name_len)
                    continue;
                const char *entry_name = reinterpret_cast<const char *>(pack.bytes.GetData() + pack.name_offsets[static_cast<int>(i)]);
                bool equal = true;
                for (int k = 0; k < name_len; ++k)
                    if (entry_name[k] != name[k]) { equal = false; break; }
                if (!equal) continue;
                size = pack.lengths[static_cast<int>(i)];
                return pack.bytes.GetData() + pack.offsets[static_cast<int>(i)];
            }
            size = 0;
            return nullptr;
        }
    }

    bool LoadCollisionAsset(const OSString &path, CollisionAsset &out, AnsiString *error)
    {
        out.Clear();
        MiniPackView pack;
        if (!LoadMiniPack(path, pack, error))
            return false;

        uint32_t hdr_size = 0;
        const uint8_t *hdr_ptr = FindEntry(pack, "CollisionHeader", hdr_size);
        if (!hdr_ptr || hdr_size < sizeof(CollisionHeader))
        {
            SetError(error, "missing CollisionHeader");
            return false;
        }
        CollisionHeader hdr{};
        const uint8_t *hp = hdr_ptr;
        hdr.magic = ReadU32(hp + 0);
        hdr.version = ReadU32(hp + 4);
        hdr.mode = ReadU32(hp + 8);
        hdr.hull_count = ReadU32(hp + 12);
        hdr.vertex_count = ReadU32(hp + 16);
        hdr.triangle_count = ReadU32(hp + 20);
        if (hdr.magic != 0x4C4F434Cu || (hdr.version != 1u && hdr.version != 2u))
        {
            SetError(error, "unsupported CollisionHeader magic/version");
            return false;
        }
        out.mode = hdr.mode;

        uint32_t vert_size = 0;
        const uint8_t *vert_ptr = FindEntry(pack, "CollisionVertices", vert_size);
        if (!vert_ptr || vert_size != hdr.vertex_count * 3u * sizeof(float))
        {
            SetError(error, "CollisionVertices missing or size mismatch");
            return false;
        }
        out.vertices.Resize(static_cast<int>(hdr.vertex_count * 3u));
        for (uint32_t i = 0; i < hdr.vertex_count * 3u; ++i)
            out.vertices[static_cast<int>(i)] = ReadF32(vert_ptr + i * 4u);

        uint32_t idx_size = 0;
        const uint8_t *idx_ptr = FindEntry(pack, "CollisionIndices", idx_size);
        if (!idx_ptr || idx_size != hdr.triangle_count * 3u * sizeof(uint32_t))
        {
            SetError(error, "CollisionIndices missing or size mismatch");
            return false;
        }
        out.indices.Resize(static_cast<int>(hdr.triangle_count * 3u));
        for (uint32_t i = 0; i < hdr.triangle_count * 3u; ++i)
        {
            const uint32_t v = ReadU32(idx_ptr + i * 4u);
            if (v >= hdr.vertex_count)
            {
                SetError(error, "collision index out of range");
                return false;
            }
            out.indices[static_cast<int>(i)] = v;
        }

        uint32_t hull_size = 0;
        const uint8_t *hull_ptr = FindEntry(pack, "CollisionHulls", hull_size);
        if (hull_ptr && hull_size == hdr.hull_count * sizeof(CollisionHullRange))
        {
            out.hulls.Resize(static_cast<int>(hdr.hull_count));
            for (uint32_t i = 0; i < hdr.hull_count; ++i)
            {
                const uint8_t *p = hull_ptr + i * sizeof(CollisionHullRange);
                CollisionHullRange r{};
                r.vertex_offset = ReadU32(p + 0);
                r.vertex_count = ReadU32(p + 4);
                r.index_offset = ReadU32(p + 8);
                r.index_count = ReadU32(p + 12);
                for (int k = 0; k < 3; ++k)
                    r.center[k] = ReadF32(p + 16 + k * 4);
                if (r.vertex_offset + r.vertex_count > hdr.vertex_count
                    || r.index_offset + r.index_count > static_cast<uint32_t>(out.indices.GetCount()))
                {
                    SetError(error, "CollisionHulls range out of bounds");
                    return false;
                }
                out.hulls[static_cast<int>(i)] = r;
            }
        }
        return true;
    }

    bool LoadModelSimpleColliders(const OSString &modelPath,
                                  ValueArray<modelpack::PackedSimpleCollider> &out, AnsiString *error)
    {
        out.Clear();
        MiniPackView pack;
        if (!LoadMiniPack(modelPath, pack, error))
            return false;
        uint32_t hdr_size = 0, payload_size = 0;
        const uint8_t *hdr_ptr = FindEntry(pack, "ModelPackHeader", hdr_size);
        const uint8_t *payload_ptr = FindEntry(pack, "ModelPayload", payload_size);
        if (!hdr_ptr || !payload_ptr)
        {
            SetError(error, "ModelPackHeader/ModelPayload missing");
            return false;
        }
        ModelPackView view;
        ModelPackDiagnostic diag;
        if (!ParseModelPack(hdr_ptr, hdr_size, payload_ptr, payload_size, view, &diag))
        {
            SetError(error, "ModelPack validation failed");
            return false;
        }
        if (view.simple_colliders && view.simple_collider_count > 0)
        {
            out.Resize(static_cast<int>(view.simple_collider_count));
            for (uint32_t i = 0; i < view.simple_collider_count; ++i)
                out[static_cast<int>(i)] = view.simple_colliders[i];
        }
        return true;
    }

    bool LoadModelCollisionRefs(const OSString &modelPath,
                                ValueArray<modelpack::PackedCollisionRef> &out, AnsiString *error)
    {
        out.Clear();
        MiniPackView pack;
        if (!LoadMiniPack(modelPath, pack, error))
            return false;
        uint32_t hdr_size = 0, payload_size = 0;
        const uint8_t *hdr_ptr = FindEntry(pack, "ModelPackHeader", hdr_size);
        const uint8_t *payload_ptr = FindEntry(pack, "ModelPayload", payload_size);
        if (!hdr_ptr || !payload_ptr)
        {
            SetError(error, "ModelPackHeader/ModelPayload missing");
            return false;
        }
        ModelPackView view;
        ModelPackDiagnostic diag;
        if (!ParseModelPack(hdr_ptr, hdr_size, payload_ptr, payload_size, view, &diag))
        {
            SetError(error, "ModelPack validation failed");
            return false;
        }
        if (view.collision_refs && view.collision_ref_count > 0)
        {
            out.Resize(static_cast<int>(view.collision_ref_count));
            for (uint32_t i = 0; i < view.collision_ref_count; ++i)
                out[static_cast<int>(i)] = view.collision_refs[i];
        }
        return true;
    }
}

