// @ulre begin
// @ulre name position_wave_ribbon
// @ulre kind Position
// @ulre priority 0
// @ulre require GeometryAttribute Position Float 3 3
// @ulre end
// Stage 2: restricted WaveRibbon deformation. Position = (t, edge, 0):
// t is stable column fraction in [0,1], edge 0 = bottom, 1 = top.
#ifndef S2_WAVE_RIBBON_GLSL
#define S2_WAVE_RIBBON_GLSL

#include "module/vertex/wave_ribbon_shared.glsl"

vec4 GetLocalPos()
{
    const float t = clamp(Position.x, 0.0, 1.0);
    const float edge = Position.y;
    return WaveRibbonLocalPosition(t, edge, WaveRibbonPhase());
}

#endif // S2_WAVE_RIBBON_GLSL
