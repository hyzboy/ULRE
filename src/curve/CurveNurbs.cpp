#include "CurveInternal.h"

namespace hgl::curve
{
    namespace
    {
        struct Vec4
        {
            float x = 0.0f;
            float y = 0.0f;
            float z = 0.0f;
            float w = 0.0f;
        };

        Vec4 Add4(const Vec4 &a, const Vec4 &b)
        {
            return Vec4{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
        }

        Vec4 Sub4(const Vec4 &a, const Vec4 &b)
        {
            return Vec4{a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w};
        }

        Vec4 Mul4(const Vec4 &a, const float s)
        {
            return Vec4{a.x * s, a.y * s, a.z * s, a.w * s};
        }

        Vec4 Lerp4(const Vec4 &a, const Vec4 &b, const float t)
        {
            return Vec4{
                a.x + (b.x - a.x) * t,
                a.y + (b.y - a.y) * t,
                a.z + (b.z - a.z) * t,
                a.w + (b.w - a.w) * t};
        }

        bool EvaluateHomogeneousDeBoor(const Vec4 *ctrl,
                                       const uint32_t control_count,
                                       const uint32_t degree,
                                       const float *knots,
                                       const float u,
                                       Vec4 &out)
        {
            if (!ctrl || !knots || control_count == 0 || degree >= control_count || degree + 1 > kCurveMaxDegree + 2)
                return false;
            if (degree >= 64u + 2u)
                return false;

            const uint32_t last_span = control_count - 1u;
            uint32_t span = last_span;
            if (u < knots[control_count])
            {
                uint32_t low = degree;
                uint32_t high = control_count;
                while (low + 1u < high)
                {
                    const uint32_t mid = (low + high) / 2u;
                    if (u < knots[mid])
                        high = mid;
                    else
                        low = mid;
                }
                span = low;
                if (span < degree)
                    span = degree;
                if (span > last_span)
                    span = last_span;
            }

            Vec4 d[kCurveMaxDegree + 4];
            for (uint32_t j = 0; j <= degree; ++j)
                d[j] = ctrl[span - degree + j];

            for (uint32_t r = 1; r <= degree; ++r)
            {
                for (uint32_t j = degree; j >= r; --j)
                {
                    const uint32_t i = span - degree + j;
                    const float denom = knots[i + degree - r + 1u] - knots[i];
                    const float alpha = denom > 1e-30f ? (u - knots[i]) / denom : 0.0f;
                    d[j] = Lerp4(d[j - 1u], d[j], alpha);
                }
            }
            out = d[degree];
            return true;
        }

        Vec4 Homogeneous(const CurveNode &node, const float weight)
        {
            return Vec4{node.position.x * weight, node.position.y * weight, node.position.z * weight, weight};
        }

        // 开放：H=原始控制点；闭合：周期均匀节点按前 p 个控制点回绕扩展。
        uint32_t BuildHomogeneous(const CurveData &curve, Vec4 *out_ctrl, const uint32_t capacity)
        {
            const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
            const uint32_t p = curve.degree;
            if (!curve.closed)
            {
                if (n > capacity)
                    return 0;
                for (uint32_t i = 0; i < n; ++i)
                    out_ctrl[i] = Homogeneous(curve.nodes[static_cast<int>(i)], curve.weights[static_cast<int>(i)]);
                return n;
            }

            const uint32_t ext = n + p;
            if (ext > capacity)
                return 0;
            for (uint32_t i = 0; i < ext; ++i)
            {
                const uint32_t src = i % n;
                out_ctrl[i] = Homogeneous(curve.nodes[static_cast<int>(src)], curve.weights[static_cast<int>(src)]);
            }
            return ext;
        }
    }

    bool BuildNurbsKnots(const uint32_t control_count,
                         const uint32_t degree,
                         const bool closed,
                         ValueArray<float> &out_knots)
    {
        out_knots.Clear();
        if (control_count < 2u || control_count > kCurveMaxNodes || degree == 0 || degree > kCurveMaxDegree)
            return false;
        if (!closed && control_count < degree + 1u)
            return false;
        if (closed && control_count < 2u)
            return false;

        if (closed)
        {
            // Ne = N + p 个扩展控制点，节点 0..N+2p；曲线域 [p, N+p]。
            const uint32_t knot_count = control_count + 2u * degree + 1u;
            out_knots.Resize(static_cast<int>(knot_count));
            for (uint32_t i = 0; i < knot_count; ++i)
                out_knots[static_cast<int>(i)] = static_cast<float>(i);
            return true;
        }

        const uint32_t knot_count = control_count + degree + 1u;
        out_knots.Resize(static_cast<int>(knot_count));
        for (uint32_t i = 0; i < knot_count; ++i)
        {
            float value = 0.0f;
            if (i <= degree)
                value = 0.0f;
            else if (i >= control_count)
                value = static_cast<float>(control_count - degree);
            else
                value = static_cast<float>(i - degree);
            out_knots[static_cast<int>(i)] = value;
        }
        return true;
    }

    CurveStatus ValidateNurbs(const CurveData &curve)
    {
        const int count = curve.nodes.GetCount();
        if (curve.kind != CurveKind::Nurbs)
            return CurveStatus::InvalidKind;
        if (count < 2 || count > static_cast<int>(kCurveMaxNodes))
            return CurveStatus::TooFewNodes;
        const uint32_t n = static_cast<uint32_t>(count);
        if (curve.degree == 0 || curve.degree > kCurveMaxDegree)
            return CurveStatus::InvalidDegree;
        if (!curve.closed && n < curve.degree + 1u)
            return CurveStatus::InvalidDegree;
        if (curve.closed && curve.explicit_keys)
            return CurveStatus::InvalidKey;
        if (curve.weights.GetCount() != count)
            return CurveStatus::InvalidWeight;

        const uint32_t expected_knots = curve.closed
            ? n + 2u * curve.degree + 1u
            : n + curve.degree + 1u;
        if (curve.knots.GetCount() != static_cast<int>(expected_knots))
            return CurveStatus::InvalidKnotVector;

        for (int i = 0; i < count; ++i)
        {
            const CurveNode &node = curve.nodes[i];
            if (!detail::IsFinite(node.position))
                return CurveStatus::NonFinite;
            const float w = curve.weights[i];
            if (!std::isfinite(w) || w <= 0.0f)
                return CurveStatus::InvalidWeight;
        }
        for (int i = 0; i < curve.knots.GetCount(); ++i)
        {
            const float k = curve.knots[i];
            if (!std::isfinite(k))
                return CurveStatus::InvalidKnotVector;
            if (i > 0 && k < curve.knots[i - 1])
                return CurveStatus::InvalidKnotVector;
        }

        const uint32_t count_ext = curve.closed ? n + curve.degree : n;
        const float domain_begin = curve.knots[static_cast<int>(curve.degree)];
        const float domain_end = curve.knots[static_cast<int>(count_ext)];
        if (!std::isfinite(domain_begin) || !std::isfinite(domain_end) || domain_end - domain_begin <= 1e-6f)
            return CurveStatus::InvalidKnotVector;

        return CurveStatus::Ok;
    }

    CurveData MakeNurbsCurve(const math::Vector3f *points,
                             const float *weights,
                             const uint32_t point_count,
                             const uint32_t degree,
                             const bool closed)
    {
        CurveData curve;
        curve.kind = CurveKind::Nurbs;
        curve.degree = degree;
        curve.closed = closed;
        if (!points || point_count == 0 || point_count > kCurveMaxNodes)
            return curve;

        curve.nodes.Reserve(static_cast<int>(point_count));
        curve.weights.Reserve(static_cast<int>(point_count));
        for (uint32_t i = 0; i < point_count; ++i)
        {
            curve.nodes.Add(MakeCurveNode(points[i], i + 1u));
            curve.weights.Add(weights ? weights[i] : 1.0f);
        }
        if (!BuildNurbsKnots(point_count, degree, closed, curve.knots))
            curve.knots.Clear();
        return curve;
    }

    namespace detail
    {
        bool GetNurbsDomain(const CurveData &curve, float &out_begin, float &out_end)
        {
            if (curve.kind != CurveKind::Nurbs || curve.nodes.IsEmpty())
                return false;
            const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
            const uint32_t p = curve.degree;
            const uint32_t count_ext = curve.closed ? n + p : n;
            if (curve.knots.GetCount() <= static_cast<int>(count_ext))
                return false;
            out_begin = curve.knots[static_cast<int>(p)];
            out_end = curve.knots[static_cast<int>(count_ext)];
            return std::isfinite(out_begin) && std::isfinite(out_end) && out_end > out_begin;
        }

        CurveStatus EvaluateNurbsInternal(const CurveData &curve,
                                          const float native_u,
                                          math::Vector3f &out_position,
                                          math::Vector3f &out_derivative)
        {
            const CurveStatus status = ValidateNurbs(curve);
            if (status != CurveStatus::Ok)
                return status;

            const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
            const uint32_t p = curve.degree;
            const uint32_t ext = curve.closed ? n + p : n;
            if (ext > kCurveMaxNodes + kCurveMaxDegree)
                return CurveStatus::SegmentLimitExceeded;

            Vec4 ctrl[kCurveMaxNodes + kCurveMaxDegree];
            Vec4 deriv_ctrl[kCurveMaxNodes + kCurveMaxDegree];
            const uint32_t built = BuildHomogeneous(curve, ctrl, kCurveMaxNodes + kCurveMaxDegree);
            if (built == 0 || built != ext)
                return CurveStatus::InvalidKnotVector;

            float domain_begin = 0.0f;
            float domain_end = 0.0f;
            if (!GetNurbsDomain(curve, domain_begin, domain_end))
                return CurveStatus::InvalidKnotVector;

            float u = native_u;
            if (u < domain_begin - 1e-5f || u > domain_end + 1e-5f)
                return CurveStatus::InvalidParameter;
            if (u < domain_begin) u = domain_begin;
            if (u > domain_end) u = domain_end;

            if (curve.closed && u >= domain_end - 1e-7f)
            {
                // 周期曲线在右端点回绕到左端点，避免重复节点处的端点退化。
                u = domain_begin;
            }

            Vec4 cw{};
            if (!EvaluateHomogeneousDeBoor(ctrl, ext, p, curve.knots.GetData(), u, cw))
                return CurveStatus::InvalidKnotVector;
            if (!std::isfinite(cw.w) || std::fabs(cw.w) <= 1e-20f)
                return CurveStatus::InvalidWeight;

            out_position = math::Vector3f(cw.x / cw.w, cw.y / cw.w, cw.z / cw.w);
            out_derivative = math::Vector3f(0.0f, 0.0f, 0.0f);

            if (p > 0)
            {
                const uint32_t dcount = ext - 1u;
                for (uint32_t i = 0; i < dcount; ++i)
                {
                    const float denom = curve.knots[static_cast<int>(i + p + 1u)] - curve.knots[static_cast<int>(i + 1u)];
                    if (denom > 1e-20f)
                        deriv_ctrl[i] = Mul4(Sub4(ctrl[i + 1u], ctrl[i]), static_cast<float>(p) / denom);
                    else
                        deriv_ctrl[i] = Vec4{};
                }
                Vec4 dww{};
                if (!EvaluateHomogeneousDeBoor(deriv_ctrl, dcount, p - 1u,
                                               curve.knots.GetData() + 1, u, dww))
                    return CurveStatus::InvalidKnotVector;

                const float w2 = cw.w * cw.w;
                out_derivative = math::Vector3f(
                    (dww.x * cw.w - cw.x * dww.w) / w2,
                    (dww.y * cw.w - cw.y * dww.w) / w2,
                    (dww.z * cw.w - cw.z * dww.w) / w2);
                if (!IsFinite(out_derivative))
                    return CurveStatus::NonFinite;
            }
            return CurveStatus::Ok;
        }
    }
}//namespace hgl::curve
