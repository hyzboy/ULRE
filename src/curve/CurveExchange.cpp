#include <hgl/curve/CurveExchange.h>
#include <hgl/curve/CurvePath.h>
#include "CurveInternal.h"

#include <cmath>

namespace hgl::curve
{
    using namespace detail;

    namespace
    {
        void ResetResult(CurveExchangeResult &result)
        {
            result.status = CurveExchangeStatus::Exact;
            result.max_error = 0.0f;
            result.diagnostic.Clear();
        }

        CurveExchangeStatus FinishError(CurveExchangeResult &result, const char *message)
        {
            result.status = CurveExchangeStatus::Unsupported;
            result.max_error = 0.0f;
            result.diagnostic = message;
            return CurveExchangeStatus::Unsupported;
        }

        CurveExchangeStatus FinishApprox(CurveExchangeResult &result, const float error, const char *message)
        {
            result.status = CurveExchangeStatus::Approximated;
            result.max_error = error;
            result.diagnostic = message;
            return CurveExchangeStatus::Approximated;
        }

        bool ValidOptions(const CurveExchangeOptions &options)
        {
            return std::isfinite(options.unit_scale) && options.unit_scale > 0.0f
                && std::isfinite(options.approximation_tolerance) && options.approximation_tolerance > 0.0f
                && options.approximation_max_segments >= 1u && options.approximation_max_segments <= 100000u;
        }

        math::Vector3f ScaleVec(const math::Vector3f &v, const float s)
        {
            return math::Vector3f(v.x * s, v.y * s, v.z * s);
        }

        math::Vector3f UnscaleVec(const math::Vector3f &v, const float s)
        {
            const float inv = 1.0f / s;
            return math::Vector3f(v.x * inv, v.y * inv, v.z * inv);
        }

        math::Vector3f ToUnrealVector(const math::Vector3f &v, const CurveExchangeOptions &o)
        {
            return math::Vector3f(v.x * o.unit_scale,
                                   (o.unreal_left_handed ? -v.y : v.y) * o.unit_scale,
                                   v.z * o.unit_scale);
        }

        math::Vector3f FromUnrealVector(const math::Vector3f &v, const CurveExchangeOptions &o)
        {
            const float inv = 1.0f / o.unit_scale;
            return math::Vector3f(v.x * inv,
                                   (o.unreal_left_handed ? -v.y : v.y) * inv,
                                   v.z * inv);
        }

        math::Vector3f ToUnrealRotation(const math::Vector3f &euler_deg, const CurveExchangeOptions &o)
        {
            if (!o.unreal_left_handed)
                return euler_deg;
            return math::Vector3f(-euler_deg.x, euler_deg.y, -euler_deg.z);
        }

        math::Vector3f FromUnrealRotation(const math::Vector3f &euler_deg, const CurveExchangeOptions &o)
        {
            if (!o.unreal_left_handed)
                return euler_deg;
            return math::Vector3f(-euler_deg.x, euler_deg.y, -euler_deg.z);
        }

        bool SameKnots(const ValueArray<float> &a, const ValueArray<float> &b)
        {
            if (a.GetCount() != b.GetCount())
                return false;
            for (int i = 0; i < a.GetCount(); ++i)
                if (std::fabs(a[i] - b[i]) > 1e-5f)
                    return false;
            return true;
        }

        BlenderHandleType ToBlenderHandleType(const CurveHandleMode mode)
        {
            switch (mode)
            {
                case CurveHandleMode::Free: return BlenderHandleType::Free;
                case CurveHandleMode::Aligned: return BlenderHandleType::Aligned;
                case CurveHandleMode::Vector: return BlenderHandleType::Vector;
                case CurveHandleMode::Auto: return BlenderHandleType::Auto;
                default: return BlenderHandleType::Free;
            }
        }

        CurveHandleMode FromBlenderHandleType(const BlenderHandleType mode)
        {
            switch (mode)
            {
                case BlenderHandleType::Free: return CurveHandleMode::Free;
                case BlenderHandleType::Aligned: return CurveHandleMode::Aligned;
                case BlenderHandleType::Vector: return CurveHandleMode::Vector;
                case BlenderHandleType::Auto: return CurveHandleMode::Auto;
                default: return CurveHandleMode::Free;
            }
        }

        UnrealSplinePointType ToUnrealType(const CurveNodeInterp mode)
        {
            switch (mode)
            {
                case CurveNodeInterp::Linear: return UnrealSplinePointType::Linear;
                case CurveNodeInterp::Constant: return UnrealSplinePointType::Constant;
                case CurveNodeInterp::CurveCustom: return UnrealSplinePointType::CurveCustomTangent;
                case CurveNodeInterp::CurveAuto: return UnrealSplinePointType::Curve;
                case CurveNodeInterp::CurveClamped: return UnrealSplinePointType::CurveClamped;
                default: return UnrealSplinePointType::CurveCustomTangent;
            }
        }

        CurveNodeInterp FromUnrealType(const UnrealSplinePointType type)
        {
            switch (type)
            {
                case UnrealSplinePointType::Linear: return CurveNodeInterp::Linear;
                case UnrealSplinePointType::Constant: return CurveNodeInterp::Constant;
                case UnrealSplinePointType::CurveCustomTangent: return CurveNodeInterp::CurveCustom;
                case UnrealSplinePointType::Curve: return CurveNodeInterp::CurveAuto;
                case UnrealSplinePointType::CurveClamped: return CurveNodeInterp::CurveClamped;
                default: return CurveNodeInterp::CurveCustom;
            }
        }

        bool IsAutoMode(const CurveNodeInterp mode)
        {
            return mode == CurveNodeInterp::CurveAuto || mode == CurveNodeInterp::CurveClamped;
        }

        // 计算 Hermite 某段的局部参数切线（dP/du，u∈[0,1]）；Constant 返回 false。
        bool HermiteSegmentTangents(const CurveData &curve,
                                    const uint32_t seg,
                                    CurveNodeInterp &out_mode,
                                    math::Vector3f &out_t0,
                                    math::Vector3f &out_t1)
        {
            const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());
            const uint32_t i = seg;
            const uint32_t j = curve.closed ? (i + 1u) % n : i + 1u;
            const CurveNode &a = curve.nodes[static_cast<int>(i)];
            const CurveNode &b = curve.nodes[static_cast<int>(j)];
            out_mode = a.interp;
            if (a.interp == CurveNodeInterp::Constant)
            {
                out_t0 = math::Vector3f(0,0,0);
                out_t1 = math::Vector3f(0,0,0);
                return false;
            }
            if (a.interp == CurveNodeInterp::Linear)
            {
                const math::Vector3f chord = Sub(b.position, a.position);
                out_t0 = chord;
                out_t1 = chord;
                return true;
            }
            if (a.interp == CurveNodeInterp::CurveCustom)
            {
                out_t0 = a.leave_tangent;
                out_t1 = b.arrive_tangent;
                return true;
            }
            const bool clamped = a.interp == CurveNodeInterp::CurveClamped;
            out_t0 = AutoTangent(curve, i, clamped);
            out_t1 = AutoTangent(curve, j, clamped);
            return true;
        }
    }

    const char *GetCurveExchangeStatusName(const CurveExchangeStatus status)
    {
        switch (status)
        {
            case CurveExchangeStatus::Exact: return "Exact";
            case CurveExchangeStatus::Approximated: return "Approximated";
            case CurveExchangeStatus::Unsupported: return "Unsupported";
            default: return "Unknown";
        }
    }

    CurveExchangeStatus ConvertToBlender(const CurveData &curve,
                                         const CurveExchangeOptions &options,
                                         BlenderSplineData &out,
                                         CurveExchangeResult &result)
    {
        out = BlenderSplineData{};
        ResetResult(result);
        if (!ValidOptions(options))
        {
            FinishError(result, "invalid exchange options");
            return CurveExchangeStatus::Unsupported;
        }
        if (ValidateCurve(curve) != CurveStatus::Ok)
        {
            FinishError(result, "invalid ULRE curve");
            return CurveExchangeStatus::Unsupported;
        }

        const int n = curve.nodes.GetCount();
        if (curve.kind == CurveKind::Polyline)
        {
            out.type = BlenderSplineType::Poly;
            out.cyclic = curve.closed;
            for (int i = 0; i < n; ++i)
            {
                BlenderPoint p;
                p.co = ScaleVec(curve.nodes[i].position, options.unit_scale);
                p.weight = 1.0f;
                out.points.Add(p);
            }
            return CurveExchangeStatus::Exact;
        }

        if (curve.kind == CurveKind::CubicBezier)
        {
            out.type = BlenderSplineType::Bezier;
            out.cyclic = curve.closed;
            for (int i = 0; i < n; ++i)
            {
                const CurveNode &node = curve.nodes[i];
                BlenderPoint p;
                p.co = ScaleVec(node.position, options.unit_scale);
                p.handle_left = ScaleVec(Add(node.position, node.handle_in), options.unit_scale);
                p.handle_right = ScaleVec(Add(node.position, node.handle_out), options.unit_scale);
                p.handle_type = ToBlenderHandleType(node.handle_mode);
                p.weight = 1.0f;
                out.points.Add(p);
            }
            return CurveExchangeStatus::Exact;
        }

        if (curve.kind == CurveKind::CubicHermite)
        {
            const uint32_t segments = GetCurveSegmentCount(curve);
            for (uint32_t s = 0; s < segments; ++s)
            {
                const uint32_t src = s;
                if (curve.nodes[static_cast<int>(src)].interp == CurveNodeInterp::Constant)
                {
                    out = BlenderSplineData{};
                    FinishError(result, "Constant Hermite discontinuity cannot be represented by one continuous Blender spline");
                    return CurveExchangeStatus::Unsupported;
                }
            }
            out.type = BlenderSplineType::Bezier;
            out.cyclic = curve.closed;
            for (int i = 0; i < n; ++i)
            {
                const CurveNode &node = curve.nodes[i];
                BlenderPoint p;
                p.co = ScaleVec(node.position, options.unit_scale);
                p.handle_left = p.co;
                p.handle_right = p.co;
                p.handle_type = BlenderHandleType::Free;
                p.weight = 1.0f;
                out.points.Add(p);
            }
            for (uint32_t s = 0; s < segments; ++s)
            {
                CurveNodeInterp mode = CurveNodeInterp::Linear;
                math::Vector3f t0, t1;
                if (!HermiteSegmentTangents(curve, s, mode, t0, t1))
                {
                    out = BlenderSplineData{};
                    FinishError(result, "Constant Hermite segment unsupported in Blender");
                    return CurveExchangeStatus::Unsupported;
                }
                const uint32_t i = s;
                const uint32_t j = curve.closed ? (i + 1u) % static_cast<uint32_t>(n) : i + 1u;
                const math::Vector3f p0 = curve.nodes[static_cast<int>(i)].position;
                const math::Vector3f p3 = curve.nodes[static_cast<int>(j)].position;
                const math::Vector3f p1 = Add(p0, Div(t0, 3.0f));
                const math::Vector3f p2 = Sub(p3, Div(t1, 3.0f));
                BlenderPoint &bi = out.points[static_cast<int>(i)];
                BlenderPoint &bj = out.points[static_cast<int>(j)];
                bi.handle_right = ScaleVec(p1, options.unit_scale);
                bj.handle_left = ScaleVec(p2, options.unit_scale);
            }
            return CurveExchangeStatus::Exact;
        }

        // NURBS：仅规范化节点规则可直接映射；其他节点向量按容差采样成 Poly。
        ValueArray<float> expected;
        if (BuildNurbsKnots(static_cast<uint32_t>(n), curve.degree, curve.closed, expected)
         && SameKnots(curve.knots, expected))
        {
            out.type = BlenderSplineType::Nurbs;
            out.cyclic = curve.closed;
            out.order_u = curve.degree + 1u;
            out.use_endpoint_u = !curve.closed;
            out.use_bezier_u = false;
            for (int i = 0; i < n; ++i)
            {
                BlenderPoint p;
                p.co = ScaleVec(curve.nodes[i].position, options.unit_scale);
                p.weight = curve.weights[i];
                out.points.Add(p);
            }
            return CurveExchangeStatus::Exact;
        }

        if (!options.allow_approximation)
        {
            FinishError(result, "Blender cannot represent arbitrary NURBS knot vector exactly; enable approximation");
            return CurveExchangeStatus::Unsupported;
        }
        CurveBakeOptions bo;
        bo.tolerance = options.approximation_tolerance / options.unit_scale;
        bo.max_segments = options.approximation_max_segments;
        CurvePath path;
        if (BakeCurvePath(curve, bo, path) != CurveStatus::Ok)
        {
            FinishError(result, "NURBS approximation bake failed");
            return CurveExchangeStatus::Unsupported;
        }
        out.type = BlenderSplineType::Poly;
        out.cyclic = false;
        for (int i = 0; i < path.samples.GetCount(); ++i)
        {
            BlenderPoint p;
            p.co = ScaleVec(path.samples[i].position, options.unit_scale);
            p.weight = 1.0f;
            out.points.Add(p);
        }
        return FinishApprox(result, options.approximation_tolerance * options.unit_scale,
                            "custom NURBS knot vector approximated as Blender Poly within tolerance");
    }

    CurveExchangeStatus ConvertFromBlender(const BlenderSplineData &data,
                                           const CurveExchangeOptions &options,
                                           CurveData &out,
                                           CurveExchangeResult &result)
    {
        out = CurveData{};
        ResetResult(result);
        if (!ValidOptions(options))
        {
            FinishError(result, "invalid exchange options");
            return CurveExchangeStatus::Unsupported;
        }
        const int n = data.points.GetCount();
        if (n < 2)
        {
            FinishError(result, "Blender spline needs at least two points");
            return CurveExchangeStatus::Unsupported;
        }

        if (data.type == BlenderSplineType::Poly)
        {
            ValueArray<math::Vector3f> pts;
            for (int i = 0; i < n; ++i)
            {
                if (!IsFinite(data.points[i].co)) { FinishError(result, "non-finite Blender point"); return CurveExchangeStatus::Unsupported; }
                pts.Add(UnscaleVec(data.points[i].co, options.unit_scale));
            }
            out = MakePolylineCurve(pts.GetData(), static_cast<uint32_t>(n), data.cyclic);
            return CurveExchangeStatus::Exact;
        }

        if (data.type == BlenderSplineType::Bezier)
        {
            for (int i = 0; i < n; ++i)
            {
                const BlenderPoint &bp = data.points[i];
                if (!IsFinite(bp.co) || !IsFinite(bp.handle_left) || !IsFinite(bp.handle_right))
                {
                    FinishError(result, "non-finite Blender Bezier data");
                    return CurveExchangeStatus::Unsupported;
                }
                CurveNode node = MakeCurveNode(UnscaleVec(bp.co, options.unit_scale), static_cast<uint32_t>(i + 1), CurveNodeInterp::CurveCustom);
                const math::Vector3f co = UnscaleVec(bp.co, options.unit_scale);
                node.handle_in = Sub(UnscaleVec(bp.handle_left, options.unit_scale), co);
                node.handle_out = Sub(UnscaleVec(bp.handle_right, options.unit_scale), co);
                node.handle_mode = FromBlenderHandleType(bp.handle_type);
                out.nodes.Add(node);
            }
            out.kind = CurveKind::CubicBezier;
            out.closed = data.cyclic;
            if (ValidateCurve(out) != CurveStatus::Ok)
            {
                out = CurveData{};
                FinishError(result, "mapped Blender Bezier curve invalid");
                return CurveExchangeStatus::Unsupported;
            }
            return CurveExchangeStatus::Exact;
        }

        if (data.type == BlenderSplineType::Nurbs)
        {
            if (data.order_u < 2 || data.order_u > kCurveMaxDegree + 1u || data.use_bezier_u)
            {
                FinishError(result, "unsupported Blender NURBS order or Bezier-NURBS mode");
                return CurveExchangeStatus::Unsupported;
            }
            if (!data.cyclic && !data.use_endpoint_u)
            {
                FinishError(result, "open Blender NURBS without endpoint is not representable by canonical ULRE NURBS");
                return CurveExchangeStatus::Unsupported;
            }
            const uint32_t degree = data.order_u - 1u;
            ValueArray<math::Vector3f> pts;
            ValueArray<float> weights;
            for (int i = 0; i < n; ++i)
            {
                const BlenderPoint &bp = data.points[i];
                if (!IsFinite(bp.co) || !std::isfinite(bp.weight) || bp.weight <= 0.0f)
                {
                    FinishError(result, "invalid Blender NURBS control point/weight");
                    return CurveExchangeStatus::Unsupported;
                }
                pts.Add(UnscaleVec(bp.co, options.unit_scale));
                weights.Add(bp.weight);
            }
            out = MakeNurbsCurve(pts.GetData(), weights.GetData(), static_cast<uint32_t>(n), degree, data.cyclic);
            ValueArray<float> knots;
            if (!BuildNurbsKnots(static_cast<uint32_t>(n), degree, data.cyclic, knots))
            {
                out = CurveData{};
                FinishError(result, "invalid Blender NURBS topology");
                return CurveExchangeStatus::Unsupported;
            }
            out.knots = knots;
            if (ValidateCurve(out) != CurveStatus::Ok)
            {
                out = CurveData{};
                FinishError(result, "mapped Blender NURBS curve invalid");
                return CurveExchangeStatus::Unsupported;
            }
            return CurveExchangeStatus::Exact;
        }

        FinishError(result, "unknown Blender spline type");
        return CurveExchangeStatus::Unsupported;
    }

    CurveExchangeStatus ConvertToUnreal(const CurveData &curve,
                                        const CurveExchangeOptions &options,
                                        UnrealSplineData &out,
                                        CurveExchangeResult &result)
    {
        out = UnrealSplineData{};
        ResetResult(result);
        if (!ValidOptions(options))
        {
            FinishError(result, "invalid exchange options");
            return CurveExchangeStatus::Unsupported;
        }
        if (ValidateCurve(curve) != CurveStatus::Ok)
        {
            FinishError(result, "invalid ULRE curve");
            return CurveExchangeStatus::Unsupported;
        }
        const uint32_t n = static_cast<uint32_t>(curve.nodes.GetCount());

        if (curve.kind == CurveKind::Nurbs)
        {
            if (!options.allow_approximation)
            {
                FinishError(result, "Unreal has no native NURBS spline; enable approximation");
                return CurveExchangeStatus::Unsupported;
            }
            CurveBakeOptions bo;
            bo.tolerance = options.approximation_tolerance / options.unit_scale;
            bo.max_segments = options.approximation_max_segments;
            CurvePath path;
            if (BakeCurvePath(curve, bo, path) != CurveStatus::Ok)
            {
                FinishError(result, "NURBS approximation bake failed");
                return CurveExchangeStatus::Unsupported;
            }
            out.closed_loop = false;
            for (int i = 0; i < path.samples.GetCount(); ++i)
            {
                const CurveBakedSample &s = path.samples[i];
                UnrealSplinePoint p;
                p.input_key = path.total_length > 1e-8f ? s.distance / path.total_length : 0.0f;
                p.position = ToUnrealVector(s.position, options);
                p.leave_tangent = ToUnrealVector(s.tangent, options);
                p.arrive_tangent = p.leave_tangent;
                p.scale = math::Vector3f(1,1,1);
                p.type = UnrealSplinePointType::Linear;
                out.points.Add(p);
            }
            return FinishApprox(result, options.approximation_tolerance * options.unit_scale,
                                "NURBS approximated as Unreal linear points within tolerance");
        }

        const uint32_t segments = GetCurveSegmentCount(curve);
        bool uses_auto = false;
        ValueArray<math::Vector3f> local_leave;
        ValueArray<math::Vector3f> local_arrive;
        local_leave.Resize(static_cast<int>(n));
        local_arrive.Resize(static_cast<int>(n));
        for (uint32_t i = 0; i < n; ++i)
        {
            local_leave[static_cast<int>(i)] = math::Vector3f(0,0,0);
            local_arrive[static_cast<int>(i)] = math::Vector3f(0,0,0);
        }

        for (uint32_t s = 0; s < segments; ++s)
        {
            const uint32_t i = s;
            const uint32_t j = curve.closed ? (i + 1u) % n : i + 1u;
            float key0 = 0.0f;
            float key1 = 1.0f;
            if (curve.explicit_keys)
            {
                key0 = curve.nodes[static_cast<int>(i)].key;
                key1 = curve.nodes[static_cast<int>(j)].key;
            }
            else
            {
                key0 = static_cast<float>(i) / static_cast<float>(segments);
                key1 = static_cast<float>(i + 1u) / static_cast<float>(segments);
            }
            const float dt = key1 - key0;
            if (!(dt > 1e-8f))
            {
                FinishError(result, "invalid key span for tangent conversion");
                return CurveExchangeStatus::Unsupported;
            }

            math::Vector3f t0, t1;
            if (curve.kind == CurveKind::Polyline)
            {
                const math::Vector3f chord = Sub(curve.nodes[static_cast<int>(j)].position, curve.nodes[static_cast<int>(i)].position);
                t0 = chord;
                t1 = chord;
            }
            else if (curve.kind == CurveKind::CubicBezier)
            {
                const CurveNode &a = curve.nodes[static_cast<int>(i)];
                const CurveNode &b = curve.nodes[static_cast<int>(j)];
                t0 = Mul(a.handle_out, 3.0f);
                t1 = Mul(b.handle_in, -3.0f);
            }
            else
            {
                CurveNodeInterp mode = CurveNodeInterp::Linear;
                if (!HermiteSegmentTangents(curve, s, mode, t0, t1))
                {
                    t0 = math::Vector3f(0,0,0);
                    t1 = math::Vector3f(0,0,0);
                }
                if (IsAutoMode(mode))
                    uses_auto = true;
            }
            local_leave[static_cast<int>(i)] = Div(t0, dt);
            local_arrive[static_cast<int>(j)] = Div(t1, dt);
        }

        out.closed_loop = curve.closed;
        out.points.Reserve(static_cast<int>(n));
        for (uint32_t i = 0; i < n; ++i)
        {
            const CurveNode &node = curve.nodes[static_cast<int>(i)];
            UnrealSplinePoint p;
            if (curve.explicit_keys)
                p.input_key = node.key;
            else if (segments > 0)
                p.input_key = static_cast<float>(i) / static_cast<float>(segments);
            p.position = ToUnrealVector(node.position, options);
            p.arrive_tangent = ToUnrealVector(local_arrive[static_cast<int>(i)], options);
            p.leave_tangent = ToUnrealVector(local_leave[static_cast<int>(i)], options);
            p.rotation_euler_deg = ToUnrealRotation(node.attributes.rotation_euler_deg, options);
            p.scale = node.attributes.scale;
            if (curve.kind == CurveKind::Polyline)
                p.type = UnrealSplinePointType::Linear;
            else if (curve.kind == CurveKind::CubicBezier)
                p.type = UnrealSplinePointType::CurveCustomTangent;
            else
                p.type = ToUnrealType(node.interp);
            out.points.Add(p);
        }

        if (uses_auto)
            return FinishApprox(result, 0.0f, "auto/clamped Hermite tangent modes may be recomputed by Unreal");
        return CurveExchangeStatus::Exact;
    }

    CurveExchangeStatus ConvertFromUnreal(const UnrealSplineData &data,
                                          const CurveExchangeOptions &options,
                                          CurveData &out,
                                          CurveExchangeResult &result)
    {
        out = CurveData{};
        ResetResult(result);
        if (!ValidOptions(options))
        {
            FinishError(result, "invalid exchange options");
            return CurveExchangeStatus::Unsupported;
        }
        const int n = data.points.GetCount();
        if (n < 2)
        {
            FinishError(result, "Unreal spline needs at least two points");
            return CurveExchangeStatus::Unsupported;
        }
        const float key_first = data.points[0].input_key;
        const float key_last = data.points[n - 1].input_key;
        const float key_span = key_last - key_first;
        if (!std::isfinite(key_span) || key_span <= 1e-6f)
        {
            FinishError(result, "invalid Unreal input key span");
            return CurveExchangeStatus::Unsupported;
        }
        for (int i = 0; i < n; ++i)
        {
            const UnrealSplinePoint &p = data.points[i];
            if (!std::isfinite(p.input_key) || !IsFinite(p.position) || !IsFinite(p.arrive_tangent)
             || !IsFinite(p.leave_tangent) || !IsFinite(p.rotation_euler_deg) || !IsFinite(p.scale)
             || p.scale.x <= 0.0f || p.scale.y <= 0.0f || p.scale.z <= 0.0f)
            {
                FinishError(result, "non-finite or invalid Unreal spline point");
                return CurveExchangeStatus::Unsupported;
            }
            if (i > 0 && p.input_key <= data.points[i - 1].input_key)
            {
                FinishError(result, "Unreal input keys must be strictly increasing");
                return CurveExchangeStatus::Unsupported;
            }
        }

        bool uses_auto = false;
        out.kind = CurveKind::CubicHermite;
        out.closed = data.closed_loop;
        out.explicit_keys = !data.closed_loop;
        for (int i = 0; i < n; ++i)
        {
            const UnrealSplinePoint &p = data.points[i];
            CurveNode node = MakeCurveNode(FromUnrealVector(p.position, options), static_cast<uint32_t>(i + 1), FromUnrealType(p.type));
            node.key = (p.input_key - key_first) / key_span;
            node.arrive_tangent = ScaleVec(FromUnrealVector(p.arrive_tangent, options), key_span);
            node.leave_tangent = ScaleVec(FromUnrealVector(p.leave_tangent, options), key_span);
            node.attributes.rotation_euler_deg = FromUnrealRotation(p.rotation_euler_deg, options);
            node.attributes.scale = p.scale;
            const bool has_outgoing_segment = data.closed_loop || (i + 1 < n);
            if (has_outgoing_segment && IsAutoMode(node.interp))
                uses_auto = true;
            out.nodes.Add(node);
        }
        if (ValidateCurve(out) != CurveStatus::Ok)
        {
            out = CurveData{};
            FinishError(result, "mapped Unreal Hermite curve invalid");
            return CurveExchangeStatus::Unsupported;
        }
        if (data.closed_loop)
            return FinishApprox(result, 0.0f, "closed Unreal loop key/tangent normalization approximated");
        if (uses_auto)
            return FinishApprox(result, 0.0f, "Unreal auto tangent modes are interpreted by ULRE Hermite rules");
        return CurveExchangeStatus::Exact;
    }
}//namespace hgl::curve
