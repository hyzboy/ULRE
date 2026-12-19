// @ulre begin
// @ulre name instance_texture_binding
// @ulre kind Utility
// @ulre priority 0
// @ulre end
// Per-batch binding for instance texture-array sampling.
// `texture_handle` is the shared bindless handle of one Texture2DArray; the
// selected layer comes from each InstanceTransformRow.texture_layer.
// Passed via pc_root.addr_texture_references for textured instance batches.
#ifndef HGL_INSTANCE_TEXTURE_BINDING_GLSL
#define HGL_INSTANCE_TEXTURE_BINDING_GLSL

#include "module/descriptor/ssbo/instance_transform.glsl"

struct InstanceTextureBinding
{
    uint64_t instance_transforms;
    uint texture_handle;
    uint layer_count;
    // Card-shadow Layer2 only: Layer1 owner texture bindless handle; 0 otherwise.
    uint layer1_owner_tex_handle;
    uint _pad0;
    uint64_t _pad1;
    // Shared 64-byte row tail with InstanceImpostorBinding: unlit Impostor
    // batches only use flags/view_meta_addr for multi-view UV reprojection.
    uint base_color_handle;
    uint normal_handle;
    uint material_handle;
    uint emissive_handle;
    uint depth_handle;
    uint flags;
    uint64_t view_meta_addr;
};

// 64-byte stride keeps every per-batch row 16-byte aligned for buffer references.
layout(buffer_reference, scalar, buffer_reference_align=16) buffer InstanceTextureBindingRef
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

#endif // HGL_INSTANCE_TEXTURE_BINDING_GLSL
