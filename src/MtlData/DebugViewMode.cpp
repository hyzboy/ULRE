#include<hgl/mtl/DebugViewMode.h>
#include<hgl/type/Str.Comp.h>

namespace hgl::mtl
{
    const char *GetDebugViewModeName(const DebugViewMode mode) noexcept
    {
        switch(mode)
        {
            case DebugViewMode::Off:         return "off";
            case DebugViewMode::WorldNormal: return "world_normal";
            case DebugViewMode::BaseColor:   return "base_color";
            case DebugViewMode::Surface:     return "surface";
            case DebugViewMode::Emissive:    return "emissive";
            case DebugViewMode::UV0:         return "uv0";
            case DebugViewMode::WorldPosition:return "world_position";
            case DebugViewMode::ShadingNormal:return "shading_normal";
            case DebugViewMode::MeshletID:    return "meshlet";
            case DebugViewMode::CullIdentity:return "cull_identity";
            case DebugViewMode::GeometryID:  return "geometry_id";
            case DebugViewMode::Wireframe:   return "wireframe";
            default:                         return "unknown";
        }
    }

    bool ParseDebugViewMode(const char *name,DebugViewMode &out_mode) noexcept
    {
        if(!name||!name[0])
            return false;

        for(uint32 i=0;i<DebugViewModeCount;i++)
        {
            const DebugViewMode mode=static_cast<DebugViewMode>(i);

            if(hgl::strcmp(GetDebugViewModeName(mode),name)==0)
            {
                out_mode=mode;
                return true;
            }
        }

        return false;
    }

    const char *GetDebugViewPolicyName(const DebugViewPolicy policy) noexcept
    {
        switch(policy)
        {
            case DebugViewPolicy::Partial: return "partial";
            case DebugViewPolicy::Strict:  return "strict";
            default:                       return "partial";
        }
    }

    bool ParseDebugViewPolicy(const char *name,DebugViewPolicy &out_policy) noexcept
    {
        if(!name || !name[0]) return false;

        if(hgl::strcmp(name,"partial")==0)
        {
            out_policy=DebugViewPolicy::Partial;
            return true;
        }
        if(hgl::strcmp(name,"strict")==0)
        {
            out_policy=DebugViewPolicy::Strict;
            return true;
        }
        return false;
    }

    const char *GetDebugViewCompileDefine(const DebugViewMode mode) noexcept
    {
        switch(mode)
        {
            case DebugViewMode::WorldNormal: return "HGL_DEBUG_VIEW_WORLD_NORMAL";
            case DebugViewMode::BaseColor:   return "HGL_DEBUG_VIEW_BASE_COLOR";
            case DebugViewMode::Surface:     return "HGL_DEBUG_VIEW_SURFACE";
            case DebugViewMode::Emissive:    return "HGL_DEBUG_VIEW_EMISSIVE";
            case DebugViewMode::UV0:         return "HGL_DEBUG_VIEW_UV0";
            case DebugViewMode::WorldPosition:return "HGL_DEBUG_VIEW_WORLD_POSITION";
            case DebugViewMode::ShadingNormal:return "HGL_DEBUG_VIEW_SHADING_NORMAL";
            case DebugViewMode::MeshletID:    return "HGL_DEBUG_VIEW_MESHLET";
            case DebugViewMode::CullIdentity:return "HGL_DEBUG_VIEW_CULL_IDENTITY";
            case DebugViewMode::GeometryID:  return "HGL_DEBUG_VIEW_GEOMETRY_ID";
            case DebugViewMode::Wireframe:   return "HGL_DEBUG_VIEW_WIREFRAME";
            default:                         return nullptr;
        }
    }
}
