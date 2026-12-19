// @ulre begin
// @ulre name instance_impostor_binding
// @ulre kind Utility
// @ulre priority 0
// @ulre end
// Per-batch Impostor PBR binding. Extends the instance texture-binding row
// layout (same first 32 bytes) with per-channel bindless array handles and
// the view metadata buffer shared by every layer of the snapshot.
#ifndef HGL_INSTANCE_IMPOSTOR_BINDING_GLSL
#define HGL_INSTANCE_IMPOSTOR_BINDING_GLSL

#include "module/descriptor/ssbo/instance_transform.glsl"

struct ImpostorViewMeta
{
    vec4 right;
    vec4 up;
    vec4 direction;
    vec4 center_half;
    vec4 depth_range;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ImpostorViewMetaRef
{
    ImpostorViewMeta views[];
};

struct InstanceImpostorBinding
{
    uint64_t instance_transforms;
    uint texture_handle;
    uint layer_count;
    uint layer1_owner_tex_handle;
    uint _pad0;
    uint64_t _pad1;
    uint base_color_handle;
    uint normal_handle;
    uint material_handle;
    uint emissive_handle;
    uint depth_handle;
    uint flags;
    uint64_t view_meta_addr;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer InstanceImpostorBindingRef
{
    uint64_t instance_transforms;
    uint texture_handle;
    uint layer_count;
    uint layer1_owner_tex_handle;
    uint _pad0;
    uint64_t _pad1;
    uint base_color_handle;
    uint normal_handle;
    uint material_handle;
    uint emissive_handle;
    uint depth_handle;
    uint flags;
    uint64_t view_meta_addr;
};

#endif // HGL_INSTANCE_IMPOSTOR_BINDING_GLSL
