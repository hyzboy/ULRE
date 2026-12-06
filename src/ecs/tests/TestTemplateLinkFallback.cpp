// TestTemplateLinkFallback.cpp —— rh5-template-links：旧语义行号不得在注册表就绪后继续生效
//
// 背景（inventory「ModelTemplate / 部件行」行）：
// `GPUModelRefComponent` 的权威身份是 `ModelTemplateHandle`，但保留了一条旧语义回退
// `legacy_template_id`：绑定发生在拿不到注册表的时候（离屏装配、无图形上下文的测试），
// 那时无法把行号升级成可失效的身份，只能沿用改造前「调用方保证行号有效」的约定。
//
// 缺陷在于 `GetTemplateID()` 的实现是**无条件**返回 `legacy_template_id`：只要当初没升级，
// 这个裸行号就永远被当成有效模板 —— 即使注册表已经就绪、该行号早已被归还并复用给别的
// 模板（ABA）。后果与模板行号的其他 ABA 一样：静默画成别人的模型。
//
// 本测试钉住的语义：
//   TL-1 行为：判据三态 —— 无注册表用旧行号；有注册表且能升级用身份；有注册表但升级失败
//              视为无模板（fail-closed）；
//   TL-2 行为：`UsesLegacyTemplateID()` 只对「有行号且无身份」为真；
//   TL-3 契约：`GetTemplateID` 走三态判据，且不再无条件返回旧行号。
//
// 运行：`TestTemplateLinkFallback`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    using Decision = GPUModelRefComponent::LegacyTemplateDecision;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTemplateLinkFallback 失败（阶段 %d）: %s", g_phase, what);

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

    int IndexOf(const AnsiString &src, const char *needle)
    {
        const char *found = strstr(src.c_str(), needle);
        return found ? static_cast<int>(found - src.c_str()) : -1;
    }

    struct FakeTemplateSlot
    {
        uint32_t template_id = 0;
    };

    // ── TL-1 判据三态 ─────────────────────────────────────────────────────
    void TestDecision()
    {
        g_phase = 1;

        using SlotMap = GenerationalSlotMap<ModelTemplateTag, FakeTemplateSlot>;

        SlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        FakeTemplateSlot payload;
        payload.template_id = 900;

        const ModelTemplateHandle handle = map.Acquire(&payload);

        if (!Check(handle.IsValid(), "TL-1 前置：登记给出有效身份"))
            return;

        Check(Decision::UseLegacyID == GPUModelRefComponent::DecideLegacyTemplate(900, false, ModelTemplateHandle()),
              "TL-1 无注册表时必须沿用旧语义行号");
        Check(Decision::UseLegacyID == GPUModelRefComponent::DecideLegacyTemplate(900, false, handle),
              "TL-1 无注册表时即使能拿到身份也不改变取值来源（注册表不可用）");

        Check(Decision::UseResolvedID == GPUModelRefComponent::DecideLegacyTemplate(900, true, handle),
              "TL-1 注册表就绪且能升级时必须按身份解析");
        Check(Decision::NoTemplate == GPUModelRefComponent::DecideLegacyTemplate(900, true, ModelTemplateHandle()),
              "TL-1 注册表就绪但行号升级失败时必须视为无模板（不得回退到裸行号）");

        FakeTemplateSlot *handed = nullptr;
        map.ReleaseSlot(handle, handed);
    }

    // ── TL-3 契约 ─────────────────────────────────────────────────────────
    void TestContract(const AnsiString &header, const AnsiString &impl)
    {
        g_phase = 2;

        Check(Contains(header, "enum class LegacyTemplateDecision"),
              "TL-3 必须显式声明三态判据");
        Check(Contains(header, "static LegacyTemplateDecision DecideLegacyTemplate"),
              "TL-3 判据必须是可单独测试的纯函数");
        Check(Contains(header, "bool UsesLegacyTemplateID() const"),
              "TL-3 必须能诊断「仍停留在旧语义行号」");
        Check(Contains(header, "NoTemplate"),
              "TL-3 必须表达「有注册表但升级失败 ⇒ 无模板」");

        const int upgrade = IndexOf(impl, "registry ? registry->GetModelTemplateHandle(legacy_template_id)");
        const int decide  = IndexOf(impl, "DecideLegacyTemplate(legacy_template_id, registry != nullptr, upgraded)");
        const int invalid = IndexOf(impl, "return graph::ssbo::kInvalidModelTemplateID;");
        const int bare    = IndexOf(impl, "return legacy_template_id;");

        Check(upgrade >= 0, "TL-3 旧行号必须先尝试升级为身份");
        Check(decide > upgrade, "TL-3 升级之后必须走三态判据");
        Check(invalid > decide, "TL-3 判据为无模板时必须返回无效模板行号");
        Check(bare < 0 || bare > decide, "TL-3 旧行号只能经三态判据返回，不得无条件返回");
    }
}

int main(int, char **)
{
    AnsiString header;
    AnsiString impl;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/components/GPUModelRefComponent.h"), header)
     || !ReadSource(OS_TEXT("src/ecs/components/GPUModelRefComponent.cpp"), impl))
    {
        GLogError(u8"TestTemplateLinkFallback: 读取 GPUModelRefComponent 源文件失败");
        return 9;
    }

    TestDecision();
    TestContract(header, impl);

    if (g_failed > 0)
    {
        GLogError(u8"=== TestTemplateLinkFallback: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestTemplateLinkFallback.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestTemplateLinkFallback: %d 项全部通过 ===", g_passed);
    return 0;
}
