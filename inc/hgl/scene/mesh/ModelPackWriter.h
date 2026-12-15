#pragma once

#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene::modelpack
{
    struct ModelPackWriteInfo
    {
        int32_t model_name_index = -1;
        uint32_t node_count = 0;
        uint32_t root_count = 0;
        uint32_t primitive_count = 0;
        uint32_t material_count = 0;
        uint32_t geometry_count = 0;
    };

    /**
     * Builds the MDL4 payload from typed table bytes. The writer is shared by
     * AssetBakeTool and tests; it performs layout/overflow checks, not schema
     * interpretation (the reader remains ModelPackView).
     */
    class ModelPackWriter
    {
        ValueArray<uint8_t> table_bytes;
        ValueArray<ModelTableDesc> directory;

    public:
        void Clear();

        bool AddTable(ModelTableType type, const void *data, uint32_t size,
                      uint32_t stride, AnsiString *out_error = nullptr);

        bool Build(const ModelPackWriteInfo &info, ModelPackHeader &out_header,
                   ValueArray<uint8_t> &out_payload,
                   AnsiString *out_error = nullptr) const;
    };
}
