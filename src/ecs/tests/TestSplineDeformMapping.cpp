#include <hgl/curve/CurvePath.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>
#include <limits>

using namespace hgl;
using namespace hgl::curve;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"SplineDeformMapping FAIL: %s", what);
        }
    }

    bool Near(const float a, const float b, const float eps = 1e-5f)
    {
        return std::fabs(a - b) <= eps;
    }

    SplineDeformParams Params(const SplineForwardAxis axis, const float start, const float end)
    {
        SplineDeformParams p;
        p.forward_axis = axis;
        p.local_axis_min = -2.0f;
        p.local_axis_max = 2.0f;
        p.range_start = start;
        p.range_end = end;
        return p;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineDeformMapping"));
    GLogInfo(u8"=== sc-smap: unified spline mapping and section clipping ===");

    const SplineForwardAxis axes[3] = { SplineForwardAxis::X, SplineForwardAxis::Y, SplineForwardAxis::Z };
    for (const SplineForwardAxis axis : axes)
    {
        SplineDeformParams p = Params(axis, 0.25f, 0.75f);
        Check(ValidateSplineDeformParams(p), "X/Y/Z valid mapping accepted");
        float d = 0.0f;
        Check(GetSplineDeformDistance(p, -2.0f, d) && Near(d, 0.25f), "t=0 maps to range_start");
        Check(GetSplineDeformDistance(p, 0.0f, d) && Near(d, 0.5f), "t=0.5 maps to range midpoint");
        Check(GetSplineDeformDistance(p, 2.0f, d) && Near(d, 0.75f), "t=1 maps to range_end");
        Check(GetSplineDeformDistance(p, -10.0f, d) && Near(d, 0.25f), "axis below min clamps");
        Check(GetSplineDeformDistance(p, 10.0f, d) && Near(d, 0.75f), "axis above max clamps");
        Check(!GetSplineDeformDistance(p, std::numeric_limits<float>::quiet_NaN(), d),
              "non-finite local axis rejected");
    }

    SplineDeformParams p = Params(SplineForwardAxis::Y, 0.25f, 0.75f);
    Check(!ValidateSplineDeformRange(-0.01f, 0.5f), "negative range_start rejected");
    Check(!ValidateSplineDeformRange(0.0f, 1.01f), "range_end > 1 rejected");
    Check(!ValidateSplineDeformRange(0.5f, 0.5f), "zero-length range rejected");
    Check(!ValidateSplineDeformRange(0.6f, 0.5f), "reversed range rejected");
    Check(!ValidateSplineDeformRange(std::numeric_limits<float>::infinity(), 0.5f), "infinite start rejected");
    Check(!ValidateSplineDeformRange(0.0f, std::numeric_limits<float>::quiet_NaN()), "NaN end rejected");
    SplineDeformParams degenerate = p;
    degenerate.local_axis_min = 1.0f;
    degenerate.local_axis_max = 1.0f;
    Check(!ValidateSplineDeformParams(degenerate), "degenerate source axis rejected");
    SplineDeformParams nonfinite_axis = p;
    nonfinite_axis.local_axis_max = std::numeric_limits<float>::infinity();
    Check(!ValidateSplineDeformParams(nonfinite_axis), "non-finite source axis rejected");
    SplineDeformParams bad_axis = p;
    bad_axis.forward_axis = static_cast<SplineForwardAxis>(99u);
    Check(!ValidateSplineDeformParams(bad_axis), "unknown forward axis rejected");

    // d boundary locations use section_count, not source vertices.
    constexpr uint32_t N = 4u;
    uint32_t index = 99u;
    float u = -1.0f;
    Check(LocateSplineDeformSection(p, N, -10.0f, index, u) && index == 1u && Near(u, 0.0f),
          "d=0.25 lands at first section boundary");
    Check(LocateSplineDeformSection(p, N, 0.0f, index, u) && index == 2u && Near(u, 0.0f),
          "d=0.5 lands at middle section boundary");
    Check(LocateSplineDeformSection(p, N, 10.0f, index, u) && index == 3u && Near(u, 0.0f),
          "d=0.75 lands at last section start");
    SplineDeformParams full = Params(SplineForwardAxis::Z, 0.0f, 1.0f);
    Check(LocateSplineDeformSection(full, N, 10.0f, index, u) && index == 3u && Near(u, 1.0f),
          "d=1 never indexes beyond last section");
    Check(LocateSplineDeformSection(full, N, -10.0f, index, u) && index == 0u && Near(u, 0.0f),
          "d=0 indexes first section");
    Check(!LocateSplineDeformSection(full, 0u, 0.0f, index, u), "zero section count rejected");
    Check(!LocateSplineDeformSection(p, N, std::numeric_limits<float>::quiet_NaN(), index, u),
          "non-finite axis locate rejected");

    // Clipping [i/N,(i+1)/N] against [0.25,0.75] for N=4:
    // section 0 [0,.25] has zero intersection, 1 and 2 full, 3 partial.
    float u0 = 0.0f, u1 = 0.0f;
    Check(!ClipSplineDeformSection(p, N, 0u, u0, u1), "section before range is clipped out");
    Check(ClipSplineDeformSection(p, N, 1u, u0, u1) && Near(u0, 0.0f) && Near(u1, 1.0f),
          "interior section is full");
    Check(ClipSplineDeformSection(p, N, 2u, u0, u1) && Near(u0, 0.0f) && Near(u1, 1.0f),
          "second interior section is full");
    Check(!ClipSplineDeformSection(p, N, 3u, u0, u1),
          "section starting at range_end is clipped out");
    SplineDeformParams partial = Params(SplineForwardAxis::X, 0.2f, 0.8f);
    Check(ClipSplineDeformSection(partial, N, 0u, u0, u1) && Near(u0, 0.8f) && Near(u1, 1.0f),
          "first partial section clips start u");
    Check(ClipSplineDeformSection(partial, N, 3u, u0, u1) && Near(u0, 0.0f) && Near(u1, 0.2f),
          "last partial section clips end u");
    Check(!ClipSplineDeformSection(p, N, N, u0, u1), "out-of-range section index rejected");

    SplineDeformParams one = Params(SplineForwardAxis::Y, 0.2f, 0.8f);
    Check(ClipSplineDeformSection(one, 1u, 0u, u0, u1) && Near(u0, 0.2f) && Near(u1, 0.8f),
          "single section clips locally in [0,1]");
    Check(LocateSplineDeformSection(one, 1u, -2.0f, index, u) && index == 0u && Near(u, 0.2f),
          "single section start maps to local u=0.2");
    Check(LocateSplineDeformSection(one, 1u, 2.0f, index, u) && index == 0u && Near(u, 0.8f),
          "single section end maps to local u=0.8");

    uint32_t first = 0u, last = 0u;
    float first_u = 0.0f, last_u = 0.0f;
    Check(GetSplineDeformSectionSpan(partial, N, first, first_u, last, last_u)
          && first == 0u && Near(first_u, 0.8f) && last == 3u && Near(last_u, 0.2f),
          "primary span records clipped first/last section endpoints");
    Check(GetSplineDeformSectionSpan(one, 1u, first, first_u, last, last_u)
          && first == 0u && last == 0u && Near(first_u, 0.2f) && Near(last_u, 0.8f),
          "single section span is consistent");
    Check(!GetSplineDeformSectionSpan(degenerate, N, first, first_u, last, last_u),
          "degenerate span rejected");

    // Section frame interpolation matches the existing CPU reference at the same u.
    SplineMeshSection section{};
    section.start_position = math::Vector3f(0.0f, 0.0f, 0.0f);
    section.end_position = math::Vector3f(10.0f, 0.0f, 0.0f);
    section.start_tangent = math::Vector3f(1.0f, 0.0f, 0.0f);
    section.end_tangent = math::Vector3f(1.0f, 0.0f, 0.0f);
    section.start_normal = math::Vector3f(0.0f, 1.0f, 0.0f);
    section.end_normal = math::Vector3f(0.0f, 1.0f, 0.0f);
    section.start_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
    section.end_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
    section.start_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
    section.end_scale = math::Vector3f(2.0f, 2.0f, 2.0f);
    section.start_width = 1.0f;
    section.end_width = 3.0f;

    SplineLinearFrame frame;
    Check(SampleSplineSectionFrame(section, 0.25f, frame) == CurveStatus::Ok
          && Near(frame.position.x, 2.5f) && Near(frame.width, 1.5f)
          && Near(frame.scale.x, 1.25f),
          "section frame interpolates position/scale/width at local u");
    SplineLinearFrame frame_bad;
    Check(SampleSplineSectionFrame(section, std::numeric_limits<float>::quiet_NaN(), frame_bad)
          == CurveStatus::NonFinite,
          "non-finite section u rejected");

    // Existing frame sampler uses the same mapping helper.
    CurveArray<SplineMeshSection> sections;
    sections.Add(section);
    sections.Add(section);
    sections.Add(section);
    sections.Add(section);
    SplineLinearFrame sample;
    Check(SampleSplineMeshFrame(sections, partial, 2.0f, sample) == CurveStatus::Ok
          && Near(sample.position.x, 2.0f),
          "SampleSplineMeshFrame reaches clipped end through the shared mapping");
    Check(SampleSplineMeshFrame(sections, degenerate, 0.0f, sample) == CurveStatus::Degenerate,
          "SampleSplineMeshFrame preserves degenerate status");
    Check(SampleSplineMeshFrame(sections, partial, std::numeric_limits<float>::quiet_NaN(), sample)
          == CurveStatus::NonFinite,
          "SampleSplineMeshFrame preserves non-finite status");

    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplineDeformMapping: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplineDeformMapping: %d checks, %d failed ===", checks, failed);
    return 1;
}
