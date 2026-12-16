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
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer InstanceTextureBindingRef
{
    uint64_t instance_transforms;
    uint texture_handle;
    uint layer_count;
};

#endif // HGL_INSTANCE_TEXTURE_BINDING_GLSL
