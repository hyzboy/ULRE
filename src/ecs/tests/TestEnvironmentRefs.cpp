// TestEnvironmentRefs.cpp —— rh4-environment-refs：环境侧只持身份，不跨帧持裸纹理指针
//
// 背景（inventory「世界与装配」行 + T1 契约 `rh4-texture-owner`）：
// `EnvironmentSystem` 在装载天空贴图后把 `const Texture*` 存进成员
// （`sky_irradiance_tex` / `sky_prefilter_tex`），注释写的是「阶段 3 复用」。
// 但这两个成员在装载之外的调用里**没有任何消费者**（唯一用途是在同一次
// `SetupSkyEnvironment` 内读格式判断 LDR）⇒ 它们只提供了悬垂风险，没有提供复用收益：
// 纹理被 `TextureManager` 释放/重载后，指针既不能自证有效，也无法被核对。
//
// 同时，环境真正写进 GPU 的是**bindless 槽号**（`ambient_env.env_tex`）。槽号会被
// 退休后重新发给别的纹理 ⇒ 槽号不是身份；环境必须同时记住「哪张贴图」。
//
// 本测试钉住的语义：
//   ER-1 行为：绑定判据看身份不看槽号（同槽不同身份 ≠ current；同身份不同槽 = 需刷新）；
//   ER-2 行为：默认构造即「未绑定」，格式/级数不伪造；
//   ER-3 行为：真实槽表上「释放 → 同槽重发」换代，证明槽号不能当身份；
//   ER-4 契约：环境头不再有裸纹理成员、绑定记录含身份/槽/级数/格式、装载器写绑定；
//   ER-5 契约：env_tex 由绑定组成、销毁清绑定、LDR 判据取自装载期格式。
//
// 运行：`TestEnvironmentRefs`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestEnvironmentRefs 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    struct FakeTexture
    {
        int tag = 0;
    };

    // ── ER-1 绑定判据看身份 ───────────────────────────────────────────────
    void TestBindingIdentity()
    {
        g_phase = 1;

        EnvironmentSystem::SkyTextureBinding binding;

        binding.unique_id = 41;
        binding.bindless  = 7;

        Check(EnvironmentSystem::IsBindingCurrent(binding, 41),
              "ER-1 身份相同且槽有效时必须判为当前");
        Check(!EnvironmentSystem::IsBindingCurrent(binding, 42),
              "ER-1 同一槽号换了贴图（身份不同）不得判为当前");

        binding.bindless = 9;
        Check(EnvironmentSystem::IsBindingCurrent(binding, 41),
              "ER-1 身份相同但槽号变了仍属同一贴图（只需刷新槽号）");

        binding.bindless = 0;
        Check(!EnvironmentSystem::IsBindingCurrent(binding, 41),
              "ER-1 槽号无效时不得判为当前");

        binding.bindless  = 7;
        binding.unique_id = 0;
        Check(!EnvironmentSystem::IsBindingCurrent(binding, 0),
              "ER-1 未绑定时不得判为当前");
    }

    // ── ER-2 默认值即未绑定 ───────────────────────────────────────────────
    void TestDefaultIsUnbound()
    {
        g_phase = 2;

        const EnvironmentSystem::SkyTextureBinding binding;

        Check(!binding.IsBound(), "ER-2 默认构造必须是未绑定");
        Check(binding.unique_id == 0 && binding.bindless == 0,
              "ER-2 默认身份与槽号都为 0");
        Check(binding.mips == 0, "ER-2 默认不得伪造 mip 级数");
        Check(binding.format == VK_FORMAT_UNDEFINED, "ER-2 默认不得伪造格式");
    }

    // ── ER-3 槽号不是身份（真实槽表行为） ─────────────────────────────────
    void TestSlotNumberIsNotIdentity()
    {
        g_phase = 3;

        struct FakeAsset { int tag = 0; };

        using AssetSlotMap = GenerationalSlotMap<TextureAssetTag, FakeAsset>;

        AssetSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        FakeAsset first;
        FakeAsset second;

        const TextureHandle h_first = map.Acquire(&first);
        if (!Check(h_first.IsValid(), "ER-3 首次登记给出有效身份"))
            return;

        FakeAsset *handed = nullptr;
        Check(map.ReleaseSlot(h_first, handed) == AssetSlotMap::ReleaseResult::Released
                  && handed == &first,
              "ER-3 释放时交出载荷");

        const TextureHandle h_second = map.Acquire(&second);
        Check(h_second.IsValid() && h_second != h_first,
              "ER-3 槽位重发必须换代（槽号相同、身份不同）");

        if (h_second.Index() == h_first.Index())
            Check(h_second.Generation() != h_first.Generation(),
                  "ER-3 同一槽位复用时世代必须变化");

        Check(map.PeekForDiagnostics(h_first) == nullptr,
              "ER-3 旧身份不得解析到重发后的新对象");

        // 换成「槽号」视角：同一个槽号（Index）此刻对应的是另一张图 —— 这就是
        // 环境不能把 env_tex 的数字当身份、必须同时记 unique_id 的原因。
        Check(h_second.Index() == h_first.Index()
                  ? map.PeekForDiagnostics(h_second) == &second
                  : true,
              "ER-3 同槽号的当前身份必须解析到当前对象");
    }

    // ── ER-4 头文件契约 ───────────────────────────────────────────────────
    void TestHeaderContract(const AnsiString &header)
    {
        g_phase = 4;

        Check(!Contains(header, "const ::hgl::render::vulkan::Texture *sky_irradiance_tex"),
              "ER-4 环境不得再跨帧持有裸纹理指针（辐照度）");
        Check(!Contains(header, "const ::hgl::render::vulkan::Texture *sky_prefilter_tex"),
              "ER-4 环境不得再跨帧持有裸纹理指针（预滤波）");
        Check(Contains(header, "struct SkyTextureBinding"),
              "ER-4 必须显式声明天空贴图的引用形态");
        Check(Contains(header, "uint64_t unique_id"), "ER-4 绑定必须记录纹理身份");
        Check(Contains(header, "uint32_t bindless"), "ER-4 绑定必须记录 bindless 槽");
        Check(Contains(header, "VkFormat format"), "ER-4 绑定必须记录装载期格式");
        Check(Contains(header, "static bool IsBindingCurrent"),
              "ER-4 必须提供单点绑定判据");
        Check(Contains(header, "bool LoadSkyTexture(const OSString &uri, SkyTextureBinding *binding_out)"),
              "ER-4 装载器必须回填绑定记录而不是裸指针");
    }

    // ── ER-5 实现契约 ─────────────────────────────────────────────────────
    void TestImplementationContract(const AnsiString &impl)
    {
        g_phase = 5;

        Check(Contains(impl, "const uint64 unique_id = texture->GetUniqueID()"),
              "ER-5 装载时必须取纹理唯一身份");
        Check(Contains(impl, "binding_out->unique_id = unique_id"),
              "ER-5 装载必须写入身份");
        Check(Contains(impl, "binding_out->bindless  = handle"),
              "ER-5 装载必须写入 bindless 槽");
        Check(Contains(impl, "binding_out->mips      = texture->GetMipLevel()"),
              "ER-5 装载必须写入 mip 级数");
        Check(Contains(impl, "binding_out->format    = texture->GetFormat()"),
              "ER-5 装载必须写入格式");
        Check(!Contains(impl, "*tex_out = texture"),
              "ER-5 装载不得再向调用方交出裸纹理指针");

        Check(Contains(impl, "math::Vector4u(sky_irradiance_binding.bindless"),
              "ER-5 env_tex 必须由绑定记录的槽号组成");
        Check(!Contains(impl, "irradiance_handle"),
              "ER-5 不得再保留一次性的裸句柄中间变量");

        Check(Contains(impl, "sky_irradiance_binding = SkyTextureBinding{}"),
              "ER-5 销毁必须清空绑定");
        Check(Contains(impl, "sky_brdf_lut_binding   = SkyTextureBinding{}"),
              "ER-5 销毁必须清空 BRDF LUT 绑定");

        Check(Contains(impl, "IsHDRTextureFormat(sky_irradiance_binding.format)"),
              "ER-5 LDR 判据必须读装载期记录的格式");
        Check(Contains(impl, "sky_irradiance_binding.IsBound() && sky_prefilter_binding.IsBound()"),
              "ER-5 provider 选择必须按绑定是否成立判断，而不是按裸句柄非零");
        Check(!Contains(impl, "sky_irradiance_tex"),
              "ER-5 实现不得再引用已删除的裸指针成员");
    }
}

int main(int, char **)
{
    AnsiString header;
    AnsiString impl;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h"), header)
     || !ReadSource(OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"), impl))
    {
        GLogError(u8"TestEnvironmentRefs: 读取 EnvironmentSystem 源文件失败");
        return 9;
    }

    TestBindingIdentity();
    TestDefaultIsUnbound();
    TestSlotNumberIsNotIdentity();
    TestHeaderContract(header);
    TestImplementationContract(impl);

    if (g_failed > 0)
    {
        GLogError(u8"=== TestEnvironmentRefs: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestEnvironmentRefs.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestEnvironmentRefs: %d 项全部通过 ===", g_passed);
    return 0;
}
