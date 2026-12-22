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

        void AppendArc(ShapeEmitter &e,
                           const math::Vector3f &center,
                           const math::Vector3f &u_axis,
                           const math::Vector3f &v_axis,
                           const float radius,
                           const float start_rad,
                           const float sweep_rad,
                           const uint32_t segments,
                           const LineColorRole role)
        {
                const float c0 = std::cos(start_rad);
                const float s0 = std::sin(start_rad);
                math::Vector3f prev = center + (u_axis * c0 + v_axis * s0) * radius;
                for (uint32_t i = 1; i <= segments; ++i)
                {
                    const float t = start_rad + sweep_rad * float(i) / float(segments);
                    const math::Vector3f cur = center + (u_axis * std::cos(t) + v_axis * std::sin(t)) * radius;
                    e.AddLocal(prev, cur, role);
                    prev = cur;
                }
        }

        float LengthSquared(const math::Vector3f &v)
        {
                return v.x * v.x + v.y * v.y + v.z * v.z;
        }

        bool IsFiniteVector(const math::Vector3f &v)
        {
                return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        math::Vector3f CrossProduct(const math::Vector3f &a, const math::Vector3f &b)
        {
                return math::Vector3f(
                    a.y * b.z - a.z * b.y,
                    a.z * b.x - a.x * b.z,
                    a.x * b.y - a.y * b.x);
        }

        bool NormalizeVector(const math::Vector3f &v, math::Vector3f &out)
        {
                const float len2 = LengthSquared(v);
                if (!std::isfinite(len2) || len2 <= 1e-12f)
                    return false;
                const float inv = 1.0f / std::sqrt(len2);
                out = math::Vector3f(v.x * inv, v.y * inv, v.z * inv);
                return true;
        }

        bool BuildArrowBasis(const math::Vector3f &dir, math::Vector3f &out_u, math::Vector3f &out_v)
        {
                const math::Vector3f ref = (std::fabs(dir.x) < 0.9f)
                    ? math::Vector3f(1.0f, 0.0f, 0.0f)
                    : math::Vector3f(0.0f, 1.0f, 0.0f);
                if (!NormalizeVector(CrossProduct(dir, ref), out_u))
                    return false;
                return NormalizeVector(CrossProduct(dir, out_u), out_v);
        }

        void AppendArrowHead(ShapeEmitter &e,
                                 const math::Vector3f &tip,
                                 const math::Vector3f &base_center,
                                 const math::Vector3f &u,
                                 const math::Vector3f &v,
                                 const float half_width,
                                 const LineColorRole role)
        {
                const math::Vector3f corners[4] = {
                    base_center + u * half_width + v * half_width,
                    base_center + u * half_width - v * half_width,
                    base_center - u * half_width - v * half_width,
                    base_center - u * half_width + v * half_width
                };
                for (int i = 0; i < 4; ++i)
                {
                    e.AddLocal(tip, corners[i], role);
                    e.AddLocal(corners[i], corners[(i + 1) & 3], role);
                }
        }

        bool BuildArrowDirection(const math::Vector3f &from,
                                     const math::Vector3f &to,
                                     math::Vector3f &out_dir,
                                     float &out_length)
        {
                if (!IsFiniteVector(from) || !IsFiniteVector(to))
                    return false;
                const math::Vector3f delta = to - from;
                const float length = std::sqrt(LengthSquared(delta));
                if (!std::isfinite(length) || length <= kEps)
                    return false;
                out_dir = math::Vector3f(delta.x / length, delta.y / length, delta.z / length);
                out_length = length;
                return true;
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

        void AppendRectXY(ShapeEmitter &e,
                          const float width,
                          const float depth,
                          const float z,
                          const LineColorRole role)
        {
            const float hw = width * 0.5f;
            const float hd = depth * 0.5f;
            const math::Vector3f p[4] = {
                {-hw, -hd, z}, { hw, -hd, z}, { hw, hd, z}, {-hw, hd, z}
            };
            for (int i = 0; i < 4; ++i)
                e.AddLocal(p[i], p[(i + 1) & 3], role);
        }

        bool AppendLineSegment(ShapeEmitter &e, const LineSegmentShapeDesc &d)
        {
            if (!IsFiniteVector(d.from) || !IsFiniteVector(d.to))
                return false;
            if (LengthSquared(d.to - d.from) <= 1e-12f)
                return false;
            e.AddLocal(d.from, d.to, LineColorRole::Primary);
            return true;
        }

        bool AppendRay(ShapeEmitter &e, const RayShapeDesc &d)
        {
            if (!IsFiniteVector(d.origin) || !IsPositive(d.length))
                return false;
            math::Vector3f dir;
            if (!NormalizeVector(d.direction, dir))
                return false;
            e.AddLocal(d.origin, d.origin + dir * d.length, LineColorRole::Primary);
            return true;
        }

        bool AppendArrow(ShapeEmitter &e, const ArrowShapeDesc &d)
        {
            if (!IsPositive(d.head_length) || !IsPositive(d.head_width))
                return false;
            math::Vector3f dir;
            float length = 0.0f;
            if (!BuildArrowDirection(d.from, d.to, dir, length))
                return false;
            if (length <= d.head_length + kEps)
                return false;
            math::Vector3f u, v;
            if (!BuildArrowBasis(dir, u, v))
                return false;

            const math::Vector3f tip = d.to;
            const math::Vector3f base = d.from + dir * (length - d.head_length);
            e.AddLocal(d.from, base, LineColorRole::Primary);
            AppendArrowHead(e, tip, base, u, v, d.head_width * 0.5f, LineColorRole::Secondary);
            return true;
        }

        bool AppendDoubleArrow(ShapeEmitter &e, const ArrowShapeDesc &d)
        {
            if (!IsPositive(d.head_length) || !IsPositive(d.head_width))
                return false;
            math::Vector3f dir;
            float length = 0.0f;
            if (!BuildArrowDirection(d.from, d.to, dir, length))
                return false;
            if (length <= 2.0f * d.head_length + kEps)
                return false;
            math::Vector3f u, v;
            if (!BuildArrowBasis(dir, u, v))
                return false;

            const math::Vector3f base_from = d.from + dir * d.head_length;
            const math::Vector3f base_to = d.to - dir * d.head_length;
            e.AddLocal(base_from, base_to, LineColorRole::Primary);
            AppendArrowHead(e, d.from, base_from, u, v, d.head_width * 0.5f, LineColorRole::Secondary);
            AppendArrowHead(e, d.to, base_to, u, v, d.head_width * 0.5f, LineColorRole::Secondary);
            return true;
        }

        bool AppendCircleShape(ShapeEmitter &e, const CircleShapeDesc &d)
        {
            if (!IsPositive(d.radius))
                return false;
            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            AppendCircle(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::Primary);
            return true;
        }

        bool ValidateArc(const float radius, const float start_deg, const float sweep_deg)
        {
            return IsPositive(radius) && std::isfinite(start_deg) && std::isfinite(sweep_deg)
                && std::fabs(sweep_deg) > 1e-4f && std::fabs(sweep_deg) <= 360.0f + 1e-3f;
        }

        bool AppendArcShape(ShapeEmitter &e, const ArcShapeDesc &d)
        {
            if (!ValidateArc(d.radius, d.start_angle_deg, d.sweep_angle_deg))
                return false;
            const uint32_t segments = ClampU32(d.segments, 2u, 256u);
            const float start = d.start_angle_deg * kPi / 180.0f;
            const float sweep = d.sweep_angle_deg * kPi / 180.0f;
            AppendArc(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.radius, start, sweep, segments, LineColorRole::Primary);
            return true;
        }

        bool AppendSectorShape(ShapeEmitter &e, const SectorShapeDesc &d)
        {
            if (!ValidateArc(d.radius, d.start_angle_deg, d.sweep_angle_deg))
                return false;
            const uint32_t segments = ClampU32(d.segments, 2u, 256u);
            const float start = d.start_angle_deg * kPi / 180.0f;
            const float sweep = d.sweep_angle_deg * kPi / 180.0f;
            AppendArc(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.radius, start, sweep, segments, LineColorRole::Primary);

            if (std::fabs(d.sweep_angle_deg) < 360.0f - 1e-3f)
            {
                const math::Vector3f center{0.0f, 0.0f, 0.0f};
                const math::Vector3f p0 = (math::Vector3f{1,0,0} * std::cos(start)
                    + math::Vector3f{0,1,0} * std::sin(start)) * d.radius;
                const float end = start + sweep;
                const math::Vector3f p1 = (math::Vector3f{1,0,0} * std::cos(end)
                    + math::Vector3f{0,1,0} * std::sin(end)) * d.radius;
                e.AddLocal(center, p0, LineColorRole::Secondary);
                e.AddLocal(center, p1, LineColorRole::Secondary);
            }
            return true;
        }

        bool AppendRectangle(ShapeEmitter &e, const RectangleShapeDesc &d)
        {
            if (!IsPositive(d.width) || !IsPositive(d.height))
                return false;
            AppendRectXY(e, d.width, d.height, 0.0f, LineColorRole::Primary);
            return true;
        }

        bool AppendPlaneGrid(ShapeEmitter &e, const PlaneGridShapeDesc &d)
        {
            if (!IsPositive(d.width) || !IsPositive(d.height))
                return false;
            if (d.subdivisions_x == 0 || d.subdivisions_y == 0)
                return false;
            const uint32_t sx = ClampU32(d.subdivisions_x, 1u, 64u);
            const uint32_t sy = ClampU32(d.subdivisions_y, 1u, 64u);
            const float hw = d.width * 0.5f;
            const float hh = d.height * 0.5f;

            for (uint32_t i = 0; i <= sx; ++i)
            {
                const float t = float(i) / float(sx);
                const float x = -hw + d.width * t;
                const LineColorRole role = (i == 0 || i == sx) ? LineColorRole::Primary : LineColorRole::Secondary;
                e.AddLocal({x, -hh, 0.0f}, {x, hh, 0.0f}, role);
            }
            for (uint32_t j = 0; j <= sy; ++j)
            {
                const float t = float(j) / float(sy);
                const float y = -hh + d.height * t;
                const LineColorRole role = (j == 0 || j == sy) ? LineColorRole::Primary : LineColorRole::Secondary;
                e.AddLocal({-hw, y, 0.0f}, {hw, y, 0.0f}, role);
            }
            return true;
        }

        bool AppendTruncatedCone(ShapeEmitter &e, const TruncatedConeShapeDesc &d)
        {
            if (!IsNonNegative(d.bottom_radius) || !IsNonNegative(d.top_radius)
             || !IsPositive(d.height)
             || (d.bottom_radius <= kEps && d.top_radius <= kEps))
                return false;

            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            const uint32_t meridians = ClampU32(d.meridian_count, 0u, 64u);
            const float zb = -d.height * 0.5f;
            const float zt = d.height * 0.5f;

            if (d.bottom_radius > kEps)
                AppendCircle(e, {0.0f, 0.0f, zb}, {1,0,0}, {0,1,0}, d.bottom_radius, segments, LineColorRole::Primary);
            if (d.top_radius > kEps)
                AppendCircle(e, {0.0f, 0.0f, zt}, {1,0,0}, {0,1,0}, d.top_radius, segments, LineColorRole::Primary);

            for (uint32_t i = 0; i < meridians; ++i)
            {
                const float a = kTwoPi * float(i) / float(meridians);
                const float ca = std::cos(a);
                const float sa = std::sin(a);
                const math::Vector3f bottom = d.bottom_radius > kEps
                    ? math::Vector3f(ca * d.bottom_radius, sa * d.bottom_radius, zb)
                    : math::Vector3f(0.0f, 0.0f, zb);
                const math::Vector3f top = d.top_radius > kEps
                    ? math::Vector3f(ca * d.top_radius, sa * d.top_radius, zt)
                    : math::Vector3f(0.0f, 0.0f, zt);
                e.AddLocal(bottom, top, LineColorRole::Secondary);
            }
            return true;
        }

        bool AppendPyramid(ShapeEmitter &e, const PyramidShapeDesc &d)
        {
            if (!IsPositive(d.base_width) || !IsPositive(d.base_depth) || !IsPositive(d.height))
                return false;
            const float zb = -d.height * 0.5f;
            const float zt = d.height * 0.5f;
            const float hw = d.base_width * 0.5f;
            const float hd = d.base_depth * 0.5f;
            const math::Vector3f base[4] = {
                {-hw, -hd, zb}, { hw, -hd, zb}, { hw, hd, zb}, {-hw, hd, zb}
            };
            const math::Vector3f apex{0.0f, 0.0f, zt};
            for (int i = 0; i < 4; ++i)
            {
                e.AddLocal(base[i], base[(i + 1) & 3], LineColorRole::Primary);
                e.AddLocal(base[i], apex, LineColorRole::Secondary);
            }
            return true;
        }

        bool AppendTruncatedPyramid(ShapeEmitter &e, const TruncatedPyramidShapeDesc &d)
        {
            if (!IsPositive(d.bottom_width) || !IsPositive(d.bottom_depth)
             || !IsPositive(d.top_width) || !IsPositive(d.top_depth)
             || !IsPositive(d.height))
                return false;
            const float zb = -d.height * 0.5f;
            const float zt = d.height * 0.5f;
            const float hbw = d.bottom_width * 0.5f;
            const float hbd = d.bottom_depth * 0.5f;
            const float htw = d.top_width * 0.5f;
            const float htd = d.top_depth * 0.5f;
            const math::Vector3f bottom[4] = {
                {-hbw, -hbd, zb}, { hbw, -hbd, zb}, { hbw, hbd, zb}, {-hbw, hbd, zb}
            };
            const math::Vector3f top[4] = {
                {-htw, -htd, zt}, { htw, -htd, zt}, { htw, htd, zt}, {-htw, htd, zt}
            };
            for (int i = 0; i < 4; ++i)
            {
                e.AddLocal(bottom[i], bottom[(i + 1) & 3], LineColorRole::Primary);
                e.AddLocal(top[i], top[(i + 1) & 3], LineColorRole::Primary);
                e.AddLocal(bottom[i], top[i], LineColorRole::Secondary);
            }
            return true;
        }

        bool AppendCross(ShapeEmitter &e, const CrossShapeDesc &d)
        {
            if (!IsPositive(d.half_length))
                return false;
            const float h = d.half_length;
            e.AddLocal({-h, 0.0f, 0.0f}, {h, 0.0f, 0.0f}, LineColorRole::Primary);
            e.AddLocal({0.0f, -h, 0.0f}, {0.0f, h, 0.0f}, LineColorRole::Primary);
            e.AddLocal({0.0f, 0.0f, -h}, {0.0f, 0.0f, h}, LineColorRole::Primary);
            return true;
        }

        bool AppendDiamond(ShapeEmitter &e, const DiamondShapeDesc &d)
        {
            if (!IsPositive(d.size.x) || !IsPositive(d.size.y) || !IsPositive(d.size.z))
                return false;
            const float hx = d.size.x * 0.5f;
            const float hy = d.size.y * 0.5f;
            const float hz = d.size.z * 0.5f;
            const math::Vector3f px_pos{hx, 0.0f, 0.0f};
            const math::Vector3f px_neg{-hx, 0.0f, 0.0f};
            const math::Vector3f py_pos{0.0f, hy, 0.0f};
            const math::Vector3f py_neg{0.0f, -hy, 0.0f};
            const math::Vector3f pz_pos{0.0f, 0.0f, hz};
            const math::Vector3f pz_neg{0.0f, 0.0f, -hz};

            const math::Vector3f xs[2] = {px_pos, px_neg};
            const math::Vector3f ys[2] = {py_pos, py_neg};
            const math::Vector3f zs[2] = {pz_pos, pz_neg};
            for (int i = 0; i < 2; ++i)
            {
                for (int j = 0; j < 2; ++j)
                {
                    e.AddLocal(xs[i], ys[j], LineColorRole::Primary);
                    e.AddLocal(xs[i], zs[j], LineColorRole::Primary);
                }
            }
            for (int i = 0; i < 2; ++i)
            {
                for (int j = 0; j < 2; ++j)
                    e.AddLocal(ys[i], zs[j], LineColorRole::Primary);
            }
            return true;
        }

        bool AppendMarker(ShapeEmitter &e, const MarkerShapeDesc &d)
        {
            if (!IsPositive(d.radius) || !IsPositive(d.height))
                return false;
            const math::Vector3f ring_center{0.0f, 0.0f, d.height};
            AppendCircle(e, ring_center, {1,0,0}, {0,1,0}, d.radius, 24u, LineColorRole::Primary);
            const math::Vector3f tip{0.0f, 0.0f, 0.0f};
            for (uint32_t i = 0; i < 4; ++i)
            {
                const float a = kTwoPi * float(i) / 4.0f;
                const math::Vector3f rim{std::cos(a) * d.radius, std::sin(a) * d.radius, d.height};
                e.AddLocal(tip, rim, LineColorRole::Secondary);
            }
            return true;
        }

        uint32_t AppendPolylineSegments(ShapeEmitter &e,
                                        const math::Vector3f *points,
                                        const uint32_t point_count,
                                        const bool closed)
        {
            uint32_t added = 0;
            for (uint32_t i = 0; i + 1u < point_count; ++i)
            {
                if (LengthSquared(points[i + 1u] - points[i]) <= 1e-12f)
                    continue;
                e.AddLocal(points[i], points[i + 1u], LineColorRole::Primary);
                ++added;
            }
            if (closed && LengthSquared(points[0] - points[point_count - 1u]) > 1e-12f)
            {
                e.AddLocal(points[point_count - 1u], points[0], LineColorRole::Primary);
                ++added;
            }
            return added;
        }

        bool AppendPolyline(ShapeEmitter &e, const PolylineShapeDesc &d)
        {
            if (d.point_count < 2u || d.point_count > kLineShapeMaxPolylinePoints)
                return false;
            for (uint32_t i = 0; i < d.point_count; ++i)
                if (!IsFiniteVector(d.points[i]))
                    return false;
            return AppendPolylineSegments(e, d.points, d.point_count, d.closed) > 0;
        }

        bool AppendPathArrow(ShapeEmitter &e, const PathArrowShapeDesc &d)
        {
            if (d.point_count < 2u || d.point_count > kLineShapeMaxPolylinePoints || !IsPositive(d.arrow_size))
                return false;
            for (uint32_t i = 0; i < d.point_count; ++i)
                if (!IsFiniteVector(d.points[i]))
                    return false;
            if (AppendPolylineSegments(e, d.points, d.point_count, false) == 0)
                return false;

            uint32_t last_valid = UINT32_MAX;
            for (uint32_t i = 0; i + 1u < d.point_count; ++i)
                if (LengthSquared(d.points[i + 1u] - d.points[i]) > 1e-12f)
                    last_valid = i;
            if (last_valid == UINT32_MAX)
                return false;

            for (uint32_t i = 0; i + 1u < d.point_count; ++i)
            {
                const math::Vector3f delta = d.points[i + 1u] - d.points[i];
                const float len2 = LengthSquared(delta);
                if (len2 <= 1e-12f)
                    continue;
                if (!d.arrow_at_each_segment && i != last_valid)
                    continue;

                const float length = std::sqrt(len2);
                if (!std::isfinite(length) || length <= d.arrow_size + kEps)
                    return false;
                const math::Vector3f dir = delta * (1.0f / length);
                math::Vector3f u, v;
                if (!BuildArrowBasis(dir, u, v))
                    return false;
                const math::Vector3f tip = d.points[i + 1u];
                const math::Vector3f base = tip - dir * d.arrow_size;
                AppendArrowHead(e, tip, base, u, v, d.arrow_size * 0.3f, LineColorRole::Secondary);
            }
            return true;
        }

        bool AppendTorus(ShapeEmitter &e, const TorusShapeDesc &d)
        {
            if (!IsPositive(d.major_radius) || !IsPositive(d.minor_radius) || d.minor_radius >= d.major_radius)
                return false;
            const uint32_t major_segments = ClampU32(d.major_segments, 8u, 256u);
            const uint32_t minor_segments = ClampU32(d.minor_segments, 4u, 128u);
            const uint32_t section_count = ClampU32(d.section_count, 1u, 64u);

            // 四条主要纬线：外赤道、内赤道、顶、底。
            AppendCircle(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.major_radius + d.minor_radius, major_segments, LineColorRole::Primary);
            AppendCircle(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.major_radius - d.minor_radius, major_segments, LineColorRole::Primary);
            AppendCircle(e, {0.0f, 0.0f, d.minor_radius}, {1,0,0}, {0,1,0}, d.major_radius, major_segments, LineColorRole::Primary);
            AppendCircle(e, {0.0f, 0.0f, -d.minor_radius}, {1,0,0}, {0,1,0}, d.major_radius, major_segments, LineColorRole::Primary);

            for (uint32_t i = 0; i < section_count; ++i)
            {
                const float a = kTwoPi * float(i) / float(section_count);
                const float ca = std::cos(a);
                const float sa = std::sin(a);
                const math::Vector3f center{ca * d.major_radius, sa * d.major_radius, 0.0f};
                const math::Vector3f radial{ca, sa, 0.0f};
                AppendCircle(e, center, radial, {0.0f, 0.0f, 1.0f}, d.minor_radius, minor_segments, LineColorRole::Secondary);
            }
            return true;
        }

        bool AppendRotationRings(ShapeEmitter &e, const RotationRingsShapeDesc &d)
        {
            if (!IsPositive(d.radius) || !std::isfinite(d.sweep_angle_deg)
             || d.sweep_angle_deg <= 1e-4f || d.sweep_angle_deg > 360.0f + 1e-3f)
                return false;
            const uint32_t segments = ClampU32(d.segments, 8u, 256u);
            const bool full = std::fabs(d.sweep_angle_deg - 360.0f) <= 1e-3f;
            const float sweep = d.sweep_angle_deg * kPi / 180.0f;

            if (full)
            {
                AppendCircle(e, {0.0f, 0.0f, 0.0f}, {0,1,0}, {0,0,1}, d.radius, segments, LineColorRole::AxisX);
                AppendCircle(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,0,1}, d.radius, segments, LineColorRole::AxisY);
                AppendCircle(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.radius, segments, LineColorRole::AxisZ);
            }
            else
            {
                AppendArc(e, {0.0f, 0.0f, 0.0f}, {0,1,0}, {0,0,1}, d.radius, 0.0f, sweep, segments, LineColorRole::AxisX);
                AppendArc(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,0,1}, d.radius, 0.0f, sweep, segments, LineColorRole::AxisY);
                AppendArc(e, {0.0f, 0.0f, 0.0f}, {1,0,0}, {0,1,0}, d.radius, 0.0f, sweep, segments, LineColorRole::AxisZ);
            }
            return true;
        }

        bool AppendRetroCamera(ShapeEmitter &e, const RetroCameraShapeDesc &d)
        {
            if (!IsPositive(d.body_size)
             || !IsPositive(d.reel_radius_scale) || !IsPositive(d.reel_thickness_scale)
             || !IsPositive(d.reel_spacing_scale) || !IsPositive(d.lens_length_scale)
             || !IsPositive(d.lens_rear_radius_scale) || !IsPositive(d.lens_front_radius_scale))
                return false;

            const float s = d.body_size;
            const float body_w = s * 1.4f;
            const float body_h = s * 0.65f;
            const float body_d = s * 1.0f;

            BoxShapeDesc body;
            body.size = {body_w, body_h, body_d};
            if (!AppendBox(e, body))
                return false;

            const float reel_radius = s * d.reel_radius_scale;
            const float reel_half_thickness = s * d.reel_thickness_scale * 0.5f;
            const float reel_spacing = s * d.reel_spacing_scale;
            const float reel_y = body_h * 0.5f + reel_radius;

            CylinderShapeDesc reel;
            reel.radius = reel_radius;
            reel.half_height = reel_half_thickness;
            reel.segments = 24u;
            reel.vertical_lines = 4u;

            for (int i = 0; i < 2; ++i)
            {
                const float reel_z = (i == 0) ? (reel_spacing * 0.5f) : (-reel_spacing * 0.5f);
                const math::Matrix4f reel_matrix =
                    e.matrix
                    * math::TranslateMatrix(0.0f, reel_y, reel_z)
                    * math::AxisYRotate(kPi * 0.5f);
                ShapeEmitter reel_emitter{e.out, reel_matrix, LineColorRole::Secondary};
                if (!AppendCylinder(reel_emitter, reel))
                    return false;
            }

            TruncatedConeShapeDesc lens;
            lens.bottom_radius = s * d.lens_front_radius_scale;
            lens.top_radius = s * d.lens_rear_radius_scale;
            lens.height = s * d.lens_length_scale;
            lens.segments = 24u;
            lens.meridian_count = 4u;
            const math::Matrix4f lens_matrix =
                e.matrix * math::TranslateMatrix(0.0f, 0.0f, -body_d * 0.5f - lens.height * 0.5f);
            ShapeEmitter lens_emitter{e.out, lens_matrix, LineColorRole::Accent};
            if (!AppendTruncatedCone(lens_emitter, lens))
                return false;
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
                case LineShapeType::LineSegment:   return AppendLineSegment(e, params.line_segment);
                case LineShapeType::Ray:           return AppendRay(e, params.ray);
                case LineShapeType::Arrow:         return AppendArrow(e, params.arrow);
                case LineShapeType::DoubleArrow:   return AppendDoubleArrow(e, params.double_arrow);
                case LineShapeType::Circle:        return AppendCircleShape(e, params.circle);
                case LineShapeType::Arc:           return AppendArcShape(e, params.arc);
                case LineShapeType::Sector:        return AppendSectorShape(e, params.sector);
                case LineShapeType::Rectangle:     return AppendRectangle(e, params.rectangle);
                case LineShapeType::PlaneGrid:     return AppendPlaneGrid(e, params.plane_grid);
                case LineShapeType::TruncatedCone: return AppendTruncatedCone(e, params.truncated_cone);
                case LineShapeType::Pyramid:       return AppendPyramid(e, params.pyramid);
                case LineShapeType::TruncatedPyramid: return AppendTruncatedPyramid(e, params.truncated_pyramid);
                case LineShapeType::Cross:         return AppendCross(e, params.cross);
                case LineShapeType::Diamond:       return AppendDiamond(e, params.diamond);
                case LineShapeType::Marker:        return AppendMarker(e, params.marker);
                case LineShapeType::Polyline:      return AppendPolyline(e, params.polyline);
                case LineShapeType::PathArrow:     return AppendPathArrow(e, params.path_arrow);
                case LineShapeType::Torus:         return AppendTorus(e, params.torus);
                case LineShapeType::RotationRings: return AppendRotationRings(e, params.rotation_rings);
                case LineShapeType::RetroCamera:   return AppendRetroCamera(e, params.retro_camera);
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
