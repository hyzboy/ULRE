#pragma once

#include <hgl/curve/CurvePath.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <cstdint>

namespace hgl::ecs::spline
{
    struct CanonicalCurveData
    {
        curve::CurveData value;
    };

    struct SplinePathKey
    {
        uint64_t hash = 0u;
        curve::CurveBakeOptions options{};
        CanonicalCurveData curve;

        bool operator==(const SplinePathKey &other) const noexcept;
    };

    struct SplineSectionKey
    {
        uint64_t hash = 0u;
        SplinePathKey path;
        SplineBakeMode mode = SplineBakeMode::Curve3D;
        uint32_t section_count = 0u;
        curve::CurveFrameOptions frame_options{};
        math::Vector3f ribbon_up{0.0f, 0.0f, 1.0f};

        bool operator==(const SplineSectionKey &other) const noexcept;
    };

    /// Validate and normalize only fields that affect curve evaluation; ids/edit modes/rotation hints are excluded.
    curve::CurveStatus MakeCanonicalCurveData(const curve::CurveData &source, CanonicalCurveData &out);
    curve::CurveStatus MakeSplinePathKey(const curve::CurveData &curve, const curve::CurveBakeOptions &options, SplinePathKey &out);
    curve::CurveStatus MakeSplineSectionKey(const SplinePathKey &path,
                                           SplineBakeMode mode,
                                           uint32_t section_count,
                                           const curve::CurveFrameOptions &frame_options,
                                           const math::Vector3f &ribbon_up,
                                           SplineSectionKey &out);
}
