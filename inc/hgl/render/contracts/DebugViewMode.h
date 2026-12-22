#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/EnumUtil.h>
#include <hgl/type/Str.Comp.h>

namespace hgl::render
{
    enum class DebugViewMode : uint8
    {
        Off = 0,
        WorldNormal,
        BaseColor,
        Surface,
        Emissive,
        UV0,
        WorldPosition,
        ShadingNormal,
        MeshletID,
        CullIdentity,
        GeometryID,
        Wireframe,

        ENUM_CLASS_RANGE(Off, Wireframe)
    };

    constexpr uint32 DebugViewModeCount = static_cast<uint32>(DebugViewMode::RANGE_SIZE);

    /// Stable names shared by configuration and the diagnostic protocol.
    inline const char *GetDebugViewModeName(const DebugViewMode mode) noexcept
    {
        switch (mode)
        {
            case DebugViewMode::Off:           return "off";
            case DebugViewMode::WorldNormal:   return "world_normal";
            case DebugViewMode::BaseColor:     return "base_color";
            case DebugViewMode::Surface:       return "surface";
            case DebugViewMode::Emissive:      return "emissive";
            case DebugViewMode::UV0:           return "uv0";
            case DebugViewMode::WorldPosition: return "world_position";
            case DebugViewMode::ShadingNormal: return "shading_normal";
            case DebugViewMode::MeshletID:     return "meshlet";
            case DebugViewMode::CullIdentity:  return "cull_identity";
            case DebugViewMode::GeometryID:    return "geometry_id";
            case DebugViewMode::Wireframe:     return "wireframe";
            default:                          return "unknown";
        }
    }

    inline bool ParseDebugViewMode(const char *name, DebugViewMode &out_mode) noexcept
    {
        if (!name || !name[0])
            return false;

        for (uint32 i = 0; i < DebugViewModeCount; ++i)
        {
            const auto mode = static_cast<DebugViewMode>(i);
            if (hgl::strcmp(GetDebugViewModeName(mode), name) == 0)
            {
                out_mode = mode;
                return true;
            }
        }
        return false;
    }

    inline bool IsDebugViewActive(const DebugViewMode mode) noexcept
    {
        return mode != DebugViewMode::Off;
    }

    enum class DebugViewPolicy : uint8
    {
        Partial = 0,    ///< Skip unsupported batches and mark the frame incomplete.
        Strict          ///< Fail the frame if any batch is unsupported.
    };

    constexpr uint32 DebugViewPolicyCount = 2u;

    inline const char *GetDebugViewPolicyName(const DebugViewPolicy policy) noexcept
    {
        return policy == DebugViewPolicy::Strict ? "strict" : "partial";
    }

    inline bool ParseDebugViewPolicy(const char *name, DebugViewPolicy &out_policy) noexcept
    {
        if (!name || !name[0])
            return false;

        for (uint32 i = 0; i < DebugViewPolicyCount; ++i)
        {
            const auto policy = static_cast<DebugViewPolicy>(i);
            if (hgl::strcmp(GetDebugViewPolicyName(policy), name) == 0)
            {
                out_policy = policy;
                return true;
            }
        }
        return false;
    }
}
