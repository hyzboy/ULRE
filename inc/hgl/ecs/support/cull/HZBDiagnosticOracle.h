#pragma once

#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    struct HZBDiagnosticMip
    {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t offset = 0;
        float minimum = 0.0f;
        float maximum = 0.0f;
        uint32_t invalid_count = 0;
    };

    class HZBDiagnosticOracle
    {
    public:
        static uint32_t CalcMipCount(uint32_t width, uint32_t height);
        /// 整条 mip 链的 float 元素总数（GPU SSBO 布局 = sum(mip_w * mip_h)）。
        static uint32_t CalcLayoutElementCount(uint32_t width, uint32_t height);
        static uint32_t CalcMipOffset(uint32_t mip,
                                      uint32_t width,
                                      uint32_t height);
        static uint32_t CalcMipWidth(uint32_t width,
                                     uint32_t mip);
        static uint32_t CalcMipHeight(uint32_t height,
                                      uint32_t mip);

        static bool Build(uint32_t width,
                          uint32_t height,
                          bool reversed_z,
                          const hgl::ValueArray<float> &source,
                          hgl::ValueArray<float> &out_pyramid,
                          hgl::ValueArray<HZBDiagnosticMip> &out_mips);

        static bool IsFiniteDepth(float depth);
        static float SanitizeDepth(float depth, bool reversed_z);
    };
}
