#ifndef HGL_SHADERLIB_MODULE_CULL_HZB_CULL_GLSL
#define HGL_SHADERLIB_MODULE_CULL_HZB_CULL_GLSL

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer HZBDepthBufferRef
{
    float values[];
};

uint HZBGetMipOffset(uint mip, uint width, uint height)
{
    uint offset = 0u;
    uint mip_width = width;
    uint mip_height = height;
    for (uint m = 0u; m < mip; ++m)
    {
        offset += mip_width * mip_height;
        if (mip_width > 1u)
            mip_width = (mip_width >> 1u) + (mip_width & 1u);
        if (mip_height > 1u)
            mip_height = (mip_height >> 1u) + (mip_height & 1u);
    }
    return offset;
}

struct HZBSphereTestDetails
{
    uint mip;
    uvec4 screen_texel_bounds;
    float nearest_depth;
    float extreme_depth;
    uint sampled;
};

bool HZBTestSphereDetailed(uint64_t hzb_addr,
                           uint hzb_width,
                           uint hzb_height,
                           uint hzb_mip_count,
                           mat4 view_projection,
                           vec3 world_center,
                           float world_radius,
                           vec2 viewport_size,
                           bool reversed_z,
                           bool wrong_z_comparison,
                           bool force_hzb_miss,
                           bool force_mip0,
                           out HZBSphereTestDetails details)
{
    const float conservative_depth = reversed_z ? 0.0 : 1.0;
    details = HZBSphereTestDetails(
        0u, uvec4(0u), conservative_depth, conservative_depth, 0u);

    if (hzb_addr == 0ul || hzb_width == 0u || hzb_height == 0u
        || hzb_mip_count == 0u || world_radius < 0.0)
        return true;

    vec3 min_p = world_center - vec3(world_radius);
    vec3 max_p = world_center + vec3(world_radius);
    vec2 ndc_min = vec2(1.0);
    vec2 ndc_max = vec2(-1.0);
    float near_depth = reversed_z ? 0.0 : 1.0;
    bool clipped_or_invalid = false;

    for (uint axis_x = 0u; axis_x < 2u; ++axis_x)
    for (uint axis_y = 0u; axis_y < 2u; ++axis_y)
    for (uint axis_z = 0u; axis_z < 2u; ++axis_z)
    {
        vec3 corner = vec3(
            axis_x == 0u ? min_p.x : max_p.x,
            axis_y == 0u ? min_p.y : max_p.y,
            axis_z == 0u ? min_p.z : max_p.z);
        vec4 clip = view_projection * vec4(corner, 1.0);
        if (clip.w <= 1e-5)
        {
            clipped_or_invalid = true;
            continue;
        }
        vec3 ndc = clip.xyz / clip.w;
        if (ndc.x < -1.0 || ndc.x > 1.0
            || ndc.y < -1.0 || ndc.y > 1.0
            || ndc.z < 0.0 || ndc.z > 1.0)
            clipped_or_invalid = true;

        ndc_min = min(ndc_min, ndc.xy);
        ndc_max = max(ndc_max, ndc.xy);
        near_depth = reversed_z ? max(near_depth, ndc.z) : min(near_depth, ndc.z);
    }

    if (clipped_or_invalid)
        return true;

    vec2 uv_min = ndc_min * 0.5 + vec2(0.5);
    vec2 uv_max = ndc_max * 0.5 + vec2(0.5);
    vec2 pixel_min = uv_min * viewport_size;
    vec2 pixel_max = uv_max * viewport_size;
    vec2 screen_extent = max(pixel_max - pixel_min, vec2(1.0));

    uint mip = 0u;
    if (!force_mip0)
    {
        float span = max(screen_extent.x, screen_extent.y);
        while (span > 2.0 && mip + 1u < hzb_mip_count)
        {
            span *= 0.5;
            ++mip;
        }
    }

    uint mip_width = hzb_width;
    uint mip_height = hzb_height;
    for (uint m = 0u; m < mip; ++m)
    {
        if (mip_width > 1u)
            mip_width = (mip_width >> 1u) + (mip_width & 1u);
        if (mip_height > 1u)
            mip_height = (mip_height >> 1u) + (mip_height & 1u);
    }

    const uint mip_offset = HZBGetMipOffset(mip, hzb_width, hzb_height);
    HZBDepthBufferRef hzb = HZBDepthBufferRef(hzb_addr);

    vec2 mip_uv_min = clamp(uv_min, vec2(0.0), vec2(1.0));
    vec2 mip_uv_max = clamp(uv_max, vec2(0.0), vec2(1.0));
    ivec2 texel_min = ivec2(floor(mip_uv_min * vec2(mip_width, mip_height)));
    ivec2 texel_max = ivec2(ceil(mip_uv_max * vec2(mip_width, mip_height)));
    texel_min = clamp(texel_min, ivec2(0), ivec2(mip_width - 1u, mip_height - 1u));
    texel_max = clamp(texel_max, ivec2(0), ivec2(mip_width - 1u, mip_height - 1u));

    details.mip = mip;
    details.screen_texel_bounds = uvec4(
        uint(texel_min.x), uint(texel_min.y),
        uint(texel_max.x), uint(texel_max.y));
    details.nearest_depth = near_depth;

    if (reversed_z)
    {
        float hzb_min_depth = 1.0;
        for (int y = texel_min.y; y <= texel_max.y; ++y)
        for (int x = texel_min.x; x <= texel_max.x; ++x)
        {
            hzb_min_depth = min(hzb_min_depth,
                                hzb.values[mip_offset + uint(y) * mip_width + uint(x)]);
        }
        details.extreme_depth = hzb_min_depth;
        details.sampled = 1u;
        if (force_hzb_miss)
            return false;
        if (wrong_z_comparison)
            return near_depth < hzb_min_depth - 1e-5;
        return near_depth >= hzb_min_depth - 1e-5;
    }
    else
    {
        float hzb_max_depth = 0.0;
        for (int y = texel_min.y; y <= texel_max.y; ++y)
        for (int x = texel_min.x; x <= texel_max.x; ++x)
        {
            hzb_max_depth = max(hzb_max_depth,
                                hzb.values[mip_offset + uint(y) * mip_width + uint(x)]);
        }
        details.extreme_depth = hzb_max_depth;
        details.sampled = 1u;
        if (force_hzb_miss)
            return false;
        if (wrong_z_comparison)
            return near_depth >= hzb_max_depth + 1e-5;
        return near_depth <= hzb_max_depth + 1e-5;
    }
}

bool HZBTestSphere(uint64_t hzb_addr,
                   uint hzb_width,
                   uint hzb_height,
                   uint hzb_mip_count,
                   mat4 view_projection,
                   vec3 world_center,
                   float world_radius,
                   vec2 viewport_size,
                   bool reversed_z)
{
    HZBSphereTestDetails details;
    return HZBTestSphereDetailed(hzb_addr, hzb_width, hzb_height,
                                 hzb_mip_count, view_projection, world_center,
                                 world_radius, viewport_size, reversed_z,
                                 false, false, false,
                                 details);
}

#endif
