#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/SerializedVertexEntry.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <vector>

namespace hgl::mtl::vertex_builder_common
{
    using namespace hgl::mtl;
    using namespace hgl::render;
    using namespace hgl::scene;

struct VertexSemanticDecl
{
    ::hgl::render::VertexSemantic semantic = ::hgl::render::VertexSemantic::Position;
    VkFormat fallback_format = VK_FORMAT_UNDEFINED;
    bool format_is_fixed = false;
    bool use_position_resolver = false;
};

struct VertexBuildInput
{
    ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;
    const scene::GeometryVertexFormat *geometry_vertex_format = nullptr;
    const VertexSemanticDecl *semantic_decls = nullptr;
    uint32 semantic_decl_count = 0;
};

struct LuminanceVertexBuildResult
{
    std::vector<mtl::SerializedVertexEntry> entries;
    VkFormat position_format = VK_FORMAT_UNDEFINED;
    VkFormat luminance_format = VK_FORMAT_UNDEFINED;
    bool use_vec2_position = false;
};

inline mtl::MaterialVertexFormat ToMaterialVertexFormat(const VkFormat format)
{
    return static_cast<mtl::MaterialVertexFormat>(static_cast<uint32>(format));
}

inline VkFormat ToVkFormat(const mtl::MaterialVertexFormat format)
{
    return static_cast<VkFormat>(static_cast<uint32>(format));
}

inline VkFormat ResolveVertexFormat(const scene::GeometryVertexFormat *geometry_vertex_format,
                                    const VertexSemanticDecl &decl)
{
    if (decl.format_is_fixed)
        return decl.fallback_format;

    const mtl::MaterialVertexInputFacts facts =
        ::hgl::scene::ProjectMaterialVertexInputFacts(geometry_vertex_format);
    const mtl::MaterialVertexFormat fallback_format =
        ToMaterialVertexFormat(decl.fallback_format);

    if (decl.use_position_resolver)
        return ToVkFormat(mtl::ResolveMaterialPositionFormat(facts, fallback_format));

    return ToVkFormat(mtl::ResolveMaterialVertexSemanticFormat(
        facts, decl.semantic, fallback_format));
}

inline void BuildVertexEntries(std::vector<mtl::SerializedVertexEntry> &out,
                               const VertexBuildInput &input)
{
    if (!input.semantic_decls || input.semantic_decl_count == 0)
        return;

    out.reserve(out.size() + input.semantic_decl_count);

    for (uint32 i = 0; i < input.semantic_decl_count; ++i)
    {
        const VertexSemanticDecl &decl = input.semantic_decls[i];
        out.push_back({
            ToMaterialVertexFormat(ResolveVertexFormat(input.geometry_vertex_format, decl)),
            decl.semantic });
    }
}

inline std::vector<mtl::SerializedVertexEntry> BuildVertexEntries(const VertexBuildInput &input)
{
    std::vector<mtl::SerializedVertexEntry> entries;
    BuildVertexEntries(entries, input);
    return entries;
}

inline void AppendTransformIDVertexEntry(std::vector<mtl::SerializedVertexEntry> &out)
{
    out.push_back({
        mtl::MaterialVertexFormat::R32_UINT,
        ::hgl::render::VertexSemantic::TransformID });
}

inline LuminanceVertexBuildResult BuildLuminanceVertexEntries(
    const scene::GeometryVertexFormat *geometry_vertex_format,
    const VkFormat position_fallback = VK_FORMAT_R32G32B32_SFLOAT,
    const VkFormat luminance_fallback = VK_FORMAT_R32_SFLOAT)
{
    LuminanceVertexBuildResult result;
    const mtl::MaterialVertexInputFacts facts =
        ::hgl::scene::ProjectMaterialVertexInputFacts(geometry_vertex_format);
    result.position_format = ToVkFormat(mtl::ResolveMaterialPositionFormat(
        facts, ToMaterialVertexFormat(position_fallback)));
    result.luminance_format = ToVkFormat(mtl::ResolveMaterialVertexSemanticFormat(
        facts, ::hgl::render::VertexSemantic::Luminance,
        ToMaterialVertexFormat(luminance_fallback)));
    result.use_vec2_position = result.position_format == VK_FORMAT_R32G32_SFLOAT;

    const VertexSemanticDecl decls[] = {
        { ::hgl::render::VertexSemantic::Position,  result.position_format,  true,  false },
        { ::hgl::render::VertexSemantic::Luminance, result.luminance_format, true,  false },
    };
    const VertexBuildInput input {
        ::hgl::render::PrimitiveType::Triangles,
        geometry_vertex_format,
        decls,
        2
    };
    result.entries = BuildVertexEntries(input);
    return result;
}

} // namespace hgl::mtl::vertex_builder_common
