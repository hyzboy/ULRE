// Shared restricted WaveRibbon deformation helpers. Both the position and the
// color provider read the same immutable phase from the single-object block at
// addr_mtl_data_addrs (not a multi-row MaterialInstanceAddresses array).
#ifndef S2_WAVE_RIBBON_SHARED_GLSL
#define S2_WAVE_RIBBON_SHARED_GLSL

#include "contract/wave_ribbon_contract.glsl"
#include "module/vertex/stream_position_vec3_decl.glsl"

float WaveRibbonPhase()
{
    WaveRibbonParameterBlock block =
        WaveRibbonParameterBlockRef(pc_root.addr_mtl_data_addrs).values[0];
    return block.phase;
}

vec4 WaveRibbonLocalPosition(float t, float edge, float phase)
{
    const float x = -5.2 + 10.4 * t;
    const float bottom_z = -1.15 + 0.18 * sin(phase * 0.7 + t * 8.0);
    const float top_z = 2.15
                      + 1.15 * sin(phase + t * 7.5)
                      + 0.35 * sin(phase * 2.3 - t * 11.0);
    const float z = mix(bottom_z, top_z, step(0.5, edge));
    return vec4(x, 0.0, z, 1.0);
}

vec4 WaveRibbonVertexColor(float t, float edge, float phase)
{
    const float glow = 0.5 + 0.5 * sin(phase * 1.4 + t * 5.0);
    const float bottom_r = 0.05 + 0.10 * t;
    const float bottom_g = 0.22 + 0.18 * glow;
    const float bottom_b = 0.58 + 0.20 * glow;
    const float top_r = 0.35 + 0.55 * glow;
    const float top_g = 0.25 + 0.55 * (1.0 - t);
    const float top_b = 0.55 + 0.40 * t;
    const vec3 bottom = vec3(bottom_r, bottom_g, bottom_b);
    const vec3 top = vec3(top_r, top_g, top_b);
    return vec4(mix(bottom, top, step(0.5, edge)), 1.0);
}

#endif // S2_WAVE_RIBBON_SHARED_GLSL
