#pragma once

#include <hgl/curve/CurveTypes.h>
#include <cmath>

namespace hgl::curve::detail
{
    inline bool IsFinite(const float v)
    {
        return std::isfinite(v);
    }

    inline bool IsFinite(const math::Vector3f &v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    inline math::Vector3f Add(const math::Vector3f &a, const math::Vector3f &b)
    {
        return math::Vector3f(a.x + b.x, a.y + b.y, a.z + b.z);
    }

    inline math::Vector3f Sub(const math::Vector3f &a, const math::Vector3f &b)
    {
        return math::Vector3f(a.x - b.x, a.y - b.y, a.z - b.z);
    }

    inline math::Vector3f Mul(const math::Vector3f &a, const float s)
    {
        return math::Vector3f(a.x * s, a.y * s, a.z * s);
    }

    inline math::Vector3f Div(const math::Vector3f &a, const float s)
    {
        const float inv = 1.0f / s;
        return math::Vector3f(a.x * inv, a.y * inv, a.z * inv);
    }

    inline float Dot(const math::Vector3f &a, const math::Vector3f &b)
    {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }

    inline math::Vector3f Cross(const math::Vector3f &a, const math::Vector3f &b)
    {
        return math::Vector3f(
            a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x);
    }

    inline float LengthSquared(const math::Vector3f &a)
    {
        return Dot(a, a);
    }

    inline float Length(const math::Vector3f &a)
    {
        return std::sqrt(LengthSquared(a));
    }

    inline bool Normalize(const math::Vector3f &v, math::Vector3f &out)
    {
        const float len = Length(v);
        if (!std::isfinite(len) || len <= 1e-8f)
        {
            out = math::Vector3f(0.0f, 0.0f, 0.0f);
            return false;
        }
        out = Div(v, len);
        return true;
    }

    inline float Clamp01(const float v)
    {
        return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    }

    inline math::Vector3f Lerp(const math::Vector3f &a, const math::Vector3f &b, const float u)
    {
        return Add(Mul(a, 1.0f - u), Mul(b, u));
    }

    inline float SmoothStep(const float u)
    {
        return u * u * (3.0f - 2.0f * u);
    }

    // CurveNurbs.cpp
    CurveStatus EvaluateNurbsInternal(const CurveData &curve,
                                      float native_u,
                                      math::Vector3f &out_position,
                                      math::Vector3f &out_derivative);
    bool GetNurbsDomain(const CurveData &curve, float &out_begin, float &out_end);
}

namespace hgl::curve::detail
{
    CurveStatus EvaluateBaseSegment(const CurveData &curve,
                                    uint32_t segment_index,
                                    float segment_t,
                                    CurveSegmentEval &out);
    math::Vector3f AutoTangent(const CurveData &curve, uint32_t node_index, bool clamped);
    void SegmentRange(const CurveData &curve,
                      uint32_t segment_index,
                      uint32_t segment_count,
                      float &out_t0,
                      float &out_t1);
}
