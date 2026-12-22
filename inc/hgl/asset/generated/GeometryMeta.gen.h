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
#include <hgl/scene/vulkan/assets/GeometryAssetSpec.h>
#include <hgl/scene/geo/InlineGeometry.h>
#include <hgl/scene/vulkan/assets/GeometryAssetSpec.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName64_NTBType(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::NTBType>(v)); }

    inline bool AssetEnumParse64_NTBType(const char *s, int64_t &out)
    {
        hgl::scene::NTBType tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_VertexNormalFormat(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::VertexNormalFormat>(v)); }

    inline bool AssetEnumParse64_VertexNormalFormat(const char *s, int64_t &out)
    {
        hgl::scene::VertexNormalFormat tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_GeometryAssetKind(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::GeometryAssetKind>(v)); }

    inline bool AssetEnumParse64_GeometryAssetKind(const char *s, int64_t &out)
    {
        hgl::scene::GeometryAssetKind tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_BuiltinShapeKind(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::BuiltinShapeKind>(v)); }

    inline bool AssetEnumParse64_BuiltinShapeKind(const char *s, int64_t &out)
    {
        hgl::scene::BuiltinShapeKind tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_BuiltinSphereParams;
    extern const ClassMetaInfo Class_BuiltinDomeParams;
    extern const ClassMetaInfo Class_BuiltinCubeParams;
    extern const ClassMetaInfo Class_BuiltinPlaneGridParams;
    extern const ClassMetaInfo Class_BuiltinCylinderParams;
    extern const ClassMetaInfo Class_BuiltinHollowCylinderParams;
    extern const ClassMetaInfo Class_BuiltinTorusParams;
    extern const ClassMetaInfo Class_BuiltinConeParams;
    extern const ClassMetaInfo Class_BuiltinCapsuleParams;
    extern const ClassMetaInfo Class_BuiltinRectangleParams;
    extern const ClassMetaInfo Class_BuiltinAxisParams;
    extern const ClassMetaInfo Class_BuiltinBoundingBoxParams;
    extern const ClassMetaInfo Class_BuiltinHexSphereParams;
    extern const ClassMetaInfo Class_BuiltinTaperedCapsuleParams;
    extern const ClassMetaInfo Class_BuiltinFrustumParams;
    extern const ClassMetaInfo Class_GeometryVertexFormatSpec;
    extern const ClassMetaInfo Class_GeometryBuiltinParamsSpec;
    extern const ClassMetaInfo Class_GeometryAssetSpec;

    inline const PropertyMetaInfo Meta_BuiltinSphereParams[] =
    {
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinSphereParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinSphereParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinSphereParams =
    {
        "BuiltinSphereParams", "", "",
        Meta_BuiltinSphereParams, (uint32_t)(sizeof(Meta_BuiltinSphereParams) / sizeof(Meta_BuiltinSphereParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinSphereParams), (uint32_t)alignof(hgl::scene::BuiltinSphereParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinDomeParams[] =
    {
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinDomeParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinDomeParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinDomeParams =
    {
        "BuiltinDomeParams", "", "",
        Meta_BuiltinDomeParams, (uint32_t)(sizeof(Meta_BuiltinDomeParams) / sizeof(Meta_BuiltinDomeParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinDomeParams), (uint32_t)alignof(hgl::scene::BuiltinDomeParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinCubeParams[] =
    {
        { "segments_x", "segments_x", "segments_x", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCubeParams, segments_x), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCubeParams::segments_x)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "segments_y", "segments_y", "segments_y", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCubeParams, segments_y), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCubeParams::segments_y)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "segments_z", "segments_z", "segments_z", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCubeParams, segments_z), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCubeParams::segments_z)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "ntb", "ntb", "ntb", "Default", "", "NTBType", "hgl::scene::NTBType", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCubeParams, ntb), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCubeParams::ntb)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_NTBType, &AssetEnumName64_NTBType },
        { "tex_coord", "tex_coord", "tex_coord", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCubeParams, tex_coord), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCubeParams::tex_coord)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinCubeParams =
    {
        "BuiltinCubeParams", "", "",
        Meta_BuiltinCubeParams, (uint32_t)(sizeof(Meta_BuiltinCubeParams) / sizeof(Meta_BuiltinCubeParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinCubeParams), (uint32_t)alignof(hgl::scene::BuiltinCubeParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinPlaneGridParams[] =
    {
        { "grid_x", "grid_x", "grid_x", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, grid_x), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::grid_x)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "grid_y", "grid_y", "grid_y", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, grid_y), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::grid_y)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sub_x", "sub_x", "sub_x", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, sub_x), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::sub_x)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sub_y", "sub_y", "sub_y", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, sub_y), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::sub_y)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "lum", "lum", "lum", "Default", "", "uint8_t", nullptr, nullptr, PropertyKind::UInt8, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, lum), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::lum)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sub_lum", "sub_lum", "sub_lum", "Default", "", "uint8_t", nullptr, nullptr, PropertyKind::UInt8, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, sub_lum), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::sub_lum)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "is_3d", "is_3d", "is_3d", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinPlaneGridParams, is_3d), (uint32_t)sizeof(decltype(hgl::scene::BuiltinPlaneGridParams::is_3d)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinPlaneGridParams =
    {
        "BuiltinPlaneGridParams", "", "",
        Meta_BuiltinPlaneGridParams, (uint32_t)(sizeof(Meta_BuiltinPlaneGridParams) / sizeof(Meta_BuiltinPlaneGridParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinPlaneGridParams), (uint32_t)alignof(hgl::scene::BuiltinPlaneGridParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinCylinderParams[] =
    {
        { "half_extend", "half_extend", "half_extend", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCylinderParams, half_extend), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCylinderParams::half_extend)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "radius", "radius", "radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCylinderParams, radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCylinderParams::radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCylinderParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCylinderParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinCylinderParams =
    {
        "BuiltinCylinderParams", "", "",
        Meta_BuiltinCylinderParams, (uint32_t)(sizeof(Meta_BuiltinCylinderParams) / sizeof(Meta_BuiltinCylinderParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinCylinderParams), (uint32_t)alignof(hgl::scene::BuiltinCylinderParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinHollowCylinderParams[] =
    {
        { "half_extend", "half_extend", "half_extend", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHollowCylinderParams, half_extend), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHollowCylinderParams::half_extend)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "inner_radius", "inner_radius", "inner_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHollowCylinderParams, inner_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHollowCylinderParams::inner_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "outer_radius", "outer_radius", "outer_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHollowCylinderParams, outer_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHollowCylinderParams::outer_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHollowCylinderParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHollowCylinderParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "cap_radial_tiles", "cap_radial_tiles", "cap_radial_tiles", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHollowCylinderParams, cap_radial_tiles), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHollowCylinderParams::cap_radial_tiles)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "cap_angular_tiles", "cap_angular_tiles", "cap_angular_tiles", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHollowCylinderParams, cap_angular_tiles), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHollowCylinderParams::cap_angular_tiles)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinHollowCylinderParams =
    {
        "BuiltinHollowCylinderParams", "", "",
        Meta_BuiltinHollowCylinderParams, (uint32_t)(sizeof(Meta_BuiltinHollowCylinderParams) / sizeof(Meta_BuiltinHollowCylinderParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinHollowCylinderParams), (uint32_t)alignof(hgl::scene::BuiltinHollowCylinderParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinTorusParams[] =
    {
        { "inner_radius", "inner_radius", "inner_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTorusParams, inner_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTorusParams::inner_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "outer_radius", "outer_radius", "outer_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTorusParams, outer_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTorusParams::outer_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTorusParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTorusParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "stacks", "stacks", "stacks", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTorusParams, stacks), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTorusParams::stacks)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uv_scale_x", "uv_scale_x", "uv_scale_x", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTorusParams, uv_scale_x), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTorusParams::uv_scale_x)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uv_scale_y", "uv_scale_y", "uv_scale_y", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTorusParams, uv_scale_y), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTorusParams::uv_scale_y)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinTorusParams =
    {
        "BuiltinTorusParams", "", "",
        Meta_BuiltinTorusParams, (uint32_t)(sizeof(Meta_BuiltinTorusParams) / sizeof(Meta_BuiltinTorusParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinTorusParams), (uint32_t)alignof(hgl::scene::BuiltinTorusParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinConeParams[] =
    {
        { "half_extend", "half_extend", "half_extend", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinConeParams, half_extend), (uint32_t)sizeof(decltype(hgl::scene::BuiltinConeParams::half_extend)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "radius", "radius", "radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinConeParams, radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinConeParams::radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinConeParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinConeParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "stacks", "stacks", "stacks", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinConeParams, stacks), (uint32_t)sizeof(decltype(hgl::scene::BuiltinConeParams::stacks)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinConeParams =
    {
        "BuiltinConeParams", "", "",
        Meta_BuiltinConeParams, (uint32_t)(sizeof(Meta_BuiltinConeParams) / sizeof(Meta_BuiltinConeParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinConeParams), (uint32_t)alignof(hgl::scene::BuiltinConeParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinCapsuleParams[] =
    {
        { "half_height", "half_height", "half_height", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCapsuleParams, half_height), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCapsuleParams::half_height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "radius", "radius", "radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCapsuleParams, radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCapsuleParams::radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCapsuleParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCapsuleParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "stacks", "stacks", "stacks", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinCapsuleParams, stacks), (uint32_t)sizeof(decltype(hgl::scene::BuiltinCapsuleParams::stacks)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinCapsuleParams =
    {
        "BuiltinCapsuleParams", "", "",
        Meta_BuiltinCapsuleParams, (uint32_t)(sizeof(Meta_BuiltinCapsuleParams) / sizeof(Meta_BuiltinCapsuleParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinCapsuleParams), (uint32_t)alignof(hgl::scene::BuiltinCapsuleParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinRectangleParams[] =
    {
        { "left", "left", "left", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, left), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::left)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "top", "top", "top", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, top), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::top)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, width), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, height), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "segments_x", "segments_x", "segments_x", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, segments_x), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::segments_x)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "segments_y", "segments_y", "segments_y", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, segments_y), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::segments_y)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "ntb", "ntb", "ntb", "Default", "", "NTBType", "hgl::scene::NTBType", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, ntb), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::ntb)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_NTBType, &AssetEnumName64_NTBType },
        { "tex_coord", "tex_coord", "tex_coord", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinRectangleParams, tex_coord), (uint32_t)sizeof(decltype(hgl::scene::BuiltinRectangleParams::tex_coord)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinRectangleParams =
    {
        "BuiltinRectangleParams", "", "",
        Meta_BuiltinRectangleParams, (uint32_t)(sizeof(Meta_BuiltinRectangleParams) / sizeof(Meta_BuiltinRectangleParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinRectangleParams), (uint32_t)alignof(hgl::scene::BuiltinRectangleParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinAxisParams[] =
    {
        { "size", "size", "size", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinAxisParams, size), (uint32_t)sizeof(decltype(hgl::scene::BuiltinAxisParams::size)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinAxisParams =
    {
        "BuiltinAxisParams", "", "",
        Meta_BuiltinAxisParams, (uint32_t)(sizeof(Meta_BuiltinAxisParams) / sizeof(Meta_BuiltinAxisParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinAxisParams), (uint32_t)alignof(hgl::scene::BuiltinAxisParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinBoundingBoxParams[] =
    {
        { "ntb", "ntb", "ntb", "Default", "", "NTBType", "hgl::scene::NTBType", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinBoundingBoxParams, ntb), (uint32_t)sizeof(decltype(hgl::scene::BuiltinBoundingBoxParams::ntb)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_NTBType, &AssetEnumName64_NTBType },
    };

    inline const ClassMetaInfo Class_BuiltinBoundingBoxParams =
    {
        "BuiltinBoundingBoxParams", "", "",
        Meta_BuiltinBoundingBoxParams, (uint32_t)(sizeof(Meta_BuiltinBoundingBoxParams) / sizeof(Meta_BuiltinBoundingBoxParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinBoundingBoxParams), (uint32_t)alignof(hgl::scene::BuiltinBoundingBoxParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinHexSphereParams[] =
    {
        { "subdivisions", "subdivisions", "subdivisions", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHexSphereParams, subdivisions), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHexSphereParams::subdivisions)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "radius", "radius", "radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHexSphereParams, radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHexSphereParams::radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uv_scale_x", "uv_scale_x", "uv_scale_x", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHexSphereParams, uv_scale_x), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHexSphereParams::uv_scale_x)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uv_scale_y", "uv_scale_y", "uv_scale_y", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinHexSphereParams, uv_scale_y), (uint32_t)sizeof(decltype(hgl::scene::BuiltinHexSphereParams::uv_scale_y)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinHexSphereParams =
    {
        "BuiltinHexSphereParams", "", "",
        Meta_BuiltinHexSphereParams, (uint32_t)(sizeof(Meta_BuiltinHexSphereParams) / sizeof(Meta_BuiltinHexSphereParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinHexSphereParams), (uint32_t)alignof(hgl::scene::BuiltinHexSphereParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinTaperedCapsuleParams[] =
    {
        { "half_height", "half_height", "half_height", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTaperedCapsuleParams, half_height), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTaperedCapsuleParams::half_height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "bottom_radius", "bottom_radius", "bottom_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTaperedCapsuleParams, bottom_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTaperedCapsuleParams::bottom_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "top_radius", "top_radius", "top_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTaperedCapsuleParams, top_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTaperedCapsuleParams::top_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTaperedCapsuleParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTaperedCapsuleParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "stacks", "stacks", "stacks", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinTaperedCapsuleParams, stacks), (uint32_t)sizeof(decltype(hgl::scene::BuiltinTaperedCapsuleParams::stacks)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinTaperedCapsuleParams =
    {
        "BuiltinTaperedCapsuleParams", "", "",
        Meta_BuiltinTaperedCapsuleParams, (uint32_t)(sizeof(Meta_BuiltinTaperedCapsuleParams) / sizeof(Meta_BuiltinTaperedCapsuleParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinTaperedCapsuleParams), (uint32_t)alignof(hgl::scene::BuiltinTaperedCapsuleParams)
    };

    inline const PropertyMetaInfo Meta_BuiltinFrustumParams[] =
    {
        { "bottom_radius", "bottom_radius", "bottom_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinFrustumParams, bottom_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinFrustumParams::bottom_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "top_radius", "top_radius", "top_radius", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinFrustumParams, top_radius), (uint32_t)sizeof(decltype(hgl::scene::BuiltinFrustumParams::top_radius)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinFrustumParams, height), (uint32_t)sizeof(decltype(hgl::scene::BuiltinFrustumParams::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "slices", "slices", "slices", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinFrustumParams, slices), (uint32_t)sizeof(decltype(hgl::scene::BuiltinFrustumParams::slices)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "generate_caps", "generate_caps", "generate_caps", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::BuiltinFrustumParams, generate_caps), (uint32_t)sizeof(decltype(hgl::scene::BuiltinFrustumParams::generate_caps)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_BuiltinFrustumParams =
    {
        "BuiltinFrustumParams", "", "",
        Meta_BuiltinFrustumParams, (uint32_t)(sizeof(Meta_BuiltinFrustumParams) / sizeof(Meta_BuiltinFrustumParams[0])),
        (uint32_t)sizeof(hgl::scene::BuiltinFrustumParams), (uint32_t)alignof(hgl::scene::BuiltinFrustumParams)
    };

    inline const PropertyMetaInfo Meta_GeometryVertexFormatSpec[] =
    {
        { "normal", "normal", "normal", "Format", "法线顶点格式；接受短名 v2un8 / VF_ 宏名 / Vulkan 原名", "VertexNormalFormat", "hgl::scene::VertexNormalFormat", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryVertexFormatSpec, normal), (uint32_t)sizeof(decltype(hgl::scene::GeometryVertexFormatSpec::normal)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_VertexNormalFormat, &AssetEnumName64_VertexNormalFormat },
    };

    inline const ClassMetaInfo Class_GeometryVertexFormatSpec =
    {
        "GeometryVertexFormatSpec", "", "`[vertex_format]` 表：顶点法线格式覆盖（可选，整表缺省即用类内缺省值）。",
        Meta_GeometryVertexFormatSpec, (uint32_t)(sizeof(Meta_GeometryVertexFormatSpec) / sizeof(Meta_GeometryVertexFormatSpec[0])),
        (uint32_t)sizeof(hgl::scene::GeometryVertexFormatSpec), (uint32_t)alignof(hgl::scene::GeometryVertexFormatSpec)
    };

    inline const PropertyMetaInfo Meta_GeometryBuiltinParamsSpec[] =
    {
        { "sphere", "sphere", "sphere", "Default", "", "BuiltinSphereParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, sphere), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::sphere)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinSphereParams, PropertyKind::None, nullptr, nullptr },
        { "dome", "dome", "dome", "Default", "", "BuiltinDomeParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, dome), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::dome)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinDomeParams, PropertyKind::None, nullptr, nullptr },
        { "cube", "cube", "cube", "Default", "", "BuiltinCubeParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, cube), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::cube)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinCubeParams, PropertyKind::None, nullptr, nullptr },
        { "plane_grid", "plane_grid", "plane_grid", "Default", "", "BuiltinPlaneGridParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, plane_grid), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::plane_grid)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinPlaneGridParams, PropertyKind::None, nullptr, nullptr },
        { "cylinder", "cylinder", "cylinder", "Default", "", "BuiltinCylinderParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, cylinder), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::cylinder)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinCylinderParams, PropertyKind::None, nullptr, nullptr },
        { "hollow_cylinder", "hollow_cylinder", "hollow_cylinder", "Default", "", "BuiltinHollowCylinderParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, hollow_cylinder), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::hollow_cylinder)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinHollowCylinderParams, PropertyKind::None, nullptr, nullptr },
        { "torus", "torus", "torus", "Default", "", "BuiltinTorusParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, torus), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::torus)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinTorusParams, PropertyKind::None, nullptr, nullptr },
        { "cone", "cone", "cone", "Default", "", "BuiltinConeParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, cone), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::cone)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinConeParams, PropertyKind::None, nullptr, nullptr },
        { "capsule", "capsule", "capsule", "Default", "", "BuiltinCapsuleParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, capsule), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::capsule)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinCapsuleParams, PropertyKind::None, nullptr, nullptr },
        { "rectangle", "rectangle", "rectangle", "Default", "", "BuiltinRectangleParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, rectangle), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::rectangle)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinRectangleParams, PropertyKind::None, nullptr, nullptr },
        { "axis", "axis", "axis", "Default", "", "BuiltinAxisParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, axis), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::axis)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinAxisParams, PropertyKind::None, nullptr, nullptr },
        { "bounding_box", "bounding_box", "bounding_box", "Default", "", "BuiltinBoundingBoxParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, bounding_box), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::bounding_box)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinBoundingBoxParams, PropertyKind::None, nullptr, nullptr },
        { "hex_sphere", "hex_sphere", "hex_sphere", "Default", "", "BuiltinHexSphereParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, hex_sphere), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::hex_sphere)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinHexSphereParams, PropertyKind::None, nullptr, nullptr },
        { "tapered_capsule", "tapered_capsule", "tapered_capsule", "Default", "", "BuiltinTaperedCapsuleParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, tapered_capsule), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::tapered_capsule)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinTaperedCapsuleParams, PropertyKind::None, nullptr, nullptr },
        { "frustum", "frustum", "frustum", "Default", "", "BuiltinFrustumParams", nullptr, nullptr, PropertyKind::Struct, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryBuiltinParamsSpec, frustum), (uint32_t)sizeof(decltype(hgl::scene::GeometryBuiltinParamsSpec::frustum)), 0u, 0.0, 0.0, 0.0, &Class_BuiltinFrustumParams, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_GeometryBuiltinParamsSpec =
    {
        "GeometryBuiltinParamsSpec", "", "`[builtin.<shape>]` 各形状参数子表。 `[builtin.sphere]` 这类**表名由 `shape` 字段的值决定**的写法，静态反射无法 表达；这里把 14 张子表展开成 14 个固定键（键名 = TOML 表名），由 `ReadFromValue` 一次读全 —— 出现几张贴就读几张，没写的表全是类内缺省值， 消费侧按 `shape` 直接取对应成员即可（不需要「先挑表再读」）。",
        Meta_GeometryBuiltinParamsSpec, (uint32_t)(sizeof(Meta_GeometryBuiltinParamsSpec) / sizeof(Meta_GeometryBuiltinParamsSpec[0])),
        (uint32_t)sizeof(hgl::scene::GeometryBuiltinParamsSpec), (uint32_t)alignof(hgl::scene::GeometryBuiltinParamsSpec)
    };

    inline const PropertyMetaInfo Meta_GeometryAssetSpec[] =
    {
        { "schema", "schema", "schema", "Identity", "格式版本，当前只接受 1", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_HasRange | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, schema), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::schema)), 0u, 1.0, 1.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Identity", "资产名（缺省取文件名主干）", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, name), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "kind", "type", "kind", "Source", "builtin 参数化 / file 读盘", "GeometryAssetKind", "hgl::scene::GeometryAssetKind", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, kind), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::kind)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_GeometryAssetKind, &AssetEnumName64_GeometryAssetKind },
        { "shape", "shape", "shape", "Source", "仅 builtin：内置形状", "BuiltinShapeKind", "hgl::scene::BuiltinShapeKind", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, shape), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::shape)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_BuiltinShapeKind, &AssetEnumName64_BuiltinShapeKind },
        { "params", "builtin", "params", "Source", "仅 builtin：形状参数子表", "GeometryBuiltinParamsSpec", nullptr, nullptr, PropertyKind::Struct, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, params), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::params)), 0u, 0.0, 0.0, 0.0, &Class_GeometryBuiltinParamsSpec, PropertyKind::None, nullptr, nullptr },
        { "file_path", "file", "file_path", "Source", "仅 file：几何资产路径", "OSString", nullptr, "geo", PropertyKind::String, PF_EditAnywhere | PF_HasAssetRef | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, file_path), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::file_path)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "vertex_format", "vertex_format", "vertex_format", "Format", "顶点格式覆盖（可选）", "GeometryVertexFormatSpec", nullptr, nullptr, PropertyKind::Struct, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::GeometryAssetSpec, vertex_format), (uint32_t)sizeof(decltype(hgl::scene::GeometryAssetSpec::vertex_format)), 0u, 0.0, 0.0, 0.0, &Class_GeometryVertexFormatSpec, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_GeometryAssetSpec =
    {
        "GeometryAssetSpec", "", "@brief 几何资产规约（`.geo.toml` / `.geo` 的唯一真源） TOML 形状： ```toml schema = 1 name   = \"unit_sphere\" type   = \"builtin\"    # 或 \"file\" shape  = \"sphere\"     # 仅 builtin file   = \"x.geometry\" # 仅 file [builtin.sphere] slices = 64 [vertex_format] normal = \"VF_V2UN8\" ``` 字段顺序即 TOML 键序；`kind` / `params` / `file_path` 的键名由 `Key` 覆盖。",
        Meta_GeometryAssetSpec, (uint32_t)(sizeof(Meta_GeometryAssetSpec) / sizeof(Meta_GeometryAssetSpec[0])),
        (uint32_t)sizeof(hgl::scene::GeometryAssetSpec), (uint32_t)alignof(hgl::scene::GeometryAssetSpec)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinSphereParams *) { return &Class_BuiltinSphereParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinDomeParams *) { return &Class_BuiltinDomeParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinCubeParams *) { return &Class_BuiltinCubeParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinPlaneGridParams *) { return &Class_BuiltinPlaneGridParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinCylinderParams *) { return &Class_BuiltinCylinderParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinHollowCylinderParams *) { return &Class_BuiltinHollowCylinderParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinTorusParams *) { return &Class_BuiltinTorusParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinConeParams *) { return &Class_BuiltinConeParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinCapsuleParams *) { return &Class_BuiltinCapsuleParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinRectangleParams *) { return &Class_BuiltinRectangleParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinAxisParams *) { return &Class_BuiltinAxisParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinBoundingBoxParams *) { return &Class_BuiltinBoundingBoxParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinHexSphereParams *) { return &Class_BuiltinHexSphereParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinTaperedCapsuleParams *) { return &Class_BuiltinTaperedCapsuleParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::BuiltinFrustumParams *) { return &Class_BuiltinFrustumParams; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::GeometryVertexFormatSpec *) { return &Class_GeometryVertexFormatSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::GeometryBuiltinParamsSpec *) { return &Class_GeometryBuiltinParamsSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::GeometryAssetSpec *) { return &Class_GeometryAssetSpec; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_BuiltinSphereParams[] = "2c04735f860d457f100bda548664268d";
    inline constexpr char kSchemaFingerprint_BuiltinDomeParams[] = "5b32d1afa13c02dab755301d7da5e001";
    inline constexpr char kSchemaFingerprint_BuiltinCubeParams[] = "0d0891f1abb52ac8022494a1058c70fe";
    inline constexpr char kSchemaFingerprint_BuiltinPlaneGridParams[] = "00cb1fe98806d5929743358d477e985f";
    inline constexpr char kSchemaFingerprint_BuiltinCylinderParams[] = "2df446fc80dd8cdae6ef48311cb6c014";
    inline constexpr char kSchemaFingerprint_BuiltinHollowCylinderParams[] = "380a564c3d8d191358dedcc9ed05061f";
    inline constexpr char kSchemaFingerprint_BuiltinTorusParams[] = "478de9cfaebb114ddbf256ab1b3b829b";
    inline constexpr char kSchemaFingerprint_BuiltinConeParams[] = "f65a438f0246299de74228b451c8c511";
    inline constexpr char kSchemaFingerprint_BuiltinCapsuleParams[] = "54263f67f2e15dddeb8047a928301631";
    inline constexpr char kSchemaFingerprint_BuiltinRectangleParams[] = "d2159b7b736cb951ed40c49d44cba78b";
    inline constexpr char kSchemaFingerprint_BuiltinAxisParams[] = "bd66f9730b35474cf280ce8b3debeb5d";
    inline constexpr char kSchemaFingerprint_BuiltinBoundingBoxParams[] = "fde4be7f10c2f21d4490e0cd90116d89";
    inline constexpr char kSchemaFingerprint_BuiltinHexSphereParams[] = "1d6cf528b30233de9679ac2bc8271384";
    inline constexpr char kSchemaFingerprint_BuiltinTaperedCapsuleParams[] = "5b9855f5f5ce3ad485dacf5f38a91b56";
    inline constexpr char kSchemaFingerprint_BuiltinFrustumParams[] = "fff36b30130f86418f778e9a3dc4bdbc";
    inline constexpr char kSchemaFingerprint_GeometryVertexFormatSpec[] = "56aafb862cf95898516007d146bca8a1";
    inline constexpr char kSchemaFingerprint_GeometryBuiltinParamsSpec[] = "2a3c033337ef906a0125cad67a882475";
    inline constexpr char kSchemaFingerprint_GeometryAssetSpec[] = "c03568e56068781e14c1eefb5c16fa93";
} // namespace hgl::asset::generated
