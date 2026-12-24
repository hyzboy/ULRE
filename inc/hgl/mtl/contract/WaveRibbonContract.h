#pragma once

#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/mtl/VertexShaderNodeConfig.h>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstring>

namespace hgl::mtl::contract
{
    /// WaveRibbon is a restricted forward-color vertex deformation program.
    /// The normal MaterialInstanceAddresses row stays 24 B / stride 24 B.
    /// A WaveRibbon parameter is one 32 B block: the standard row at offset 0
    /// followed by phase at offset 24 and layout version at offset 28.
    constexpr uint32_t WAVE_RIBBON_LAYOUT_VERSION = 1u;
    constexpr uint32_t WAVE_RIBBON_STANDARD_ROW_BYTES = sizeof(MaterialInstanceAddresses);
    constexpr uint32_t WAVE_RIBBON_PHASE_OFFSET = 24u;
    constexpr uint32_t WAVE_RIBBON_VERSION_OFFSET = 28u;
    constexpr uint32_t WAVE_RIBBON_BLOCK_BYTES = 32u;
    constexpr uint32_t WAVE_RIBBON_BLOCK_ALIGN = 16u;

    struct alignas(WAVE_RIBBON_BLOCK_ALIGN) WaveRibbonParameterBlock
    {
        MaterialInstanceAddresses material{};
        float phase = 0.0f;
        uint32_t layout_version = WAVE_RIBBON_LAYOUT_VERSION;
    };

    static_assert(sizeof(MaterialInstanceAddresses) == 24u,
                  "the generic material instance row stride must remain 24 B");
    static_assert(sizeof(WaveRibbonParameterBlock) == WAVE_RIBBON_BLOCK_BYTES,
                  "WaveRibbon parameter block must be exactly 32 B");
    static_assert(alignof(WaveRibbonParameterBlock) == WAVE_RIBBON_BLOCK_ALIGN,
                  "WaveRibbon parameter block must be 16 B aligned");
    static_assert(offsetof(WaveRibbonParameterBlock, material) == 0u,
                  "standard material row must remain at offset 0");
    static_assert(offsetof(WaveRibbonParameterBlock, phase) == WAVE_RIBBON_PHASE_OFFSET,
                  "phase must be at offset 24");
    static_assert(offsetof(WaveRibbonParameterBlock, layout_version) == WAVE_RIBBON_VERSION_OFFSET,
                  "layout version must be at offset 28");

    inline bool IsFiniteWavePhase(const float phase) noexcept
    {
        return std::isfinite(phase);
    }

    inline bool IsSupportedWaveRibbonParameterBlock(const WaveRibbonParameterBlock &block) noexcept
    {
        return block.layout_version == WAVE_RIBBON_LAYOUT_VERSION
            && IsFiniteWavePhase(block.phase);
    }

    /// Only the forward-color triangles variant is admitted in the first version.
    enum class WaveRibbonPass : uint8_t
    {
        ForwardColor = 0,
        ShadowDepth = 1,
        Other = 2,
    };

    struct WaveRibbonProgramRequest
    {
        VertexShaderNodeConfig vertex_config{};
        bool uses_palette_color = false;
        bool triangle_list = true;
        bool single_record_instance = true;
        uint32_t first_instance = 0u;
        WaveRibbonPass pass = WaveRibbonPass::ForwardColor;
    };

    inline bool IsSupportedWaveRibbonProgram(const WaveRibbonProgramRequest &request) noexcept
    {
        const VertexShaderNodeConfig &cfg = request.vertex_config;
        return cfg.input == VertexInputMode::Vec3Position
            && (cfg.position_mapping == PositionMappingMode::Passthrough3D
                || cfg.position_mapping == PositionMappingMode::WaveRibbonDeform)
            && cfg.orientation == OrientationMode::World
            && cfg.scale == ScaleMode::World
            && cfg.projection == ProjectionMode::WorldCameraVP
            && !request.uses_palette_color
            && request.triangle_list
            && request.single_record_instance
            && request.first_instance == 0u
            && request.pass == WaveRibbonPass::ForwardColor;
    }

    /// Frozen input encoding for the WaveRibbon source mesh.
    ///
    /// Vertex layout: Position3 = (t, edge, 0), Color4 = original color.
    /// t is in [0,1] and matches c/cols for column c; edge is 0 for the bottom
    /// vertex and 1 for the top vertex. Two vertices per column (bottom, top)
    /// are indexed as two triangles per column with the existing strip winding.
    struct WaveRibbonInputVertex
    {
        float position[3] = { 0.0f, 0.0f, 0.0f };
        float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    };

    constexpr uint32_t WAVE_RIBBON_EDGE_BOTTOM = 0u;
    constexpr uint32_t WAVE_RIBBON_EDGE_TOP = 1u;

    inline uint32_t GetWaveRibbonColumnCount(const uint32_t vertex_count, const uint32_t index_count) noexcept
    {
        if (vertex_count < 4u || (vertex_count & 1u) != 0u)
            return 0u;
        const uint32_t columns = vertex_count / 2u - 1u;
        if (columns == 0u || index_count != columns * 6u)
            return 0u;
        return columns;
    }

    /// Exact first-version input validator.  It rejects any palette/wrong-shape
    /// source before a program or GPU range can be selected.
    inline bool ValidateWaveRibbonInput(const WaveRibbonInputVertex *vertices,
                                        const uint32_t vertex_count,
                                        const uint32_t *indices,
                                        const uint32_t index_count) noexcept
    {
        if (!vertices || !indices)
            return false;

        const uint32_t columns = GetWaveRibbonColumnCount(vertex_count, index_count);
        if (columns == 0u)
            return false;

        for (uint32_t c = 0u; c <= columns; ++c)
        {
            const float expected_t = static_cast<float>(c) / static_cast<float>(columns);
            for (uint32_t edge = 0u; edge < 2u; ++edge)
            {
                const WaveRibbonInputVertex &v = vertices[c * 2u + edge];
                if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) || !std::isfinite(v.position[2]))
                    return false;
                if (std::fabs(v.position[0] - expected_t) > 1e-5f
                    || v.position[1] != static_cast<float>(edge)
                    || v.position[2] != 0.0f)
                    return false;
                for (int k = 0; k < 4; ++k)
                {
                    if (!std::isfinite(v.color[k]) || v.color[k] < 0.0f || v.color[k] > 1.0f)
                        return false;
                }
            }
        }

        for (uint32_t c = 0u; c < columns; ++c)
        {
            const uint32_t base = c * 2u;
            const uint32_t expected[6] = {
                base, base + 2u, base + 1u,
                base + 1u, base + 2u, base + 3u
            };
            for (uint32_t k = 0u; k < 6u; ++k)
            {
                const uint32_t index = indices[c * 6u + k];
                if (index != expected[k] || index >= vertex_count)
                    return false;
            }
        }
        return true;
    }

    /// Read-side mirror helper: extracts the two Wave-tail fields from raw bytes.
    inline bool ReadWaveRibbonTail(const uint8_t *block, const uint32_t block_bytes,
                                   float &out_phase, uint32_t &out_version) noexcept
    {
        if (!block || block_bytes < WAVE_RIBBON_BLOCK_BYTES)
            return false;
        std::memcpy(&out_phase, block + WAVE_RIBBON_PHASE_OFFSET, sizeof(out_phase));
        std::memcpy(&out_version, block + WAVE_RIBBON_VERSION_OFFSET, sizeof(out_version));
        return IsFiniteWavePhase(out_phase) && out_version == WAVE_RIBBON_LAYOUT_VERSION;
    }
}
