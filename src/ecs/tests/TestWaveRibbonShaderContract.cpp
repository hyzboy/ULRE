#include <hgl/mtl/VertexShaderNodeConfig.h>
#include <hgl/mtl/VertexNodeConfigResolver.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/StageSPVCompiler.h>
#include <hgl/mtl/MaterialRecipeFile.h>
#include <hgl/mtl/contract/WaveRibbonContract.h>
#include <hgl/mtl/contract/ShaderGenProfileTargetVersion.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>

using namespace hgl;
using namespace hgl::mtl;
using namespace hgl::mtl::contract;
using hgl::render::PrimitiveType;
using hgl::render::VertexSemantic;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"WaveRibbonShaderContract FAIL: %s", what);
        }
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got = 0;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));
        return !out.IsEmpty();
    }

    bool Contains(const AnsiString &text, const char *needle)
    {
        return std::strstr(text.c_str(), needle) != nullptr;
    }

    constexpr char kWaveRecipe[] =
        "schema = 1\n"
        "name = \"WaveRibbon.ShaderContract\"\n"
        "domain = \"UnlitTexture\"\n"
        "\n"
        "[transform]\n"
        "source = \"Vec3Position\"\n"
        "mapping = \"WaveRibbonDeform\"\n"
        "orientation = \"World\"\n"
        "scale = \"World\"\n"
        "projection = \"WorldCameraVP\"\n";
}

int main()
{
    logger::InitLogger(OS_TEXT("TestWaveRibbonShaderContract"));
    GLogInfo(u8"=== sc-dabi: restricted WaveRibbon vertex position/color provider ===");

    PositionMappingMode parsed_mapping = PositionMappingMode::Passthrough3D;
    Check(hgl::serialize::EnumParse("WaveRibbonDeform", parsed_mapping)
          && parsed_mapping == PositionMappingMode::WaveRibbonDeform,
          "enum parser recognizes WaveRibbonDeform");
    Check(GetPositionMappingComponentCount(PositionMappingMode::WaveRibbonDeform) == 3u
          && GetPositionMappingComponentCount(PositionMappingMode::Passthrough3D) == 3u
          && GetPositionMappingComponentCount(PositionMappingMode::LiftXY_XY0) == 2u,
          "WaveRibbon position mapping consumes three components");

    MaterialRecipeFileData file_data;
    const MaterialRecipeFileParseResult parse_result =
        ParseMaterialRecipeFile(kWaveRecipe, static_cast<int>(sizeof(kWaveRecipe) - 1u), file_data);
    Check(parse_result == MaterialRecipeFileParseResult::OK
          && file_data.recipe.vertex_node_config.position_mapping
                == PositionMappingMode::WaveRibbonDeform,
          "recipe transform mapping parses to WaveRibbonDeform");

    VertexShaderNodeConfig wave_cfg = MakeDefault3DNodeConfig();
    wave_cfg.position_mapping = PositionMappingMode::WaveRibbonDeform;
    const char *module_path = VertexNodeConfigResolver::GetMappingModulePath(wave_cfg);
    Check(module_path && std::strcmp(module_path, "module/vertex/position_wave_ribbon.glsl") == 0,
          "resolver selects WaveRibbon position provider module");
    const uint64 wave_hash = VertexNodeConfigResolver::GetHash(wave_cfg);
    Check(wave_hash == VertexNodeConfigResolver::GetHash(wave_cfg)
          && wave_hash != VertexNodeConfigResolver::GetHash(MakeDefault3DNodeConfig()),
          "config hash distinguishes WaveRibbon and stays stable");
    Check(MATERIAL_CODEGEN_GENERATION >= 19u,
          "material codegen generation advanced for new provider emission");

    WaveRibbonProgramRequest wr{};
    wr.vertex_config = wave_cfg;
    Check(IsSupportedWaveRibbonProgram(wr), "WaveRibbon forward-color program accepted");
    wr.pass = WaveRibbonPass::ShadowDepth;
    Check(!IsSupportedWaveRibbonProgram(wr), "WaveRibbon shadow pass rejected");
    wr.pass = WaveRibbonPass::ForwardColor;
    wr.uses_palette_color = true;
    Check(!IsSupportedWaveRibbonProgram(wr), "WaveRibbon palette color rejected");

    const scene::GeometryVertexFormat wave_geometry{
        {VertexSemantic::Position, VF_V3F},
        {VertexSemantic::Color, VF_V4F},
    };
    const MaterialVertexInputFacts wave_facts =
        scene::ProjectMaterialVertexInputFacts(&wave_geometry);

    ResolvedMaterial definition{};
    definition.domain_name = "WaveRibbonShaderTest";
    definition.vertex_provider_policy = MaterialVertexProviderPolicy::GeometryOnly;
    definition.vertex_node_config = wave_cfg;
    definition.vertex_varying.emit_vertex_color_from_palette = false;

    MaterialBuildRequest request{};
    request.vertex_input = wave_facts;
    request.primitive_type = PrimitiveType::Triangles;
    request.shader_program_purpose = ShaderProgramPurpose::ForwardColor;
    MaterialResolvedVertexABI abi{};
    Check(BuildResolvedMaterialVertexABI(definition, request, abi)
          && abi.position_format == MaterialVertexFormat::R32G32B32_SFLOAT
          && Contains(abi.vertex_input_glsl, "stream_color_wave_ribbon.glsl")
          && Contains(abi.vertex_input_glsl, "stream_position_vec3.glsl")
          && !Contains(abi.vertex_input_glsl, "stream_color.glsl"),
          "ABI builder selects WaveRibbon color provider replacing default stream_color");

    request.shader_program_purpose = ShaderProgramPurpose::ShadowDepth;
    abi = MaterialResolvedVertexABI{};
    Check(!BuildResolvedMaterialVertexABI(definition, request, abi),
          "ABI builder isolates non forward-color pass for WaveRibbon");
    request.shader_program_purpose = ShaderProgramPurpose::ForwardColor;
    request.primitive_type = PrimitiveType::Lines;
    abi = MaterialResolvedVertexABI{};
    Check(!BuildResolvedMaterialVertexABI(definition, request, abi),
          "ABI builder rejects non-triangle topology for WaveRibbon");
    request.primitive_type = PrimitiveType::Triangles;
    definition.vertex_varying.emit_vertex_color_from_palette = true;
    abi = MaterialResolvedVertexABI{};
    Check(!BuildResolvedMaterialVertexABI(definition, request, abi),
          "ABI builder rejects palette color for WaveRibbon");
    definition.vertex_varying.emit_vertex_color_from_palette = false;

    // Geometry without the required V4F color stream must fail before shader emission.
    const scene::GeometryVertexFormat position_only{
        {VertexSemantic::Position, VF_V3F},
    };
    request.vertex_input = scene::ProjectMaterialVertexInputFacts(&position_only);
    abi = MaterialResolvedVertexABI{};
    Check(!BuildResolvedMaterialVertexABI(definition, request, abi),
          "ABI builder rejects WaveRibbon without V4F color attribute");
    request.vertex_input = wave_facts;

    // Default VertexColor path remains byte-for-byte on its original module selection.
    ResolvedMaterial default_def = definition;
    default_def.vertex_node_config = MakeDefault3DNodeConfig();
    request.shader_program_purpose = ShaderProgramPurpose::ForwardColor;
    abi = MaterialResolvedVertexABI{};
    Check(BuildResolvedMaterialVertexABI(default_def, request, abi)
          && Contains(abi.vertex_input_glsl, "stream_color.glsl")
          && !Contains(abi.vertex_input_glsl, "stream_color_wave_ribbon.glsl")
          && !Contains(abi.vertex_input_glsl, "position_wave_ribbon"),
          "default VertexColor path unchanged");

    // Provider modules and shared declaration are present and source-consistent.
    AnsiString position_glsl, color_glsl, shared_glsl, decl_glsl, stream_glsl;
    Check(ReadSource(OS_TEXT("ShaderLibrary/module/vertex/position_wave_ribbon.glsl"), position_glsl)
          && ReadSource(OS_TEXT("ShaderLibrary/module/vertex/stream_color_wave_ribbon.glsl"), color_glsl)
          && ReadSource(OS_TEXT("ShaderLibrary/module/vertex/wave_ribbon_shared.glsl"), shared_glsl)
          && ReadSource(OS_TEXT("ShaderLibrary/module/vertex/stream_position_vec3_decl.glsl"), decl_glsl)
          && ReadSource(OS_TEXT("ShaderLibrary/module/vertex/stream_position_vec3.glsl"), stream_glsl),
          "WaveRibbon GLSL provider files readable");
    Check(Contains(position_glsl, "WaveRibbonLocalPosition")
          && Contains(position_glsl, "GetLocalPos()")
          && Contains(color_glsl, "WaveRibbonVertexColor")
          && Contains(color_glsl, "GetVertexColor()")
          && Contains(color_glsl, "#define S1_STREAM_COLOR 1")
          && Contains(color_glsl, "void LoadColor()")
          && Contains(shared_glsl, "WaveRibbonParameterBlockRef(pc_root.addr_mtl_data_addrs).values[0]")
          && Contains(shared_glsl, "sin(phase * 0.7 + t * 8.0)")
          && Contains(shared_glsl, "sin(phase + t * 7.5)")
          && Contains(shared_glsl, "sin(phase * 2.3 - t * 11.0)")
          && Contains(shared_glsl, "sin(phase * 1.4 + t * 5.0)")
          && Contains(decl_glsl, "vec3 Position;")
          && Contains(stream_glsl, "stream_position_vec3_decl.glsl"),
          "position/color providers share one phase and mirror BuildWave formula");

    // Compile the real position/color provider pair through the production
    // GLSL compiler to prove the modules parse and share one Position/phase.
    static constexpr char kWaveVertexProbe[] = R"GLSL(#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_ARB_gpu_shader_int64 : require
layout(push_constant) uniform WaveProbeRoot
{
    uint64_t addr_mtl_data_addrs;
} pc_root;
#include "module/vertex/stream_color_wave_ribbon.glsl"
#include "module/vertex/position_wave_ribbon.glsl"
void main()
{
    Position = vec3(0.25, 1.0, 0.0);
    const vec4 local = GetLocalPos();
    const vec4 color = GetVertexColor();
    gl_Position = local + vec4(color.rgb * 0.0, 0.0);
}
)GLSL";
    bool compiler_ready = ::hgl::render::InitShaderCompiler();
    Check(compiler_ready, "production GLSL compiler initializes");
    if (compiler_ready)
    {
        AnsiString compile_diag;
        ::hgl::render::SPVData *spv = ::hgl::render::CompileShader(
            static_cast<uint32_t>(1u), kWaveVertexProbe, &compile_diag);
        const bool compiled = spv && spv->result && spv->spv_data && spv->spv_length > 0u;
        if (!compiled)
            GLogError(u8"WaveRibbon shader probe compile failed: %s", compile_diag.c_str());
        Check(compiled, "WaveRibbon position/color providers compile to SPIR-V");
        if (spv)
            ::hgl::render::FreeSPVData(spv);
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== sc-dabi: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== sc-dabi: %d checks, %d failed ===", checks, failed);
    return 1;
}
