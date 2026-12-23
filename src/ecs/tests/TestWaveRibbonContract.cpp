#include <hgl/mtl/contract/WaveRibbonContract.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

using namespace hgl;
using namespace hgl::mtl;
using namespace hgl::mtl::contract;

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
            GLogError(u8"WaveRibbonContract FAIL: %s", what);
        }
    }

    void MakeValidWave(uint32_t cols, ValueArray<WaveRibbonInputVertex> &vertices,
                       ValueArray<uint32_t> &indices)
    {
        const uint32_t column_count = cols + 1u;
        for (uint32_t c = 0u; c < column_count; ++c)
        {
            const float t = static_cast<float>(c) / static_cast<float>(cols);
            for (uint32_t edge = 0u; edge < 2u; ++edge)
            {
                WaveRibbonInputVertex v;
                v.position[0] = t;
                v.position[1] = static_cast<float>(edge);
                v.position[2] = 0.0f;
                v.color[0] = edge ? 0.8f : 0.1f;
                v.color[1] = 0.4f;
                v.color[2] = 0.6f;
                v.color[3] = 1.0f;
                vertices.Add(v);
            }
        }
        for (uint32_t c = 0u; c < cols; ++c)
        {
            const uint32_t base = c * 2u;
            indices.Add(base); indices.Add(base + 2u); indices.Add(base + 1u);
            indices.Add(base + 1u); indices.Add(base + 2u); indices.Add(base + 3u);
        }
    }

    bool ReadSource(const char *path, std::string &out)
    {
        FILE *f = nullptr;
        fopen_s(&f, path, "rb");
        if (!f)
            return false;
        out.clear();
        char buf[512];
        size_t n = 0;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            out.append(buf, n);
        fclose(f);
        return true;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestWaveRibbonContract"));
    GLogInfo(u8"=== sc-wspec: WaveRibbon ABI and input contract ===");

    Check(sizeof(MaterialInstanceAddresses) == 24u, "generic row remains 24 B");
    Check(sizeof(WaveRibbonParameterBlock) == 32u, "Wave block is 32 B");
    Check(alignof(WaveRibbonParameterBlock) == 16u, "Wave block is 16 B aligned");
    Check(offsetof(WaveRibbonParameterBlock, material) == 0u, "standard row prefix is offset 0");
    Check(offsetof(WaveRibbonParameterBlock, phase) == 24u, "phase is offset 24");
    Check(offsetof(WaveRibbonParameterBlock, layout_version) == 28u, "layout version is offset 28");

    WaveRibbonParameterBlock block;
    block.material.payload_index = 3u;
    block.material.shadow_flags = 2u;
    block.phase = 1.25f;
    Check(IsSupportedWaveRibbonParameterBlock(block), "valid block accepted");
    block.phase = std::numeric_limits<float>::infinity();
    Check(!IsSupportedWaveRibbonParameterBlock(block), "infinite phase rejected");
    block.phase = std::numeric_limits<float>::quiet_NaN();
    Check(!IsSupportedWaveRibbonParameterBlock(block), "NaN phase rejected");
    block.phase = 0.5f;
    block.layout_version = WAVE_RIBBON_LAYOUT_VERSION + 1u;
    Check(!IsSupportedWaveRibbonParameterBlock(block), "unknown layout version rejected");
    block.layout_version = WAVE_RIBBON_LAYOUT_VERSION;

    // Simulate the single-object GPU block bytes and read the tail back.
    uint8_t bytes[WAVE_RIBBON_BLOCK_BYTES] = {};
    std::memcpy(bytes, &block, sizeof(block));
    float read_phase = 0.0f;
    uint32_t read_version = 0u;
    Check(ReadWaveRibbonTail(bytes, sizeof(bytes), read_phase, read_version)
          && read_phase == block.phase && read_version == WAVE_RIBBON_LAYOUT_VERSION,
          "raw block readback sees phase/version at frozen offsets");
    Check(!ReadWaveRibbonTail(bytes, sizeof(bytes) - 1u, read_phase, read_version),
          "short block readback rejected");
    bytes[28] = 9u;
    Check(!ReadWaveRibbonTail(bytes, sizeof(bytes), read_phase, read_version),
          "readback rejects unknown version byte");

    // Program selection: only the single-instance forward-color triangles variant.
    WaveRibbonProgramRequest req;
    req.vertex_config = MakeDefault3DNodeConfig();
    Check(IsSupportedWaveRibbonProgram(req), "default 3D forward-color single instance accepted");
    req.uses_palette_color = true;
    Check(!IsSupportedWaveRibbonProgram(req), "palette color rejected");
    req.uses_palette_color = false;
    req.vertex_config.input = VertexInputMode::Vec2Position;
    Check(!IsSupportedWaveRibbonProgram(req), "non-Position3 input rejected");
    req.vertex_config = MakeDefault3DNodeConfig();
    req.vertex_config.position_mapping = PositionMappingMode::LiftXY_XY0;
    Check(!IsSupportedWaveRibbonProgram(req), "non-passthrough position mapping rejected");
    req.vertex_config = MakeDefault3DNodeConfig();
    req.vertex_config.orientation = OrientationMode::CameraFacingFree;
    Check(!IsSupportedWaveRibbonProgram(req), "unsupported orientation rejected");
    req.vertex_config = MakeDefault3DNodeConfig();
    req.triangle_list = false;
    Check(!IsSupportedWaveRibbonProgram(req), "non-triangle topology rejected");
    req.triangle_list = true;
    req.single_record_instance = false;
    Check(!IsSupportedWaveRibbonProgram(req), "instanced records rejected");
    req.single_record_instance = true;
    req.first_instance = 1u;
    Check(!IsSupportedWaveRibbonProgram(req), "non-zero first_instance rejected");
    req.first_instance = 0u;
    req.pass = WaveRibbonPass::ShadowDepth;
    Check(!IsSupportedWaveRibbonProgram(req), "shadow pass rejected");
    req.pass = WaveRibbonPass::ForwardColor;

    // Input encoding and exact strip topology.
    ValueArray<WaveRibbonInputVertex> vertices;
    ValueArray<uint32_t> indices;
    constexpr uint32_t cols = 4u;
    MakeValidWave(cols, vertices, indices);
    Check(ValidateWaveRibbonInput(vertices.GetData(), vertices.GetCount(), indices.GetData(), indices.GetCount()),
          "valid WaveRibbon input accepted");
    Check(GetWaveRibbonColumnCount(vertices.GetCount(), indices.GetCount()) == cols,
          "column count derives from fixed vertex/index layout");
    Check(!ValidateWaveRibbonInput(nullptr, vertices.GetCount(), indices.GetData(), indices.GetCount()),
          "null vertices rejected");
    Check(!ValidateWaveRibbonInput(vertices.GetData(), vertices.GetCount(), nullptr, indices.GetCount()),
          "null indices rejected");
    Check(!ValidateWaveRibbonInput(vertices.GetData(), vertices.GetCount() - 1u,
                                   indices.GetData(), indices.GetCount()),
          "odd/wrong vertex layout rejected");
    Check(!ValidateWaveRibbonInput(vertices.GetData(), vertices.GetCount(),
                                   indices.GetData(), indices.GetCount() - 1u),
          "wrong index count rejected");

    ValueArray<WaveRibbonInputVertex> bad_t = vertices;
    bad_t[2].position[0] += 0.05f;
    Check(!ValidateWaveRibbonInput(bad_t.GetData(), bad_t.GetCount(), indices.GetData(), indices.GetCount()),
          "non-stable t rejected");
    ValueArray<WaveRibbonInputVertex> bad_edge = vertices;
    bad_edge[1].position[1] = 2.0f;
    Check(!ValidateWaveRibbonInput(bad_edge.GetData(), bad_edge.GetCount(), indices.GetData(), indices.GetCount()),
          "invalid bottom/top edge marker rejected");
    ValueArray<WaveRibbonInputVertex> bad_z = vertices;
    bad_z[0].position[2] = 0.1f;
    Check(!ValidateWaveRibbonInput(bad_z.GetData(), bad_z.GetCount(), indices.GetData(), indices.GetCount()),
          "unexpected input z rejected");
    ValueArray<WaveRibbonInputVertex> bad_color = vertices;
    bad_color[0].color[1] = std::numeric_limits<float>::quiet_NaN();
    Check(!ValidateWaveRibbonInput(bad_color.GetData(), bad_color.GetCount(), indices.GetData(), indices.GetCount()),
          "non-finite color rejected");
    ValueArray<uint32_t> bad_index = indices;
    bad_index[1] = 999u;
    Check(!ValidateWaveRibbonInput(vertices.GetData(), vertices.GetCount(), bad_index.GetData(), bad_index.GetCount()),
          "missing/out-of-range triangle index rejected");

    // GLSL contract text must mirror the C++ constants, field order and alignment.
    std::string glsl;
    const bool glsl_read = ReadSource("ShaderLibrary/contract/wave_ribbon_contract.glsl", glsl);
    Check(glsl_read, "GLSL contract readable from repo root");
    if (glsl_read)
    {
        Check(glsl.find("#define HGL_WAVE_RIBBON_LAYOUT_VERSION 1u") != std::string::npos
              && glsl.find("#define HGL_WAVE_RIBBON_PHASE_OFFSET 24u") != std::string::npos
              && glsl.find("#define HGL_WAVE_RIBBON_VERSION_OFFSET 28u") != std::string::npos
              && glsl.find("#define HGL_WAVE_RIBBON_BLOCK_BYTES 32u") != std::string::npos
              && glsl.find("#define HGL_WAVE_RIBBON_BLOCK_ALIGN 16u") != std::string::npos,
              "GLSL macros mirror C++ offsets/version");
        Check(glsl.find("buffer_reference_align=16") != std::string::npos,
              "GLSL buffer reference is 16 B aligned");

        const char *fields[] = {
            "uint payload_index;", "uint texture_reference_index;", "float shadow_bias_multiplier;",
            "uint shadow_flags;", "uint shadow_owner_lo;", "uint shadow_owner_hi;",
            "float phase;", "uint layout_version;"
        };
        size_t cursor = glsl.find("struct WaveRibbonParameterBlock");
        bool order_ok = cursor != std::string::npos;
        for (const char *field : fields)
        {
            const size_t pos = order_ok ? glsl.find(field, cursor) : std::string::npos;
            if (pos == std::string::npos)
            {
                order_ok = false;
                break;
            }
            cursor = pos + std::strlen(field);
        }
        Check(order_ok, "GLSL block fields mirror the standard row, phase and version order");

        std::string root;
        const bool root_read = ReadSource("ShaderLibrary/domain/root_bindings.glsl", root);
        Check(root_read
              && root.find("uint payload_index;") < root.find("uint shadow_owner_hi;"),
              "generic root MaterialInstanceAddresses row remains unchanged");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestWaveRibbonContract: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestWaveRibbonContract: %d checks, %d failed ===", checks, failed);
    return 1;
}
