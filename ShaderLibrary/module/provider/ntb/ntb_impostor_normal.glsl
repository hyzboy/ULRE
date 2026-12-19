// @ulre begin
// @ulre name ntb_impostor_normal
// @ulre kind Utility
// @ulre priority 0
// @ulre slot ntb_provider
// @ulre uses ntb_interface
// @ulre uses ntb_orthonormal
// @ulre end
// Impostor NTB provider: the reconstructed model-local normal has already been
// transformed to world space by main(), so only an orthonormal frame is built.
#ifndef HGL_NTB_IMPOSTOR_NORMAL_GLSL
#define HGL_NTB_IMPOSTOR_NORMAL_GLSL

#include "module/interface/ntb_interface.glsl"
#include "module/provider/ntb/ntb_orthonormal.glsl"

NTBSpace GetNTB(NTBInput ntb_input)
{
    return BuildOrthoNTB(normalize(ntb_input.surface.worldNormal));
}

#endif // HGL_NTB_IMPOSTOR_NORMAL_GLSL
