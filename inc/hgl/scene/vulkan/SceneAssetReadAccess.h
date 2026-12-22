#pragma once

#include <hgl/CoreType.h>

namespace hgl
{
    class LoadedFileManager;
}

namespace hgl::asset
{
    class AssetReadService;
}

namespace hgl::scene
{
    class AssetResidencyBoard;

    /// Narrow, non-owning view over the existing GraphicsContext read/domain services.
    /// No ECS dependency and no additional IO manager is introduced.
    struct SceneAssetReadAccess
    {
        LoadedFileManager *files = nullptr;
        asset::AssetReadService *reads = nullptr;
        uint64 device_domain = 0;
        AssetResidencyBoard *residency = nullptr;
    };
}//namespace hgl::scene
