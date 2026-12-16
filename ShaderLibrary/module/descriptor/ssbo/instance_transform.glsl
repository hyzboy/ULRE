// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/scene/ssbo/InstanceTransform.h → InstanceTransformRow
//   布局：kind=ssbo bda=1 access=readwrite size=64 align=16 ref_align=16
//   说明：通用批量实例变换行（64B）；位置/四元数/缩放/pixel_size/TextureArray layer/保留 flags。批次级朝向与尺寸策略不入行，由 shader/draw 配置选择。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_INSTANCE_TRANSFORM_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_INSTANCE_TRANSFORM_GLSL

struct InstanceTransformData
{
    float position[3];
    float _pad_pos;
    float rotation[4];
    float scale[3];
    float _pad_scale;
    float pixel_size[2];
    uint texture_layer;
    uint flags;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer InstanceTransformBufferRef
{
    InstanceTransformData instances[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_INSTANCE_TRANSFORM_GLSL
