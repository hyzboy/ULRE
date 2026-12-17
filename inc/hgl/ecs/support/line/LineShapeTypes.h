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

        // 以下类型只追加，保持既有枚举数值不变。
        LineSegment,
        Ray,
        Arrow,
        DoubleArrow,
        Circle,
        Arc,
        Sector,
        Rectangle,
        PlaneGrid,
        TruncatedCone,
        Pyramid,
        TruncatedPyramid,
        Cross,
        Diamond,
        Marker,
        Polyline,
        PathArrow,
        Torus,
        RotationRings,
        RetroCamera,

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

    struct LineSegmentShapeDesc
    {
        math::Vector3f from{0.0f, 0.0f, 0.0f};
        math::Vector3f to{0.0f, 0.0f, 1.0f};
    };

    struct RayShapeDesc
    {
        math::Vector3f origin{0.0f, 0.0f, 0.0f};
        math::Vector3f direction{0.0f, 0.0f, 1.0f};
        float length = 1.0f;
    };

    struct ArrowShapeDesc
    {
        math::Vector3f from{0.0f, 0.0f, 0.0f};
        math::Vector3f to{0.0f, 0.0f, 1.0f};
        float head_length = 0.2f;
        float head_width = 0.1f;
    };

    struct CircleShapeDesc
    {
        float radius = 1.0f;
        uint32_t segments = 32;
    };

    struct ArcShapeDesc
    {
        float radius = 1.0f;
        float start_angle_deg = 0.0f;
        float sweep_angle_deg = 90.0f;
        uint32_t segments = 16;
    };

    struct SectorShapeDesc
    {
        float radius = 1.0f;
        float start_angle_deg = 0.0f;
        float sweep_angle_deg = 90.0f;
        uint32_t segments = 16;
    };

    struct RectangleShapeDesc
    {
        float width = 1.0f;
        float height = 1.0f;
    };

    struct PlaneGridShapeDesc
    {
        float width = 2.0f;
        float height = 2.0f;
        uint32_t subdivisions_x = 4;
        uint32_t subdivisions_y = 4;
    };

    struct TruncatedConeShapeDesc
    {
        float bottom_radius = 0.5f;
        float top_radius = 0.3f;
        float height = 1.0f;
        uint32_t segments = 24;
        uint32_t meridian_count = 4;
    };

    struct PyramidShapeDesc
    {
        float base_width = 1.0f;
        float base_depth = 1.0f;
        float height = 1.0f;
    };

    struct TruncatedPyramidShapeDesc
    {
        float bottom_width = 1.0f;
        float bottom_depth = 1.0f;
        float top_width = 0.5f;
        float top_depth = 0.5f;
        float height = 1.0f;
    };

    struct CrossShapeDesc
    {
        float half_length = 0.5f;
    };

    struct DiamondShapeDesc
    {
        math::Vector3f size{1.0f, 1.0f, 1.0f};
    };

    struct MarkerShapeDesc
    {
        float radius = 0.25f;
        float height = 1.0f;
    };

    inline constexpr uint32_t kLineShapeMaxPolylinePoints = 32;

    struct PolylineShapeDesc
    {
        uint32_t point_count = 0;
        math::Vector3f points[kLineShapeMaxPolylinePoints]{};
        bool closed = false;
    };

    struct PathArrowShapeDesc
    {
        uint32_t point_count = 0;
        math::Vector3f points[kLineShapeMaxPolylinePoints]{};
        float arrow_size = 0.15f;
        bool arrow_at_each_segment = false;
    };

    struct TorusShapeDesc
    {
        float major_radius = 1.0f;
        float minor_radius = 0.25f;
        uint32_t major_segments = 32;
        uint32_t minor_segments = 8;
        uint32_t section_count = 8;
    };

    struct RotationRingsShapeDesc
    {
        float radius = 1.0f;
        uint32_t segments = 32;
        float sweep_angle_deg = 360.0f;
    };

    struct RetroCameraShapeDesc
    {
        float body_size = 0.5f;
        float reel_radius_scale = 0.35f;
        float reel_thickness_scale = 0.12f;
        float reel_spacing_scale = 0.55f;
        float lens_length_scale = 0.6f;
        float lens_rear_radius_scale = 0.3f;
        float lens_front_radius_scale = 0.22f;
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

        LineSegmentShapeDesc line_segment;
        RayShapeDesc ray;
        ArrowShapeDesc arrow;
        ArrowShapeDesc double_arrow;
        CircleShapeDesc circle;
        ArcShapeDesc arc;
        SectorShapeDesc sector;
        RectangleShapeDesc rectangle;
        PlaneGridShapeDesc plane_grid;
        TruncatedConeShapeDesc truncated_cone;
        PyramidShapeDesc pyramid;
        TruncatedPyramidShapeDesc truncated_pyramid;
        CrossShapeDesc cross;
        DiamondShapeDesc diamond;
        MarkerShapeDesc marker;
        PolylineShapeDesc polyline;
        PathArrowShapeDesc path_arrow;
        TorusShapeDesc torus;
        RotationRingsShapeDesc rotation_rings;
        RetroCameraShapeDesc retro_camera;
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

    inline LineShapeDesc MakeLineSegmentShapeDesc(const math::Vector3f &from,
                                                  const math::Vector3f &to)
    {
        LineShapeDesc d;
        d.type = LineShapeType::LineSegment;
        d.params.line_segment.from = from;
        d.params.line_segment.to = to;
        return d;
    }

    inline LineShapeDesc MakeRayShapeDesc(const math::Vector3f &origin,
                                          const math::Vector3f &direction,
                                          const float length = 1.0f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Ray;
        d.params.ray.origin = origin;
        d.params.ray.direction = direction;
        d.params.ray.length = length;
        return d;
    }

    inline LineShapeDesc MakeArrowShapeDesc(const math::Vector3f &from,
                                            const math::Vector3f &to,
                                            const float head_length = 0.2f,
                                            const float head_width = 0.1f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Arrow;
        d.params.arrow.from = from;
        d.params.arrow.to = to;
        d.params.arrow.head_length = head_length;
        d.params.arrow.head_width = head_width;
        return d;
    }

    inline LineShapeDesc MakeDoubleArrowShapeDesc(const math::Vector3f &from,
                                                  const math::Vector3f &to,
                                                  const float head_length = 0.2f,
                                                  const float head_width = 0.1f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::DoubleArrow;
        d.params.double_arrow.from = from;
        d.params.double_arrow.to = to;
        d.params.double_arrow.head_length = head_length;
        d.params.double_arrow.head_width = head_width;
        return d;
    }

    inline LineShapeDesc MakeCircleShapeDesc(const float radius,
                                             const uint32_t segments = 32)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Circle;
        d.params.circle.radius = radius;
        d.params.circle.segments = segments;
        return d;
    }

    inline LineShapeDesc MakeArcShapeDesc(const float radius,
                                          const float start_angle_deg,
                                          const float sweep_angle_deg,
                                          const uint32_t segments = 16)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Arc;
        d.params.arc.radius = radius;
        d.params.arc.start_angle_deg = start_angle_deg;
        d.params.arc.sweep_angle_deg = sweep_angle_deg;
        d.params.arc.segments = segments;
        return d;
    }

    inline LineShapeDesc MakeSectorShapeDesc(const float radius,
                                             const float start_angle_deg,
                                             const float sweep_angle_deg,
                                             const uint32_t segments = 16)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Sector;
        d.params.sector.radius = radius;
        d.params.sector.start_angle_deg = start_angle_deg;
        d.params.sector.sweep_angle_deg = sweep_angle_deg;
        d.params.sector.segments = segments;
        return d;
    }

    inline LineShapeDesc MakeRectangleShapeDesc(const float width,
                                                const float height)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Rectangle;
        d.params.rectangle.width = width;
        d.params.rectangle.height = height;
        return d;
    }

    inline LineShapeDesc MakePlaneGridShapeDesc(const float width,
                                                const float height,
                                                const uint32_t subdivisions_x = 4,
                                                const uint32_t subdivisions_y = 4)
    {
        LineShapeDesc d;
        d.type = LineShapeType::PlaneGrid;
        d.params.plane_grid.width = width;
        d.params.plane_grid.height = height;
        d.params.plane_grid.subdivisions_x = subdivisions_x;
        d.params.plane_grid.subdivisions_y = subdivisions_y;
        return d;
    }

    inline LineShapeDesc MakeTruncatedConeShapeDesc(const float bottom_radius,
                                                    const float top_radius,
                                                    const float height,
                                                    const uint32_t segments = 24,
                                                    const uint32_t meridian_count = 4)
    {
        LineShapeDesc d;
        d.type = LineShapeType::TruncatedCone;
        d.params.truncated_cone.bottom_radius = bottom_radius;
        d.params.truncated_cone.top_radius = top_radius;
        d.params.truncated_cone.height = height;
        d.params.truncated_cone.segments = segments;
        d.params.truncated_cone.meridian_count = meridian_count;
        return d;
    }

    inline LineShapeDesc MakePyramidShapeDesc(const float base_width,
                                              const float base_depth,
                                              const float height)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Pyramid;
        d.params.pyramid.base_width = base_width;
        d.params.pyramid.base_depth = base_depth;
        d.params.pyramid.height = height;
        return d;
    }

    inline LineShapeDesc MakeTruncatedPyramidShapeDesc(const float bottom_width,
                                                       const float bottom_depth,
                                                       const float top_width,
                                                       const float top_depth,
                                                       const float height)
    {
        LineShapeDesc d;
        d.type = LineShapeType::TruncatedPyramid;
        d.params.truncated_pyramid.bottom_width = bottom_width;
        d.params.truncated_pyramid.bottom_depth = bottom_depth;
        d.params.truncated_pyramid.top_width = top_width;
        d.params.truncated_pyramid.top_depth = top_depth;
        d.params.truncated_pyramid.height = height;
        return d;
    }

    inline LineShapeDesc MakeCrossShapeDesc(const float half_length)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Cross;
        d.params.cross.half_length = half_length;
        return d;
    }

    inline LineShapeDesc MakeDiamondShapeDesc(const math::Vector3f &size)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Diamond;
        d.params.diamond.size = size;
        return d;
    }

    inline LineShapeDesc MakeMarkerShapeDesc(const float radius,
                                             const float height)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Marker;
        d.params.marker.radius = radius;
        d.params.marker.height = height;
        return d;
    }

    inline LineShapeDesc MakePolylineShapeDesc(const math::Vector3f *points,
                                               const uint32_t point_count,
                                               const bool closed = false)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Polyline;
        d.params.polyline.point_count = point_count;
        d.params.polyline.closed = closed;
        const uint32_t copy_count = point_count < kLineShapeMaxPolylinePoints ? point_count : kLineShapeMaxPolylinePoints;
        if (points)
        {
            for (uint32_t i = 0; i < copy_count; ++i)
                d.params.polyline.points[i] = points[i];
        }
        return d;
    }

    inline LineShapeDesc MakePathArrowShapeDesc(const math::Vector3f *points,
                                                const uint32_t point_count,
                                                const float arrow_size = 0.15f,
                                                const bool arrow_at_each_segment = false)
    {
        LineShapeDesc d;
        d.type = LineShapeType::PathArrow;
        d.params.path_arrow.point_count = point_count;
        d.params.path_arrow.arrow_size = arrow_size;
        d.params.path_arrow.arrow_at_each_segment = arrow_at_each_segment;
        const uint32_t copy_count = point_count < kLineShapeMaxPolylinePoints ? point_count : kLineShapeMaxPolylinePoints;
        if (points)
        {
            for (uint32_t i = 0; i < copy_count; ++i)
                d.params.path_arrow.points[i] = points[i];
        }
        return d;
    }

    inline LineShapeDesc MakeTorusShapeDesc(const float major_radius,
                                             const float minor_radius,
                                             const uint32_t major_segments = 32,
                                             const uint32_t minor_segments = 8,
                                             const uint32_t section_count = 8)
    {
        LineShapeDesc d;
        d.type = LineShapeType::Torus;
        d.params.torus.major_radius = major_radius;
        d.params.torus.minor_radius = minor_radius;
        d.params.torus.major_segments = major_segments;
        d.params.torus.minor_segments = minor_segments;
        d.params.torus.section_count = section_count;
        return d;
    }

    inline LineShapeDesc MakeRotationRingsShapeDesc(const float radius,
                                                     const uint32_t segments = 32,
                                                     const float sweep_angle_deg = 360.0f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::RotationRings;
        d.params.rotation_rings.radius = radius;
        d.params.rotation_rings.segments = segments;
        d.params.rotation_rings.sweep_angle_deg = sweep_angle_deg;
        return d;
    }

    inline LineShapeDesc MakeRetroCameraShapeDesc(const float body_size = 0.5f)
    {
        LineShapeDesc d;
        d.type = LineShapeType::RetroCamera;
        d.params.retro_camera.body_size = body_size;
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
