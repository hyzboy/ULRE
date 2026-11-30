#include <hgl/ecs/support/cull/HZBDiagnosticOracle.h>

namespace hgl::ecs
{
    uint32_t HZBDiagnosticOracle::CalcMipCount(
        uint32_t width,
        uint32_t height)
    {
        if (width == 0u || height == 0u)
            return 0u;

        uint32_t mip_count = 1u;
        uint32_t mip_width = width;
        uint32_t mip_height = height;
        while (mip_width > 1u || mip_height > 1u)
        {
            mip_width = mip_width > 1u ? (mip_width + 1u) >> 1u : 1u;
            mip_height = mip_height > 1u ? (mip_height + 1u) >> 1u : 1u;
            ++mip_count;
        }
        return mip_count;
    }

    uint32_t HZBDiagnosticOracle::CalcLayoutElementCount(
        uint32_t width,
        uint32_t height)
    {
        const uint32_t mip_count = CalcMipCount(width, height);
        uint32_t total = 0u;
        for (uint32_t mip = 0u; mip < mip_count; ++mip)
            total += CalcMipWidth(width, mip) * CalcMipHeight(height, mip);
        return total;
    }

    uint32_t HZBDiagnosticOracle::CalcMipWidth(
        uint32_t width,
        uint32_t mip)
    {
        for (uint32_t m = 0u; m < mip; ++m)
        {
            if (width > 1u)
                width = (width + 1u) >> 1u;
            else
                width = 1u;
        }
        return width;
    }

    uint32_t HZBDiagnosticOracle::CalcMipHeight(
        uint32_t height,
        uint32_t mip)
    {
        for (uint32_t m = 0u; m < mip; ++m)
        {
            if (height > 1u)
                height = (height + 1u) >> 1u;
            else
                height = 1u;
        }
        return height;
    }

    uint32_t HZBDiagnosticOracle::CalcMipOffset(
        uint32_t mip,
        uint32_t width,
        uint32_t height)
    {
        uint32_t offset = 0u;
        for (uint32_t m = 0u; m < mip; ++m)
        {
            offset += CalcMipWidth(width, m)
                    * CalcMipHeight(height, m);
        }
        return offset;
    }

    bool HZBDiagnosticOracle::IsFiniteDepth(float depth)
    {
        union FloatBits
        {
            float f;
            uint32_t u;
        } bits;

        bits.f = depth;
        const uint32_t exponent = (bits.u >> 23u) & 255u;
        const uint32_t mantissa = bits.u & 0x7fffffu;
        return exponent != 255u
            && !(exponent == 255u && mantissa != 0u);
    }

    float HZBDiagnosticOracle::SanitizeDepth(
        float depth,
        bool reversed_z)
    {
        if (IsFiniteDepth(depth))
            return depth;
        return reversed_z ? 0.0f : 1.0f;
    }

    bool HZBDiagnosticOracle::Build(
        uint32_t width,
        uint32_t height,
        bool reversed_z,
        const hgl::ValueArray<float> &source,
        hgl::ValueArray<float> &out_pyramid,
        hgl::ValueArray<HZBDiagnosticMip> &out_mips)
    {
        if (width == 0u
            || height == 0u
            || static_cast<uint32_t>(source.GetCount())
                != width * height)
            return false;

        const uint32_t mip_count = CalcMipCount(width, height);
        uint32_t total = 0u;
        for (uint32_t mip = 0u; mip < mip_count; ++mip)
        {
            total += CalcMipWidth(width, mip)
                   * CalcMipHeight(height, mip);
        }

        out_pyramid.Clear();
        out_mips.Clear();
        if (!out_pyramid.Resize(static_cast<int>(total)))
            return false;
        if (!out_mips.Resize(static_cast<int>(mip_count)))
            return false;

        const uint32_t mip0_offset = 0u;
        float *pyramid = out_pyramid.GetData();
        HZBDiagnosticMip *mips = out_mips.GetData();

        mips[0].width = width;
        mips[0].height = height;
        mips[0].offset = mip0_offset;
        mips[0].minimum = 1.0f;
        mips[0].maximum = 0.0f;
        mips[0].invalid_count = 0u;

        for (uint32_t y = 0u; y < height; ++y)
        {
            for (uint32_t x = 0u; x < width; ++x)
            {
                const uint32_t index = y * width + x;
                const float depth = SanitizeDepth(source[index], reversed_z);
                pyramid[index] = depth;
                if (!IsFiniteDepth(source[index]))
                    ++mips[0].invalid_count;
                if (depth < mips[0].minimum)
                    mips[0].minimum = depth;
                if (depth > mips[0].maximum)
                    mips[0].maximum = depth;
            }
        }

        for (uint32_t mip = 1u; mip < mip_count; ++mip)
        {
            const uint32_t src_width = CalcMipWidth(width, mip - 1u);
            const uint32_t src_height = CalcMipHeight(height, mip - 1u);
            const uint32_t dst_width = CalcMipWidth(width, mip);
            const uint32_t dst_height = CalcMipHeight(height, mip);
            const uint32_t src_offset = CalcMipOffset(mip - 1u, width, height);
            const uint32_t dst_offset = CalcMipOffset(mip, width, height);

            mips[mip].width = dst_width;
            mips[mip].height = dst_height;
            mips[mip].offset = dst_offset;
            mips[mip].minimum = 1.0f;
            mips[mip].maximum = 0.0f;
            mips[mip].invalid_count = 0u;

            for (uint32_t y = 0u; y < dst_height; ++y)
            {
                for (uint32_t x = 0u; x < dst_width; ++x)
                {
                    const uint32_t sx = x * 2u;
                    const uint32_t sy = y * 2u;
                    const uint32_t sx1 = sx + 1u < src_width ? sx + 1u : sx;
                    const uint32_t sy1 = sy + 1u < src_height ? sy + 1u : sy;

                    const float d00 =
                        pyramid[src_offset + sy * src_width + sx];
                    const float d10 =
                        pyramid[src_offset + sy * src_width + sx1];
                    const float d01 =
                        pyramid[src_offset + sy1 * src_width + sx];
                    const float d11 =
                        pyramid[src_offset + sy1 * src_width + sx1];

                    float extreme = reversed_z ? 1.0f : 0.0f;
                    if (reversed_z)
                    {
                        if (d00 < extreme) extreme = d00;
                        if (d10 < extreme) extreme = d10;
                        if (d01 < extreme) extreme = d01;
                        if (d11 < extreme) extreme = d11;
                    }
                    else
                    {
                        if (d00 > extreme) extreme = d00;
                        if (d10 > extreme) extreme = d10;
                        if (d01 > extreme) extreme = d01;
                        if (d11 > extreme) extreme = d11;
                    }

                    const uint32_t dst_index =
                        dst_offset + y * dst_width + x;
                    pyramid[dst_index] = extreme;

                    if (extreme < mips[mip].minimum)
                        mips[mip].minimum = extreme;
                    if (extreme > mips[mip].maximum)
                        mips[mip].maximum = extreme;
                }
            }
        }

        return true;
    }
}
