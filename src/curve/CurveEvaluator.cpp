#include "CurveInternal.h"

namespace hgl::curve
{
    using namespace detail;

    namespace
    {
        bool IsValidHandleMode(const CurveHandleMode mode)
        {
            return mode == CurveHandleMode::Free
                || mode == CurveHandleMode::Aligned
                || mode == CurveHandleMode::Vector
                || mode == CurveHandleMode::Auto;
        }

        bool IsValidInterp(const CurveNodeInterp mode)
        {
            return mode == CurveNodeInterp::Linear
                || mode == CurveNodeInterp::Constant
                || mode == CurveNodeInterp::CurveCustom
                || mode == CurveNodeInterp::CurveAuto
                || mode == CurveNodeInterp::CurveClamped;
        }

        bool ValidateBaseCurve(const CurveData &curve)
        {
            if (curve.space != CurveSpace::Curve3D && curve.space != CurveSpace::Curve2D)
                return false;
            const int count = curve.nodes.GetCount();
            if (count < 2 || count > static_cast<int>(kCurveMaxNodes))
                return false;
            for (int i = 0; i < count; ++i)
            {
                const CurveNode &n = curve.nodes[i];
                if (!IsFinite(n.position)
                 || !IsFinite(n.handle_in) || !IsFinite(n.handle_out)
                 || !IsFinite(n.arrive_tangent) || !IsFinite(n.leave_tangent)
                 || !std::isfinite(n.key)
                 || !IsValidHandleMode(n.handle_mode) || !IsValidInterp(n.interp))
                    return false;
                if (curve.space == CurveSpace::Curve2D && std::fabs(n.position.z) > 1e-4f)
                    return false;
                if (!std::isfinite(n.attributes.width) || n.attributes.width <= 0.0f
                 || !std::isfinite(n.attributes.roll_rad)
                 || !IsFinite(n.attributes.scale)
                 || n.attributes.scale.x <= 0.0f || n.attributes.scale.y <= 0.0f || n.attributes.scale.z <= 0.0f
                 || !IsFinite(n.attributes.rotation_euler_deg))
                    return false;
            }

            if (curve.explicit_keys)
            {
                if (curve.closed)
                    return false;
                for (int i = 0; i < count; ++i)
                {
                    const float key = curve.nodes[i].key;
                    if (i == 0 && std::fabs(key) > 1e-5f)
                        return false;
                    if (i == count - 1 && std::fabs(key - 1.0f) > 1e-5f)
                        return false;
                    if (i > 0 && key <= curve.nodes[i - 1].key + 1e-6f)
                        return false;
                }
            }
            return true;
        }

        bool FindBaseSegment(const CurveData &curve,
                             const uint32_t segment_count,
                             const float t,
                             uint32_t &out_segment,
                             float &out_segment_t)
        {
            if (curve.explicit_keys)
            {
                for (uint32_t i = 0; i + 1u < static_cast<uint32_t>(curve.nodes.GetCount()); ++i)
                {
                    const float k0 = curve.nodes[static_cast<int>(i)].key;
                    const float k1 = curve.nodes[static_cast<int>(i + 1u)].key;
                    if (t < k1 || i + 2u == static_cast<uint32_t>(curve.nodes.GetCount()))
                    {
                        out_segment = i;
                        const float span = k1 - k0;
                        out_segment_t = span > 1e-12f ? (t - k0) / span : 0.0f;
                        out_segment_t = out_segment_t < 0.0f ? 0.0f : (out_segment_t > 1.0f ? 1.0f : out_segment_t);
                        return true;
                    }
                }
                out_segment = segment_count > 0 ? segment_count - 1u : 0u;
                out_segment_t = 1.0f;
                return true;
            }

            if (t >= 1.0f)
            {
                out_segment = segment_count - 1u;
                out_segment_t = 1.0f;
                return true;
            }
            const float f = t * static_cast<float>(segment_count);
            uint32_t seg = static_cast<uint32_t>(f);
            if (seg >= segment_count)
                seg = segment_count - 1u;
            out_segment = seg;
            out_segment_t = f - static_cast<float>(seg);
            if (out_segment_t < 0.0f) out_segment_t = 0.0f;
            if (out_segment_t > 1.0f) out_segment_t = 1.0f;
            return true;
        }
    }

    CurveNode MakeCurveNode(const math::Vector3f &position,
                            const uint32_t id,
                            const CurveNodeInterp interp)
    {
        CurveNode node;
        node.id = id;
        node.position = position;
        node.interp = interp;
        return node;
    }

    CurveData MakePolylineCurve(const math::Vector3f *points,
                                const uint32_t point_count,
                                const bool closed)
    {
        CurveData curve;
        curve.kind = CurveKind::Polyline;
        curve.closed = closed;
        if (!points || point_count == 0 || point_count > kCurveMaxNodes)
            return curve;
        curve.nodes.Reserve(static_cast<int>(point_count));
        for (uint32_t i = 0; i < point_count; ++i)
            curve.nodes.Add(MakeCurveNode(points[i], i + 1u, CurveNodeInterp::Linear));
        return curve;
    }

    CurveData MakeBezierCurve(const math::Vector3f *points,
                              const uint32_t point_count,
                              const bool closed)
    {
        CurveData curve = MakePolylineCurve(points, point_count, closed);
        curve.kind = CurveKind::CubicBezier;
        for (int i = 0; i < curve.nodes.GetCount(); ++i)
            curve.nodes[i].interp = CurveNodeInterp::CurveCustom;
        return curve;
    }

    CurveData MakeHermiteCurve(const math::Vector3f *points,
                               const uint32_t point_count,
                               const bool closed)
    {
        CurveData curve = MakePolylineCurve(points, point_count, closed);
        curve.kind = CurveKind::CubicHermite;
        for (int i = 0; i < curve.nodes.GetCount(); ++i)
            curve.nodes[i].interp = CurveNodeInterp::CurveAuto;
        return curve;
    }

    CurveStatus ValidateCurve(const CurveData &curve)
    {
        if (curve.kind != CurveKind::Polyline
         && curve.kind != CurveKind::CubicBezier
         && curve.kind != CurveKind::CubicHermite
         && curve.kind != CurveKind::Nurbs)
            return CurveStatus::InvalidKind;

        if (curve.kind == CurveKind::Nurbs)
            return ValidateNurbs(curve);
        if (curve.explicit_keys && curve.kind == CurveKind::Nurbs)
            return CurveStatus::InvalidKey;
        if (!ValidateBaseCurve(curve))
        {
            if (curve.nodes.GetCount() < 2)
                return CurveStatus::TooFewNodes;
            return CurveStatus::NonFinite;
        }
        return CurveStatus::Ok;
    }

    uint32_t GetCurveSegmentCount(const CurveData &curve)
    {
        const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
        if (n < 2u)
            return 0u;
        if (curve.kind == CurveKind::Nurbs)
            return ValidateNurbs(curve) == CurveStatus::Ok ? 1u : 0u;
        return curve.closed ? n : n - 1u;
    }

    namespace detail
    {
        void SegmentRange(const CurveData &curve,
                          const uint32_t segment_index,
                          const uint32_t segment_count,
                          float &out_t0,
                          float &out_t1)
        {
            if (curve.explicit_keys)
            {
                out_t0 = curve.nodes[static_cast<int>(segment_index)].key;
                out_t1 = curve.nodes[static_cast<int>(segment_index + 1u)].key;
                return;
            }
            const float inv = 1.0f / static_cast<float>(segment_count);
            out_t0 = static_cast<float>(segment_index) * inv;
            out_t1 = static_cast<float>(segment_index + 1u) * inv;
        }

        math::Vector3f AutoTangent(const CurveData &curve, const uint32_t node_index, const bool clamped)
        {
            const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
            const uint32_t i = node_index % n;
            const bool closed = curve.closed;
            const uint32_t prev = closed ? (i + n - 1u) % n : (i > 0u ? i - 1u : i);
            const uint32_t next = closed ? (i + 1u) % n : (i + 1u < n ? i + 1u : i);
            const math::Vector3f p = curve.nodes[static_cast<int>(i)].position;
            const math::Vector3f p_prev = curve.nodes[static_cast<int>(prev)].position;
            const math::Vector3f p_next = curve.nodes[static_cast<int>(next)].position;

            math::Vector3f tangent = Mul(Sub(p_next, p_prev), 0.5f);
            if (!clamped)
                return tangent;

            const math::Vector3f v_in = Sub(p, p_prev);
            const math::Vector3f v_out = Sub(p_next, p);
            const bool has_in = prev != i;
            const bool has_out = next != i;
            if (has_in && has_out && Dot(v_in, v_out) <= 0.0f)
                return math::Vector3f(0.0f, 0.0f, 0.0f);

            float min_chord = 0.0f;
            if (has_in)
                min_chord = Length(v_in);
            if (has_out)
            {
                const float len_out = Length(v_out);
                min_chord = (min_chord > 0.0f && min_chord < len_out) ? min_chord : len_out;
            }
            const float max_len = 3.0f * min_chord;
            const float len = Length(tangent);
            if (len > max_len && len > 1e-12f)
                tangent = Mul(tangent, max_len / len);
            return tangent;
        }

        CurveStatus EvaluateBaseSegment(const CurveData &curve,
                                        const uint32_t segment_index,
                                        const float segment_t,
                                        CurveSegmentEval &out)
        {
            const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
            const uint32_t count = GetCurveSegmentCount(curve);
            if (segment_index >= count)
                return CurveStatus::InvalidIndex;
            const uint32_t i = segment_index;
            const uint32_t j = curve.closed ? (i + 1u) % n : i + 1u;
            const CurveNode &a = curve.nodes[static_cast<int>(i)];
            const CurveNode &b = curve.nodes[static_cast<int>(j)];
            const float u = Clamp01(segment_t);

            out.position = math::Vector3f(0.0f, 0.0f, 0.0f);
            out.derivative = math::Vector3f(0.0f, 0.0f, 0.0f);
            out.constant_hold = false;

            if (curve.kind == CurveKind::Polyline)
            {
                out.position = Lerp(a.position, b.position, u);
                out.derivative = Sub(b.position, a.position);
                return CurveStatus::Ok;
            }

            if (curve.kind == CurveKind::CubicBezier)
            {
                const math::Vector3f p0 = a.position;
                const math::Vector3f p1 = Add(p0, a.handle_out);
                const math::Vector3f p2 = Add(b.position, b.handle_in);
                const math::Vector3f p3 = b.position;
                const float one = 1.0f - u;
                const float u2 = u * u;
                const float u3 = u2 * u;
                const float b0 = one * one * one;
                const float b1 = 3.0f * one * one * u;
                const float b2 = 3.0f * one * u2;
                const float b3 = u3;
                out.position = Add(Add(Mul(p0, b0), Mul(p1, b1)), Add(Mul(p2, b2), Mul(p3, b3)));
                out.derivative = Add(
                    Add(Mul(Sub(p1, p0), 3.0f * one * one), Mul(Sub(p2, p1), 6.0f * one * u)),
                    Mul(Sub(p3, p2), 3.0f * u2));
                return CurveStatus::Ok;
            }

            if (curve.kind == CurveKind::CubicHermite)
            {
                if (a.interp == CurveNodeInterp::Linear)
                {
                    out.position = Lerp(a.position, b.position, u);
                    out.derivative = Sub(b.position, a.position);
                    return CurveStatus::Ok;
                }
                if (a.interp == CurveNodeInterp::Constant)
                {
                    if (u >= 1.0f - 1e-7f)
                        out.position = b.position;
                    else
                    {
                        out.position = a.position;
                        out.constant_hold = true;
                    }
                    out.derivative = math::Vector3f(0.0f, 0.0f, 0.0f);
                    return CurveStatus::Ok;
                }

                math::Vector3f t0;
                math::Vector3f t1;
                if (a.interp == CurveNodeInterp::CurveCustom)
                {
                    t0 = a.leave_tangent;
                    t1 = b.arrive_tangent;
                }
                else
                {
                    const bool clamped = a.interp == CurveNodeInterp::CurveClamped;
                    t0 = AutoTangent(curve, i, clamped);
                    t1 = AutoTangent(curve, j, clamped);
                }

                const float u2 = u * u;
                const float u3 = u2 * u;
                const float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
                const float h10 = u3 - 2.0f * u2 + u;
                const float h01 = -2.0f * u3 + 3.0f * u2;
                const float h11 = u3 - u2;
                out.position = Add(Add(Mul(a.position, h00), Mul(t0, h10)), Add(Mul(b.position, h01), Mul(t1, h11)));

                const float dh00 = 6.0f * u2 - 6.0f * u;
                const float dh10 = 3.0f * u2 - 4.0f * u + 1.0f;
                const float dh01 = -6.0f * u2 + 6.0f * u;
                const float dh11 = 3.0f * u2 - 2.0f * u;
                out.derivative = Add(Add(Mul(a.position, dh00), Mul(t0, dh10)), Add(Mul(b.position, dh01), Mul(t1, dh11)));
                return CurveStatus::Ok;
            }

            return CurveStatus::Unsupported;
        }
    }

    CurveStatus EvaluateCurveSegment(const CurveData &curve,
                                     const uint32_t segment_index,
                                     const float segment_t,
                                     CurveSegmentEval &out)
    {
        if (!std::isfinite(segment_t) || segment_t < 0.0f || segment_t > 1.0f)
            return CurveStatus::InvalidParameter;
        const CurveStatus status = ValidateCurve(curve);
        if (status != CurveStatus::Ok)
            return status;
        if (curve.kind == CurveKind::Nurbs)
            return CurveStatus::Unsupported;
        return EvaluateBaseSegment(curve, segment_index, segment_t, out);
    }

    CurveStatus EvaluateCurve(const CurveData &curve,
                              const float normalized_parameter,
                              CurveEvalResult &out)
    {
        if (!std::isfinite(normalized_parameter) || normalized_parameter < -1e-6f || normalized_parameter > 1.0f + 1e-6f)
            return CurveStatus::InvalidParameter;
        const CurveStatus status = ValidateCurve(curve);
        if (status != CurveStatus::Ok)
            return status;

        const float t = Clamp01(normalized_parameter);
        out = CurveEvalResult{};
        out.parameter = t;

        if (curve.kind == CurveKind::Nurbs)
        {
            float begin = 0.0f;
            float end = 1.0f;
            if (!GetNurbsDomain(curve, begin, end))
                return CurveStatus::InvalidKnotVector;
            const float u = begin + (end - begin) * t;
            math::Vector3f pos;
            math::Vector3f der;
            const CurveStatus ns = EvaluateNurbsInternal(curve, u, pos, der);
            if (ns != CurveStatus::Ok)
                return ns;
            out.position = pos;
            out.derivative = Mul(der, end - begin);
            out.tangent = math::Vector3f(0.0f, 0.0f, 0.0f);
            out.has_tangent = Normalize(der, out.tangent);
            out.parameter = t;
            out.native_parameter = u;
            out.segment_index = 0;
            out.segment_t = t;
            return CurveStatus::Ok;
        }

        const uint32_t segments = GetCurveSegmentCount(curve);
        if (segments == 0)
            return CurveStatus::TooFewNodes;
        uint32_t seg = 0;
        float u = 0.0f;
        if (!FindBaseSegment(curve, segments, t, seg, u))
            return CurveStatus::InvalidParameter;
        CurveSegmentEval local;
        const CurveStatus es = EvaluateBaseSegment(curve, seg, u, local);
        if (es != CurveStatus::Ok)
            return es;

        float t0 = 0.0f;
        float t1 = 1.0f;
        SegmentRange(curve, seg, segments, t0, t1);
        const float span = t1 - t0;
        out.position = local.position;
        out.derivative = span > 1e-12f ? Div(local.derivative, span) : math::Vector3f(0.0f, 0.0f, 0.0f);
        out.tangent = math::Vector3f(0.0f, 0.0f, 0.0f);
        out.has_tangent = Normalize(local.derivative, out.tangent);
        out.parameter = t;
        out.native_parameter = t;
        out.segment_index = seg;
        out.segment_t = u;

        const CurveNode &source = curve.nodes[static_cast<int>(seg)];
        out.discontinuous = source.interp == CurveNodeInterp::Constant && u >= 1.0f - 1e-7f;
        return CurveStatus::Ok;
    }

    CurveStatus EvaluateCurveNative(const CurveData &curve,
                                    const float native_parameter,
                                    CurveEvalResult &out)
    {
        if (!std::isfinite(native_parameter))
            return CurveStatus::InvalidParameter;
        if (curve.kind != CurveKind::Nurbs)
            return EvaluateCurve(curve, native_parameter, out);

        const CurveStatus status = ValidateCurve(curve);
        if (status != CurveStatus::Ok)
            return status;
        float begin = 0.0f;
        float end = 1.0f;
        if (!GetNurbsDomain(curve, begin, end))
            return CurveStatus::InvalidKnotVector;
        if (native_parameter < begin - 1e-5f || native_parameter > end + 1e-5f)
            return CurveStatus::InvalidParameter;

        math::Vector3f pos;
        math::Vector3f der;
        const float clamped = native_parameter < begin ? begin : (native_parameter > end ? end : native_parameter);
        const CurveStatus ns = EvaluateNurbsInternal(curve, clamped, pos, der);
        if (ns != CurveStatus::Ok)
            return ns;

        out = CurveEvalResult{};
        out.position = pos;
        out.derivative = der;
        out.tangent = math::Vector3f(0.0f, 0.0f, 0.0f);
        out.has_tangent = Normalize(der, out.tangent);
        out.native_parameter = clamped;
        out.parameter = (clamped - begin) / (end - begin);
        out.segment_index = 0;
        out.segment_t = out.parameter;
        return CurveStatus::Ok;
    }

    CurveStatus EvaluateCurveAttributes(const CurveData &curve,
                                        const float normalized_parameter,
                                        CurveNodeAttributes &out)
    {
        if (!std::isfinite(normalized_parameter) || normalized_parameter < -1e-6f || normalized_parameter > 1.0f + 1e-6f)
            return CurveStatus::InvalidParameter;
        const CurveStatus status = ValidateCurve(curve);
        if (status != CurveStatus::Ok)
            return status;

        const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
        const float t = Clamp01(normalized_parameter);
        uint32_t a = 0;
        uint32_t b = 0;
        float u = 0.0f;

        if (curve.kind == CurveKind::Nurbs)
        {
            const float f = t * static_cast<float>(n - 1u);
            a = static_cast<uint32_t>(f);
            if (a >= n - 1u) { a = n - 1u; b = n - 1u; u = 0.0f; }
            else { b = a + 1u; u = f - static_cast<float>(a); }
        }
        else if (curve.explicit_keys)
        {
            uint32_t seg = 0;
            const uint32_t seg_count = GetCurveSegmentCount(curve);
            FindBaseSegment(curve, seg_count, t, seg, u);
            a = seg;
            b = seg + 1u;
            if (u >= 1.0f - 1e-7f && t >= 1.0f - 1e-7f) { a = n - 1u; b = n - 1u; u = 0.0f; }
        }
        else if (curve.closed)
        {
            if (t >= 1.0f - 1e-7f)
            {
                a = 0;
                b = 0;
                u = 0.0f;
            }
            else
            {
                const float f = t * static_cast<float>(n);
                a = static_cast<uint32_t>(f);
                if (a >= n) a = n - 1u;
                b = (a + 1u) % n;
                u = f - static_cast<float>(a);
            }
        }
        else
        {
            const float f = t * static_cast<float>(n - 1u);
            a = static_cast<uint32_t>(f);
            if (a >= n - 1u) { a = n - 1u; b = n - 1u; u = 0.0f; }
            else { b = a + 1u; u = f - static_cast<float>(a); }
        }

        const CurveNodeAttributes &aa = curve.nodes[static_cast<int>(a)].attributes;
        const CurveNodeAttributes &bb = curve.nodes[static_cast<int>(b)].attributes;
        u = Clamp01(u);
        out.width = aa.width + (bb.width - aa.width) * u;
        out.roll_rad = aa.roll_rad + (bb.roll_rad - aa.roll_rad) * u;
        out.scale = Lerp(aa.scale, bb.scale, u);
        out.rotation_euler_deg = Lerp(aa.rotation_euler_deg, bb.rotation_euler_deg, u);
        return CurveStatus::Ok;
    }

    bool GetCurveBreakpoints(const CurveData &curve, ValueArray<float> &out)
    {
        out.Clear();
        if (ValidateCurve(curve) != CurveStatus::Ok)
            return false;
        out.Add(0.0f);

        if (curve.kind == CurveKind::Nurbs)
        {
            float begin = 0.0f;
            float end = 1.0f;
            if (!GetNurbsDomain(curve, begin, end))
            {
                out.Clear();
                return false;
            }
            for (int i = 0; i < curve.knots.GetCount(); ++i)
            {
                const float k = curve.knots[i];
                if (k <= begin + 1e-6f || k >= end - 1e-6f)
                    continue;
                const float t = (k - begin) / (end - begin);
                if (t > out[out.GetCount() - 1] + 1e-6f)
                    out.Add(t);
            }
        }
        else
        {
            const uint32_t seg_count = GetCurveSegmentCount(curve);
            for (uint32_t i = 1u; i < seg_count; ++i)
            {
                float t0 = 0.0f;
                float t1 = 1.0f;
                SegmentRange(curve, i, seg_count, t0, t1);
                if (t0 > out[out.GetCount() - 1] + 1e-6f && t0 < 1.0f - 1e-6f)
                    out.Add(t0);
            }
        }
        if (out[out.GetCount() - 1] < 1.0f - 1e-6f)
            out.Add(1.0f);
        else
            out[out.GetCount() - 1] = 1.0f;
        return true;
    }
}//namespace hgl::curve
