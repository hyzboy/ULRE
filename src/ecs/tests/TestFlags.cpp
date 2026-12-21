// TestFlags.cpp —— 强类型位掩码模板 Flags<BitType> 行为契约
//
// 覆盖：
//   - 默认构造 / 单 bit 构造 / 底层整型兼容构造；
//   - | & ^ ~ 与复合赋值 |= &= ^=；
//   - Has / HasAny / ToMask / ToBinary 与显式转换；
//   - Vulkan 核心位掩码注册（BufferUsage / ImageUsage / ShaderStage /
//     MemoryProperty / ColorComponent / CullMode）及与底层常量的一致性。
//
// 纯 CPU：不依赖设备。运行：`TestFlags`，退出码 0 = 全部通过。

#include <hgl/type/Flags.h>
#include <hgl/render/vulkan/Flags.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

namespace hgl::test
{
    enum class SampleFlagBits : uint32_t
    {
        eNone = 0,
        eA = 1u << 0,
        eB = 1u << 1,
        eC = 1u << 2,
        eD = 1u << 3,
    };

    using SampleFlags = Flags<SampleFlagBits>;
}

HGL_ENABLE_BITMASK_FLAGS(::hgl::test::SampleFlagBits,
    uint32_t(0x1) | uint32_t(0x2) | uint32_t(0x4) | uint32_t(0x8))

namespace
{
    using namespace hgl;
    using namespace hgl::test;

    constexpr SampleFlags kAB = SampleFlagBits::eA | SampleFlagBits::eB;
    constexpr SampleFlags kCD = SampleFlagBits::eC | SampleFlagBits::eD;
    constexpr SampleFlags kABC = kAB | SampleFlagBits::eC;

    static_assert(kAB.ToMask() == ((1u << 0) | (1u << 1)), "bit OR must produce expected mask");
    static_assert((kAB & SampleFlagBits::eA).ToMask() == (1u << 0), "bit AND must isolate matching bit");
    static_assert((kAB ^ kAB).ToMask() == 0u, "bit XOR of equal flags must be zero");
    static_assert((~SampleFlagBits::eA).ToMask() == ((1u << 1) | (1u << 2) | (1u << 3)),
                  "bit NOT must stay within allFlags");
    static_assert((~kAB & kCD) == kCD, "NOT then AND must select complementary bits");
    static_assert(kAB.Has(SampleFlagBits::eA), "Has(single bit) must detect set bit");
    static_assert(kAB.Has(kAB), "Has(flags) must require all bits");
    static_assert(!kAB.Has(kABC), "Has(flags) must reject missing bits");
    static_assert(kAB.HasAny(kABC), "HasAny must detect any overlap");
    static_assert(!kAB.HasAny(kCD), "HasAny must reject disjoint masks");
    static_assert(kAB == kAB, "equality must compare masks");
    static_assert(kAB != kABC, "inequality must compare masks");
    static_assert(SampleFlags(SampleFlagBits::eA) == SampleFlagBits::eA, "Flags == BitType must be supported");
    static_assert(SampleFlagBits::eA == SampleFlags(SampleFlagBits::eA), "BitType == Flags must be supported");
    static_assert(SampleFlagBits::eA != kCD, "BitType != Flags must be supported");
    static_assert(kAB.ToBinary() == kAB.ToMask(), "ToBinary must alias ToMask");
    static_assert(SampleFlags(SampleFlagBits::eA).ToMask() == 1u, "BitType constructor must work");
    static_assert(SampleFlags(uint32_t(0xAu)).ToMask() == 0xAu, "MaskType compatibility constructor must work");

    // Vulkan 核心位掩码与原生常量逐位对齐。
    static_assert((::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc | ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer).ToMask() ==
                      (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
                  "BufferUsageFlags must match Vulkan C bits");
    static_assert((::hgl::render::vulkan::ImageUsageFlagBits::eColorAttachment | ::hgl::render::vulkan::ImageUsageFlagBits::eSampled).ToMask() ==
                      (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT),
                  "ImageUsageFlags must match Vulkan C bits");
    static_assert((::hgl::render::vulkan::ShaderStageFlagBits::eTaskEXT | ::hgl::render::vulkan::ShaderStageFlagBits::eMeshEXT |
                   ::hgl::render::vulkan::ShaderStageFlagBits::eFragment | ::hgl::render::vulkan::ShaderStageFlagBits::eCompute).ToMask() ==
                      (VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT |
                       VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT),
                  "ShaderStageFlags must match Vulkan C bits");
    static_assert((::hgl::render::vulkan::MemoryPropertyFlagBits::eHostVisible | ::hgl::render::vulkan::MemoryPropertyFlagBits::eHostCoherent).ToMask() ==
                      (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
                  "MemoryPropertyFlags must match Vulkan C bits");
    static_assert((::hgl::render::vulkan::ColorComponentFlagBits::eR | ::hgl::render::vulkan::ColorComponentFlagBits::eG |
                   ::hgl::render::vulkan::ColorComponentFlagBits::eB | ::hgl::render::vulkan::ColorComponentFlagBits::eA).ToMask() ==
                      (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                       VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT),
                  "ColorComponentFlags must match Vulkan C bits");
    static_assert(::hgl::render::vulkan::CullModeFlags(::hgl::render::vulkan::CullModeFlagBits::eFrontAndBack).ToMask() == VK_CULL_MODE_FRONT_AND_BACK,
                  "CullModeFlags must match Vulkan C bits");

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestFlags 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void TestDefaultAndConstruction()
    {
        const SampleFlags empty;
        Check(!empty, "默认构造必须为空");
        Check(empty.ToMask() == 0u, "默认构造掩码必须为 0");
        Check(!empty.HasAny(kAB), "空掩码不得命中任何位");

        const SampleFlags a(SampleFlagBits::eA);
        Check(static_cast<bool>(a), "非空掩码必须可显式转 bool");
        Check(a.ToMask() == 1u, "单 bit 构造必须得到对应位值");

        const SampleFlags fromRaw(uint32_t(0x6u));
        Check(fromRaw.ToMask() == 0x6u, "MaskType 兼容构造必须保留原值");
        Check(fromRaw == (SampleFlagBits::eB | SampleFlagBits::eC), "兼容构造与位组合必须相等");
    }

    void TestOperatorsAndAssignments()
    {
        SampleFlags f = kAB;
        f |= SampleFlagBits::eC;
        Check(f == kABC, "|= 必须正确并入位");
        f &= SampleFlagBits::eB;
        Check(f == SampleFlagBits::eB, "&= 必须正确屏蔽位");
        f ^= SampleFlagBits::eD;
        Check(f == (SampleFlagBits::eB | SampleFlagBits::eD), "^= 必须正确翻转位");
        Check((f & ~(SampleFlagBits::eB | SampleFlagBits::eD)).ToMask() == 0u, "~ 必须得到补集");
    }

    void TestVulkanFlagQueries()
    {
        constexpr ::hgl::render::vulkan::BufferUsageFlags usage =
            ::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc |
            ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer |
            ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;

        static_assert(usage.Has(::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer), "Buffer usage Has must work");
        Check(usage.Has(::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc), "Buffer usage 必须包含 TRANSFER_SRC");
        Check(!usage.Has(::hgl::render::vulkan::BufferUsageFlagBits::eIndexBuffer), "Buffer usage 不得包含 INDEX");
        Check(usage.HasAny(::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer |
                           ::hgl::render::vulkan::BufferUsageFlagBits::eUniformBuffer),
              "Buffer usage HasAny 必须命中交集");

        const ::hgl::render::vulkan::MemoryPropertyFlags mem =
            ::hgl::render::vulkan::MemoryPropertyFlagBits::eHostVisible |
            ::hgl::render::vulkan::MemoryPropertyFlagBits::eHostCoherent;
        Check(mem.Has(::hgl::render::vulkan::MemoryPropertyFlagBits::eHostVisible), "内存属性必须包含 HOST_VISIBLE");
        Check(mem.Has(::hgl::render::vulkan::MemoryPropertyFlagBits::eHostCoherent), "内存属性必须包含 HOST_COHERENT");
        Check(!mem.Has(::hgl::render::vulkan::MemoryPropertyFlagBits::eDeviceLocal), "内存属性不得包含 DEVICE_LOCAL");

        constexpr ::hgl::render::vulkan::CullModeFlags cull =
            ::hgl::render::vulkan::CullModeFlagBits::eBack;
        Check(cull == VK_CULL_MODE_BACK_BIT, "CullModeFlags 必须与原生值可比较");
        Check((cull & ::hgl::render::vulkan::CullModeFlagBits::eBack).ToMask() == VK_CULL_MODE_BACK_BIT,
              "CullModeFlags 位与结果必须正确");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestFlags"));

    TestDefaultAndConstruction();
    TestOperatorsAndAssignments();
    TestVulkanFlagQueries();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestFlags: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestFlags: %d 项全部通过 ===", g_passed);
    return 0;
}
