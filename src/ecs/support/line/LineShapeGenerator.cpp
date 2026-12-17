#include <hgl/ecs/support/line/LineShapeGenerator.h>

#include <cmath>

namespace hgl::ecs
{
    namespace
    {
        constexpr float kPi = 3.14159265358979323846f;
        constexpr float kTwoPi = kPi * 2.0f;
        constexpr float kEps = 1e-6f;

        bool IsPositive(const float v)
        {
            return std::isfinite(v) && v > kEps;
        }

        bool IsNonNegative(const float v)
        {
            return std::isfinite(v) && v >= 0.0f;
        }

        uint32_t ClampU32(const uint32_t v, const uint32_t lo, const uint32_t hi)
        {
            return v < lo ? lo : (v > hi ? hi : v);
        }

        math::Vector3f TransformPoint(const math::Matrix4f &m, const math::Vector3f &v)
        {
            const glm::vec4 p = m * glm::vec4(v.x, v.y, v.z, 1.0f);
            return math::Vector3f(p.x, p.y, p.z);
        }

        struct ShapeEmitter
        {
            ValueArray<LineSegmentData> &out;
            const math::Matrix4f &matrix;
            LineColorRole override_role = LineColorRole::Count; // Count = 不覆盖

            void AddLocal(const math::Vector3f &a, const math::Vector3f &b, const LineColorRole role)
            {
                const math::Vector3f wa = TransformPoint(matrix, a);
                const math::Vector3f wb = TransformPoint(matrix, b);
                const float dx = wb.x - wa.x;
                const float dy = wb.y - wa.y;
                const float dz = wb.z - wa.z;
                if (dx * dx + dy * dy + dz * dz <= 1e-12f)
                    return;

                LineSegmentData seg;
                seg.from = wa;
                seg.to = wb;
                seg.role = (override_role == LineColorRole::Count) ? role : override_role;
                out.Add(seg);
            }
        };

        void AppendCircle(ShapeEmitter &e,
                          const math::Vector3f &center,
                          const math::Vector3f &u_axis,
                          const math::Vector3f &v_axis,
                          const float radius,
                          const uint32_t segments,
                          const LineColorRole role)
        {
            math::Vector3f prev = center + u_axis * radius;
            for (uint32_t i = 1; i <= segments; ++i)
            {
                const float t = kTwoPi * float(i) / float(segments);
                const math::Vector3f cur = center + (u_axis * std::cos(t) + v_axis * std::sin(t)) * radius;
                e.AddLocal(prev, cur, role);
                prev = cur;
            }
        }

        math::Vector3f PlanePoint(const int plane, const float fixed, const float u, const float v)
        {
            switch (plane)
            {
                case 0:  return math::Vector3f(u, v, fixed); // XY 平面，z=fixed
                case 1:  return math::Vector3f(u, fixed, v); // XZ 平面，y=fixed
                default: return math::Vector3f(fixed, u, v); // YZ 平面，x=fixed
            }
        }

        bool AppendBox(ShapeEmitter &e, const BoxShapeDesc &d)
        {
            if (!IsPositive(d.size.x) || !IsPositive(d.size.y) || !IsPositive(d.size.z))
                return false;

            const float hx = d.size.x * 0.5f;
            const float hy = d.size.y * 0.5f;
            const float hz = d.size.z * 0.5f;

            const math::Vector3f p[8] = {
                {-hx, -hy, -hz}, { hx, -hy, -hz}, { hx,  hy, -hz}, {-hx,  hy, -hz},
                {-hx, -hy,  hz}, { hx, -hy,  hz}, { hx,  hy,  hz}, {-hx,  hy,  hz}
            };

            static constexpr uint8_t edges[12][2] = {
                {0,1},{1,2},{2,3},{3,0},
                {4,5},{5,6},{6,7},{7,4},
                {0,4},{1,5},{2,6},{3,7}
            };

            for (const auto &edge : edges)
                e.AddLocal(p[edge[0]], p[edge[1]], LineColorRole::Primary);
            return true;
        }

        bool AppendAxis(ShapeEmitter &e, const AxisShapeDesc &d)
        {
            if (!IsPositive(d.length))
                return false;

            e.AddLocal({0.0f, 0.0f, 0.0f}, {d.length, 0.0f, 0.0f}, LineColorRole::AxisX);
            e.AddLocal({0.0f, 0.0f, 0.0f}, {0.0f, d.length, 0.0f}, LineColorRole::AxisY);
            e.AddLocal({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, d.length}, LineColorRole::AxisZ);
            return true;
        }

        bool AppendRoundedBox(ShapeEmitter &e, const RoundedBoxShapeDesc &d)
        {
            if (!IsPositive(d.size.x) || !IsPositive(d.size.y) || !IsPositive(d.size.z))
                return false;

            const float max_radius = (d.size.x < d.size.y ? d.size.x : d.size.y);
            const float min_half = (max_radius < d.size.z ? max_radius : d.size.z) * 0.5f;
            const float radius = d.edge_radius <= 0.0f ? 0.0f
                               : (d.edge_radius > min_half ? min_half : d.edge_radius);

            if (radius <= kEps)
            {
                BoxShapeDesc box;
                box.size = d.size;
                return AppendBox(e, box);
            }

            const uint32_t arc_segments = ClampU32(d.arc_segments, 1u, 64u);
            const float half[3] = { d.size.x * 0.5f, d.size.y * 0.5f, d.size.z * 0.5f };
            const float inner[3] = { half[0] - radius, half[1] - radius, half[2] - radius };

            // 6 个外表面上的圆角矩形轮廓（直边 + 4 个 1/4 圆弧）。
            for (int plane = 0; plane < 3; ++plane)
            {
                int u_axis = 0;
                int v_axis = 0;
                if (plane == 0)      { u_axis = 0; v_axis = 1; } // Z 平面
                else if (plane == 1) { u_axis = 0; v_axis = 2; } // Y 平面
                else                 { u_axis = 1; v_axis = 2; } // X 平面

                const float fixed_half = half[plane];
                const float hu = inner[u_axis];
                const float hv = inner[v_axis];
                const float outer_u = hu + radius;
                const float outer_v = hv + radius;

                for (int sign_index = 0; sign_index < 2; ++sign_index)
                {
                    const float fixed = (sign_index == 0 ? -1.0f : 1.0f) * fixed_half;

                    for (int sv = -1; sv <= 1; sv += 2)
                    {
                        const float v = float(sv) * outer_v;
                        e.AddLocal(PlanePoint(plane, fixed, -hu, v),
                                   PlanePoint(plane, fixed,  hu, v),
                                   LineColorRole::Primary);
                    }

                    for (int su = -1; su <= 1; su += 2)
                    {
                        const float u = float(su) * outer_u;
                        e.AddLocal(PlanePoint(plane, fixed, u, -hv),
                                   PlanePoint(plane, fixed, u,  hv),
                                   LineColorRole::Primary);
                    }

                    for (int su = -1; su <= 1; su += 2)
                    {
                        for (int sv = -1; sv <= 1; sv += 2)
                        {
                            const float cu = float(su) * hu;
                            const float cv = float(sv) * hv;

                            math::Vector3f prev = PlanePoint(plane, fixed,
                                                             cu + float(su) * radius,
                                                             cv);
                            for (uint32_t i = 1; i <= arc_segments; ++i)
                            {
                                const float t = (kPi * 0.5f) * float(i) / float(arc_segments);
                                const float u = cu + float(su) * radius * std::cos(t);
                                const float v = cv + float(sv) * radius * std::sin(t);
                                const math::Vector3f cur = PlanePoint(plane, fixed, u, v);
                                e.AddLocal(prev, cur, LineColorRole::Secondary);
                                prev = cur;
                            }
                        }
                    }
                }
            }

            return true;
        }

        bool AppendRoundedSphere(ShapeEmitter &e, const RoundedSphereShapeDesc &d)
        {
            if (!IsPositive(d.radius))
                return false;

            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            const uint32_t rings = ClampU32(d.latitude_rings, 0u, 16u);

            const math::Vector3f origin{0.0f, 0.0f, 0.0f};
            AppendCircle(e, origin, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);
            AppendCircle(e, origin, {1,0,0}, {0,0,1}, d.radius, segments, LineColorRole::Primary);
            AppendCircle(e, origin, {0,1,0}, {0,0,1}, d.radius, segments, LineColorRole::Primary);

            for (uint32_t ring = 1; ring <= rings; ++ring)
            {
                const float phi = -kPi * 0.5f + kPi * float(ring) / float(rings + 1u);
                const float z = d.radius * std::sin(phi);
                const float r = d.radius * std::cos(phi);
                if (r <= kEps)
                    continue;
                AppendCircle(e, {0.0f, 0.0f, z}, {1,0,0}, {0,1,0}, r, segments, LineColorRole::Secondary);
            }

            return true;
        }

        bool AppendCapsule(ShapeEmitter &e, const CapsuleShapeDesc &d)
        {
            if (!IsPositive(d.radius) || !IsNonNegative(d.half_height))
                return false;

            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            const uint32_t meridians = ClampU32(d.meridians, 0u, 32u);

            const math::Vector3f top_center{0.0f, 0.0f, d.half_height};
            const math::Vector3f bottom_center{0.0f, 0.0f, -d.half_height};
            AppendCircle(e, top_center, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);
            AppendCircle(e, bottom_center, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);

            for (uint32_t i = 0; i < meridians; ++i)
            {
                const float a = kTwoPi * float(i) / float(meridians);
                const float ux = std::cos(a) * d.radius;
                const float uy = std::sin(a) * d.radius;
                e.AddLocal({ux, uy, -d.half_height}, {ux, uy, d.half_height}, LineColorRole::Secondary);
            }

            const uint32_t arc_planes = (meridians >= 4u) ? 2u : 1u;
            const uint32_t arc_segments = (segments + 1u) / 2u;
            for (uint32_t p = 0; p < arc_planes; ++p)
            {
                const float a = (p == 0) ? 0.0f : (kPi * 0.5f);
                const float ca = std::cos(a);
                const float sa = std::sin(a);

                math::Vector3f prev_top{ca * d.radius, sa * d.radius, d.half_height};
                math::Vector3f prev_bottom{ca * d.radius, sa * d.radius, -d.half_height};
                for (uint32_t i = 1; i <= arc_segments; ++i)
                {
                    const float t = kPi * float(i) / float(arc_segments);
                    const float ct = std::cos(t);
                    const float st = std::sin(t);
                    const math::Vector3f cur_top{ca * d.radius * ct, sa * d.radius * ct, d.half_height + d.radius * st};
                    const math::Vector3f cur_bottom{ca * d.radius * ct, sa * d.radius * ct, -d.half_height - d.radius * st};
                    e.AddLocal(prev_top, cur_top, LineColorRole::Secondary);
                    e.AddLocal(prev_bottom, cur_bottom, LineColorRole::Secondary);
                    prev_top = cur_top;
                    prev_bottom = cur_bottom;
                }
            }

            return true;
        }

        bool AppendCylinder(ShapeEmitter &e, const CylinderShapeDesc &d)
        {
            if (!IsPositive(d.radius) || !IsPositive(d.half_height))
                return false;

            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            const uint32_t vertical_lines = ClampU32(d.vertical_lines, 0u, 64u);

            AppendCircle(e, {0.0f, 0.0f, d.half_height}, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);
            AppendCircle(e, {0.0f, 0.0f, -d.half_height}, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);

            for (uint32_t i = 0; i < vertical_lines; ++i)
            {
                const float a = kTwoPi * float(i) / float(vertical_lines);
                const float x = std::cos(a) * d.radius;
                const float y = std::sin(a) * d.radius;
                e.AddLocal({x, y, -d.half_height}, {x, y, d.half_height}, LineColorRole::Secondary);
            }

            return true;
        }

        bool AppendSpotlightCone(ShapeEmitter &e, const SpotlightConeShapeDesc &d)
        {
            if (!IsPositive(d.radius) || !IsPositive(d.height))
                return false;

            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            const uint32_t ray_count = ClampU32(d.ray_count, 0u, 64u);

            const float apex_z = d.height * 0.5f;
            const float base_z = -apex_z;
            const math::Vector3f apex{0.0f, 0.0f, apex_z};

            AppendCircle(e, {0.0f, 0.0f, base_z}, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);

            for (uint32_t i = 0; i < ray_count; ++i)
            {
                const float a = kTwoPi * float(i) / float(ray_count);
                const math::Vector3f base_point{std::cos(a) * d.radius, std::sin(a) * d.radius, base_z};
                e.AddLocal(apex, base_point, LineColorRole::Secondary);
            }

            if (d.include_axis)
                e.AddLocal(apex, {0.0f, 0.0f, base_z}, LineColorRole::Accent);

            return true;
        }

        struct FrustumCorners
        {
            math::Vector3f near_corners[4];
            math::Vector3f far_corners[4];
        };

        bool BuildFrustumCorners(const CameraFrustumShapeDesc &d, FrustumCorners &out)
        {
            if (!std::isfinite(d.fov_y_degrees) || d.fov_y_degrees <= 1.0f || d.fov_y_degrees >= 179.0f)
                return false;
            if (!IsPositive(d.aspect) || !IsPositive(d.near_plane) || !IsPositive(d.far_plane) || d.far_plane <= d.near_plane)
                return false;

            const float tan_half = std::tan(d.fov_y_degrees * kPi / 360.0f);
            const float half_h_near = tan_half * d.near_plane;
            const float half_w_near = half_h_near * d.aspect;
            const float half_h_far = tan_half * d.far_plane;
            const float half_w_far = half_h_far * d.aspect;

            // 相机局部空间：朝向 -Z（与 RH 视空间一致）。
            out.near_corners[0] = {-half_w_near, -half_h_near, -d.near_plane};
            out.near_corners[1] = { half_w_near, -half_h_near, -d.near_plane};
            out.near_corners[2] = { half_w_near,  half_h_near, -d.near_plane};
            out.near_corners[3] = {-half_w_near,  half_h_near, -d.near_plane};

            out.far_corners[0] = {-half_w_far, -half_h_far, -d.far_plane};
            out.far_corners[1] = { half_w_far, -half_h_far, -d.far_plane};
            out.far_corners[2] = { half_w_far,  half_h_far, -d.far_plane};
            out.far_corners[3] = {-half_w_far,  half_h_far, -d.far_plane};
            return true;
        }

        bool AppendCameraFrustum(ShapeEmitter &e, const CameraFrustumShapeDesc &d)
        {
            FrustumCorners c;
            if (!BuildFrustumCorners(d, c))
                return false;

            for (int i = 0; i < 4; ++i)
            {
                const int j = (i + 1) & 3;
                e.AddLocal(c.near_corners[i], c.near_corners[j], LineColorRole::Primary);
                e.AddLocal(c.far_corners[i], c.far_corners[j], LineColorRole::Secondary);
                e.AddLocal(c.near_corners[i], c.far_corners[i], LineColorRole::Primary);
            }
            return true;
        }

        bool AppendCamera(ShapeEmitter &e, const CameraShapeDesc &d)
        {
            FrustumCorners c;
            if (!BuildFrustumCorners(d.frustum, c))
                return false;

            for (int i = 0; i < 4; ++i)
            {
                const int j = (i + 1) & 3;
                e.AddLocal(c.near_corners[i], c.near_corners[j], LineColorRole::Primary);
                e.AddLocal(c.far_corners[i], c.far_corners[j], LineColorRole::Secondary);
                e.AddLocal(c.near_corners[i], c.far_corners[i], LineColorRole::Primary);
                // 相机原点 → 近平面四角（机身锥体）。
                e.AddLocal({0.0f, 0.0f, 0.0f}, c.near_corners[i], LineColorRole::Accent);
            }

            if (IsPositive(d.body_size))
            {
                BoxShapeDesc body;
                body.size = {d.body_size, d.body_size, d.body_size};
                if (!AppendBox(e, body))
                    return false;
            }
            return true;
        }

        bool AppendShape(ShapeEmitter &e, const LineShapeType type, const LineShapeParams &params)
        {
            switch (type)
            {
                case LineShapeType::Box:           return AppendBox(e, params.box);
                case LineShapeType::Axis:          return AppendAxis(e, params.axis);
                case LineShapeType::RoundedBox:    return AppendRoundedBox(e, params.rounded_box);
                case LineShapeType::RoundedSphere: return AppendRoundedSphere(e, params.rounded_sphere);
                case LineShapeType::Capsule:       return AppendCapsule(e, params.capsule);
                case LineShapeType::Cylinder:      return AppendCylinder(e, params.cylinder);
                case LineShapeType::SpotlightCone: return AppendSpotlightCone(e, params.spotlight_cone);
                case LineShapeType::CameraFrustum: return AppendCameraFrustum(e, params.camera_frustum);
                case LineShapeType::Camera:        return AppendCamera(e, params.camera);
                case LineShapeType::Compound:
                case LineShapeType::Count:
                default:                           return false;
            }
        }
    }

    bool BuildLineShapePart(const LineShapePart &part,
                            const math::Matrix4f &parent_matrix,
                            ValueArray<LineSegmentData> &out_segments)
    {
        if (part.type == LineShapeType::Compound || part.type == LineShapeType::Count)
            return false;

        const math::Matrix4f matrix = parent_matrix * part.local_matrix;
        ShapeEmitter e{out_segments, matrix};
        return AppendShape(e, part.type, part.params);
    }

    bool BuildLineShape(const LineShapeDesc &desc, LineShapeGeometry &out)
    {
        out.segments.Clear();

        const math::Matrix4f identity(1.0f);
        ShapeEmitter e{out.segments, identity};

        if (desc.type == LineShapeType::Compound)
        {
            if (desc.compound_part_count == 0 || desc.compound_part_count > kLineShapeMaxCompoundParts)
            {
                out.segments.Clear();
                return false;
            }

            for (uint32_t i = 0; i < desc.compound_part_count; ++i)
            {
                const LineShapePart &part = desc.compound_parts[i];
                if (part.type == LineShapeType::Compound || part.type == LineShapeType::Count)
                {
                    out.segments.Clear();
                    return false;
                }

                ShapeEmitter part_emitter{out.segments, part.local_matrix};
                if (!AppendShape(part_emitter, part.type, part.params))
                {
                    out.segments.Clear();
                    return false;
                }
            }
            return true;
        }

        if (!AppendShape(e, desc.type, desc.params))
        {
            out.segments.Clear();
            return false;
        }
        return true;
    }
}//namespace hgl::ecs
