#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/assets/GeometryAssetSpec.h>

namespace hgl::scene
{
    bool LoadGeometryAssetSpecFromTOML(const OSString &filename, GeometryAssetSpec &out_spec);

    bool ParseGeometryAssetSpec(const char *content, size_t size, const os_char *debug_name,
                                GeometryAssetSpec &out_spec);
}
