#pragma once

#include <hgl/CoreType.h>

namespace hgl::render::vulkan
{
    struct DeviceCloseReport;
}

namespace hgl::scene
{
    class AssetResidencyBoard;
    class BufferLifecycleBook;
    class GlobalSSBOBufferRegistry;
    class TextureManager;

    /// Read-only residency-domain view used for close diagnostics.
    struct SceneResidencyCloseAccess
    {
        const AssetResidencyBoard *residency = nullptr;
    };

    /// Read-only frame-resource services; no ownership or retirement authority.
    struct SceneFrameResourceCloseAccess
    {
        const TextureManager *textures = nullptr;
        const GlobalSSBOBufferRegistry *global_ssbo = nullptr;
        const BufferLifecycleBook *buffer_lifecycle = nullptr;
    };

    /// Snapshot of close-coordination evidence. Close itself remains exclusively
    /// coordinated by GraphicsContext; consumers can only inspect this snapshot.
    struct SceneCloseEvidenceAccess
    {
        const ::hgl::render::vulkan::DeviceCloseReport *report = nullptr;
        bool admissions_open = false;
        bool shutdown_started = false;
        uint32 refused_admissions = 0;
        uint32 refused_retirements = 0;
    };

    /// Narrow, non-owning close-facing view split into independent facets.
    struct SceneDeviceCloseAccess
    {
        SceneResidencyCloseAccess residency{};
        SceneFrameResourceCloseAccess frame_resources{};
        SceneCloseEvidenceAccess evidence{};
    };
}
