#include <hgl/ecs/support/cull/HZBDiagnosticOracle.h>
#include <hgl/log/Log.h>
#include <hgl/type/ValueArray.h>

using namespace hgl;
using namespace hgl::ecs;

static bool Approx(float a, float b)
{
    const float d = a - b;
    return d >= -0.0001f && d <= 0.0001f;
}

int main()
{
    if (HZBDiagnosticOracle::CalcMipCount(5u, 3u) != 4u
        || HZBDiagnosticOracle::CalcMipCount(1u, 1u) != 1u
        || HZBDiagnosticOracle::CalcMipCount(1u, 0u) != 0u)
    {
        GLogError(u8"HZB diagnostic mip-count contract failed");
        return 1;
    }
    if (HZBDiagnosticOracle::CalcMipWidth(5u, 1u) != 3u
        || HZBDiagnosticOracle::CalcMipWidth(5u, 2u) != 2u
        || HZBDiagnosticOracle::CalcMipHeight(3u, 1u) != 2u
        || HZBDiagnosticOracle::CalcMipHeight(3u, 2u) != 1u)
    {
        GLogError(u8"HZB diagnostic odd mip-size contract failed");
        return 2;
    }
    if (HZBDiagnosticOracle::CalcMipOffset(0u, 5u, 3u) != 0u
        || HZBDiagnosticOracle::CalcMipOffset(1u, 5u, 3u) != 15u
        || HZBDiagnosticOracle::CalcMipOffset(2u, 5u, 3u) != 21u)
    {
        GLogError(u8"HZB diagnostic mip-offset contract failed");
        return 3;
    }

    if (HZBDiagnosticOracle::CalcLayoutElementCount(5u, 3u) != 24u
        || HZBDiagnosticOracle::CalcLayoutElementCount(1u, 1u) != 1u
        || HZBDiagnosticOracle::CalcLayoutElementCount(0u, 3u) != 0u
        || HZBDiagnosticOracle::CalcLayoutElementCount(4096u, 1u) != 8191u
        || HZBDiagnosticOracle::CalcLayoutElementCount(1u, 4096u) != 8191u
        || HZBDiagnosticOracle::CalcMipCount(4096u, 1u) != 13u)
    {
        GLogError(u8"HZB diagnostic layout element-count contract failed");
        return 11;
    }

    // 奇数/极端分辨率：逐级 ceil-half 的尺寸与 offset 必须与布局总数自洽。
    const uint32_t odd_dims[][2] = {
        { 1279u, 719u }, { 719u, 1279u }, { 1u, 1279u }, { 3u, 5u }
    };
    for (const auto &odd_dim : odd_dims)
    {
        const uint32_t odd_width = odd_dim[0];
        const uint32_t odd_height = odd_dim[1];
        const uint32_t odd_mips =
            HZBDiagnosticOracle::CalcMipCount(odd_width, odd_height);
        uint32_t expected = 0u;
        for (uint32_t mip = 0u; mip < odd_mips; ++mip)
        {
            const uint32_t w =
                HZBDiagnosticOracle::CalcMipWidth(odd_width, mip);
            const uint32_t h =
                HZBDiagnosticOracle::CalcMipHeight(odd_height, mip);
            if (HZBDiagnosticOracle::CalcMipOffset(mip, odd_width, odd_height)
                    != expected)
            {
                GLogError(u8"HZB diagnostic odd mip offset drift");
                return 12;
            }
            expected += w * h;
        }
        if (expected
                != HZBDiagnosticOracle::CalcLayoutElementCount(odd_width, odd_height)
            || HZBDiagnosticOracle::CalcMipOffset(odd_mips, odd_width, odd_height)
                != expected)
        {
            GLogError(u8"HZB diagnostic odd layout total drift");
            return 12;
        }
    }

    // 2x2 reversed-Z：min 归约必须把最远（最小深度）样本抬到父级。
    {
        ValueArray<float> corner;
        corner.Resize(4);
        corner[0] = 0.9f;
        corner[1] = 0.4f;
        corner[2] = 0.7f;
        corner[3] = 0.2f;

        ValueArray<float> corner_pyramid;
        ValueArray<HZBDiagnosticMip> corner_mips;
        if (!HZBDiagnosticOracle::Build(2u, 2u, true, corner,
                                       corner_pyramid, corner_mips)
            || corner_mips.GetCount() != 2u
            || !Approx(corner_pyramid[4], 0.2f)
            || !HZBDiagnosticOracle::Build(2u, 2u, false, corner,
                                           corner_pyramid, corner_mips)
            || !Approx(corner_pyramid[4], 0.9f))
        {
            GLogError(u8"HZB diagnostic 2x2 reversed-Z min/max contract failed");
            return 13;
        }
    }

    ValueArray<float> source;
    source.Resize(15);
    const float values[] = {
        0.1f, 0.2f, 0.3f, 0.4f, 0.5f,
        0.6f, 0.7f, 0.8f, 0.9f, 1.0f,
        0.2f, 0.3f, 0.4f, 0.5f, 0.6f
    };
    for (uint32_t i = 0u; i < 15u; ++i)
        source[i] = values[i];

    ValueArray<float> pyramid;
    ValueArray<HZBDiagnosticMip> mips;
    if (!HZBDiagnosticOracle::Build(5u, 3u, false, source, pyramid, mips)
        || mips.GetCount() != 4
        || pyramid.GetCount() != 24)
    {
        GLogError(u8"HZB diagnostic ordinary-Z pyramid build failed");
        return 4;
    }

    const uint32_t mip2 = HZBDiagnosticOracle::CalcMipOffset(2u, 5u, 3u);
    if (!Approx(pyramid[mip2], 0.9f)
        || !Approx(pyramid[mip2 + 1u], 1.0f)
        || !Approx(mips[3].minimum, 1.0f)
        || !Approx(mips[3].maximum, 1.0f))
    {
        GLogError(u8"HZB diagnostic ordinary-Z extreme failed");
        return 5;
    }

    pyramid.Clear();
    mips.Clear();
    if (!HZBDiagnosticOracle::Build(5u, 3u, true, source, pyramid, mips)
        || mips.GetCount() != 4)
    {
        GLogError(u8"HZB diagnostic reversed-Z pyramid build failed");
        return 6;
    }
    const uint32_t reversed_mip1 =
        HZBDiagnosticOracle::CalcMipOffset(1u, 5u, 3u);
    if (!Approx(pyramid[reversed_mip1], 0.1f)
        || !Approx(pyramid[reversed_mip1 + 1u], 0.3f)
        || !Approx(pyramid[reversed_mip1 + 2u], 0.5f))
    {
        GLogError(u8"HZB diagnostic reversed-Z extreme failed");
        return 7;
    }

    ValueArray<float> invalid_source;
    invalid_source.Resize(1);
    union
    {
        float f;
        uint32_t u;
    } nan;
    nan.u = 0x7fc00000u;
    invalid_source[0] = nan.f;
    ValueArray<float> invalid_pyramid;
    ValueArray<HZBDiagnosticMip> invalid_mips;
    if (HZBDiagnosticOracle::IsFiniteDepth(nan.f)
        || !HZBDiagnosticOracle::Build(1u, 1u, false,
                                       invalid_source,
                                       invalid_pyramid,
                                       invalid_mips)
        || !Approx(HZBDiagnosticOracle::SanitizeDepth(nan.f, false), 1.0f)
        || !Approx(HZBDiagnosticOracle::SanitizeDepth(nan.f, true), 0.0f)
        || !Approx(invalid_pyramid[0], 1.0f)
        || !Approx(invalid_mips[0].minimum, 1.0f)
        || !Approx(invalid_mips[0].maximum, 1.0f)
        || invalid_mips[0].invalid_count != 1u)
    {
        GLogError(u8"HZB diagnostic non-finite depth contract failed");
        return 8;
    }

    union
    {
        float f;
        uint32_t u;
    } positive_infinity;
    positive_infinity.u = 0x7f800000u;

    invalid_source[0] = positive_infinity.f;
    if (!HZBDiagnosticOracle::Build(1u, 1u, false,
                                   invalid_source,
                                   invalid_pyramid,
                                   invalid_mips)
        || !Approx(invalid_pyramid[0], 1.0f)
        || invalid_mips[0].invalid_count != 1u
        || !HZBDiagnosticOracle::Build(1u, 1u, true,
                                       invalid_source,
                                       invalid_pyramid,
                                       invalid_mips)
        || !Approx(invalid_pyramid[0], 0.0f)
        || !Approx(invalid_mips[0].minimum, 0.0f)
        || !Approx(invalid_mips[0].maximum, 0.0f)
        || invalid_mips[0].invalid_count != 1u)
    {
        GLogError(u8"HZB diagnostic infinite depth contract failed");
        return 9;
    }

    ValueArray<float> invalid_pyramid_source;
    invalid_pyramid_source.Resize(15);
    for (uint32_t i = 0u; i < 15u; ++i)
        invalid_pyramid_source[i] = 0.5f;
    invalid_pyramid_source[14] = nan.f;

    if (!HZBDiagnosticOracle::Build(5u, 3u, false,
                                   invalid_pyramid_source,
                                   invalid_pyramid,
                                   invalid_mips)
        || !Approx(invalid_pyramid[
                       HZBDiagnosticOracle::CalcMipOffset(2u, 5u, 3u) + 1u],
                   1.0f))
    {
        GLogError(u8"HZB diagnostic sanitized edge depth was not propagated");
        return 10;
    }

    GLogInfo(u8"TestHZBDiagnosticOracle: all checks passed");
    return 0;
}
