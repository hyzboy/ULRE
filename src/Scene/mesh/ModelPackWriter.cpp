#include <hgl/scene/mesh/ModelPackWriter.h>

#include <climits>
#include <cstring>

namespace hgl::scene::modelpack
{
    namespace
    {
        bool Fail(AnsiString *out_error, const char *message)
        {
            if (out_error)
                *out_error = message;
            return false;
        }

        bool HasTable(const ValueArray<ModelTableDesc> &directory, ModelTableType type)
        {
            const uint32_t wanted = static_cast<uint32_t>(type);
            for (int i = 0; i < directory.GetCount(); ++i)
                if (directory[i].type == wanted)
                    return true;
            return false;
        }

        bool AppendPadding(ValueArray<uint8_t> &bytes, uint32_t alignment)
        {
            const uint32_t remainder = static_cast<uint32_t>(bytes.GetCount()) % alignment;
            const uint32_t padding = remainder == 0 ? 0 : alignment - remainder;
            for (uint32_t i = 0; i < padding; ++i)
                if (bytes.Add(uint8_t(0)) < 0)
                    return false;
            return true;
        }
    }

    void ModelPackWriter::Clear()
    {
        table_bytes.Clear();
        directory.Clear();
    }

    bool ModelPackWriter::AddTable(const ModelTableType type, const void *data,
                                   const uint32_t size, const uint32_t stride,
                                   AnsiString *out_error)
    {
        if (out_error)
            out_error->Clear();
        if (size > 0 && !data)
            return Fail(out_error, "non-empty table has a null data pointer");
        if (size > static_cast<uint32_t>(INT_MAX))
            return Fail(out_error, "table exceeds ValueArray capacity");
        if (stride > 0 && size % stride != 0)
            return Fail(out_error, "table size is not a multiple of its stride");
        if (HasTable(directory, type))
            return Fail(out_error, "duplicate table type");
        const uint64_t aligned_size =
            (static_cast<uint64_t>(table_bytes.GetCount()) + 7u) & ~uint64_t(7u);
        if (aligned_size + size > static_cast<uint64_t>(INT_MAX)
            || aligned_size + size > UINT32_MAX)
            return Fail(out_error, "model table payload exceeds supported size");
        if (!AppendPadding(table_bytes, 8))
            return Fail(out_error, "failed to align table payload");

        ModelTableDesc desc{};
        desc.type = static_cast<uint32_t>(type);
        desc.offset = static_cast<uint32_t>(table_bytes.GetCount());
        desc.size = size;
        desc.stride = stride;
        if (size > 0
            && table_bytes.Add(reinterpret_cast<const uint8_t *>(data), static_cast<int>(size)) < 0)
            return Fail(out_error, "failed to append table bytes");
        if (directory.Add(desc) < 0)
            return Fail(out_error, "failed to append table directory entry");
        return true;
    }

    bool ModelPackWriter::Build(const ModelPackWriteInfo &info,
                                ModelPackHeader &out_header,
                                ValueArray<uint8_t> &out_payload,
                                AnsiString *out_error) const
    {
        if (out_error)
            out_error->Clear();
        out_payload.Clear();
        out_header = ModelPackHeader{};

        constexpr ModelTableType required[] = {
            ModelTableType::NameTable,
            ModelTableType::NodeTable,
            ModelTableType::NodePrimIndex,
            ModelTableType::NodeChildIndex,
            ModelTableType::RootIndex,
            ModelTableType::TRSTable,
            ModelTableType::BoundsTable,
            ModelTableType::PrimitiveTable,
            ModelTableType::MaterialTable,
            ModelTableType::GeometryTable,
            ModelTableType::StringPool,
        };
        for (const ModelTableType type : required)
            if (!HasTable(directory, type))
                return Fail(out_error, "required core table is missing");

        if (directory.GetCount() <= 0
            || static_cast<uint64_t>(directory.GetCount()) * sizeof(ModelTableDesc) > UINT32_MAX)
            return Fail(out_error, "invalid table directory size");
        if (table_bytes.GetCount() > 0
            && out_payload.Add(table_bytes.GetData(), table_bytes.GetCount()) < 0)
            return Fail(out_error, "failed to copy table payload");
        if (!AppendPadding(out_payload, 4))
            return Fail(out_error, "failed to align table directory");

        out_header.magic = kModelPackV4Magic;
        out_header.version_major = kModelPackVersionMajor;
        out_header.version_minor = kModelPackVersionMinor;
        out_header.flags = kModelPackFlagLittleEndian;
        out_header.model_name_index = info.model_name_index;
        out_header.node_count = info.node_count;
        out_header.root_count = info.root_count;
        out_header.primitive_count = info.primitive_count;
        out_header.material_count = info.material_count;
        out_header.geometry_count = info.geometry_count;
        out_header.dir_offset = static_cast<uint32_t>(out_payload.GetCount());
        out_header.dir_count = static_cast<uint32_t>(directory.GetCount());

        const uint64_t payload_size = static_cast<uint64_t>(out_payload.GetCount())
                                    + static_cast<uint64_t>(directory.GetCount()) * sizeof(ModelTableDesc);
        if (payload_size > UINT32_MAX || payload_size > static_cast<uint64_t>(INT_MAX))
            return Fail(out_error, "model payload exceeds supported size");
        if (out_payload.Add(reinterpret_cast<const uint8_t *>(directory.GetData()),
                            directory.GetCount() * static_cast<int>(sizeof(ModelTableDesc))) < 0)
            return Fail(out_error, "failed to append table directory");
        out_header.payload_size = static_cast<uint32_t>(payload_size);
        return true;
    }
}
