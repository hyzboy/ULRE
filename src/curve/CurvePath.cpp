#include <hgl/curve/CurvePath.h>
#include "CurveInternal.h"

#include <glm/glm.hpp>

namespace hgl::curve
{
    using namespace detail;

    namespace
    {
        struct BakeState
        {
            const CurveData *curve = nullptr;
            CurvePath *path = nullptr;
            float tolerance = 0.01f;
            uint32_t max_segments = 4096u;
            uint32_t max_depth = 20u;
            bool failed = false;
            CurveStatus status = CurveStatus::Ok;
        };

        bool NearPoint(const math::Vector3f &a, const math::Vector3f &b, const float eps)
        {
            return LengthSquared(Sub(a, b)) <= eps * eps;
        }

        void AddSample(CurvePath &path,
                       const float parameter,
                       const math::Vector3f &position,
                       const math::Vector3f &tangent,
                       const bool has_tangent,
                       const bool break_before)
        {
            CurveBakedSample sample;
            sample.parameter = parameter;
            sample.position = position;
            sample.tangent = tangent;
            sample.has_tangent = has_tangent;
            sample.break_before = break_before;

            if (path.samples.IsEmpty())
            {
                sample.distance = 0.0f;
                sample.break_before = false;
            }
            else
            {
                const CurveBakedSample &prev = path.samples[path.samples.GetCount() - 1];
                sample.distance = prev.distance + (break_before ? 0.0f : Length(Sub(position, prev.position)));
            }
            path.samples.Add(sample);
        }

        bool EvaluateSafe(const CurveData &curve, const float t, CurveEvalResult &ev)
        {
            return EvaluateCurve(curve, t, ev) == CurveStatus::Ok;
        }

        float TangentAngle(const CurveEvalResult &a, const CurveEvalResult &b)
        {
            if (!a.has_tangent || !b.has_tangent)
                return 0.0f;
            float d = Dot(a.tangent, b.tangent);
            if (d > 1.0f) d = 1.0f;
            if (d < -1.0f) d = -1.0f;
            return std::acos(d);
        }

        bool RefineSpan(BakeState &state,
                        const float t0,
                        const float t1,
                        const CurveEvalResult &e0,
                        const CurveEvalResult &e1,
                        const uint32_t depth,
                        CurveEvalResult &out_end)
        {
            if (state.failed)
                return false;

            const float tm = (t0 + t1) * 0.5f;
            const float q1 = t0 + (t1 - t0) * 0.25f;
            const float q3 = t0 + (t1 - t0) * 0.75f;
            CurveEvalResult em;
            CurveEvalResult eq1;
            CurveEvalResult eq3;
            if (!EvaluateSafe(*state.curve, tm, em)
             || !EvaluateSafe(*state.curve, q1, eq1)
             || !EvaluateSafe(*state.curve, q3, eq3))
            {
                state.failed = true;
                state.status = CurveStatus::NonFinite;
                return false;
            }

            const float angle_tol = 0.05f;
            const float d_mid = Length(Sub(em.position, Lerp(e0.position, e1.position, 0.5f)));
            const float d_q1 = Length(Sub(eq1.position, Lerp(e0.position, em.position, 0.5f)));
            const float d_q3 = Length(Sub(eq3.position, Lerp(em.position, e1.position, 0.5f)));
            const float max01 = d_mid > d_q1 ? d_mid : d_q1;
            const float max_dev = max01 > d_q3 ? max01 : d_q3;
            const float a0 = TangentAngle(e0, em);
            const float a1 = TangentAngle(em, e1);
            const float max_angle = a0 > a1 ? a0 : a1;

            bool flat = max_dev <= state.tolerance && max_angle <= angle_tol;
            if (state.curve->kind == CurveKind::Polyline)
                flat = true;
            if (state.curve->kind == CurveKind::CubicHermite)
            {
                const uint32_t seg = e0.segment_index;
                if (seg < static_cast<uint32_t>(state.curve->nodes.GetCount())
                 && state.curve->nodes[static_cast<int>(seg)].interp == CurveNodeInterp::Linear)
                    flat = true;
            }

            if (flat)
            {
                if (state.path->samples.GetCount() - 1 >= static_cast<int>(state.max_segments))
                {
                    state.failed = true;
                    state.status = CurveStatus::SegmentLimitExceeded;
                    return false;
                }
                AddSample(*state.path, t1, e1.position, e1.tangent, e1.has_tangent, false);
                out_end = e1;
                return true;
            }

            if (depth >= state.max_depth)
            {
                state.failed = true;
                state.status = CurveStatus::SegmentLimitExceeded;
                return false;
            }

            CurveEvalResult left_end;
            if (!RefineSpan(state, t0, tm, e0, em, depth + 1u, left_end))
                return false;
            CurveEvalResult right_end;
            return RefineSpan(state, tm, t1, em, e1, depth + 1u, right_end);
        }

        bool IsConstantSpan(const CurveData &curve, const float t_mid, uint32_t &out_segment)
        {
            if (curve.kind != CurveKind::CubicHermite)
                return false;
            const uint32_t segment_count = GetCurveSegmentCount(curve);
            if (segment_count == 0)
                return false;
            uint32_t seg = 0;
            if (curve.explicit_keys)
            {
                for (uint32_t i = 0; i < segment_count; ++i)
                {
                    const float k0 = curve.nodes[static_cast<int>(i)].key;
                    const float k1 = curve.nodes[static_cast<int>(i + 1u)].key;
                    if (t_mid >= k0 && t_mid <= k1)
                    {
                        seg = i;
                        break;
                    }
                }
            }
            else
            {
                const float f = t_mid * static_cast<float>(segment_count);
                seg = static_cast<uint32_t>(f);
                if (seg >= segment_count) seg = segment_count - 1u;
            }
            if (curve.nodes[static_cast<int>(seg)].interp != CurveNodeInterp::Constant)
                return false;
            out_segment = seg;
            return true;
        }

        bool ValidateBakeOptions(const CurveBakeOptions &options)
        {
            return std::isfinite(options.tolerance) && options.tolerance > 0.0f
                && options.max_segments >= 1u && options.max_segments <= 1000000u
                && options.max_depth >= 1u && options.max_depth <= 30u;
        }

        math::Vector3f RotateAround(const math::Vector3f &v,
                                    const math::Vector3f &axis,
                                    const float angle)
        {
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            const math::Vector3f cross = Cross(axis, v);
            const float d = Dot(axis, v) * (1.0f - c);
            return Add(Add(Mul(v, c), Mul(cross, s)), Mul(axis, d));
        }

        math::Vector3f SafeNormalFromUp(const math::Vector3f &tangent,
                                        const math::Vector3f &up_hint)
        {
            math::Vector3f n = Sub(up_hint, Mul(tangent, Dot(up_hint, tangent)));
            if (Normalize(n, n))
                return n;
            const math::Vector3f fallback = std::fabs(tangent.y) < 0.9f
                ? math::Vector3f(0.0f, 1.0f, 0.0f)
                : math::Vector3f(1.0f, 0.0f, 0.0f);
            n = Sub(fallback, Mul(tangent, Dot(fallback, tangent)));
            if (Normalize(n, n))
                return n;
            return math::Vector3f(1.0f, 0.0f, 0.0f);
        }

        void TransportNormal(const math::Vector3f &t_prev,
                             const math::Vector3f &t_next,
                             const math::Vector3f &n_prev,
                             const math::Vector3f &up_hint,
                             math::Vector3f &out_normal)
        {
            const float dot = Dot(t_prev, t_next);
            math::Vector3f n = n_prev;
            if (dot < 1.0f - 1e-7f)
            {
                math::Vector3f axis = Cross(t_prev, t_next);
                if (dot <= -1.0f + 1e-5f)
                {
                    axis = Cross(t_prev, up_hint);
                    if (!Normalize(axis, axis))
                        axis = Cross(t_prev, math::Vector3f(1.0f, 0.0f, 0.0f));
                    if (!Normalize(axis, axis))
                        axis = Cross(t_prev, math::Vector3f(0.0f, 1.0f, 0.0f));
                    if (Normalize(axis, axis))
                        n = RotateAround(n_prev, axis, 3.14159265359f);
                }
                else if (Normalize(axis, axis))
                {
                    float c = dot;
                    if (c > 1.0f) c = 1.0f;
                    if (c < -1.0f) c = -1.0f;
                    n = RotateAround(n_prev, axis, std::acos(c));
                }
            }
            n = Sub(n, Mul(t_next, Dot(n, t_next)));
            if (!Normalize(n, n))
                n = SafeNormalFromUp(t_next, up_hint);
            out_normal = n;
        }

        bool BuildFramesAtDistances(const CurveData &curve,
                                    const CurvePath &path,
                                    const ValueArray<float> &distances,
                                    const CurveFrameOptions &options,
                                    ValueArray<CurveFrame> &out)
        {
            out.Clear();
            if (distances.IsEmpty())
                return false;
            if (!IsFinite(options.initial_up) || LengthSquared(options.initial_up) <= 1e-12f)
                return false;

            const int count = distances.GetCount();
            out.Resize(count);
            math::Vector3f prior_tangent(0.0f, 0.0f, 1.0f);
            bool has_prior = false;

            for (int i = 0; i < count; ++i)
            {
                CurvePathQuery q;
                if (EvaluateCurveAtDistance(curve, path, distances[i], false, q) != CurveStatus::Ok)
                    return false;
                CurveFrame &f = out[i];
                f.distance = q.distance;
                f.parameter = q.parameter;
                f.position = q.position;
                f.tangent = q.has_tangent ? q.tangent : prior_tangent;
                f.normal = math::Vector3f(1.0f, 0.0f, 0.0f);
                f.binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
                f.roll_rad = 0.0f;
                f.scale = math::Vector3f(1.0f, 1.0f, 1.0f);
                f.width = 1.0f;
                if (q.has_tangent)
                {
                    prior_tangent = q.tangent;
                    has_prior = true;
                }
            }

            for (int i = 0; i < count; ++i)
            {
                if (has_prior && LengthSquared(out[i].tangent) > 1e-10f)
                    continue;
                math::Vector3f dir(0.0f, 0.0f, 1.0f);
                bool found = false;
                for (int d = 1; d < count && !found; ++d)
                {
                    if (i + d < count && LengthSquared(Sub(out[i + d].position, out[i].position)) > 1e-12f)
                    {
                        Normalize(Sub(out[i + d].position, out[i].position), dir);
                        found = true;
                    }
                    else if (i - d >= 0 && LengthSquared(Sub(out[i].position, out[i - d].position)) > 1e-12f)
                    {
                        Normalize(Sub(out[i].position, out[i - d].position), dir);
                        found = true;
                    }
                }
                if (!found)
                    dir = math::Vector3f(0.0f, 0.0f, 1.0f);
                out[i].tangent = dir;
            }

            math::Vector3f normal = SafeNormalFromUp(out[0].tangent, options.initial_up);
            out[0].normal = normal;
            for (int i = 1; i < count; ++i)
            {
                math::Vector3f next_normal;
                TransportNormal(out[i - 1].tangent, out[i].tangent, out[i - 1].normal, options.initial_up, next_normal);
                out[i].normal = next_normal;
            }

            if (path.closed && options.correct_closed_twist && count >= 2 && path.total_length > 1e-8f)
            {
                math::Vector3f end_tangent = out[count - 1].tangent;
                math::Vector3f end_normal = out[count - 1].normal;
                CurvePathQuery end_q;
                if (EvaluateCurveAtDistance(curve, path, path.total_length, false, end_q) == CurveStatus::Ok && end_q.has_tangent)
                {
                    math::Vector3f transported;
                    TransportNormal(out[count - 1].tangent, end_q.tangent, out[count - 1].normal, options.initial_up, transported);
                    end_tangent = end_q.tangent;
                    end_normal = transported;
                }
                const math::Vector3f n0 = out[0].normal;
                const float c = Dot(end_normal, n0);
                const float s = Dot(Cross(end_normal, n0), end_tangent);
                const float twist = std::atan2(s, c);
                for (int i = 0; i < count; ++i)
                {
                    const float u = out[i].distance / path.total_length;
                    out[i].normal = RotateAround(out[i].normal, out[i].tangent, -twist * u);
                    math::Vector3f nn = Sub(out[i].normal, Mul(out[i].tangent, Dot(out[i].normal, out[i].tangent)));
                    if (!Normalize(nn, nn))
                        nn = SafeNormalFromUp(out[i].tangent, options.initial_up);
                    out[i].normal = nn;
                }
            }

            for (int i = 0; i < count; ++i)
            {
                CurveFrame &f = out[i];
                CurveNodeAttributes attrs;
                if (EvaluateCurveAttributes(curve, f.parameter, attrs) == CurveStatus::Ok)
                {
                    f.roll_rad = attrs.roll_rad;
                    f.scale = attrs.scale;
                    f.width = attrs.width;
                }
                math::Vector3f n = f.normal;
                if (std::fabs(f.roll_rad) > 1e-8f)
                    n = RotateAround(n, f.tangent, f.roll_rad);
                math::Vector3f nn = Sub(n, Mul(f.tangent, Dot(n, f.tangent)));
                if (!Normalize(nn, nn))
                    nn = SafeNormalFromUp(f.tangent, options.initial_up);
                f.normal = nn;
                math::Vector3f b = Cross(f.normal, f.tangent);
                if (!Normalize(b, b))
                    b = math::Vector3f(0.0f, 1.0f, 0.0f);
                f.binormal = b;
            }
            return true;
        }
    }

    CurveStatus BakeCurvePath(const CurveData &curve,
                              const CurveBakeOptions &options,
                              CurvePath &out)
    {
        out = CurvePath{};
        if (!ValidateBakeOptions(options))
            return CurveStatus::ToleranceInvalid;
        const CurveStatus v = ValidateCurve(curve);
        if (v != CurveStatus::Ok)
            return v;

        out.closed = curve.closed;
        ValueArray<float> breaks;
        if (!GetCurveBreakpoints(curve, breaks) || breaks.GetCount() < 2)
            return CurveStatus::InvalidParameter;

        CurveEvalResult first;
        const CurveStatus fs = EvaluateCurve(curve, 0.0f, first);
        if (fs != CurveStatus::Ok)
            return fs;
        AddSample(out, 0.0f, first.position, first.tangent, first.has_tangent, false);

        const int span_count = breaks.GetCount() - 1;
        for (int span = 0; span < span_count; ++span)
        {
            const float t0 = breaks[span];
            const float t1 = breaks[span + 1];
            uint32_t constant_seg = 0;
            if (IsConstantSpan(curve, (t0 + t1) * 0.5f, constant_seg))
            {
                const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
                const uint32_t next = curve.closed ? (constant_seg + 1u) % n : constant_seg + 1u;
                const math::Vector3f hold_pos = curve.nodes[static_cast<int>(constant_seg)].position;
                const math::Vector3f jump_pos = curve.nodes[static_cast<int>(next)].position;
                if (!NearPoint(hold_pos, out.samples[out.samples.GetCount() - 1].position, 1e-6f))
                {
                    if (out.samples.GetCount() - 1 >= static_cast<int>(options.max_segments))
                        return CurveStatus::SegmentLimitExceeded;
                    AddSample(out, t0, hold_pos, math::Vector3f(0.0f, 0.0f, 0.0f), false, false);
                }
                if (!NearPoint(jump_pos, hold_pos, 1e-6f))
                {
                    out.has_breaks = true;
                    AddSample(out, t1, jump_pos, math::Vector3f(0.0f, 0.0f, 0.0f), false, true);
                }
                continue;
            }

            CurveEvalResult e0;
            CurveEvalResult e1;
            if (!EvaluateSafe(curve, t0, e0) || !EvaluateSafe(curve, t1, e1))
                return CurveStatus::NonFinite;

            const CurveBakedSample &last = out.samples[out.samples.GetCount() - 1];
            if (std::fabs(last.parameter - t0) > 1e-6f)
            {
                if (out.samples.GetCount() - 1 >= static_cast<int>(options.max_segments))
                    return CurveStatus::SegmentLimitExceeded;
                const bool break_before = last.break_before || !NearPoint(last.position, e0.position, 1e-6f);
                if (!NearPoint(last.position, e0.position, 1e-6f) || std::fabs(last.parameter - t0) > 1e-6f)
                {
                    AddSample(out, t0, e0.position, e0.tangent, e0.has_tangent, break_before);
                    if (break_before) out.has_breaks = true;
                }
            }

            BakeState state;
            state.curve = &curve;
            state.path = &out;
            state.tolerance = options.tolerance;
            state.max_segments = options.max_segments;
            state.max_depth = options.max_depth;
            CurveEvalResult end_ev;
            if (!RefineSpan(state, t0, t1, e0, e1, 0u, end_ev))
                return state.status != CurveStatus::Ok ? state.status : CurveStatus::SegmentLimitExceeded;
        }

        if (out.samples.GetCount() < 2)
            return CurveStatus::Degenerate;
        out.total_length = out.samples[out.samples.GetCount() - 1].distance;
        if (!(out.total_length > 0.0f) || !std::isfinite(out.total_length))
            return CurveStatus::Degenerate;
        return CurveStatus::Ok;
    }

    CurveStatus EvaluateCurveAtDistance(const CurveData &curve,
                                        const CurvePath &path,
                                        const float distance,
                                        const bool wrap_closed,
                                        CurvePathQuery &out)
    {
        const int count = path.samples.GetCount();
        if (count < 2 || !(path.total_length > 0.0f) || !std::isfinite(path.total_length))
            return CurveStatus::Degenerate;
        if (!std::isfinite(distance))
            return CurveStatus::InvalidParameter;

        float s = distance;
        if (path.closed && wrap_closed)
        {
            s = std::fmod(s, path.total_length);
            if (s < 0.0f) s += path.total_length;
        }
        else
        {
            if (s < 0.0f) s = 0.0f;
            if (s > path.total_length) s = path.total_length;
        }

        int lo = 0;
        int hi = count - 1;
        while (lo < hi)
        {
            const int mid = (lo + hi) / 2;
            if (path.samples[mid].distance <= s)
                lo = mid + 1;
            else
                hi = mid;
        }
        int base = lo - 1;
        if (base < 0) base = 0;

        const CurveBakedSample &a = path.samples[base];
        out = CurvePathQuery{};
        out.distance = s;
        out.parameter = a.parameter;
        out.position = a.position;
        out.tangent = a.tangent;
        out.has_tangent = a.has_tangent;

        if (std::fabs(a.distance - s) <= 1e-7f || base + 1 >= count)
            return CurveStatus::Ok;

        const float span = path.samples[base + 1].distance - a.distance;
        if (span <= 1e-12f)
            return CurveStatus::Ok;
        const CurveBakedSample &b = path.samples[base + 1];
        const float u = (s - a.distance) / span;
        out.parameter = a.parameter + (b.parameter - a.parameter) * u;
        CurveEvalResult ev;
        if (EvaluateCurve(curve, out.parameter, ev) == CurveStatus::Ok)
        {
            out.position = ev.position;
            out.tangent = ev.tangent;
            out.has_tangent = ev.has_tangent;
        }
        else
        {
            out.position = Lerp(a.position, b.position, u);
            const math::Vector3f t = Lerp(a.tangent, b.tangent, u);
            out.has_tangent = Normalize(t, out.tangent);
        }
        return CurveStatus::Ok;
    }

    CurveStatus FindNearestOnCurve(const CurveData &curve,
                                   const CurvePath &path,
                                   const math::Vector3f &point,
                                   CurveNearestResult &out)
    {
        (void)curve;
        const int count = path.samples.GetCount();
        if (count < 2 || !(path.total_length > 0.0f))
            return CurveStatus::Degenerate;
        if (!IsFinite(point))
            return CurveStatus::NonFinite;

        float best_d2 = 1e30f;
        out = CurveNearestResult{};
        for (int i = 0; i < count; ++i)
        {
            const math::Vector3f d = Sub(point, path.samples[i].position);
            const float d2 = LengthSquared(d);
            if (d2 < best_d2)
            {
                best_d2 = d2;
                out.distance = std::sqrt(d2);
                out.parameter = path.samples[i].parameter;
                out.path_distance = path.samples[i].distance;
                out.position = path.samples[i].position;
            }
            if (i == 0 || path.samples[i].break_before)
                continue;
            const CurveBakedSample &a = path.samples[i - 1];
            const CurveBakedSample &b = path.samples[i];
            const math::Vector3f ab = Sub(b.position, a.position);
            const float len2 = LengthSquared(ab);
            if (len2 <= 1e-12f)
                continue;
            const float u = Clamp01(Dot(Sub(point, a.position), ab) / len2);
            const math::Vector3f pos = Add(a.position, Mul(ab, u));
            const float d2seg = LengthSquared(Sub(point, pos));
            if (d2seg < best_d2)
            {
                best_d2 = d2seg;
                out.distance = std::sqrt(d2seg);
                out.position = pos;
                out.parameter = a.parameter + (b.parameter - a.parameter) * u;
                out.path_distance = a.distance + (b.distance - a.distance) * u;
            }
        }
        return CurveStatus::Ok;
    }

    CurveStatus SampleCurveFrames(const CurveData &curve,
                                  const CurvePath &path,
                                  const uint32_t sample_count,
                                  const bool include_end,
                                  const CurveFrameOptions &options,
                                  ValueArray<CurveFrame> &out)
    {
        out.Clear();
        if (sample_count == 0 || !(path.total_length > 0.0f))
            return CurveStatus::Degenerate;
        if (!IsFinite(options.initial_up) || LengthSquared(options.initial_up) <= 1e-12f)
            return CurveStatus::InvalidParameter;

        ValueArray<float> distances;
        distances.Reserve(static_cast<int>(sample_count));
        if (sample_count == 1u)
        {
            distances.Add(0.0f);
        }
        else if (include_end)
        {
            for (uint32_t i = 0; i < sample_count; ++i)
                distances.Add(path.total_length * static_cast<float>(i) / static_cast<float>(sample_count - 1u));
        }
        else
        {
            const float step = path.total_length / static_cast<float>(sample_count);
            for (uint32_t i = 0; i < sample_count; ++i)
                distances.Add(step * static_cast<float>(i));
        }

        if (!BuildFramesAtDistances(curve, path, distances, options, out))
            return CurveStatus::Degenerate;
        return CurveStatus::Ok;
    }

    CurveStatus SampleCurveFramesBySpacing(const CurveData &curve,
                                           const CurvePath &path,
                                           const float spacing,
                                           const CurveFrameOptions &options,
                                           ValueArray<CurveFrame> &out)
    {
        out.Clear();
        if (!(path.total_length > 0.0f) || !std::isfinite(spacing) || spacing <= 0.0f)
            return CurveStatus::InvalidParameter;
        if (!IsFinite(options.initial_up) || LengthSquared(options.initial_up) <= 1e-12f)
            return CurveStatus::InvalidParameter;

        ValueArray<float> distances;
        const float total = path.total_length;
        const float count_f = total / spacing;
        if (count_f > 1000000.0f)
            return CurveStatus::SegmentLimitExceeded;
        uint32_t count = static_cast<uint32_t>(count_f);
        for (uint32_t i = 0; i <= count; ++i)
        {
            const float d = spacing * static_cast<float>(i);
            if (d >= total - 1e-5f)
            {
                distances.Add(total);
                break;
            }
            distances.Add(d);
        }
        if (distances.IsEmpty() || distances[distances.GetCount() - 1] < total - 1e-6f)
            distances.Add(total);
        if (!BuildFramesAtDistances(curve, path, distances, options, out))
            return CurveStatus::Degenerate;
        return CurveStatus::Ok;
    }

    CurveStatus SampleCurveTrajectory(const CurveData &curve,
                                      const CurvePath &path,
                                      const CurveMotionKey *keys,
                                      const uint32_t key_count,
                                      const float time,
                                      const bool wrap_closed,
                                      CurvePathQuery &out)
    {
        if (!keys || key_count < 2 || !std::isfinite(time))
            return CurveStatus::InvalidParameter;
        for (uint32_t i = 0; i < key_count; ++i)
        {
            if (!std::isfinite(keys[i].time) || !std::isfinite(keys[i].normalized_distance)
             || keys[i].normalized_distance < -1e-6f || keys[i].normalized_distance > 1.0f + 1e-6f)
                return CurveStatus::InvalidParameter;
            if (i > 0 && keys[i].time <= keys[i - 1u].time)
                return CurveStatus::InvalidParameter;
        }
        if (time < keys[0].time - 1e-6f || time > keys[key_count - 1u].time + 1e-6f)
            return CurveStatus::InvalidParameter;

        float norm_distance = keys[0].normalized_distance;
        if (time >= keys[key_count - 1u].time)
            norm_distance = keys[key_count - 1u].normalized_distance;
        else
        {
            for (uint32_t i = 0; i + 1u < key_count; ++i)
            {
                if (time <= keys[i + 1u].time)
                {
                    const float span = keys[i + 1u].time - keys[i].time;
                    const float u = span > 1e-12f ? (time - keys[i].time) / span : 0.0f;
                    norm_distance = keys[i].normalized_distance
                        + (keys[i + 1u].normalized_distance - keys[i].normalized_distance) * u;
                    break;
                }
            }
        }
        return EvaluateCurveAtDistance(curve, path, norm_distance * path.total_length, wrap_closed, out);
    }

    CurveStatus BuildSplineMeshSections(const CurveData &curve,
                                        const CurvePath &path,
                                        const uint32_t section_count,
                                        const CurveFrameOptions &options,
                                        ValueArray<SplineMeshSection> &out)
    {
        out.Clear();
        if (section_count == 0 || section_count > 100000u || !(path.total_length > 0.0f))
            return CurveStatus::InvalidParameter;

        ValueArray<float> distances;
        distances.Reserve(static_cast<int>(section_count) + 1);
        for (uint32_t i = 0; i <= section_count; ++i)
            distances.Add(path.total_length * static_cast<float>(i) / static_cast<float>(section_count));

        ValueArray<CurveFrame> frames;
        if (!BuildFramesAtDistances(curve, path, distances, options, frames))
            return CurveStatus::Degenerate;
        if (frames.GetCount() != static_cast<int>(section_count) + 1)
            return CurveStatus::Degenerate;

        out.Reserve(static_cast<int>(section_count));
        for (uint32_t i = 0; i < section_count; ++i)
        {
            const CurveFrame &a = frames[static_cast<int>(i)];
            const CurveFrame &b = frames[static_cast<int>(i + 1u)];
            SplineMeshSection section;
            section.start_distance = a.distance;
            section.end_distance = b.distance;
            section.start_position = a.position;
            section.end_position = b.position;
            section.start_tangent = a.tangent;
            section.end_tangent = b.tangent;
            section.start_normal = a.normal;
            section.start_binormal = a.binormal;
            section.end_normal = b.normal;
            section.end_binormal = b.binormal;
            section.start_scale = a.scale;
            section.end_scale = b.scale;
            section.start_roll_rad = a.roll_rad;
            section.end_roll_rad = b.roll_rad;
            out.Add(section);
        }
        return CurveStatus::Ok;
    }

    CurveStatus TransformCurvePositionToWorld(const math::Matrix4f &world,
                                              const math::Vector3f &local_position,
                                              math::Vector3f &out_position)
    {
        if (!IsFinite(local_position))
            return CurveStatus::NonFinite;
        const glm::vec4 p = world * glm::vec4(local_position.x, local_position.y, local_position.z, 1.0f);
        out_position = math::Vector3f(p.x, p.y, p.z);
        return IsFinite(out_position) ? CurveStatus::Ok : CurveStatus::NonFinite;
    }

    CurveStatus TransformCurvePointToWorld(const math::Matrix4f &world,
                                           const math::Vector3f &local_position,
                                           math::Vector3f &out_position)
    {
        return TransformCurvePositionToWorld(world, local_position, out_position);
    }

    CurveStatus TransformCurveDirectionToWorld(const math::Matrix4f &world,
                                               const math::Vector3f &local_direction,
                                               math::Vector3f &out_direction)
    {
        if (!IsFinite(local_direction))
            return CurveStatus::NonFinite;
        const glm::vec4 d = world * glm::vec4(local_direction.x, local_direction.y, local_direction.z, 0.0f);
        math::Vector3f dir(d.x, d.y, d.z);
        if (!Normalize(dir, out_direction))
            return CurveStatus::Degenerate;
        return CurveStatus::Ok;
    }

    CurveStatus TransformCurveFrameToWorld(const math::Matrix4f &world,
                                           const CurveFrame &local,
                                           CurveWorldSample &out)
    {
        out = CurveWorldSample{};
        CurveStatus s = TransformCurvePositionToWorld(world, local.position, out.position);
        if (s != CurveStatus::Ok) return s;
        s = TransformCurveDirectionToWorld(world, local.tangent, out.tangent);
        if (s != CurveStatus::Ok) return s;
        s = TransformCurveDirectionToWorld(world, local.normal, out.normal);
        if (s != CurveStatus::Ok) return s;
        s = TransformCurveDirectionToWorld(world, local.binormal, out.binormal);
        if (s != CurveStatus::Ok) return s;
        out.roll_rad = local.roll_rad;
        out.scale = local.scale;
        return CurveStatus::Ok;
    }
}//namespace hgl::curve
