// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/AssetGen/asset_gen.py 生成，请勿手工修改。
//   属性元数据表：供检查器 GUI、文档导出、严格键校验与通用格式后端消费。
//   它是「结构长什么样」的**唯一运行期真源**，与格式无关。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <cstddef>

#include <hgl/asset/AssetObject.h>
#include <hgl/scene/assets/LevelSpec.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName_LevelMaterialType(const hgl::scene::LevelMaterialType v)
    {
        switch (v)
        {
        case hgl::scene::LevelMaterialType::PBRSurface: return "PBRSurface";
        case hgl::scene::LevelMaterialType::EmissiveSurface: return "EmissiveSurface";
        case hgl::scene::LevelMaterialType::TransmissionSurface: return "TransmissionSurface";
        case hgl::scene::LevelMaterialType::PBRAdvancedSurface: return "PBRAdvancedSurface";
        }
        return nullptr;
    }

    inline bool AssetEnumParse_LevelMaterialType(const char *s, hgl::scene::LevelMaterialType &out)
    {
        if (!s) return false;
        if (hgl::stricmp(s, "PBRSurface") == 0) { out = hgl::scene::LevelMaterialType::PBRSurface; return true; }
        if (hgl::stricmp(s, "EmissiveSurface") == 0) { out = hgl::scene::LevelMaterialType::EmissiveSurface; return true; }
        if (hgl::stricmp(s, "TransmissionSurface") == 0) { out = hgl::scene::LevelMaterialType::TransmissionSurface; return true; }
        if (hgl::stricmp(s, "PBRAdvancedSurface") == 0) { out = hgl::scene::LevelMaterialType::PBRAdvancedSurface; return true; }
        return false;
    }

    inline const char *AssetEnumName_LevelCameraMode(const hgl::scene::LevelCameraMode v)
    {
        switch (v)
        {
        case hgl::scene::LevelCameraMode::ViewModel: return "view_model";
        case hgl::scene::LevelCameraMode::Free: return "free";
        case hgl::scene::LevelCameraMode::LookAt: return "look_at";
        case hgl::scene::LevelCameraMode::FirstPerson: return "first_person";
        }
        return nullptr;
    }

    inline bool AssetEnumParse_LevelCameraMode(const char *s, hgl::scene::LevelCameraMode &out)
    {
        if (!s) return false;
        if (hgl::stricmp(s, "view_model") == 0) { out = hgl::scene::LevelCameraMode::ViewModel; return true; }
        if (hgl::stricmp(s, "ViewModel") == 0) { out = hgl::scene::LevelCameraMode::ViewModel; return true; }
        if (hgl::stricmp(s, "free") == 0) { out = hgl::scene::LevelCameraMode::Free; return true; }
        if (hgl::stricmp(s, "Free") == 0) { out = hgl::scene::LevelCameraMode::Free; return true; }
        if (hgl::stricmp(s, "look_at") == 0) { out = hgl::scene::LevelCameraMode::LookAt; return true; }
        if (hgl::stricmp(s, "LookAt") == 0) { out = hgl::scene::LevelCameraMode::LookAt; return true; }
        if (hgl::stricmp(s, "first_person") == 0) { out = hgl::scene::LevelCameraMode::FirstPerson; return true; }
        if (hgl::stricmp(s, "FirstPerson") == 0) { out = hgl::scene::LevelCameraMode::FirstPerson; return true; }
        return false;
    }

    inline const char *AssetEnumName64_LevelMaterialType(const int64_t v)
    { return AssetEnumName_LevelMaterialType(static_cast<hgl::scene::LevelMaterialType>(v)); }

    inline bool AssetEnumParse64_LevelMaterialType(const char *s, int64_t &out)
    {
        hgl::scene::LevelMaterialType tmp{};
        if (!AssetEnumParse_LevelMaterialType(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_LevelCameraMode(const int64_t v)
    { return AssetEnumName_LevelCameraMode(static_cast<hgl::scene::LevelCameraMode>(v)); }

    inline bool AssetEnumParse64_LevelCameraMode(const char *s, int64_t &out)
    {
        hgl::scene::LevelCameraMode tmp{};
        if (!AssetEnumParse_LevelCameraMode(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_LevelTransformSpec;
    extern const ClassMetaInfo Class_LevelTextureSpec;
    extern const ClassMetaInfo Class_LevelMaterialSpec;
    extern const ClassMetaInfo Class_LevelNodeSpec;
    extern const ClassMetaInfo Class_LevelCameraSpec;
    extern const ClassMetaInfo Class_LevelClearColorSpec;
    extern const ClassMetaInfo Class_LevelSpec;

    inline const PropertyMetaInfo Meta_LevelTransformSpec[] =
    {
        { "position", "position", "position", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTransformSpec, position), (uint32_t)sizeof(decltype(hgl::scene::LevelTransformSpec::position)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "rotation_axis", "rotation_axis", "rotation_axis", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTransformSpec, rotation_axis), (uint32_t)sizeof(decltype(hgl::scene::LevelTransformSpec::rotation_axis)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "rotation_angle_deg", "rotation_angle_deg", "rotation_angle_deg", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTransformSpec, rotation_angle_deg), (uint32_t)sizeof(decltype(hgl::scene::LevelTransformSpec::rotation_angle_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "scale", "scale", "scale", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTransformSpec, scale), (uint32_t)sizeof(decltype(hgl::scene::LevelTransformSpec::scale)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelTransformSpec =
    {
        "LevelTransformSpec", "", "",
        Meta_LevelTransformSpec, (uint32_t)(sizeof(Meta_LevelTransformSpec) / sizeof(Meta_LevelTransformSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelTransformSpec), (uint32_t)alignof(hgl::scene::LevelTransformSpec)
    };

    inline const PropertyMetaInfo Meta_LevelTextureSpec[] =
    {
        { "name", "name", "name", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTextureSpec, name), (uint32_t)sizeof(decltype(hgl::scene::LevelTextureSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uri", "uri", "uri", "Default", "", "OSString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTextureSpec, uri), (uint32_t)sizeof(decltype(hgl::scene::LevelTextureSpec::uri)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "required", "required", "required", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelTextureSpec, required), (uint32_t)sizeof(decltype(hgl::scene::LevelTextureSpec::required)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelTextureSpec =
    {
        "LevelTextureSpec", "", "",
        Meta_LevelTextureSpec, (uint32_t)(sizeof(Meta_LevelTextureSpec) / sizeof(Meta_LevelTextureSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelTextureSpec), (uint32_t)alignof(hgl::scene::LevelTextureSpec)
    };

    inline const PropertyMetaInfo Meta_LevelMaterialSpec[] =
    {
        { "name", "name", "name", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, name), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "type", "type", "type", "Default", "", "LevelMaterialType", "hgl::scene::LevelMaterialType", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, type), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::type)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_LevelMaterialType, &AssetEnumName64_LevelMaterialType },
        { "base_color", "base_color", "base_color", "Default", "", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, base_color), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::base_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "metallic", "metallic", "metallic", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, metallic), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::metallic)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "roughness", "roughness", "roughness", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, roughness), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "normal_scale", "normal_scale", "normal_scale", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, normal_scale), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::normal_scale)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "fresnel", "fresnel", "fresnel", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, fresnel), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::fresnel)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "color", "color", "color", "Default", "", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, color), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "trans_color", "trans_color", "trans_color", "Default", "", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, trans_color), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::trans_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "clearcoat", "clearcoat", "clearcoat", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, clearcoat), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::clearcoat)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "clearcoat_roughness", "clearcoat_roughness", "clearcoat_roughness", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, clearcoat_roughness), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::clearcoat_roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sheen_color", "sheen_color", "sheen_color", "Default", "", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, sheen_color), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::sheen_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sheen_roughness", "sheen_roughness", "sheen_roughness", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, sheen_roughness), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::sheen_roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "anisotropy", "anisotropy", "anisotropy", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, anisotropy), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::anisotropy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "subsurface_power", "subsurface_power", "subsurface_power", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, subsurface_power), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::subsurface_power)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "thickness", "thickness", "thickness", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, thickness), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::thickness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "textures", "textures", "textures", "Default", "", "ManagedArray<LevelTextureSpec>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelMaterialSpec, textures), (uint32_t)sizeof(decltype(hgl::scene::LevelMaterialSpec::textures)), 0u, 0.0, 0.0, 0.0, &Class_LevelTextureSpec, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelMaterialSpec =
    {
        "LevelMaterialSpec", "", "",
        Meta_LevelMaterialSpec, (uint32_t)(sizeof(Meta_LevelMaterialSpec) / sizeof(Meta_LevelMaterialSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelMaterialSpec), (uint32_t)alignof(hgl::scene::LevelMaterialSpec)
    };

    inline const PropertyMetaInfo Meta_LevelNodeSpec[] =
    {
        { "name", "name", "name", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, name), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "parent", "parent", "parent", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, parent), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::parent)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "geometry", "geometry", "geometry", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, geometry), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::geometry)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "model", "model", "model", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, model), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::model)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "recipe", "recipe", "recipe", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, recipe), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::recipe)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "material", "material", "material", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, material), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::material)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mobility", "mobility", "mobility", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, mobility), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::mobility)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "visible", "visible", "visible", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, visible), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::visible)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "transform", "transform", "transform", "Default", "", "LevelTransformSpec", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelNodeSpec, transform), (uint32_t)sizeof(decltype(hgl::scene::LevelNodeSpec::transform)), 0u, 0.0, 0.0, 0.0, &Class_LevelTransformSpec, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelNodeSpec =
    {
        "LevelNodeSpec", "", "",
        Meta_LevelNodeSpec, (uint32_t)(sizeof(Meta_LevelNodeSpec) / sizeof(Meta_LevelNodeSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelNodeSpec), (uint32_t)alignof(hgl::scene::LevelNodeSpec)
    };

    inline const PropertyMetaInfo Meta_LevelCameraSpec[] =
    {
        { "enabled", "enabled", "enabled", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, enabled), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::enabled)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mode", "mode", "mode", "Default", "", "LevelCameraMode", "hgl::scene::LevelCameraMode", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, mode), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::mode)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_LevelCameraMode, &AssetEnumName64_LevelCameraMode },
        { "position", "position", "position", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, position), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::position)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "target", "target", "target", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, target), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::target)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "distance", "distance", "distance", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, distance), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::distance)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "yaw", "yaw", "yaw", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, yaw), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::yaw)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "pitch", "pitch", "pitch", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, pitch), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::pitch)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "fov_deg", "fov_deg", "fov_deg", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, fov_deg), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::fov_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "near_plane", "near_plane", "near_plane", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, near_plane), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::near_plane)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "far_plane", "far_plane", "far_plane", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, far_plane), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::far_plane)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "main", "main", "main", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelCameraSpec, main), (uint32_t)sizeof(decltype(hgl::scene::LevelCameraSpec::main)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelCameraSpec =
    {
        "LevelCameraSpec", "", "",
        Meta_LevelCameraSpec, (uint32_t)(sizeof(Meta_LevelCameraSpec) / sizeof(Meta_LevelCameraSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelCameraSpec), (uint32_t)alignof(hgl::scene::LevelCameraSpec)
    };

    inline const PropertyMetaInfo Meta_LevelClearColorSpec[] =
    {
        { "enabled", "enabled", "enabled", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelClearColorSpec, enabled), (uint32_t)sizeof(decltype(hgl::scene::LevelClearColorSpec::enabled)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "value", "value", "value", "Default", "", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelClearColorSpec, value), (uint32_t)sizeof(decltype(hgl::scene::LevelClearColorSpec::value)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelClearColorSpec =
    {
        "LevelClearColorSpec", "", "",
        Meta_LevelClearColorSpec, (uint32_t)(sizeof(Meta_LevelClearColorSpec) / sizeof(Meta_LevelClearColorSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelClearColorSpec), (uint32_t)alignof(hgl::scene::LevelClearColorSpec)
    };

    inline const PropertyMetaInfo Meta_LevelSpec[] =
    {
        { "schema", "schema", "schema", "Default", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, schema), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, name), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "description", "description", "description", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, description), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::description)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "camera", "camera", "camera", "Default", "", "LevelCameraSpec", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, camera), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::camera)), 0u, 0.0, 0.0, 0.0, &Class_LevelCameraSpec, PropertyKind::None, nullptr, nullptr },
        { "clear_color", "clear_color", "clear_color", "Default", "", "LevelClearColorSpec", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, clear_color), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::clear_color)), 0u, 0.0, 0.0, 0.0, &Class_LevelClearColorSpec, PropertyKind::None, nullptr, nullptr },
        { "materials", "materials", "materials", "Default", "", "ManagedArray<LevelMaterialSpec>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, materials), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::materials)), 0u, 0.0, 0.0, 0.0, &Class_LevelMaterialSpec, PropertyKind::Struct, nullptr, nullptr },
        { "nodes", "nodes", "nodes", "Default", "", "ManagedArray<LevelNodeSpec>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::LevelSpec, nodes), (uint32_t)sizeof(decltype(hgl::scene::LevelSpec::nodes)), 0u, 0.0, 0.0, 0.0, &Class_LevelNodeSpec, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_LevelSpec =
    {
        "LevelSpec", "", "",
        Meta_LevelSpec, (uint32_t)(sizeof(Meta_LevelSpec) / sizeof(Meta_LevelSpec[0])),
        (uint32_t)sizeof(hgl::scene::LevelSpec), (uint32_t)alignof(hgl::scene::LevelSpec)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelTransformSpec *) { return &Class_LevelTransformSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelTextureSpec *) { return &Class_LevelTextureSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelMaterialSpec *) { return &Class_LevelMaterialSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelNodeSpec *) { return &Class_LevelNodeSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelCameraSpec *) { return &Class_LevelCameraSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelClearColorSpec *) { return &Class_LevelClearColorSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::LevelSpec *) { return &Class_LevelSpec; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_LevelTransformSpec[] = "7f1a8a19daa01aedac05e1cd8db15b20";
    inline constexpr char kSchemaFingerprint_LevelTextureSpec[] = "008f58966a16605fe472209c93d33735";
    inline constexpr char kSchemaFingerprint_LevelMaterialSpec[] = "8674ba1499924fde0fd25396ea039abc";
    inline constexpr char kSchemaFingerprint_LevelNodeSpec[] = "f133abeee8917c1b89cff84e289e088d";
    inline constexpr char kSchemaFingerprint_LevelCameraSpec[] = "280842100d2404f49cef83c07357db21";
    inline constexpr char kSchemaFingerprint_LevelClearColorSpec[] = "f2a34e99681c4144b9c5351d9917973c";
    inline constexpr char kSchemaFingerprint_LevelSpec[] = "b7d43997d0532e82642c703b2da37bef";
} // namespace hgl::asset::generated
