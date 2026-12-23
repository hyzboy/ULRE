#include <hgl/ecs/support/spline/SplineCurveCacheKey.h>
#include <hgl/util/hash/FNV1a.h>
#include <cmath>
#include <cstring>

namespace hgl::ecs::spline
{
    namespace
    {
        float Canon(float v)
        {
            return v == 0.0f ? 0.0f : v;
        }

        void Canon(math::Vector3f &v)
        {
            v.x = Canon(v.x);
            v.y = Canon(v.y);
            v.z = Canon(v.z);
        }

        bool Finite(const math::Vector3f &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        template<typename H>
        void AppendVec(H &h, const math::Vector3f &v)
        {
            h << v.x << v.y << v.z;
        }

        bool SameVec(const math::Vector3f &a, const math::Vector3f &b)
        {
            return a.x == b.x && a.y == b.y && a.z == b.z;
        }

        template<typename H>
        void AppendCurve(H &h, const curve::CurveData &c)
        {
            h << c.schema_version << static_cast<uint32_t>(c.kind) << static_cast<uint32_t>(c.space)
              << c.closed << c.explicit_keys << c.degree << c.source_flags
              << static_cast<uint32_t>(c.nodes.size()) << static_cast<uint32_t>(c.weights.size())
              << static_cast<uint32_t>(c.knots.size());
            for (const auto &node : c.nodes)
            {
                AppendVec(h, node.position);
                AppendVec(h, node.handle_in);
                AppendVec(h, node.handle_out);
                AppendVec(h, node.arrive_tangent);
                AppendVec(h, node.leave_tangent);
                h << static_cast<uint32_t>(node.interp) << node.key << node.attributes.width
                  << node.attributes.roll_rad;
                AppendVec(h, node.attributes.scale);
            }
            for (const float v : c.weights) h << v;
            for (const float v : c.knots) h << v;
        }

        bool SameCurve(const curve::CurveData &a, const curve::CurveData &b)
        {
            if (a.schema_version != b.schema_version || a.kind != b.kind || a.space != b.space
             || a.closed != b.closed || a.explicit_keys != b.explicit_keys || a.degree != b.degree
             || a.source_flags != b.source_flags || a.nodes.size() != b.nodes.size()
             || a.weights.size() != b.weights.size() || a.knots.size() != b.knots.size())
                return false;
            for (int i = 0; i < a.nodes.size(); ++i)
            {
                const auto &x = a.nodes[i];
                const auto &y = b.nodes[i];
                if (!SameVec(x.position, y.position) || !SameVec(x.handle_in, y.handle_in)
                 || !SameVec(x.handle_out, y.handle_out) || !SameVec(x.arrive_tangent, y.arrive_tangent)
                 || !SameVec(x.leave_tangent, y.leave_tangent) || x.interp != y.interp || x.key != y.key
                 || x.attributes.width != y.attributes.width || x.attributes.roll_rad != y.attributes.roll_rad
                 || !SameVec(x.attributes.scale, y.attributes.scale))
                    return false;
            }
            for (int i = 0; i < a.weights.size(); ++i) if (a.weights[i] != b.weights[i]) return false;
            for (int i = 0; i < a.knots.size(); ++i) if (a.knots[i] != b.knots[i]) return false;
            return true;
        }

        uint64_t PathHash(const curve::CurveData &c, const curve::CurveBakeOptions &o)
        {
            hash::FNV1aHasher64 h;
            AppendCurve(h, c);
            h << o.tolerance << o.max_segments << o.max_depth;
            uint64_t result = h;
            return result == 0u ? 1u : result;
        }
    }

    curve::CurveStatus MakeCanonicalCurveData(const curve::CurveData &source, CanonicalCurveData &out)
    {
        const curve::CurveStatus status = curve::ValidateCurve(source);
        if (status != curve::CurveStatus::Ok)
            return status;
        CanonicalCurveData c;
        c.value = source;
        for (auto &node : c.value.nodes)
        {
            Canon(node.position); Canon(node.handle_in); Canon(node.handle_out);
            Canon(node.arrive_tangent); Canon(node.leave_tangent);
            node.key = Canon(node.key);
            node.attributes.width = Canon(node.attributes.width);
            node.attributes.roll_rad = Canon(node.attributes.roll_rad);
            Canon(node.attributes.scale);
            node.id = 0u;
            node.handle_mode = curve::CurveHandleMode::Free;
            node.attributes.rotation_euler_deg = math::Vector3f(0.0f);
        }
        for (float &v : c.value.weights) v = Canon(v);
        for (float &v : c.value.knots) v = Canon(v);
        out.value = c.value;
        return curve::CurveStatus::Ok;
    }

    bool SplinePathKey::operator==(const SplinePathKey &other) const noexcept
    {
        return hash == other.hash && options.tolerance == other.options.tolerance
            && options.max_segments == other.options.max_segments && options.max_depth == other.options.max_depth
            && SameCurve(curve.value, other.curve.value);
    }

    bool SplineSectionKey::operator==(const SplineSectionKey &other) const noexcept
    {
        return hash == other.hash && path == other.path && mode == other.mode
            && section_count == other.section_count
            && frame_options.correct_closed_twist == other.frame_options.correct_closed_twist
            && SameVec(frame_options.initial_up, other.frame_options.initial_up)
            && SameVec(ribbon_up, other.ribbon_up);
    }

    curve::CurveStatus MakeSplinePathKey(const curve::CurveData &curve, const curve::CurveBakeOptions &options, SplinePathKey &out)
    {
        if (!std::isfinite(options.tolerance) || options.tolerance <= 0.0f
         || options.max_segments == 0u || options.max_depth == 0u)
            return curve::CurveStatus::ToleranceInvalid;
        CanonicalCurveData canonical;
        const curve::CurveStatus status = MakeCanonicalCurveData(curve, canonical);
        if (status != curve::CurveStatus::Ok)
            return status;
        SplinePathKey key;
        key.curve = canonical;
        key.options = options;
        key.options.tolerance = Canon(key.options.tolerance);
        key.hash = PathHash(key.curve.value, key.options);
        out = key;
        return curve::CurveStatus::Ok;
    }

    curve::CurveStatus MakeSplineSectionKey(const SplinePathKey &path,
                                           SplineBakeMode mode,
                                           uint32_t section_count,
                                           const curve::CurveFrameOptions &frame_options,
                                           const math::Vector3f &ribbon_up,
                                           SplineSectionKey &out)
    {
        if (section_count == 0u || (mode != SplineBakeMode::Curve3D && mode != SplineBakeMode::Ribbon2D))
            return curve::CurveStatus::InvalidParameter;
        if (!Finite(frame_options.initial_up) || !Finite(ribbon_up))
            return curve::CurveStatus::NonFinite;
        SplineSectionKey key;
        key.path = path;
        key.mode = mode;
        key.section_count = section_count;
        key.frame_options = frame_options;
        Canon(key.frame_options.initial_up);
        key.ribbon_up = ribbon_up;
        Canon(key.ribbon_up);
        hash::FNV1aHasher64 h;
        AppendCurve(h, path.curve.value);
        h << path.options.tolerance << path.options.max_segments << path.options.max_depth
          << static_cast<uint32_t>(mode) << section_count << key.frame_options.correct_closed_twist;
        AppendVec(h, key.frame_options.initial_up);
        AppendVec(h, key.ribbon_up);
        key.hash = static_cast<uint64_t>(h);
        if (key.hash == 0u) key.hash = 1u;
        out = key;
        return curve::CurveStatus::Ok;
    }
}
