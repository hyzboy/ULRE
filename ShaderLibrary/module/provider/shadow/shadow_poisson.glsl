// @ulre begin
// @ulre name shadow_poisson
// @ulre kind Utility
// @ulre priority 0
// @ulre uses descriptor_macros
// @ulre end

#ifndef SHADOW_POISSON_GLSL
#define SHADOW_POISSON_GLSL

#ifndef HGL_SHADOW_PCF_POISSON_TAPS
#define HGL_SHADOW_PCF_POISSON_TAPS 16
#endif

#if HGL_SHADOW_PCF_POISSON_TAPS > 0
// 32 点 Poisson 磁盘（固定种子生成，半径归一化到 1，最小间距 ≈ 0.27）。
// 采样范围与旧版 3x3 盒式一致：偏移量 = 磁盘坐标 * texel * pcf_radius。
const vec2 ShadowPoissonDisk[32] = vec2[32](
    vec2( 0.000000,  0.000000), vec2(-0.978611, -0.205718), vec2( 0.733448,  0.676034),
    vec2( 0.004679, -0.997756), vec2( 0.927512, -0.349982), vec2(-0.330630,  0.941093),
    vec2(-0.839914,  0.453569), vec2(-0.482138, -0.560177), vec2( 0.385253, -0.536410),
    vec2( 0.159607,  0.559925), vec2( 0.571619,  0.115694), vec2(-0.348539,  0.358100),
    vec2(-0.035266, -0.447095), vec2(-0.482025, -0.118002), vec2( 0.289812,  0.948986),
    vec2( 0.988193,  0.026413), vec2( 0.402792, -0.912604), vec2(-0.762932,  0.103883),
    vec2( 0.737857, -0.672531), vec2(-0.652872,  0.732887), vec2(-0.345053, -0.899931),
    vec2( 0.319079, -0.148446), vec2( 0.492496,  0.443917), vec2(-0.855182, -0.515254),
    vec2( 0.900179,  0.351873), vec2(-0.145322,  0.685199), vec2( 0.647886, -0.202118),
    vec2( 0.254332,  0.223268), vec2(-0.046856,  0.340706), vec2(-0.020054,  0.942472),
    vec2( 0.436034,  0.718961), vec2( 0.140202, -0.678706));

// 每片元旋转相位：gl_FragCoord 生成交错梯度噪声（Jimenez）再映射到 [0, 2π)。
float ShadowPoissonPhase(vec2 frag_coord)
{
    const float noise =
        fract(52.9829189 * fract(0.06711056 * frag_coord.x + 0.00583715 * frag_coord.y));
    return noise * 6.28318530717958648;
}
#endif

#endif // SHADOW_POISSON_GLSL
