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

        bool ValidateTransform(const glm::mat4 &matrix, glm::mat3 &out_rotation, float &out_scale)
        {
            const glm::vec3 c0(matrix[0]);
            const glm::vec3 c1(matrix[1]);
            const glm::vec3 c2(matrix[2]);
            if (!IsFinite(c0.x) || !IsFinite(c0.y) || !IsFinite(c0.z)
             || !IsFinite(c1.x) || !IsFinite(c1.y) || !IsFinite(c1.z)
             || !IsFinite(c2.x) || !IsFinite(c2.y) || !IsFinite(c2.z)
             || !IsFinite(matrix[3].x) || !IsFinite(matrix[3].y) || !IsFinite(matrix[3].z))
                return false;

            const float l0 = glm::length(c0);
            const float l1 = glm::length(c1);
            const float l2 = glm::length(c2);
            if (l0 <= 1e-6f || l1 <= 1e-6f || l2 <= 1e-6f)
                return false;

            const float max_scale = l0 > l1 ? (l0 > l2 ? l0 : l2) : (l1 > l2 ? l1 : l2);
            const float tolerance = max_scale * 1e-4f;
            if (std::fabs(l0 - l1) > tolerance || std::fabs(l0 - l2) > tolerance)
                return false;

            out_rotation = glm::mat3(c0 / l0, c1 / l1, c2 / l2);
            if (glm::determinant(out_rotation) <= 0.0f)
                return false;

            out_scale = (l0 + l1 + l2) / 3.0f;
            return true;
        }

        bool TransformSection(hgl::curve::SplineMeshSection &section,
                              const glm::mat4 &matrix,
                              const glm::mat3 &rotation,
                              const float scale)
        {
            const auto position = [&matrix](const hgl::math::Vector3f &p, hgl::math::Vector3f &out)
            {
                const glm::vec4 v = matrix * glm::vec4(p.x, p.y, p.z, 1.0f);
                out = hgl::math::Vector3f(v.x, v.y, v.z);
            };
            const auto direction = [&rotation](const hgl::math::Vector3f &v, hgl::math::Vector3f &out)
            {
                const glm::vec3 d = rotation * glm::vec3(v.x, v.y, v.z);
                const float length = glm::length(d);
                if (length > 1e-8f)
                    out = hgl::math::Vector3f(d.x / length, d.y / length, d.z / length);
                else
                    out = v;
            };

            position(section.start_position, section.start_position);
            position(section.end_position, section.end_position);

            direction(section.start_tangent, section.start_tangent);
            direction(section.end_tangent, section.end_tangent);
            direction(section.start_normal, section.start_normal);
            direction(section.end_normal, section.end_normal);
            direction(section.start_binormal, section.start_binormal);
            direction(section.end_binormal, section.end_binormal);

            section.start_scale *= scale;
            section.end_scale *= scale;
            return IsFinite(section.start_position) && IsFinite(section.end_position)
                && IsFinite(section.start_scale) && IsFinite(section.end_scale);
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

        hgl::curve::SplineDeformParams MakeDeformParams(const SplineMeshComponent &component,
                                                         const hgl::math::Vector3f &local_min,
                                                         const hgl::math::Vector3f &local_max)
        {
            hgl::curve::SplineDeformParams params{};
            params.forward_axis = component.forward_axis;
            params.range_start = component.range_start;
            params.range_end = component.range_end;
            switch (component.forward_axis)
            {
                case hgl::curve::SplineForwardAxis::X:
                    params.local_axis_min = local_min.x;
                    params.local_axis_max = local_max.x;
                    break;
                case hgl::curve::SplineForwardAxis::Z:
                    params.local_axis_min = local_min.z;
                    params.local_axis_max = local_max.z;
                    break;
                case hgl::curve::SplineForwardAxis::Y:
                default:
                    params.local_axis_min = local_min.y;
                    params.local_axis_max = local_max.y;
                    break;
            }
            return params;
        }

        SplineMeshStatusReason ValidateCommon(const SplineMeshComponent &component,
                                               const hgl::math::Vector3f &source_min,
                                               const hgl::math::Vector3f &source_max,
                                               SplineBakedSnapshot &out)
        {
            out = {};
            out.cpu_revision = component.requested_revision;
            out.deform_params.forward_axis = component.forward_axis;
            out.deform_params.range_start = component.range_start;
            out.deform_params.range_end = component.range_end;

            if (component.section_count == 0u || component.section_count > 100000u
             || !ValidateRange(component.range_start, component.range_end))
            {
                out.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
                return SplineMeshStatusReason::InvalidForwardAxis;
            }
            if (!ValidateForwardAxis(component.forward_axis))
            {
                out.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
                return SplineMeshStatusReason::InvalidForwardAxis;
            }
            if (component.bake_mode == SplineBakeMode::Ribbon2D
             && component.forward_axis != hgl::curve::SplineForwardAxis::Y)
            {
                out.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
                return SplineMeshStatusReason::InvalidForwardAxis;
            }
            if (!IsFinite(source_min) || !IsFinite(source_max))
            {
                out.status_reason = SplineMeshStatusReason::InvalidSections;
                return SplineMeshStatusReason::InvalidSections;
            }

            const hgl::curve::SplineDeformParams params = MakeDeformParams(component, source_min, source_max);
            if (!(params.local_axis_max > params.local_axis_min)
             || !IsFinite(params.local_axis_min) || !IsFinite(params.local_axis_max))
            {
                out.status_reason = SplineMeshStatusReason::InvalidForwardAxis;
                return SplineMeshStatusReason::InvalidForwardAxis;
            }
            out.deform_params = params;
            return SplineMeshStatusReason::None;
        }

        SplineMeshStatusReason BakeSections(const SplineMeshComponent &component,
                                            const glm::mat4 &world_transform,
                                            const hgl::math::Vector3f &source_min,
                                            const hgl::math::Vector3f &source_max,
                                            hgl::ValueArray<hgl::curve::SplineMeshSection> &out_sections,
                                            hgl::curve::SplineDeformParams &out_params,
                                            hgl::ValueArray<hgl::curve::SplineMeshSection> *out_local_sections = nullptr)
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

            glm::mat3 rotation{};
            float scale = 1.0f;
            if (!ValidateTransform(world_transform, rotation, scale))
                return SplineMeshStatusReason::UnsupportedTransform;

            if (out_local_sections)
                *out_local_sections = sections;

            for (int i = 0; i < sections.GetCount(); ++i)
            {
                if (!TransformSection(sections[i], world_transform, rotation, scale))
                    return SplineMeshStatusReason::InvalidSections;
            }

            out_sections = sections;
            out_params = MakeDeformParams(component, source_min, source_max);
            return SplineMeshStatusReason::None;
        }

        SplineMeshStatusReason BakeSingle(const SplineMeshComponent &component,
                                          const glm::mat4 &world_transform,
                                          const hgl::math::Vector3f &source_min,
                                          const hgl::math::Vector3f &source_max,
                                          const uint64_t serial,
                                          SplineBakedSnapshot &out)
        {
            SplineMeshStatusReason reason = ValidateCommon(component, source_min, source_max, out);
            if (reason != SplineMeshStatusReason::None)
                return reason;

            hgl::ValueArray<hgl::curve::SplineMeshSection> sections;
            hgl::ValueArray<hgl::curve::SplineMeshSection> local_sections;
            hgl::curve::SplineDeformParams params{};
            reason = BakeSections(component, world_transform, source_min, source_max,
                                  sections, params, &local_sections);
            if (reason != SplineMeshStatusReason::None)
                return reason;

            out.sections = sections;
            out.local_sections = local_sections;
            out.has_source_bounds = true;
            out.source_bounds_min = source_min;
            out.source_bounds_max = source_max;
            out.deform_params = params;
            out.section_count = component.section_count;
            out.instance_count = 1u;
            out.serial = serial;
            out.valid = true;
            out.drawable = true;

            BoundsAccumulator bounds;
            for (int i = 0; i < out.sections.GetCount(); ++i)
            {
                const hgl::curve::SplineMeshSection &s = out.sections[i];
                ExpandFrameBounds(bounds, s.start_position, s.start_normal, s.start_binormal,
                                  s.start_scale, s.start_width, component.forward_axis, source_min, source_max);
                ExpandFrameBounds(bounds, s.end_position, s.end_normal, s.end_binormal,
                                  s.end_scale, s.end_width, component.forward_axis, source_min, source_max);
            }
            if (bounds.initialized)
            {
                out.has_bounds = true;
                out.bounds_min = bounds.min;
                out.bounds_max = bounds.max;
            }
            return SplineMeshStatusReason::None;
        }
    }

    bool SplineLocalCacheKey::operator==(const SplineLocalCacheKey &other) const noexcept
    {
        return hash == other.hash
            && section_key == other.section_key
            && forward_axis == other.forward_axis
            && range_start == other.range_start && range_end == other.range_end
            && source_bounds_min.x == other.source_bounds_min.x
            && source_bounds_min.y == other.source_bounds_min.y
            && source_bounds_min.z == other.source_bounds_min.z
            && source_bounds_max.x == other.source_bounds_max.x
            && source_bounds_max.y == other.source_bounds_max.y
            && source_bounds_max.z == other.source_bounds_max.z;
    }

    SplineMeshStatusReason MakeSplineLocalCacheKey(const SplineMeshComponent &component,
                                                   const hgl::math::Vector3f &source_bounds_min,
                                                   const hgl::math::Vector3f &source_bounds_max,
                                                   SplineLocalCacheKey &out_key)
    {
        out_key = {};
        SplineBakedSnapshot validation{};
        const SplineMeshStatusReason common = ValidateCommon(component, source_bounds_min, source_bounds_max, validation);
        if (common != SplineMeshStatusReason::None)
            return common;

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

        SplineLocalCacheKey key{};
        key.section_key = section_key;
        key.forward_axis = component.forward_axis;
        key.range_start = component.range_start;
        key.range_end = component.range_end;
        key.source_bounds_min = source_bounds_min;
        key.source_bounds_max = source_bounds_max;

        hgl::hash::FNV1aHasher64 hasher(section_key.hash);
        hasher << static_cast<uint32_t>(component.forward_axis)
               << component.range_start << component.range_end;
        hasher << source_bounds_min.x << source_bounds_min.y << source_bounds_min.z;
        hasher << source_bounds_max.x << source_bounds_max.y << source_bounds_max.z;
        key.hash = static_cast<uint64_t>(hasher);
        if (key.hash == 0u)
            key.hash = 1u;
        out_key = key;
        return SplineMeshStatusReason::None;
    }

    SplineMeshStatusReason BakeSplineLocalSnapshot(const SplineMeshComponent &component,
                                                   const hgl::math::Vector3f &source_bounds_min,
                                                   const hgl::math::Vector3f &source_bounds_max,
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

        SplineBakedSnapshot validation{};
        const SplineMeshStatusReason common = ValidateCommon(component, source_bounds_min, source_bounds_max, validation);
        if (common != SplineMeshStatusReason::None)
        {
            out_snapshot.status_reason = common;
            return common;
        }

        hgl::ValueArray<hgl::curve::SplineMeshSection> sections;
        hgl::curve::SplineDeformParams params{};
        const SplineMeshStatusReason reason = BakeSections(component, glm::mat4(1.0f),
                                                           source_bounds_min, source_bounds_max,
                                                           sections, params);
        if (reason != SplineMeshStatusReason::None)
        {
            out_snapshot.status_reason = reason;
            return reason;
        }

        out_snapshot.sections = sections;
        out_snapshot.deform_params = params;
        out_snapshot.has_source_bounds = true;
        out_snapshot.source_bounds_min = source_bounds_min;
        out_snapshot.source_bounds_max = source_bounds_max;
        out_snapshot.section_count = component.section_count;
        out_snapshot.valid = true;
        out_snapshot.drawable = true;
        out_snapshot.status_reason = SplineMeshStatusReason::None;

        BoundsAccumulator bounds;
        for (int i = 0; i < out_snapshot.sections.GetCount(); ++i)
        {
            const hgl::curve::SplineMeshSection &s = out_snapshot.sections[i];
            ExpandFrameBounds(bounds, s.start_position, s.start_normal, s.start_binormal,
                              s.start_scale, s.start_width, component.forward_axis,
                              source_bounds_min, source_bounds_max);
            ExpandFrameBounds(bounds, s.end_position, s.end_normal, s.end_binormal,
                              s.end_scale, s.end_width, component.forward_axis,
                              source_bounds_min, source_bounds_max);
        }
        if (bounds.initialized)
        {
            out_snapshot.has_bounds = true;
            out_snapshot.bounds_min = bounds.min;
            out_snapshot.bounds_max = bounds.max;
        }
        return SplineMeshStatusReason::None;
    }

    SplineMeshStatusReason BakeSplineSnapshot(const SplineMeshComponent &component,
                                               const glm::mat4 &world_transform,
                                               const hgl::math::Vector3f &source_bounds_min,
                                               const hgl::math::Vector3f &source_bounds_max,
                                               const uint64_t serial,
                                               SplineBakedSnapshot &out_snapshot)
    {
        if (!component.enabled)
        {
            out_snapshot = {};
            out_snapshot.cpu_revision = component.requested_revision;
            out_snapshot.status_reason = SplineMeshStatusReason::Disabled;
            return SplineMeshStatusReason::Disabled;
        }
        const SplineMeshStatusReason reason = BakeSingle(component, world_transform,
                                                        source_bounds_min, source_bounds_max,
                                                        serial, out_snapshot);
        if (reason != SplineMeshStatusReason::None)
        {
            out_snapshot.valid = false;
            out_snapshot.drawable = false;
            out_snapshot.status_reason = reason;
            out_snapshot.serial = serial;
        }
        return reason;
    }

    SplineMeshStatusReason BakeSplineSnapshot(const InstancedSplineMeshComponent &component,
                                               const glm::mat4 &world_transform,
                                               const hgl::math::Vector3f &source_bounds_min,
                                               const hgl::math::Vector3f &source_bounds_max,
                                               const uint64_t serial,
                                               SplineBakedSnapshot &out_snapshot)
    {
        out_snapshot = {};
        out_snapshot.cpu_revision = component.requested_revision;
        if (!component.enabled)
        {
            out_snapshot.status_reason = SplineMeshStatusReason::Disabled;
            out_snapshot.serial = serial;
            return SplineMeshStatusReason::Disabled;
        }
        if (component.instances.IsEmpty())
        {
            out_snapshot.status_reason = SplineMeshStatusReason::EmptyCurve;
            out_snapshot.serial = serial;
            return SplineMeshStatusReason::EmptyCurve;
        }

        SplineMeshComponent batch_view;
        batch_view.primitive_handle = component.primitive_handle;
        batch_view.source_uri = component.source_uri;
        batch_view.bake_mode = component.bake_mode;
        batch_view.forward_axis = component.forward_axis;
        batch_view.section_count = component.section_count;
        batch_view.frame_options = component.frame_options;
        batch_view.ribbon_up = component.ribbon_up;
        batch_view.bake_options = component.bake_options;
        batch_view.range_start = component.range_start;
        batch_view.range_end = component.range_end;
        batch_view.enabled = true;

        const SplineMeshStatusReason common_reason = ValidateCommon(batch_view, source_bounds_min, source_bounds_max, out_snapshot);
        if (common_reason != SplineMeshStatusReason::None)
        {
            out_snapshot.valid = false;
            out_snapshot.drawable = false;
            out_snapshot.status_reason = common_reason;
            out_snapshot.serial = serial;
            return common_reason;
        }

        hgl::ValueArray<hgl::curve::SplineMeshSection> flat_sections;
        hgl::ValueArray<hgl::curve::SplineMeshSection> local_flat_sections;
        hgl::curve::SplineDeformParams params{};
        hgl::curve::SplineDeformParams out_params{};
        bool params_set = false;
        const int instance_count = component.instances.GetCount();
        for (int ii = 0; ii < instance_count; ++ii)
        {
            const SplineInstanceItem *item = component.instances[ii];
            if (!item)
            {
                out_snapshot.valid = false;
                out_snapshot.drawable = false;
                out_snapshot.status_reason = SplineMeshStatusReason::InvalidCurve;
                out_snapshot.serial = serial;
                return SplineMeshStatusReason::InvalidCurve;
            }
            SplineMeshComponent item_view = batch_view;
            item_view.curve = item->curve;

            hgl::ValueArray<hgl::curve::SplineMeshSection> item_sections;
            hgl::ValueArray<hgl::curve::SplineMeshSection> item_local_sections;
            const SplineMeshStatusReason reason = BakeSections(item_view, world_transform,
                                                               source_bounds_min, source_bounds_max,
                                                               item_sections, params, &item_local_sections);
            if (reason != SplineMeshStatusReason::None)
            {
                out_snapshot.valid = false;
                out_snapshot.drawable = false;
                out_snapshot.status_reason = reason;
                out_snapshot.serial = serial;
                return reason;
            }
            if (item_sections.GetCount() != static_cast<int>(component.section_count))
            {
                out_snapshot.valid = false;
                out_snapshot.drawable = false;
                out_snapshot.status_reason = SplineMeshStatusReason::InvalidSections;
                out_snapshot.serial = serial;
                return SplineMeshStatusReason::InvalidSections;
            }
            if (!params_set)
            {
                out_params = params;
                params_set = true;
            }
            for (int si = 0; si < item_sections.GetCount(); ++si)
            {
                flat_sections.Add(item_sections[si]);
                local_flat_sections.Add(item_local_sections[si]);
            }
        }

        out_snapshot.sections = flat_sections;
        out_snapshot.local_sections = local_flat_sections;
        out_snapshot.has_source_bounds = true;
        out_snapshot.source_bounds_min = source_bounds_min;
        out_snapshot.source_bounds_max = source_bounds_max;
        out_snapshot.deform_params = out_params;
        out_snapshot.section_count = component.section_count;
        out_snapshot.instance_count = static_cast<uint32_t>(instance_count);
        out_snapshot.serial = serial;
        out_snapshot.valid = true;
        out_snapshot.drawable = true;
        out_snapshot.status_reason = SplineMeshStatusReason::None;

        BoundsAccumulator bounds;
        for (int i = 0; i < out_snapshot.sections.GetCount(); ++i)
        {
            const hgl::curve::SplineMeshSection &s = out_snapshot.sections[i];
            ExpandFrameBounds(bounds, s.start_position, s.start_normal, s.start_binormal,
                              s.start_scale, s.start_width, component.forward_axis, source_bounds_min, source_bounds_max);
            ExpandFrameBounds(bounds, s.end_position, s.end_normal, s.end_binormal,
                              s.end_scale, s.end_width, component.forward_axis, source_bounds_min, source_bounds_max);
        }
        if (bounds.initialized)
        {
            out_snapshot.has_bounds = true;
            out_snapshot.bounds_min = bounds.min;
            out_snapshot.bounds_max = bounds.max;
        }
        return SplineMeshStatusReason::None;
    }
}
