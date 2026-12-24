// @ulre begin
// @ulre name stream_color_wave_ribbon
// @ulre kind Utility
// @ulre priority 3
// @ulre provide Color
// @ulre end
// Stage 1 color provider for WaveRibbon: replaces the default vertex-color
// provider; the declared V4F color stream remains in the geometry ABI but the
// output color is generated from the same t/edge/phase as the position provider.
#ifndef S1_WAVE_RIBBON_COLOR_GLSL
#define S1_WAVE_RIBBON_COLOR_GLSL

#include "module/vertex/wave_ribbon_shared.glsl"

#define S1_STREAM_COLOR 1

void LoadColor() { }

vec4 GetVertexColor()
{
    const float t = clamp(Position.x, 0.0, 1.0);
    const float edge = Position.y;
    return WaveRibbonVertexColor(t, edge, WaveRibbonPhase());
}

#endif // S1_STREAM_COLOR_WAVE_RIBBON_GLSL
