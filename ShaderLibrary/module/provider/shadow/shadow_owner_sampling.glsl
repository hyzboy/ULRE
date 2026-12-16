// @ulre begin
// @ulre name shadow_owner_sampling
// @ulre kind Utility
// @ulre priority 0
// @ulre uses bindless_textures
// @ulre uses shadow_poisson
// @ulre end

#ifndef SHADOW_OWNER_SAMPLING_GLSL
#define SHADOW_OWNER_SAMPLING_GLSL

#include "module/descriptor/bindless_textures.glsl"
#include "module/provider/shadow/shadow_poisson.glsl"

// Owner textures use RGBA32F with four 16-bit chunks (lo32: r|g<<16, hi32: b|a<<16).
// Every chunk is exactly representable in float32, so the existing float bindless
// texture2DArray contract can carry full 64-bit identities without lossy casts.
uvec2 LoadShadowOwnerPacked(uint owner_tex_handle, uint samp_idx, ivec2 texel, uint layer)
{
    if (owner_tex_handle == 0u)
        return uvec2(0u);

    const vec4 packed = texelFetch(
        sampler2DArray(bindless_tex[nonuniformEXT(owner_tex_handle - 1u)],
                       bindless_samp[nonuniformEXT(samp_idx)]),
        ivec3(texel, int(layer)), 0);

    const uvec4 chunks = uvec4(packed + 0.5);
    return uvec2(chunks.x | (chunks.y << 16u), chunks.z | (chunks.w << 16u));
}

float LoadShadowDepthPoint(uint depth_tex_handle, uint samp_idx, ivec2 texel, uint layer)
{
    if (depth_tex_handle == 0u)
        return 0.0;

    return texelFetch(
        sampler2DArray(bindless_tex[nonuniformEXT(depth_tex_handle - 1u)],
                       bindless_samp[nonuniformEXT(samp_idx)]),
        ivec3(texel, int(layer)), 0).r;
}

bool IsValidShadowOwner(uvec2 owner)
{
    return owner.x != 0u || owner.y != 0u;
}

bool IsEmptyShadowOwnerDepth(float depth, uvec2 owner)
{
    return depth == 0.0f && !IsValidShadowOwner(owner);
}

bool IsValidShadowOwnerDepth(float depth, uvec2 owner)
{
    return IsValidShadowOwner(owner)
        && !isnan(depth) && !isinf(depth)
        && depth > 0.0f && depth <= 1.0f;
}

// Returns: -1 invalid layer data, 0 empty (no occlusion sample), 1 valid.
int ResolveOwnedShadowDepth(float nearest_depth, uvec2 nearest_owner,
                            float secondary_depth, uvec2 secondary_owner,
                            uvec2 receiver, out float out_depth)
{
    out_depth = 0.0f;

    const bool nearest_empty = IsEmptyShadowOwnerDepth(nearest_depth, nearest_owner);
    const bool secondary_empty = IsEmptyShadowOwnerDepth(secondary_depth, secondary_owner);
    if (!nearest_empty && !IsValidShadowOwnerDepth(nearest_depth, nearest_owner))
        return -1;
    if (!secondary_empty)
    {
        if (!IsValidShadowOwnerDepth(secondary_depth, secondary_owner)
         || secondary_owner == nearest_owner
         || nearest_empty
         || secondary_depth > nearest_depth)
            return -1;
    }

    if (nearest_empty)
        return 0;
    if (!IsValidShadowOwner(receiver) || nearest_owner != receiver)
    {
        out_depth = nearest_depth;
        return 1;
    }
    if (secondary_empty)
        return 0;

    out_depth = secondary_depth;
    return 1;
}

// GPU-side per-tap owner-aware PCF. Each tap resolves the two owner-labelled layers
// against the receiver before comparing depth. Reversed-Z matches shadow_pcf:
// a stored depth strictly nearer (greater) than ref_depth occludes; equality is lit.
// Returns -1 on malformed layer data, otherwise 1 and writes lit fraction [0,1].
int EvalOwnerAwareShadowPCF(uint depth1_handle, uint owner1_handle, uint depth1_layer,
                            uint depth2_handle, uint owner2_handle, uint depth2_layer,
                            vec2 uv, vec2 texel, float radius, float ref_depth,
                            bool wrap_uv, float phase, uvec2 receiver, out float unshadowed)
{
    unshadowed = 0.0f;
    if (depth1_handle == 0u)
        return 1;

    const ivec2 size = textureSize(
        sampler2DArray(bindless_tex[nonuniformEXT(depth1_handle - 1u)], bindless_samp[0]), 0).xy;
    if (size.x <= 0 || size.y <= 0)
        return -1;

    const float cos_phase = cos(phase);
    const float sin_phase = sin(phase);
    const vec2 scale = texel * radius;

    float lit = 0.0f;
    int samples = 0;

#if HGL_SHADOW_PCF_POISSON_TAPS > 0
    const int taps = min(HGL_SHADOW_PCF_POISSON_TAPS, 32);
    for (int i = 0; i < taps; ++i)
    {
        const vec2 p = ShadowPoissonDisk[i];
        const vec2 rotated = vec2(p.x * cos_phase - p.y * sin_phase,
                                  p.x * sin_phase + p.y * cos_phase);
        vec2 tap_uv = uv + rotated * scale;
        tap_uv = wrap_uv ? fract(tap_uv) : clamp(tap_uv, vec2(0.0), vec2(1.0));
        const ivec2 tc = clamp(ivec2(floor(tap_uv * vec2(size))), ivec2(0), size - 1);

        const float d1 = LoadShadowDepthPoint(depth1_handle, 0u, tc, depth1_layer);
        const uvec2 o1 = LoadShadowOwnerPacked(owner1_handle, 0u, tc, depth1_layer);
        const float d2 = LoadShadowDepthPoint(depth2_handle, 0u, tc, depth2_layer);
        const uvec2 o2 = LoadShadowOwnerPacked(owner2_handle, 0u, tc, depth2_layer);

        float resolved = 0.0f;
        const int status = ResolveOwnedShadowDepth(d1, o1, d2, o2, receiver, resolved);
        if (status < 0)
            return -1;
        if (status == 1 && resolved > ref_depth)
            lit += 0.0f;
        else
            lit += 1.0f;
        ++samples;
    }
#else
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            const vec2 delta = vec2(float(dx) * cos_phase - float(dy) * sin_phase,
                                    float(dx) * sin_phase + float(dy) * cos_phase);
            vec2 tap_uv = uv + delta * scale;
            tap_uv = wrap_uv ? fract(tap_uv) : clamp(tap_uv, vec2(0.0), vec2(1.0));
            const ivec2 tc = clamp(ivec2(floor(tap_uv * vec2(size))), ivec2(0), size - 1);

            const float d1 = LoadShadowDepthPoint(depth1_handle, 0u, tc, depth1_layer);
            const uvec2 o1 = LoadShadowOwnerPacked(owner1_handle, 0u, tc, depth1_layer);
            const float d2 = LoadShadowDepthPoint(depth2_handle, 0u, tc, depth2_layer);
            const uvec2 o2 = LoadShadowOwnerPacked(owner2_handle, 0u, tc, depth2_layer);

            float resolved = 0.0f;
            const int status = ResolveOwnedShadowDepth(d1, o1, d2, o2, receiver, resolved);
            if (status < 0)
                return -1;
            if (status == 1 && resolved > ref_depth)
                lit += 0.0f;
            else
                lit += 1.0f;
            ++samples;
        }
    }
#endif

    if (samples <= 0)
        return -1;
    unshadowed = lit / float(samples);
    return 1;
}

bool IsLegacyCardShadowHandles(uint card_depth1, uint card_owner1,
                               uint card_depth2, uint card_owner2)
{
    return (card_depth1 | card_owner1 | card_depth2 | card_owner2) == 0u;
}

// Production combined PCF: ordinary casters keep the existing hardware compare
// filter (sampler2DArrayShadow) per tap; card layers are point-fetched and
// resolved per tap before combining with the ordinary occlusion result.
// Returns -1 when the partition setup itself is unavailable/partial; the caller
// must fail closed instead of silently falling back to the ordinary layer.
// Once the setup is valid, malformed per-texel card data makes that tap occlude.
int EvalCombinedShadowPCF(uint depth_handle, uint depth_samp_idx, uint depth_layer,
                          uint card_depth1, uint card_owner1, uint card_layer1,
                          uint card_depth2, uint card_owner2, uint card_layer2,
                          vec2 uv, vec2 texel, float radius, float ref_depth,
                          bool wrap_uv, float phase, uvec2 receiver,
                          out float unshadowed)
{
    unshadowed = 0.0f;
    if (depth_handle == 0u
        || card_depth1 == 0u || card_owner1 == 0u
        || card_depth2 == 0u || card_owner2 == 0u)
        return -1;

    const ivec3 ordinary_size = textureSize(
        sampler2DArray(bindless_tex[nonuniformEXT(depth_handle - 1u)],
                       bindless_samp[nonuniformEXT(depth_samp_idx)]), 0);
    if (ordinary_size.x <= 0 || ordinary_size.y <= 0 || ordinary_size.z <= 0
        || depth_layer >= uint(ordinary_size.z))
        return -1;

    const ivec3 d1_size = textureSize(
        sampler2DArray(bindless_tex[nonuniformEXT(card_depth1 - 1u)],
                       bindless_samp[nonuniformEXT(depth_samp_idx)]), 0);
    const ivec3 d2_size = textureSize(
        sampler2DArray(bindless_tex[nonuniformEXT(card_depth2 - 1u)],
                       bindless_samp[nonuniformEXT(depth_samp_idx)]), 0);
    const ivec3 o1_size = textureSize(
        sampler2DArray(bindless_tex[nonuniformEXT(card_owner1 - 1u)],
                       bindless_samp[nonuniformEXT(depth_samp_idx)]), 0);
    const ivec3 o2_size = textureSize(
        sampler2DArray(bindless_tex[nonuniformEXT(card_owner2 - 1u)],
                       bindless_samp[nonuniformEXT(depth_samp_idx)]), 0);
    if (d1_size.xy != ordinary_size.xy || d2_size.xy != ordinary_size.xy
        || o1_size.xy != ordinary_size.xy || o2_size.xy != ordinary_size.xy
        || card_layer1 >= uint(d1_size.z) || card_layer1 >= uint(o1_size.z)
        || card_layer2 >= uint(d2_size.z) || card_layer2 >= uint(o2_size.z))
        return -1;

    const ivec2 size = ordinary_size.xy;
    const float cos_phase = cos(phase);
    const float sin_phase = sin(phase);
    const vec2 scale = texel * radius;
    float lit = 0.0f;
    int samples = 0;

    const int tap_count =
#if HGL_SHADOW_PCF_POISSON_TAPS > 0
        min(HGL_SHADOW_PCF_POISSON_TAPS, 32);
#else
        9;
#endif
    for (int i = 0; i < tap_count; ++i)
    {
        vec2 tap_uv;
#if HGL_SHADOW_PCF_POISSON_TAPS > 0
        const vec2 p = ShadowPoissonDisk[i];
        const vec2 rotated = vec2(p.x * cos_phase - p.y * sin_phase,
                                  p.x * sin_phase + p.y * cos_phase);
        tap_uv = uv + rotated * scale;
#else
        const int dx = (i % 3) - 1;
        const int dy = (i / 3) - 1;
        const vec2 delta = vec2(float(dx) * cos_phase - float(dy) * sin_phase,
                                float(dx) * sin_phase + float(dy) * cos_phase);
        tap_uv = uv + delta * scale;
#endif
        tap_uv = wrap_uv ? fract(tap_uv) : clamp(tap_uv, vec2(0.0), vec2(1.0));
        const float ordinary_lit = texture(
            sampler2DArrayShadow(bindless_tex[nonuniformEXT(depth_handle - 1u)],
                                 bindless_samp[nonuniformEXT(depth_samp_idx)]),
            vec4(tap_uv, float(depth_layer), ref_depth));
        const ivec2 tc = clamp(ivec2(floor(tap_uv * vec2(size))), ivec2(0), size - 1);
        const float d1 = LoadShadowDepthPoint(card_depth1, depth_samp_idx, tc, card_layer1);
        const uvec2 o1 = LoadShadowOwnerPacked(card_owner1, depth_samp_idx, tc, card_layer1);
        const float d2 = LoadShadowDepthPoint(card_depth2, depth_samp_idx, tc, card_layer2);
        const uvec2 o2 = LoadShadowOwnerPacked(card_owner2, depth_samp_idx, tc, card_layer2);
        float resolved = 0.0f;
        const int status = ResolveOwnedShadowDepth(d1, o1, d2, o2, receiver, resolved);
        float tap_lit = ordinary_lit;
        if (status < 0)
            tap_lit = 0.0f; // malformed per-texel data: conservative occlusion
        else if (status == 1 && resolved > ref_depth)
            tap_lit = 0.0f;
        lit += tap_lit;
        ++samples;
    }
    if (samples <= 0)
        return -1;
    unshadowed = lit / float(samples);
    return 1;
}

#endif // SHADOW_OWNER_SAMPLING_GLSL
