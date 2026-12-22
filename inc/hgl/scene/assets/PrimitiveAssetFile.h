#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/assets/PrimitiveAssetSpec.h>

namespace hgl::scene
{
    bool LoadPrimitiveAssetSpecFromTOML(const OSString &filename, PrimitiveAssetSpec &out_spec);

    bool ParsePrimitiveAssetSpec(const char *content, size_t size,
                                 const os_char *debug_name,
                                 PrimitiveAssetSpec &out_spec);
}
