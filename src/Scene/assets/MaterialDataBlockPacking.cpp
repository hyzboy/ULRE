#include <hgl/scene/assets/MaterialDataBlockPacking.h>

#include <hgl/mtl/MaterialDataBlockFlat.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>

#include <cstring>

namespace hgl::scene
{
    namespace
    {
        uint32 RowBytesFor(const GlobalSSBOType type) noexcept
        {
            return GetGlobalSSBOTypeStructStride(type);
        }

        /// 授权行 → 物理行（逐字节等于 `MaterialDataRows.h` 的结构体）。
        bool PackRow(const ::hgl::mtl::MaterialDataRowSpec &src,
                     const GlobalSSBOType type,
                     uint8 *dst) noexcept
        {
            switch (type)
            {
            case GlobalSSBOType::PBRSurface:
            {
                ssbo::PBRSurfaceRow row;
                row.base_color   = src.base_color;
                row.metallic     = src.metallic;
                row.roughness    = src.roughness;
                row.normal_scale = src.normal_scale;
                row.fresnel      = src.fresnel;
                memcpy(dst, &row, sizeof(row));
                return true;
            }
            case GlobalSSBOType::EmissiveSurface:
            {
                ssbo::EmissiveSurfaceRow row;
                row.color = src.color;
                memcpy(dst, &row, sizeof(row));
                return true;
            }
            case GlobalSSBOType::TransmissionSurface:
            {
                ssbo::TransmissionSurfaceRow row{};
                row.trans_color = src.trans_color.packUnorm4x8();
                memcpy(dst, &row, sizeof(row));
                return true;
            }
            case GlobalSSBOType::PBRAdvancedSurface:
            {
                ssbo::PBRAdvancedSurfaceRow row;
                row.base_color          = src.base_color;
                row.metallic            = src.metallic;
                row.roughness           = src.roughness;
                row.normal_scale        = src.normal_scale;
                row.fresnel             = src.fresnel;
                row.clearcoat           = src.clearcoat;
                row.clearcoat_roughness = src.clearcoat_roughness;
                row.sheen_roughness     = src.sheen_roughness;
                row.anisotropy          = src.anisotropy;
                row.sheen_color         = src.sheen_color.packUnorm4x8();
                row.subsurface_power    = src.subsurface_power;
                row.thickness           = src.thickness;
                memcpy(dst, &row, sizeof(row));
                return true;
            }
            default:
                return false;
            }
        }

        void WriteU16(uint8 *dst, const uint16 value) noexcept
        {
            dst[0] = static_cast<uint8>(value & 0xFF);
            dst[1] = static_cast<uint8>((value >> 8) & 0xFF);
        }

        void WriteU32(uint8 *dst, const uint32 value) noexcept
        {
            dst[0] = static_cast<uint8>(value & 0xFF);
            dst[1] = static_cast<uint8>((value >> 8) & 0xFF);
            dst[2] = static_cast<uint8>((value >> 16) & 0xFF);
            dst[3] = static_cast<uint8>((value >> 24) & 0xFF);
        }

        uint16 ReadU16(const uint8 *src) noexcept
        {
            return static_cast<uint16>(src[0] | (static_cast<uint16>(src[1]) << 8));
        }

        uint32 ReadU32(const uint8 *src) noexcept
        {
            return static_cast<uint32>(src[0])
                 | (static_cast<uint32>(src[1]) << 8)
                 | (static_cast<uint32>(src[2]) << 16)
                 | (static_cast<uint32>(src[3]) << 24);
        }
    }//namespace

    bool BuildMaterialDataBlock(const ::hgl::mtl::MaterialDataBlockSpec &spec,
                                MaterialDataBlock &out_block) noexcept
    {
        out_block = MaterialDataBlock{};

        if (!::hgl::mtl::IsMaterialDataBlockTarget(spec.target))
            return false;

        GlobalSSBOType type = GlobalSSBOType::PBRSurface;
        if (!TryGetGlobalSSBOType(spec.target, type)
         || !IsMaterialContentGlobalSSBOType(type))
            return false;

        const int row_count = spec.rows.GetCount();
        if (row_count <= 0 || static_cast<uint32>(row_count) > ::hgl::mtl::kMaterialDataBlockMaxRows)
            return false;

        const uint32 row_bytes = RowBytesFor(type);
        if (row_bytes == 0)
            return false;

        const uint32 byte_size = row_bytes * static_cast<uint32>(row_count);

        ValueArray<uint8> payload;
        if (!payload.Resize(static_cast<int>(byte_size)))
            return false;

        uint8 *dst = payload.GetData();
        const ::hgl::mtl::MaterialDataRowSpec *src = spec.rows.GetData();

        // 逐行摊平：每行写进 payload 的字节与 GPU 侧结构体逐字节相同，
        // 因此上传时不需要任何再次解释（`AcquireRowRange` + `memcpy` 即可）。
        for (int i = 0; i < row_count; ++i, dst += row_bytes)
        {
            if (!PackRow(src[i], type, dst))
                return false;
        }

        out_block.type      = type;
        out_block.row_bytes = row_bytes;
        out_block.payload   = std::move(payload);
        return true;
    }

    bool WriteMaterialDataBlockBinary(const MaterialDataBlock &block,
                                      ValueArray<uint8> &out_bytes) noexcept
    {
        out_bytes.Clear();

        if (!block.IsValid() || !IsMaterialContentGlobalSSBOType(block.type))
            return false;
        if (block.row_bytes != RowBytesFor(block.type))
            return false;

        const uint32 row_count = block.GetRowCount();
        const uint32 byte_size = block.GetByteSize();

        if (row_count == 0 || row_count > ::hgl::mtl::kMaterialDataBlockMaxRows)
            return false;

        // 定长头 + 行区，小端存放（本项目所有目标平台都是小端，Vulkan 侧同样）。
        if (!out_bytes.Resize(static_cast<int>(kMaterialDataBlockBinaryHeaderSize + byte_size)))
            return false;

        uint8 *dst = out_bytes.GetData();

        dst[0] = 'M';
        dst[1] = 'D';
        dst[2] = 'B';
        dst[3] = '1';
        WriteU16(dst + 4, kMaterialDataBlockBinaryVersion);
        dst[6] = static_cast<uint8>(block.type);
        dst[7] = 0;
        WriteU32(dst + 8, block.row_bytes);
        WriteU32(dst + 12, row_count);

        memcpy(dst + kMaterialDataBlockBinaryHeaderSize, block.GetData(), byte_size);
        return true;
    }

    bool ViewMaterialDataBlockBinary(const uint8 *data,
                                     const uint64 size,
                                     MaterialDataBlockView &out_view,
                                     AnsiString &out_error) noexcept
    {
        out_view = MaterialDataBlockView{};
        out_error.Clear();

        if (!data || size < kMaterialDataBlockBinaryHeaderSize)
        {
            out_error = "数据不足一个块头";
            return false;
        }

        if (data[0] != 'M' || data[1] != 'D' || data[2] != 'B' || data[3] != '1')
        {
            out_error = "块头 magic 不是 MDB1";
            return false;
        }

        const uint16 version = ReadU16(data + 4);
        if (version != kMaterialDataBlockBinaryVersion)
        {
            out_error = "块头 version 不受支持";
            return false;
        }

        const uint32 row_type = data[6];
        if (row_type >= GlobalSSBOTypeCount)
        {
            out_error = "块头 row_type 越界";
            return false;
        }

        const auto type = static_cast<GlobalSSBOType>(row_type);
        if (!IsMaterialContentGlobalSSBOType(type))
        {
            out_error = "块头 row_type 不是材质内容行";
            return false;
        }

        const uint32 row_bytes = ReadU32(data + 8);
        if (row_bytes != RowBytesFor(type))
        {
            out_error = "块头 row_bytes 与类型的物理行宽不符";
            return false;
        }

        const uint32 row_count = ReadU32(data + 12);
        if (row_count == 0 || row_count > ::hgl::mtl::kMaterialDataBlockMaxRows)
        {
            out_error = "块头 row_count 不合法";
            return false;
        }

        const uint64 need = static_cast<uint64>(kMaterialDataBlockBinaryHeaderSize)
                          + static_cast<uint64>(row_bytes) * row_count;
        if (size < need)
        {
            out_error = "行区长度不足（文件被截断？）";
            return false;
        }

        out_view.type      = type;
        out_view.row_bytes = row_bytes;
        out_view.row_count = row_count;
        out_view.rows      = data + kMaterialDataBlockBinaryHeaderSize;
        return true;
    }

    bool ReadMaterialDataBlockBinary(const uint8 *data,
                                     const uint64 size,
                                     MaterialDataBlock &out_block,
                                     AnsiString &out_error) noexcept
    {
        out_block = MaterialDataBlock{};

        MaterialDataBlockView view;
        if (!ViewMaterialDataBlockBinary(data, size, view, out_error))
            return false;

        const uint32 byte_size = view.GetByteSize();

        ValueArray<uint8> payload;
        if (!payload.Resize(static_cast<int>(byte_size)))
        {
            out_error = "分配块 payload 失败";
            return false;
        }

        memcpy(payload.GetData(), view.rows, byte_size);

        out_block.type      = view.type;
        out_block.row_bytes = view.row_bytes;
        out_block.payload   = std::move(payload);
        return true;
    }

    bool BuildMaterialDataBlockFromFlat(const uint8 *data,
                                        const uint64 size,
                                        MaterialDataBlock &out_block,
                                        AnsiString *out_error) noexcept
    {
        out_block = MaterialDataBlock{};

        ::hgl::mtl::MaterialDataBlockSpec spec;
        AnsiString decode_error;
        if (!::hgl::mtl::DecodeMaterialDataBlockFlat(data, size, spec,
                                                      out_error ? &decode_error : nullptr))
        {
            if (out_error)
                *out_error = decode_error;
            return false;
        }

        if (!BuildMaterialDataBlock(spec, out_block))
        {
            if (out_error)
                *out_error = "摊平为物理行失败";
            return false;
        }

        return true;
    }
}//namespace hgl::scene
