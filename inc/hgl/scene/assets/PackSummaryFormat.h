// PackSummaryFormat.h — 包级二进制摘要索引 `.asset_summary.bin` 契约
//
// 布局（全部小端，文件位于挂载包根目录）：
//   PackSummaryHeader (32B)
//   TextureSummaryEntry[texture_count] (每行 64B，按 AssetID 16 字节字典序升序)
//   ModelSummaryEntry[model_count]     (每行 68B，按 AssetID 16 字节字典序升序)
//
// 说明：计划初稿按 48/64B 估算 TeTextureSummaryEntry/ModelSummaryEntry，但实际
// TexPixelFormat 为 10B（packed），字段对齐后纹理行最小为 64B；模型行 4 个
// uint16 计数 + uint32 flags 为 68B。此处用 static_assert 锁定实际契约。
//
// 表中的 AssetID 以规范大端 16 字节（AssetID::ToBytes）落盘，因此字节字典序与
// AssetID 数值序（high, low）一致；解析视图直接对原始字节做二分查找，查询零分配。

#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <hgl/asset/AssetID.h>
#include <hgl/scene/assets/TextureFileFormat.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene::pack_summary
{
    constexpr uint32_t kPackSummaryMagic = 0x4D555341u; // 'ASUM' little-endian
    constexpr uint16_t kPackSummaryVersion = 1u;

    constexpr uint32_t kModelSummaryFlagHasBounds = 1u << 0;
    constexpr uint32_t kModelSummaryFlagHasSkeleton = 1u << 1;
    constexpr uint32_t kModelSummaryFlagHasAnimation = 1u << 2;

    enum class PackSummaryError : uint32_t
    {
        Ok = 0,
        InvalidArgument,
        Truncated,
        BadMagic,
        UnsupportedVersion,
        BadFlags,
        BadSize,
        BadOrder,
        BadEntry,
        DuplicateID,
        ZeroID,
        NotSorted,
    };

    inline const char *GetPackSummaryErrorName(PackSummaryError code)
    {
        switch (code)
        {
            case PackSummaryError::Ok: return "ok";
            case PackSummaryError::InvalidArgument: return "invalid_argument";
            case PackSummaryError::Truncated: return "truncated";
            case PackSummaryError::BadMagic: return "bad_magic";
            case PackSummaryError::UnsupportedVersion: return "unsupported_version";
            case PackSummaryError::BadFlags: return "bad_flags";
            case PackSummaryError::BadSize: return "bad_size";
            case PackSummaryError::BadOrder: return "bad_order";
            case PackSummaryError::BadEntry: return "bad_entry";
            case PackSummaryError::DuplicateID: return "duplicate_id";
            case PackSummaryError::ZeroID: return "zero_id";
            case PackSummaryError::NotSorted: return "not_sorted";
            default: return "unknown";
        }
    }

#pragma pack(push,1)
    struct PackSummaryHeader
    {
        uint32_t magic;
        uint16_t version;
        uint16_t flags;
        uint32_t texture_count;
        uint32_t model_count;
        uint64_t generated_at_unix;
        uint64_t reserved;
    };

    struct TextureSummaryEntry
    {
        hgl::asset::AssetID id;              // 盘上规范大端 16B；内存内 AssetID
        uint8_t  view_type;                  // TextureFileHeader.type
        uint8_t  mipmaps;                    // 链级数（>=1）
        uint16_t reserved;
        uint32_t width;
        uint32_t height;
        uint32_t depth_or_layers;
        hgl::scene::TexPixelFormat pixel_format; // 10B packed
        uint8_t  align_padding[6];           // 将 payload_bytes 对齐到 48B
        uint64_t payload_bytes;              // 整条 mip 链像素字节数（不含文件头）
        uint32_t tail_mip_offset;            // 最末级 mip 在 .Tex2D 文件中的字节偏移
        uint32_t tail_mip_size;              // 最末级 mip 字节数
    };

    struct ModelSummaryEntry
    {
        hgl::asset::AssetID id;
        float    local_aabb_min[3];
        float    local_aabb_max[3];
        float    sphere_center[3];
        float    sphere_radius;
        uint16_t geometry_count;
        uint16_t material_count;
        uint16_t skeleton_count;
        uint16_t anim_count;
        uint32_t flags;                      // kModelSummaryFlag*
    };
#pragma pack(pop)

    static_assert(sizeof(PackSummaryHeader) == 32, "PackSummaryHeader size mismatch");
    static_assert(sizeof(TextureSummaryEntry) == 64, "TextureSummaryEntry size mismatch");
    static_assert(sizeof(ModelSummaryEntry) == 68, "ModelSummaryEntry size mismatch");
    static_assert(sizeof(hgl::asset::AssetID) == 16, "AssetID size mismatch");

    constexpr size_t kPackSummaryHeaderSize = 32;
    constexpr size_t kTextureSummaryEntrySize = 64;
    constexpr size_t kModelSummaryEntrySize = 68;

    /// 计算 2D 纹理最末级 Mip 在文件中的偏移与字节数（偏移含 32B 文件头）。
    inline bool ComputeTexture2DTailMip(const hgl::scene::TexPixelFormat &pixel_format,
                                        uint32_t width, uint32_t height,
                                        uint32_t zero_bytes, uint32_t total_bytes,
                                        uint32_t mipmaps,
                                        uint32_t &out_offset, uint32_t &out_size)
    {
        out_offset = 0;
        out_size = 0;
        if (total_bytes == 0)
            return false;
        if (mipmaps <= 1)
        {
            out_offset = static_cast<uint32_t>(TextureFileHeaderLength);
            out_size = total_bytes;
            return true;
        }
        const uint32_t prev_bytes = ComputeTexture2DMipmapChainBytes(
            pixel_format, width, height, zero_bytes, mipmaps - 1);
        if (prev_bytes >= total_bytes)
            return false;
        out_offset = static_cast<uint32_t>(TextureFileHeaderLength) + prev_bytes;
        out_size = total_bytes - prev_bytes;
        return true;
    }

    namespace detail
    {
        inline void StoreU16(uint8_t *p, uint16_t v)
        {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        }

        inline void StoreU32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        }

        inline void StoreU64(uint8_t *p, uint64_t v)
        {
            StoreU32(p, static_cast<uint32_t>(v & 0xFFFFFFFFu));
            StoreU32(p + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
        }

        inline uint16_t LoadU16(const uint8_t *p)
        {
            return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }

        inline uint32_t LoadU32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0])
                 | (static_cast<uint32_t>(p[1]) << 8)
                 | (static_cast<uint32_t>(p[2]) << 16)
                 | (static_cast<uint32_t>(p[3]) << 24);
        }

        inline uint64_t LoadU64(const uint8_t *p)
        {
            return static_cast<uint64_t>(LoadU32(p))
                 | (static_cast<uint64_t>(LoadU32(p + 4)) << 32);
        }

        inline void StoreF32(uint8_t *p, float value)
        {
            uint32_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            StoreU32(p, bits);
        }

        inline float LoadF32(const uint8_t *p)
        {
            const uint32_t bits = LoadU32(p);
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            return value;
        }

        inline int CompareIDBytes(const uint8_t *a, const uint8_t *b)
        {
            return std::memcmp(a, b, hgl::asset::AssetID::kByteCount);
        }

        inline bool IDLess(const hgl::asset::AssetID &a, const hgl::asset::AssetID &b)
        {
            return (a.high < b.high) || (a.high == b.high && a.low < b.low);
        }

        inline void SerializeTextureEntry(const TextureSummaryEntry &e, uint8_t *p)
        {
            std::memset(p, 0, kTextureSummaryEntrySize);
            e.id.ToBytes(p);
            p[16] = e.view_type;
            p[17] = e.mipmaps;
            StoreU16(p + 18, e.reserved);
            StoreU32(p + 20, e.width);
            StoreU32(p + 24, e.height);
            StoreU32(p + 28, e.depth_or_layers);
            std::memcpy(p + 32, &e.pixel_format, sizeof(hgl::scene::TexPixelFormat));
            // p[42..47] 为对齐填充，保持 0
            StoreU64(p + 48, e.payload_bytes);
            StoreU32(p + 56, e.tail_mip_offset);
            StoreU32(p + 60, e.tail_mip_size);
        }

        inline void ParseTextureEntry(const uint8_t *p, TextureSummaryEntry &e)
        {
            e = TextureSummaryEntry{};
            e.id = hgl::asset::AssetID::FromBytes(p);
            e.view_type = p[16];
            e.mipmaps = p[17];
            e.reserved = LoadU16(p + 18);
            e.width = LoadU32(p + 20);
            e.height = LoadU32(p + 24);
            e.depth_or_layers = LoadU32(p + 28);
            std::memcpy(&e.pixel_format, p + 32, sizeof(hgl::scene::TexPixelFormat));
            e.payload_bytes = LoadU64(p + 48);
            e.tail_mip_offset = LoadU32(p + 56);
            e.tail_mip_size = LoadU32(p + 60);
        }

        inline void SerializeModelEntry(const ModelSummaryEntry &e, uint8_t *p)
        {
            std::memset(p, 0, kModelSummaryEntrySize);
            e.id.ToBytes(p);
            for (int i = 0; i < 3; ++i) StoreF32(p + 16 + i * 4, e.local_aabb_min[i]);
            for (int i = 0; i < 3; ++i) StoreF32(p + 28 + i * 4, e.local_aabb_max[i]);
            for (int i = 0; i < 3; ++i) StoreF32(p + 40 + i * 4, e.sphere_center[i]);
            StoreF32(p + 52, e.sphere_radius);
            StoreU16(p + 56, e.geometry_count);
            StoreU16(p + 58, e.material_count);
            StoreU16(p + 60, e.skeleton_count);
            StoreU16(p + 62, e.anim_count);
            StoreU32(p + 64, e.flags);
        }

        inline void ParseModelEntry(const uint8_t *p, ModelSummaryEntry &e)
        {
            e = ModelSummaryEntry{};
            e.id = hgl::asset::AssetID::FromBytes(p);
            for (int i = 0; i < 3; ++i) e.local_aabb_min[i] = LoadF32(p + 16 + i * 4);
            for (int i = 0; i < 3; ++i) e.local_aabb_max[i] = LoadF32(p + 28 + i * 4);
            for (int i = 0; i < 3; ++i) e.sphere_center[i] = LoadF32(p + 40 + i * 4);
            e.sphere_radius = LoadF32(p + 52);
            e.geometry_count = LoadU16(p + 56);
            e.material_count = LoadU16(p + 58);
            e.skeleton_count = LoadU16(p + 60);
            e.anim_count = LoadU16(p + 62);
            e.flags = LoadU32(p + 64);
        }
    }//namespace detail

    inline void SortTextureSummaryEntries(ValueArray<TextureSummaryEntry> &entries)
    {
        // 离线摘要表通常仅数百行；插入排序稳定、无 STL 依赖且足够。
        for (int i = 1; i < entries.GetCount(); ++i)
        {
            const TextureSummaryEntry key = entries[i];
            int j = i - 1;
            while (j >= 0 && detail::IDLess(key.id, entries[j].id))
            {
                entries[j + 1] = entries[j];
                --j;
            }
            entries[j + 1] = key;
        }
    }

    inline void SortModelSummaryEntries(ValueArray<ModelSummaryEntry> &entries)
    {
        for (int i = 1; i < entries.GetCount(); ++i)
        {
            const ModelSummaryEntry key = entries[i];
            int j = i - 1;
            while (j >= 0 && detail::IDLess(key.id, entries[j].id))
            {
                entries[j + 1] = entries[j];
                --j;
            }
            entries[j + 1] = key;
        }
    }

    struct PackSummaryView
    {
        const uint8_t *bytes = nullptr;
        size_t size = 0;
        PackSummaryHeader header{};
        bool valid = false;

        uint32_t TextureCount() const { return valid ? header.texture_count : 0u; }
        uint32_t ModelCount() const { return valid ? header.model_count : 0u; }

        const uint8_t *TextureTable() const
        {
            return valid ? bytes + kPackSummaryHeaderSize : nullptr;
        }

        const uint8_t *ModelTable() const
        {
            return valid
                ? bytes + kPackSummaryHeaderSize
                    + static_cast<size_t>(header.texture_count) * kTextureSummaryEntrySize
                : nullptr;
        }

        bool GetTextureSummary(uint32_t index, TextureSummaryEntry &out) const
        {
            if (!valid || index >= header.texture_count)
                return false;
            detail::ParseTextureEntry(
                TextureTable() + static_cast<size_t>(index) * kTextureSummaryEntrySize, out);
            return true;
        }

        bool GetModelSummary(uint32_t index, ModelSummaryEntry &out) const
        {
            if (!valid || index >= header.model_count)
                return false;
            detail::ParseModelEntry(
                ModelTable() + static_cast<size_t>(index) * kModelSummaryEntrySize, out);
            return true;
        }

        bool FindTextureSummary(const hgl::asset::AssetID &id, TextureSummaryEntry &out) const
        {
            if (!valid || header.texture_count == 0)
                return false;
            uint8_t key[hgl::asset::AssetID::kByteCount];
            id.ToBytes(key);
            const uint8_t *table = TextureTable();
            uint32_t lo = 0, hi = header.texture_count;
            while (lo < hi)
            {
                const uint32_t mid = lo + (hi - lo) / 2;
                const int cmp = detail::CompareIDBytes(
                    table + static_cast<size_t>(mid) * kTextureSummaryEntrySize, key);
                if (cmp < 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo >= header.texture_count)
                return false;
            const uint8_t *entry = table + static_cast<size_t>(lo) * kTextureSummaryEntrySize;
            if (detail::CompareIDBytes(entry, key) != 0)
                return false;
            detail::ParseTextureEntry(entry, out);
            return true;
        }

        bool FindModelSummary(const hgl::asset::AssetID &id, ModelSummaryEntry &out) const
        {
            if (!valid || header.model_count == 0)
                return false;
            uint8_t key[hgl::asset::AssetID::kByteCount];
            id.ToBytes(key);
            const uint8_t *table = ModelTable();
            uint32_t lo = 0, hi = header.model_count;
            while (lo < hi)
            {
                const uint32_t mid = lo + (hi - lo) / 2;
                const int cmp = detail::CompareIDBytes(
                    table + static_cast<size_t>(mid) * kModelSummaryEntrySize, key);
                if (cmp < 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo >= header.model_count)
                return false;
            const uint8_t *entry = table + static_cast<size_t>(lo) * kModelSummaryEntrySize;
            if (detail::CompareIDBytes(entry, key) != 0)
                return false;
            detail::ParseModelEntry(entry, out);
            return true;
        }
    };

    inline bool ParsePackSummary(const void *data, size_t size,
                                 PackSummaryView &out,
                                 PackSummaryError *out_error = nullptr)
    {
        out = PackSummaryView{};
        auto fail = [out_error](PackSummaryError e) -> bool
        {
            if (out_error) *out_error = e;
            return false;
        };
        if (!data || size < kPackSummaryHeaderSize)
            return fail(size < kPackSummaryHeaderSize ? PackSummaryError::Truncated
                                                       : PackSummaryError::InvalidArgument);

        const uint8_t *p = static_cast<const uint8_t *>(data);
        PackSummaryHeader h{};
        h.magic = detail::LoadU32(p + 0);
        h.version = detail::LoadU16(p + 4);
        h.flags = detail::LoadU16(p + 6);
        h.texture_count = detail::LoadU32(p + 8);
        h.model_count = detail::LoadU32(p + 12);
        h.generated_at_unix = detail::LoadU64(p + 16);
        h.reserved = detail::LoadU64(p + 24);

        if (h.magic != kPackSummaryMagic)
            return fail(PackSummaryError::BadMagic);
        if (h.version != kPackSummaryVersion)
            return fail(PackSummaryError::UnsupportedVersion);
        if (h.flags != 0u || h.reserved != 0u)
            return fail(PackSummaryError::BadFlags);

        const uint64_t expected = static_cast<uint64_t>(kPackSummaryHeaderSize)
            + static_cast<uint64_t>(h.texture_count) * kTextureSummaryEntrySize
            + static_cast<uint64_t>(h.model_count) * kModelSummaryEntrySize;
        if (expected != size)
            return fail(PackSummaryError::BadSize);

        const uint8_t *tex_table = p + kPackSummaryHeaderSize;
        for (uint32_t i = 0; i < h.texture_count; ++i)
        {
            const uint8_t *e = tex_table + static_cast<size_t>(i) * kTextureSummaryEntrySize;
            bool zero = true;
            for (int k = 0; k < hgl::asset::AssetID::kByteCount; ++k)
                if (e[k] != 0) { zero = false; break; }
            if (zero) return fail(PackSummaryError::ZeroID);
            if (i > 0)
            {
                const uint8_t *prev = e - kTextureSummaryEntrySize;
                const int cmp = detail::CompareIDBytes(prev, e);
                if (cmp > 0) return fail(PackSummaryError::BadOrder);
                if (cmp == 0) return fail(PackSummaryError::DuplicateID);
            }
        }

        const uint8_t *model_table = tex_table
            + static_cast<size_t>(h.texture_count) * kTextureSummaryEntrySize;
        for (uint32_t i = 0; i < h.model_count; ++i)
        {
            const uint8_t *e = model_table + static_cast<size_t>(i) * kModelSummaryEntrySize;
            bool zero = true;
            for (int k = 0; k < hgl::asset::AssetID::kByteCount; ++k)
                if (e[k] != 0) { zero = false; break; }
            if (zero) return fail(PackSummaryError::ZeroID);
            if (i > 0)
            {
                const uint8_t *prev = e - kModelSummaryEntrySize;
                const int cmp = detail::CompareIDBytes(prev, e);
                if (cmp > 0) return fail(PackSummaryError::BadOrder);
                if (cmp == 0) return fail(PackSummaryError::DuplicateID);
            }
        }

        out.bytes = p;
        out.size = size;
        out.header = h;
        out.valid = true;
        if (out_error) *out_error = PackSummaryError::Ok;
        return true;
    }

    inline bool BuildPackSummaryBytes(const ValueArray<TextureSummaryEntry> &textures,
                                      const ValueArray<ModelSummaryEntry> &models,
                                      uint64_t generated_at_unix,
                                      ValueArray<uint8_t> &out,
                                      PackSummaryError *out_error = nullptr)
    {
        auto fail = [out_error](PackSummaryError e) -> bool
        {
            if (out_error) *out_error = e;
            return false;
        };
        out.Clear();
        const int tc = textures.GetCount();
        const int mc = models.GetCount();
        if (tc < 0 || mc < 0)
            return fail(PackSummaryError::InvalidArgument);

        uint64_t prev_tex_high = 0, prev_tex_low = 0;
        for (int i = 0; i < tc; ++i)
        {
            const auto &id = textures[i].id;
            if (id.IsZero()) return fail(PackSummaryError::ZeroID);
            if (i > 0)
            {
                if (detail::IDLess(id, hgl::asset::AssetID{ prev_tex_high, prev_tex_low }))
                    return fail(PackSummaryError::NotSorted);
                if (id.high == prev_tex_high && id.low == prev_tex_low)
                    return fail(PackSummaryError::DuplicateID);
            }
            prev_tex_high = id.high;
            prev_tex_low = id.low;
        }
        uint64_t prev_model_high = 0, prev_model_low = 0;
        for (int i = 0; i < mc; ++i)
        {
            const auto &id = models[i].id;
            if (id.IsZero()) return fail(PackSummaryError::ZeroID);
            if (i > 0)
            {
                if (detail::IDLess(id, hgl::asset::AssetID{ prev_model_high, prev_model_low }))
                    return fail(PackSummaryError::NotSorted);
                if (id.high == prev_model_high && id.low == prev_model_low)
                    return fail(PackSummaryError::DuplicateID);
            }
            prev_model_high = id.high;
            prev_model_low = id.low;
        }

        const uint64_t total = static_cast<uint64_t>(kPackSummaryHeaderSize)
            + static_cast<uint64_t>(tc) * kTextureSummaryEntrySize
            + static_cast<uint64_t>(mc) * kModelSummaryEntrySize;
        if (total > 0x7FFFFFFFULL)
            return fail(PackSummaryError::InvalidArgument);

        out.Resize(static_cast<int>(total));
        uint8_t *p = out.GetData();
        detail::StoreU32(p + 0, kPackSummaryMagic);
        detail::StoreU16(p + 4, kPackSummaryVersion);
        detail::StoreU16(p + 6, 0u);
        detail::StoreU32(p + 8, static_cast<uint32_t>(tc));
        detail::StoreU32(p + 12, static_cast<uint32_t>(mc));
        detail::StoreU64(p + 16, generated_at_unix);
        detail::StoreU64(p + 24, 0u);
        p += kPackSummaryHeaderSize;
        for (int i = 0; i < tc; ++i, p += kTextureSummaryEntrySize)
            detail::SerializeTextureEntry(textures[i], p);
        for (int i = 0; i < mc; ++i, p += kModelSummaryEntrySize)
            detail::SerializeModelEntry(models[i], p);
        if (out_error) *out_error = PackSummaryError::Ok;
        return true;
    }
}//namespace hgl::scene::pack_summary
