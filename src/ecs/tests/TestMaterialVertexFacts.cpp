#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/StageSPVCompiler.h>
#include <hgl/mtl/contract/ShaderGenProfileTargetVersion.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::mtl;

namespace
{
    uint64 LegacyProgramBuildContextHash(
        const ::hgl::render::PrimitiveType primitive_type,
        const scene::GeometryVertexFormat *geometry,
        const contract::PhysicalDeviceProfileLite *profile,
        const ShaderProgramPurpose purpose,
        const char *ambient_module_name,
        const bool use_meshlet_task_pipeline)
    {
        hgl::hash::FNV1aHasher64 h;
        h << primitive_type
          << (geometry ? geometry->GetVertexInputHash() : 0)
          << contract::GetShaderCompilerProfileHash(profile)
          << static_cast<uint32>(purpose);

        const bool depth_purpose =
            purpose == ShaderProgramPurpose::DepthOnly
         || purpose == ShaderProgramPurpose::ShadowDepth;
        if (!depth_purpose && ambient_module_name && ambient_module_name[0])
            h << ambient_module_name;
        if (use_meshlet_task_pipeline)
            h << static_cast<uint32>(0x4D4C5450u);
        return h;
    }

    bool CheckHashParity(const scene::GeometryVertexFormat &geometry)
    {
        const MaterialVertexInputFacts facts =
            scene::ProjectMaterialVertexInputFacts(geometry);
        return facts.has_format
            && facts.GetVertexInputHash() == geometry.GetVertexInputHash();
    }

    bool CheckBuildContextParity(const scene::GeometryVertexFormat &geometry)
    {
        const MaterialVertexInputFacts facts =
            scene::ProjectMaterialVertexInputFacts(geometry);
        const ::hgl::render::PrimitiveType primitive =
            ::hgl::render::PrimitiveType::Triangles;

        struct Case
        {
            ShaderProgramPurpose purpose;
            const char *ambient;
            bool meshlet;
        };
        const Case cases[] = {
            { ShaderProgramPurpose::ForwardColor, nullptr, false },
            { ShaderProgramPurpose::ForwardColor, "ambient_light_ibl", false },
            { ShaderProgramPurpose::DepthOnly, "ambient_light_ibl", false },
            { ShaderProgramPurpose::ShadowDepth, nullptr, true },
        };
        for (const Case &c : cases)
        {
            const uint64 expected = LegacyProgramBuildContextHash(
                primitive, &geometry, nullptr, c.purpose, c.ambient, c.meshlet);
            const uint64 actual = HashMaterialProgramBuildContext(
                primitive, facts, nullptr, c.purpose, c.ambient, c.meshlet);
            if (actual != expected)
                return false;
        }
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialVertexFacts"));
    GLogInfo(u8"=== 材质顶点事实投影 / 键一致性测试 ===");

    const scene::GeometryVertexFormat standard{
        {::hgl::render::VertexSemantic::Position, VF_V3F},
        {::hgl::render::VertexSemantic::TexCoord, VF_V2HF},
        {::hgl::render::VertexSemantic::Normal,   VF_V3F},
    };
    const scene::GeometryVertexFormat unsupported_order{
        {::hgl::render::VertexSemantic::Normal,   VF_V3HF},
        {::hgl::render::VertexSemantic::Color,    VF_V4UN8},
        {::hgl::render::VertexSemantic::Position, VF_V2I16},
    };
    const scene::GeometryVertexFormat empty_geometry{};

    if (!CheckHashParity(standard)
     || !CheckHashParity(unsupported_order)
     || !CheckHashParity(empty_geometry))
    {
        GLogError(u8"FAIL: 投影事实哈希必须与旧 GeometryVertexFormat::GetVertexInputHash 逐值一致");
        return 1;
    }
    GLogInfo(u8"PASS: 投影事实哈希与旧口径一致（含空格式 / 非支持格式 / 自定义顺序）");

    if (!CheckBuildContextParity(standard)
     || !CheckBuildContextParity(unsupported_order))
    {
        GLogError(u8"FAIL: 构建上下文键必须与前向/ambient/深度/阴影/meshlet 旧口径逐值一致");
        return 2;
    }
    GLogInfo(u8"PASS: 构建上下文键保持环境/用途/拓扑变体口径不变");

    const MaterialVertexInputFacts null_facts =
        scene::ProjectMaterialVertexInputFacts(
            static_cast<const scene::GeometryVertexFormat *>(nullptr));
    if (null_facts.has_format
     || null_facts.GetVertexInputHash() != 0
     || null_facts.HasSemantic(::hgl::render::VertexSemantic::Position)
     || ResolveMaterialPositionFormat(
            null_facts, MaterialVertexFormat::R32G32B32_SFLOAT)
            != MaterialVertexFormat::R32G32B32_SFLOAT)
    {
        GLogError(u8"FAIL: 无几何格式必须保持 fail-closed 且有明确 fallback");
        return 3;
    }

    const MaterialVertexInputFacts standard_facts =
        scene::ProjectMaterialVertexInputFacts(standard);
    if (ResolveMaterialPositionFormat(
            standard_facts, MaterialVertexFormat::Undefined)
            != MaterialVertexFormat::R32G32B32_SFLOAT
     || ResolveMaterialVertexSemanticFormat(
            standard_facts, ::hgl::render::VertexSemantic::Normal,
            MaterialVertexFormat::Undefined)
            != MaterialVertexFormat::R32G32B32_SFLOAT
     || ResolveMaterialVertexSemanticFormat(
            standard_facts, ::hgl::render::VertexSemantic::Color,
            MaterialVertexFormat::R8_UINT)
            != MaterialVertexFormat::R8_UINT)
    {
        GLogError(u8"FAIL: 语义格式解析/缺省回退错误");
        return 4;
    }

    ResolvedMaterial definition{};
    definition.domain_name = "TestVertexFactDomain";
    definition.vertex_provider_policy = MaterialVertexProviderPolicy::GeometryOnly;
    definition.vertex_node_config.input = VertexInputMode::Vec3Position;
    definition.vertex_node_config.position_mapping = PositionMappingMode::Passthrough3D;

    MaterialBuildRequest request{};
    request.vertex_input = standard_facts;
    MaterialResolvedVertexABI abi{};
    if (!BuildResolvedMaterialVertexABI(definition, request, abi)
     || abi.position_format != MaterialVertexFormat::R32G32B32_SFLOAT
     || !abi.vertex_input_glsl.Contains("stream_position_vec3.glsl"))
    {
        GLogError(u8"FAIL: 合法顶点事实应解析出 vec3 位置 ABI");
        return 5;
    }

    const scene::GeometryVertexFormat position_only{
        {::hgl::render::VertexSemantic::Position, VF_V3F},
    };
    definition.vertex_semantic_requirements.Add(
        MakeMaterialVertexSemanticRequirement(::hgl::render::VertexSemantic::TexCoord));
    request.vertex_input =
        scene::ProjectMaterialVertexInputFacts(position_only);
    abi = MaterialResolvedVertexABI{};
    if (!BuildResolvedMaterialVertexABI(definition, request, abi)
     || !abi.vertex_input_glsl.Contains("stream_uv.glsl"))
    {
        GLogError(u8"FAIL: 缺少 UV 属性时必须回退到 stream_uv 默认解码模块");
        return 6;
    }

    const MaterialVertexInputFacts no_position =
        scene::ProjectMaterialVertexInputFacts(empty_geometry);
    request.vertex_input = no_position;
    abi = MaterialResolvedVertexABI{};
    if (BuildResolvedMaterialVertexABI(definition, request, abi))
    {
        GLogError(u8"FAIL: 缺少 Position 属性必须拒绝构建 ABI");
        return 7;
    }

    definition.vertex_semantic_requirements.Clear();
    definition.vertex_varying.emit_vertex_color_from_palette = true;
    request.vertex_input = standard_facts;
    abi = MaterialResolvedVertexABI{};
    if (BuildResolvedMaterialVertexABI(definition, request, abi))
    {
        GLogError(u8"FAIL: 调色板顶点色缺少 R8_UINT 颜色流必须拒绝");
        return 8;
    }

    GLogInfo(u8"PASS: 缺失属性/默认解码回退/调色板格式门禁均符合预期");
    GLogInfo(u8"=== TestMaterialVertexFacts: 全部测试通过 ===");
    return 0;
}
