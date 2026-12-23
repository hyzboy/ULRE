// wave_ribbon_contract.glsl — frozen WaveRibbon single-object parameter block.
// Keep field order and scalar offsets identical to inc/hgl/mtl/contract/WaveRibbonContract.h.
// This block is only valid as one single-instance forward-color block; it is not a
// multi-row MaterialInstanceAddresses array. Generic rows stay 24 B with stride 24 B.
#ifndef HGL_WAVE_RIBBON_CONTRACT_GLSL
#define HGL_WAVE_RIBBON_CONTRACT_GLSL

#define HGL_WAVE_RIBBON_LAYOUT_VERSION 1u
#define HGL_WAVE_RIBBON_PHASE_OFFSET 24u
#define HGL_WAVE_RIBBON_VERSION_OFFSET 28u
#define HGL_WAVE_RIBBON_BLOCK_BYTES 32u
#define HGL_WAVE_RIBBON_BLOCK_ALIGN 16u
#define HGL_WAVE_RIBBON_EDGE_BOTTOM 0u
#define HGL_WAVE_RIBBON_EDGE_TOP 1u

struct WaveRibbonParameterBlock
{
    uint payload_index;
    uint texture_reference_index;
    float shadow_bias_multiplier;
    uint shadow_flags;
    uint shadow_owner_lo;
    uint shadow_owner_hi;
    float phase;
    uint layout_version;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer WaveRibbonParameterBlockRef
{
    WaveRibbonParameterBlock values[];
};

#endif // HGL_WAVE_RIBBON_CONTRACT_GLSL
