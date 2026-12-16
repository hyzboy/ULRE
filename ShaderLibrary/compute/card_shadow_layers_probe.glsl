#version 450
#extension GL_EXT_scalar_block_layout : enable
#extension GL_EXT_buffer_reference : enable
#extension GL_ARB_gpu_shader_int64 : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable

layout(local_size_x = 64) in;

struct Candidate
{
    uint64_t owner;
    float depth;
    uint _pad;
};

struct Layers
{
    uint64_t nearest_owner;
    float nearest_depth;
    uint _pad0;
    uint64_t secondary_owner;
    float secondary_depth;
    uint _pad1;
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer CandidateRef
{
    Candidate items[];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) buffer LayersRef
{
    Layers items[];
};

layout(push_constant) uniform Push
{
    uint64_t candidates_addr;
    uint64_t layers_addr;
    uint pixel_count;
    uint candidate_count;
} pc;

void main()
{
    const uint pixel = gl_GlobalInvocationID.x;
    if (pixel >= pc.pixel_count)
        return;

    CandidateRef in_ref = CandidateRef(pc.candidates_addr);
    LayersRef out_ref = LayersRef(pc.layers_addr);

    uint64_t nearest_owner = 0ul;
    float nearest_depth = 0.0;
    uint64_t secondary_owner = 0ul;
    float secondary_depth = 0.0;

    const uint base = pixel * pc.candidate_count;
    for (uint i = 0u; i < pc.candidate_count; ++i)
    {
        const Candidate c = in_ref.items[base + i];
        if (c.owner == 0ul || !(c.depth > 0.0) || !(c.depth <= 1.0)
         || isnan(c.depth) || isinf(c.depth))
            continue;

        if (nearest_owner == 0ul)
        {
            nearest_owner = c.owner;
            nearest_depth = c.depth;
            continue;
        }

        if (nearest_owner == c.owner)
        {
            if (c.depth > nearest_depth)
                nearest_depth = c.depth;
            continue;
        }

        if (c.depth > nearest_depth)
        {
            secondary_owner = nearest_owner;
            secondary_depth = nearest_depth;
            nearest_owner = c.owner;
            nearest_depth = c.depth;
            continue;
        }

        if (secondary_owner == 0ul || c.depth > secondary_depth)
        {
            secondary_owner = c.owner;
            secondary_depth = c.depth;
        }
    }

    Layers result;
    result.nearest_owner = nearest_owner;
    result.nearest_depth = nearest_depth;
    result._pad0 = 0u;
    result.secondary_owner = secondary_owner;
    result.secondary_depth = secondary_depth;
    result._pad1 = 0u;
    out_ref.items[pixel] = result;
}
