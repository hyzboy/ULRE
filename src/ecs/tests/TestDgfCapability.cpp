#include <hgl/render/vulkan/VKDgfCapability.h>
#include <hgl/log/Log.h>
#include <cstring>

using namespace hgl;
using namespace hgl::render::vulkan;

int main()
{
    int checks = 0;
    int failed = 0;
    auto Check = [&](bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError("[TestDgfCapability] %s", what);
        }
    };

    DenseGeometryFormatCapability cap;
    Check(!cap.extension && !cap.feature && !cap.Usable(), "默认能力必须为 false");
    cap.extension = true;
    Check(!cap.Usable(), "只有扩展、无特性时不可用");
    cap.extension = false;
    cap.feature = true;
    Check(!cap.Usable(), "无扩展时特性位不得单独判为可用");
    cap.extension = true;
    Check(cap.Usable(), "扩展与特性同时为真才可用");
    cap.feature = false;
    Check(!cap.Usable(), "特性不满足时不可用");

    Check(std::strcmp(VK_AMDX_DENSE_GEOMETRY_FORMAT_EXTENSION_NAME,
                      "VK_AMDX_dense_geometry_format") == 0,
          "DGF 扩展名");
    Check(VK_AMDX_DENSE_GEOMETRY_FORMAT_SPEC_VERSION == 1, "DGF 扩展版本");
    Check(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DENSE_GEOMETRY_FORMAT_FEATURES_AMDX
              == static_cast<VkStructureType>(1000478000),
          "DGF 特性结构 sType");
    Check(static_cast<uint64_t>(VK_BUFFER_USAGE_2_COMPRESSED_DATA_DGF1_BIT_AMDX)
              == 0x200000000ULL,
          "DGF buffer usage 位");

    if (failed != 0)
    {
        GLogError("[TestDgfCapability] %d/%d 项检查失败", failed, checks);
        return 1;
    }
    GLogInfo("[TestDgfCapability] %d 项断言，失败 0", checks);
    return 0;
}
