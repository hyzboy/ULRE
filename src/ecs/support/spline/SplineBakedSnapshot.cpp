#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/util/hash/FNV1a.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>

namespace hgl::ecs
{
    namespace
    {
        bool IsFinite(const float value)
        {
            return std::isfinite(value) != 0;
        }

        bool IsFinite(const hgl::math::Vector3f &value)
        {
            return IsFinite(value.x) && IsFinite(value.y) && IsFinite(value.z);
        }

        bool ValidateForwardAxis(const hgl::curve::SplineForwardAxis axis)
        {
            return axis == hgl::curve::SplineForwardAxis::X
                || axis == hgl::curve::SplineForwardAxis::Y
                || axis == hgl::curve::SplineForwardAxis::Z;
        }

        bool ValidateRange(const float start, const float end)
        {
            return hgl::curve::ValidateSplineDeformRange(start, end);
        }

        struct BoundsAccumulator
        {
            bool initialized = false;
            hgl::math::Vector3f min{0.0f, 0.0f, 0.0f};
            hgl::math::Vector3f max{0.0f, 0.0f, 0.0f};

            void Add(const hgl::math::Vector3f &p)
            {
                if (!initialized)
                {
                    min = p;
                    max = p;
                    initialized = true;
                    return;
                }
                if (p.x < min.x) min.x = p.x;
                if (p.y < min.y) min.y = p.y;
                if (p.z < min.z) min.z = p.z;
                if (p.x > max.x) max.x = p.x;
                if (p.y > max.y) max.y = p.y;
                if (p.z > max.z) max.z = p.z;
            }
        };

        void ExpandFrameBounds(BoundsAccumulator &bounds,
                               const hgl::math::Vector3f &position,
                               const hgl::math::Vector3f &normal,
                               const hgl::math::Vector3f &binormal,
                               const hgl::math::Vector3f &scale,
                               const float width,
                               const hgl::curve::SplineForwardAxis axis,
                               const hgl::math::Vector3f &local_min,
                               const hgl::math::Vector3f &local_max)
        {
            float n_min = 0.0f;
            float n_max = 0.0f;
            float b_min = 0.0f;
            float b_max = 0.0f;
            float n_scale = 1.0f;
            float b_scale = 1.0f;

            switch (axis)
            {
                case hgl::curve::SplineForwardAxis::X:
                    n_min = local_min.y;
                    n_max = local_max.y;
                    b_min = -local_max.z;
                    b_max = -local_min.z;
                    n_scale = scale.y;
                    b_scale = scale.z;
                    break;
                case hgl::curve::SplineForwardAxis::Z:
                    n_min = local_min.x;
                    n_max = local_max.x;
                    b_min = -local_max.y;
                    b_max = -local_min.y;
                    n_scale = scale.x;
                    b_scale = scale.y;
                    break;
                case hgl::curve::SplineForwardAxis::Y:
                default:
                    n_min = local_min.x;
                    n_max = local_max.x;
                    b_min = local_min.z;
                    b_max = local_max.z;
                    n_scale = scale.x;
                    b_scale = scale.z;
                    break;
            }

            const float n_values[2] = {n_min, n_max};
            const float b_values[2] = {b_min, b_max};
            for (int ni = 0; ni < 2; ++ni)
            {
                for (int bi = 0; bi < 2; ++bi)
                {
                    const float n_offset = n_values[ni] * n_scale * width;
                    const float b_offset = b_values[bi] * b_scale;
                    bounds.Add(hgl::math::Vector3f(
                        position.x + normal.x * n_offset + binormal.x * b_offset,
                        position.y + normal.y * n_offset + binormal.y * b_offset,
                        position.z + normal.z * n_offset + binormal.z * b_offset));
                }
            }
        }

        SplineMeshStatusReason BuildLocalSections(
            const SplineMeshComponent &component,
            hgl::ValueArray<hgl::curve::SplineMeshSection> &out_sections)
        {
            if (component.curve.nodes.IsEmpty())
                return SplineMeshStatusReason::EmptyCurve;

            if (component.bake_mode == SplineBakeMode::Ribbon2D)
            {
                if (component.curve.space != hgl::curve::CurveSpace::Curve2D)
                    return SplineMeshStatusReason::InvalidCurve;
            }
            else if (component.curve.space != hgl::curve::CurveSpace::Curve3D)
            {
                return SplineMeshStatusReason::InvalidCurve;
            }

            hgl::curve::CurvePath path;
            if (hgl::curve::BakeCurvePath(component.curve, component.bake_options, path) != hgl::curve::CurveStatus::Ok)
                return SplineMeshStatusReason::InvalidCurve;

            hgl::curve::CurveArray<hgl::curve::SplineMeshSection> sections;
            hgl::curve::CurveStatus status = hgl::curve::CurveStatus::InvalidParameter;
            if (component.bake_mode == SplineBakeMode::Ribbon2D)
            {
                status = hgl::curve::BuildSplineRibbon2DSections(component.curve, path,
                                                                 component.section_count,
                                                                 component.ribbon_up,
                                                                 sections);
            }
            else
            {
                status = hgl::curve::BuildSplineMeshSections(component.curve, path,
                                                             component.section_count,
                                                             component.frame_options,
                                                             sections);
            }
            if (status != hgl::curve::CurveStatus::Ok || sections.IsEmpty())
                return SplineMeshStatusReason::InvalidSections;

            out_sections = sections;
            return SplineMeshStatusReason::None;
        }
    }

    bool ValidateSplineInstanceTransform(const glm::mat4 &matrix,
                                         glm::mat3 *out_rotation,
                                         float *out_scale)
    {
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                if (!IsFinite(matrix[column][row]))
                    return false;
        if (std::fabs(matrix[0][3]) > 1e-5f || std::fabs(matrix[1][3]) > 1e-5f
            || std::fabs(matrix[2][3]) > 1e-5f || std::fabs(matrix[3][3] - 1.0f) > 1e-5f)
            return false;

        const glm::vec3 c0(matrix[0]);
        const glm::vec3 c1(matrix[1]);
        const glm::vec3 c2(matrix[2]);
        const float l0 = glm::length(c0);
        const float l1 = glm::length(c1);
        const float l2 = glm::length(c2);
        if (l0 <= 1e-6f || l1 <= 1e-6f || l2 <= 1e-6f)
            return false;

        const float max_scale = l0 > l1 ? (l0 > l2 ? l0 : l2) : (l1 > l2 ? l1 : l2);
        const float tolerance = max_scale * 1e-4f;
        if (std::fabs(l0 - l1) > tolerance || std::fabs(l0 - l2) > tolerance
            || std::fabs(l1 - l2) > tolerance)
            return false;
        if (std::fabs(glm::dot(c0, c1)) > tolerance * l0
            || std::fabs(glm::dot(c0, c2)) > tolerance * l0
            || std::fabs(glm::dot(c1, c2)) > tolerance * l1)
            return false;

        if (out_rotation)
            *out_rotation = glm::mat3(c0 / l0, c1 / l1, c2 / l2);
        if (glm::determinant(glm::mat3(c0, c1, c2)) <= 0.0f)
            return false;
        if (out_scale)
            *out_scale = (l0 + l1 + l2) / 3.0f;
        return true;
    }

    bool SplineLocalCacheKey::operator==(const SplineLocalCacheKey &other) const noexcept
    {
        return hash == other.hash && section_key == other.section_key;
    }

    SplineMeshStatusReason MakeSplineLocalCacheKey(const SplineMeshComponent &component,
                                                   SplineLocalCacheKey &out_key)
    {
        out_key = {};
        if (component.section_count == 0u || component.section_count > 100000u)
            return SplineMeshStatusReason::InvalidSections;
        if (component.curve.nodes.IsEmpty())
            return SplineMeshStatusReason::EmptyCurve;
        if (component.bake_mode == SplineBakeMode::Ribbon2D)
        {
            if (component.curve.space != hgl::curve::CurveSpace::Curve2D)
                return SplineMeshStatusReason::InvalidCurve;
        }
        else if (component.curve.space != hgl::curve::CurveSpace::Curve3D)
        {
            return SplineMeshStatusReason::InvalidCurve;
        }

        spline::SplinePathKey path_key{};
        if (spline::MakeSplinePathKey(component.curve, component.bake_options, path_key)
            != hgl::curve::CurveStatus::Ok)
            return SplineMeshStatusReason::InvalidCurve;
        spline::SplineSectionKey section_key{};
        if (spline::MakeSplineSectionKey(path_key,
                                         component.bake_mode, component.section_count,
                                         component.frame_options, component.ribbon_up,
                                         section_key) != hgl::curve::CurveStatus::Ok)
            return SplineMeshStatusReason::InvalidCurve;

        out_key.section_key = section_key;
        out_key.hash = section_key.hash == 0u ? 1u : section_key.hash;
        return SplineMeshStatusReason::None;
    }

    SplineMeshStatusReason BakeSplineLocalSnapshot(const SplineMeshComponent &component,
                                                   const uint64_t serial,
                                                   SplineLocalCurveSnapshot &out_snapshot)
    {
        out_snapshot = {};
        out_snapshot.cpu_revision = component.requested_revision;
        out_snapshot.serial = serial;
        if (!component.enabled)
        {
            out_snapshot.status_reason = SplineMeshStatusReason::Disabled;
            return SplineMeshStatusReason::Disabled;
        }

        SplineLocalCacheKey key{};
        const SplineMeshStatusReason key_reason = MakeSplineLocalCacheKey(component, key);
        if (key_reason != SplineMeshStatusReason::None)
        {
            out_snapshot.status_reason = key_reason;
            return key_reason;
        }

        hgl::ValueArray<hgl::curve::SplineMeshSection> sections;
        const SplineMeshStatusReason reason = BuildLocalSections(component, sections);
        if (reason != SplineMeshStatusReason::None)
        {
            out_snapshot.status_reason = reason;
            return reason;
        }

        out_snapshot.sections = sections;
        out_snapshot.section_count = component.section_count;
        out_snapshot.valid = true;
        out_snapshot.drawable = true;
        out_snapshot.status_reason = SplineMeshStatusReason::None;
        return SplineMeshStatusReason::None;
    }

    SplineMeshStatusReason BuildSplineMappingBinding(const SplineLocalCurveSnapshot &curve,
                                                     const SplineBakeMode mode,
                                                     const curve::SplineForwardAxis forward_axis,
                                                     const float range_start, const float range_end,
                                                     const hgl::math::Vector3f &source_bounds_min,
                                                     const hgl::math::Vector3f &source_bounds_max,
                                                     SplineMappingBinding &out_binding)
    {
        out_binding = {};
        out_binding.forward_axis = forward_axis;
        out_binding.range_start = range_start;
        out_binding.range_end = range_end;
        out_binding.source_bounds_min = source_bounds_min;
        out_binding.source_bounds_max = source_bounds_max;

        if (!curve.valid || curve.sections.IsEmpty())
        {
            out_binding.status_reason = SplineMeshStatusReason::InvalidCurve;
            return out_binding.status_reason;
        }
        if (!ValidateRange(range_start, range_end))
        {
            out_binding.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
            return out_binding.status_reason;
        }
        if (!ValidateForwardAxis(forward_axis))
        {
            out_binding.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
            return out_binding.status_reason;
        }
        if (mode == SplineBakeMode::Ribbon2D && forward_axis != curve::SplineForwardAxis::Y)
        {
            out_binding.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
            return out_binding.status_reason;
        }
        if (!IsFinite(source_bounds_min) || !IsFinite(source_bounds_max))
        {
            out_binding.status_reason = SplineMeshStatusReason::InvalidSections;
            return out_binding.status_reason;
        }

        curve::SplineDeformParams params{};
        params.forward_axis = forward_axis;
        params.range_start = range_start;
        params.range_end = range_end;
        switch (forward_axis)
        {
            case curve::SplineForwardAxis::X:
                params.local_axis_min = source_bounds_min.x;
                params.local_axis_max = source_bounds_max.x;
                break;
            case curve::SplineForwardAxis::Z:
                params.local_axis_min = source_bounds_min.z;
                params.local_axis_max = source_bounds_max.z;
                break;
            case curve::SplineForwardAxis::Y:
            default:
                params.local_axis_min = source_bounds_min.y;
                params.local_axis_max = source_bounds_max.y;
                break;
        }
        if (!(params.local_axis_max > params.local_axis_min)
            || !IsFinite(params.local_axis_min) || !IsFinite(params.local_axis_max))
        {
            out_binding.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
            return out_binding.status_reason;
        }
        out_binding.deform_params = params;

        BoundsAccumulator bounds;
        for (int i = 0; i < curve.sections.GetCount(); ++i)
        {
            const curve::SplineMeshSection &s = curve.sections[i];
            ExpandFrameBounds(bounds, s.start_position, s.start_normal, s.start_binormal,
                              s.start_scale, s.start_width, forward_axis,
                              source_bounds_min, source_bounds_max);
            ExpandFrameBounds(bounds, s.end_position, s.end_normal, s.end_binormal,
                              s.end_scale, s.end_width, forward_axis,
                              source_bounds_min, source_bounds_max);
        }
        if (bounds.initialized)
        {
            out_binding.has_bounds = true;
            out_binding.bounds_min = bounds.min;
            out_binding.bounds_max = bounds.max;
        }
        out_binding.valid = true;
        out_binding.status_reason = SplineMeshStatusReason::None;
        return SplineMeshStatusReason::None;
    }

    SplineMeshStatusReason BuildSplineInstanceBinding(const SplineLocalCurveSnapshot *curve,
                                                      const SplineMappingBinding &mapping,
                                                      const glm::mat4 &local_transform,
                                                      SplineInstanceBinding &out_binding)
    {
        out_binding = {};
        if (!curve || !curve->valid || !mapping.valid)
        {
            out_binding.status_reason = mapping.status_reason != SplineMeshStatusReason::None
                ? mapping.status_reason
                : SplineMeshStatusReason::InvalidCurve;
            return out_binding.status_reason;
        }
        glm::mat3 rotation(1.0f);
        float scale = 1.0f;
        if (!ValidateSplineInstanceTransform(local_transform, &rotation, &scale))
        {
            out_binding.status_reason = SplineMeshStatusReason::UnsupportedTransform;
            return out_binding.status_reason;
        }
        out_binding.valid = true;
        out_binding.status_reason = SplineMeshStatusReason::None;
        out_binding.curve = curve;
        out_binding.local_transform = local_transform;
        out_binding.mapping = mapping;
        return SplineMeshStatusReason::None;
    }

}
