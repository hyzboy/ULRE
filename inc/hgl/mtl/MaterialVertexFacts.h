#pragma once

#include <hgl/CoreType.h>
#include <hgl/render/contracts/VertexAttribDef.h>
#include <hgl/util/hash/FNV1a.h>

namespace hgl::mtl
{
    /**
     * 后端中立的顶点属性格式标识。
     *
     * 数值与 Vulkan `VkFormat` 逐值一致，用于保持顶点输入哈希与既有烘焙缓存键
     * 不变；Scene 在借用期从 `GeometryVertexFormat` 投影为本类型，材质构建层
     * 不包含 Vulkan 头也不持有 `VkFormat`。未知/扩展格式通过同一数值空间透传，
     * 不会把不同未支持格式折叠成同一个缓存键。
     */
    enum class MaterialVertexFormat : uint32_t
    {
        Undefined                          = 0,
        R8_UNORM                           = 9,
        R8_SNORM                           = 10,
        R8_UINT                            = 13,
        R8_SINT                            = 14,
        R8G8_UNORM                         = 16,
        R8G8_SNORM                         = 17,
        R8G8_UINT                          = 20,
        R8G8_SINT                          = 21,
        R8G8B8_UNORM                       = 23,
        R8G8B8_SNORM                       = 24,
        R8G8B8_UINT                        = 27,
        R8G8B8_SINT                        = 28,
        R8G8B8A8_UNORM                     = 37,
        R8G8B8A8_SNORM                     = 38,
        R8G8B8A8_UINT                      = 41,
        R8G8B8A8_SINT                      = 42,
        A2B10G10R10_UNORM_PACK32           = 64,
        R16_UNORM                          = 70,
        R16_SNORM                          = 71,
        R16_UINT                           = 74,
        R16_SINT                           = 75,
        R16_SFLOAT                         = 76,
        R16G16_UNORM                       = 77,
        R16G16_SNORM                       = 78,
        R16G16_UINT                        = 81,
        R16G16_SINT                        = 82,
        R16G16_SFLOAT                      = 83,
        R16G16B16_UNORM                    = 84,
        R16G16B16_SNORM                    = 85,
        R16G16B16_UINT                     = 88,
        R16G16B16_SINT                     = 89,
        R16G16B16_SFLOAT                   = 90,
        R16G16B16A16_UNORM                 = 91,
        R16G16B16A16_SNORM                 = 92,
        R16G16B16A16_UINT                  = 95,
        R16G16B16A16_SINT                  = 96,
        R16G16B16A16_SFLOAT                = 97,
        R32_UINT                           = 98,
        R32_SINT                           = 99,
        R32_SFLOAT                         = 100,
        R32G32_UINT                        = 101,
        R32G32_SINT                        = 102,
        R32G32_SFLOAT                      = 103,
        R32G32B32_UINT                     = 104,
        R32G32B32_SINT                     = 105,
        R32G32B32_SFLOAT                   = 106,
        R32G32B32A32_UINT                  = 107,
        R32G32B32A32_SINT                  = 108,
        R32G32B32A32_SFLOAT                = 109,
    };

    inline constexpr uint32 kMaterialVertexMaxAttributes = 16;

    struct MaterialVertexAttributeFact
    {
        ::hgl::render::VertexSemantic semantic = ::hgl::render::VertexSemantic::Unknown;
        MaterialVertexFormat          format   = MaterialVertexFormat::Undefined;
        uint8                         vec_size = 0;
        uint32                        stride   = 0;
    };

    /**
     * 借用期投影出的顶点输入事实（纯值、自持，不指向 Scene 对象）。
     *
     * `has_format == false` 对应历史 `geometry_vertex_format == nullptr`：没有
     * 几何格式信息，ABI 构建失败、键中的顶点输入部分为 0。属性顺序、字段宽度
     * 与 `GeometryVertexFormat::GetVertexInputHash()` 完全一致，因此迁移前后
     * 同一几何算出的 program 键逐位相同。
     */
    struct MaterialVertexInputFacts
    {
        bool     has_format      = false;
        uint32   attribute_count = 0;
        MaterialVertexAttributeFact attributes[kMaterialVertexMaxAttributes]{};

        const MaterialVertexAttributeFact *Find(
            const ::hgl::render::VertexSemantic semantic) const noexcept
        {
            if (!has_format || semantic == ::hgl::render::VertexSemantic::Unknown)
                return nullptr;

            for (uint32 i = 0; i < attribute_count; ++i)
            {
                if (attributes[i].semantic == semantic)
                    return &attributes[i];
            }
            return nullptr;
        }

        bool HasSemantic(const ::hgl::render::VertexSemantic semantic) const noexcept
        {
            return Find(semantic) != nullptr;
        }

        uint64 GetVertexInputHash() const noexcept
        {
            if (!has_format)
                return 0;

            hgl::hash::FNV1aHasher64 h;
            h << attribute_count;
            for (uint32 i = 0; i < attribute_count; ++i)
            {
                const MaterialVertexAttributeFact &attribute = attributes[i];
                h << attribute.semantic
                  << attribute.format
                  << attribute.vec_size
                  << attribute.stride;
            }
            return h;
        }
    };

    inline MaterialVertexFormat ResolveMaterialVertexSemanticFormat(
        const MaterialVertexInputFacts &facts,
        const ::hgl::render::VertexSemantic semantic,
        const MaterialVertexFormat fallback_format) noexcept
    {
        const MaterialVertexAttributeFact *attribute = facts.Find(semantic);
        if (!attribute || attribute->format == MaterialVertexFormat::Undefined)
            return fallback_format;
        return attribute->format;
    }

    inline MaterialVertexFormat ResolveMaterialPositionFormat(
        const MaterialVertexInputFacts &facts,
        const MaterialVertexFormat fallback_format) noexcept
    {
        return ResolveMaterialVertexSemanticFormat(
            facts, ::hgl::render::VertexSemantic::Position, fallback_format);
    }
}//namespace hgl::mtl
