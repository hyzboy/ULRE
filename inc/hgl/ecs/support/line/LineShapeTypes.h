#pragma once

#include <hgl/color/Color.h>
#include <hgl/math/Matrix.h>
#include <hgl/math/Vector.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    /// 调试线框形状的颜色语义角色；管理器按实例 LineColorScheme 映射到全局调色板索引。
    enum class LineColorRole : uint8_t
    {
        Primary = 0,
        Secondary,
        AxisX,
        AxisY,
        AxisZ,
        Accent,

        Count
    };

    /// 每个形状实例的颜色方案：角色 -> color_palette 索引（0..255）。
    struct LineColorScheme
    {
        uint8_t palette_index[size_t(LineColorRole::Count)]{
            static_cast<uint8_t>(COLOR::GoldenYellow),
            static_cast<uint8_t>(COLOR::LightGray),
            static_cast<uint8_t>(COLOR::BlenderAxisRed),
            static_cast<uint8_t>(COLOR::BlenderAxisGreen),
            static_cast<uint8_t>(COLOR::BlenderAxisBlue),
            static_cast<uint8_t>(COLOR::Cyan)
        };
    };

    /// 一条本地/世界空间线段 + 颜色角色。
    struct LineSegmentData
    {
        math::Vector3f from{0.0f, 0.0f, 0.0f};
        math::Vector3f to{0.0f, 0.0f, 0.0f};
        LineColorRole role = LineColorRole::Primary;
    };

    struct LineShapeGeometry
    {
        ValueArray<LineSegmentData> segments;
    };

    enum class LineShapeType : uint8_t
    {
        Box = 0,
        Axis,
        RoundedBox,
        RoundedSphere,
        Capsule,
        Cylinder,
        SpotlightCone,
        CameraFrustum,
        Camera,
        Compound,

        Count
    };

    struct BoxShapeDesc
    {
        math::Vector3f size{1.0f, 1.0f, 1.0f};
    };

    struct AxisShapeDesc
    {
        float length = 1.0f;
    };

    struct RoundedBoxShapeDesc
    {
        math::Vector3f size{1.0f, 1.0f, 1.0f};
        float edge_radius = 0.1f;
        uint32_t arc_segments = 6;
    };

    struct RoundedSphereShapeDesc
    {
        float radius = 0.5f;
        uint32_t segments = 32;
        uint32_t latitude_rings = 2;
    };

    struct CapsuleShapeDesc
    {
        float radius = 0.5f;
        float half_height = 0.5f;
        uint32_t segments = 24;
        uint32_t meridians = 4;
    };

    struct CylinderShapeDesc
    {
        float radius = 0.5f;
        float half_height = 0.5f;
        uint32_t segments = 24;
        uint32_t vertical_lines = 4;
    };

    struct SpotlightConeShapeDesc
    {
        float radius = 0.5f;
        float height = 1.0f;
        uint32_t segments = 24;
        uint32_t ray_count = 4;
        bool include_axis = false;
    };

    struct CameraFrustumShapeDesc
    {
        float fov_y_degrees = 60.0f;
        float aspect = 16.0f / 9.0f;
        float near_plane = 0.1f;
        float far_plane = 10.0f;
    };

    struct CameraShapeDesc
    {
        CameraFrustumShapeDesc frustum;
        float body_size = 0.12f;
    };

    /// 一种形状的全部参数（各类型共用同一存储，按 type 读取对应成员）。
    struct LineShapeParams
    {
        BoxShapeDesc box;
        AxisShapeDesc axis;
        RoundedBoxShapeDesc rounded_box;
        RoundedSphereShapeDesc rounded_sphere;
        CapsuleShapeDesc capsule;
        CylinderShapeDesc cylinder;
        SpotlightConeShapeDesc spotlight_cone;
        CameraFrustumShapeDesc camera_frustum;
        CameraShapeDesc camera;
    };

    inline constexpr uint32_t kLineShapeMaxCompoundParts = 8;

    /// Compound 形状的子部件（不允许嵌套 Compound，最大 kLineShapeMaxCompoundParts 个）。
    struct LineShapePart
    {
        LineShapeType type = LineShapeType::Box;
        LineShapeParams params;
        math::Matrix4f local_matrix = math::Matrix4f(1.0f);
    };

    /// 形状描述（POD，可平凡拷贝；管理器以字节/字段哈希作为形状缓存键）。
    struct LineShapeDesc
    {
        LineShapeType type = LineShapeType::Box;
        LineShapeParams params;

        uint32_t compound_part_count = 0;
        LineShapePart compound_parts[kLineShapeMaxCompoundParts];
    };

    inline LineShapeDesc MakeBoxShapeDesc(const math::Vector3f &size)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Box;
        d.params.box.size = size;
        return d;
    }

    inline LineShapeDesc MakeAxisShapeDesc(const float length = 1.0f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Axis;
        d.params.axis.length = length;
        return d;
    }

    inline LineShapeDesc MakeRoundedBoxShapeDesc(const math::Vector3f &size,
                                                 const float edge_radius,
                                                 const uint32_t arc_segments = 6)
    {
        LineShapeDesc d;
        d.type = LineShapeType::RoundedBox;
        d.params.rounded_box.size = size;
        d.params.rounded_box.edge_radius = edge_radius;
        d.params.rounded_box.arc_segments = arc_segments;
        return d;
    }

    inline LineShapeDesc MakeRoundedSphereShapeDesc(const float radius,
                                                    const uint32_t segments = 32,
                                                    const uint32_t latitude_rings = 2)
    {
        LineShapeDesc d;
        d.type = LineShapeType::RoundedSphere;
        d.params.rounded_sphere.radius = radius;
        d.params.rounded_sphere.segments = segments;
        d.params.rounded_sphere.latitude_rings = latitude_rings;
        return d;
    }

    inline LineShapeDesc MakeCapsuleShapeDesc(const float radius,
                                              const float half_height,
                                              const uint32_t segments = 24,
                                              const uint32_t meridians = 4)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Capsule;
        d.params.capsule.radius = radius;
        d.params.capsule.half_height = half_height;
        d.params.capsule.segments = segments;
        d.params.capsule.meridians = meridians;
        return d;
    }

    inline LineShapeDesc MakeCylinderShapeDesc(const float radius,
                                               const float half_height,
                                               const uint32_t segments = 24,
                                               const uint32_t vertical_lines = 4)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Cylinder;
        d.params.cylinder.radius = radius;
        d.params.cylinder.half_height = half_height;
        d.params.cylinder.segments = segments;
        d.params.cylinder.vertical_lines = vertical_lines;
        return d;
    }

    inline LineShapeDesc MakeSpotlightConeShapeDesc(const float radius,
                                                    const float height,
                                                    const uint32_t segments = 24,
                                                    const uint32_t ray_count = 4,
                                                    const bool include_axis = false)
    {
        LineShapeDesc d;
        d.type = LineShapeType::SpotlightCone;
        d.params.spotlight_cone.radius = radius;
        d.params.spotlight_cone.height = height;
        d.params.spotlight_cone.segments = segments;
        d.params.spotlight_cone.ray_count = ray_count;
        d.params.spotlight_cone.include_axis = include_axis;
        return d;
    }

    inline LineShapeDesc MakeCameraFrustumShapeDesc(const float fov_y_degrees,
                                                    const float aspect,
                                                    const float near_plane,
                                                    const float far_plane)
    {
        LineShapeDesc d;
        d.type = LineShapeType::CameraFrustum;
        d.params.camera_frustum.fov_y_degrees = fov_y_degrees;
        d.params.camera_frustum.aspect = aspect;
        d.params.camera_frustum.near_plane = near_plane;
        d.params.camera_frustum.far_plane = far_plane;
        return d;
    }

    inline LineShapeDesc MakeCameraShapeDesc(const float fov_y_degrees,
                                             const float aspect,
                                             const float near_plane,
                                             const float far_plane,
                                             const float body_size = 0.12f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Camera;
        d.params.camera.frustum.fov_y_degrees = fov_y_degrees;
        d.params.camera.frustum.aspect = aspect;
        d.params.camera.frustum.near_plane = near_plane;
        d.params.camera.frustum.far_plane = far_plane;
        d.params.camera.body_size = body_size;
        return d;
    }

    inline LineShapePart MakeCompoundPart(const LineShapeType type,
                                          const LineShapeParams &params,
                                          const math::Matrix4f &local_matrix = math::Matrix4f(1.0f))
    {
        LineShapePart part;
        part.type = type;
        part.params = params;
        part.local_matrix = local_matrix;
        return part;
    }
}//namespace hgl::ecs
