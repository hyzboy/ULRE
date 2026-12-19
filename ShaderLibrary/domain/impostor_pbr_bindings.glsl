// impostor_pbr_bindings.glsl — Impostor PBR 域的数据布局。
// 该域不使用 MTL_TEX/MTL_ROW：全部表面通道由实例批次绑定的 Texture2DArray
// 与视角元数据 buffer_reference 提供（见 instance_impostor_binding.glsl）。
#ifndef HGL_DOMAIN_IMPOSTOR_PBR_BINDINGS_GLSL
#define HGL_DOMAIN_IMPOSTOR_PBR_BINDINGS_GLSL

#include "contract/sampler_presets.glsl"
#include "module/descriptor/bindless_textures.glsl"
#include "module/descriptor/ssbo/instance_impostor_binding.glsl"
#include "module/provider/impostor/impostor_reconstruction.glsl"

#endif // HGL_DOMAIN_IMPOSTOR_PBR_BINDINGS_GLSL
