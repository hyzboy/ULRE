// TestTemplateBindingIdentity.cpp —— rh5-template-owner：模板绑定按身份核对，不只按行号
//
// 背景（inventory「GPU 长期表与行池」行 + T1 契约）：
// `ModelTemplateMaterialTable` 以**裸行号** `uint32_t template_id` 为键。行号由
// `GlobalSSBOBufferRegistry::Acquire(ModelTemplatePool)` 发出、`ReleaseID` 归还，
// 归还后会被下一个模板复用（ABA）。旧实现直接按键命中 ⇒ 旧绑定会命中**别人的**模板，
// 材质行与 Shading Group 全错，而且不报错 —— 这是「静默画错」类缺陷。
//
// 注册表早已提供代际身份（`ModelTemplateHandle` / `GetModelTemplateHandle` /
// `ResolveModelTemplateID`），本节点把它接进绑定表：有身份时命中必须核对
// 「身份仍解析到同一行号」。
//
// 本测试钉住的语义：
//   TB-1 行为：判定看「身份解析出的行号」，不看身份相等（表重建后整份绑定作废）；
//   TB-2 行为：真实槽表上「归还 → 复用」换代，旧身份解析不到旧行号；
//   TB-3 契约：表头暴露身份、判据与陈旧计数；实现里命中先核对、注册补身份、Clear 归零。
//
// 运行：`TestTemplateBindingIdentity`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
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

    struct FakeTemplateSlot
    {
        uint32_t template_id = 0;
    };

    using SlotMap = GenerationalSlotMap<ModelTemplateTag, FakeTemplateSlot>;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTemplateBindingIdentity 失败（阶段 %d）: %s", g_phase, what);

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

    // ── TB-1 判定看行号，不看身份相等 ─────────────────────────────────────
    void TestBindingCurrentRule()
    {
        g_phase = 1;

        SlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        FakeTemplateSlot payload;
        payload.template_id = 77;

        const ModelTemplateHandle handle = map.Acquire(&payload);

        if (!Check(handle.IsValid(), "TB-1 前置：登记给出有效身份"))
            return;

        TemplateRenderBinding binding;
        binding.template_id = 77;

        // 无身份 = 旧路径：沿用改造前的直接命中语义。
        Check(TemplateRenderBinding::IsCurrent(binding, 77),
              "TB-1 无身份时必须视为成立（旧路径兼容）");
        Check(TemplateRenderBinding::IsCurrent(binding, 0),
              "TB-1 无身份时不因解析失败而判陈旧");

        // 有身份：解析出的行号必须与记录一致。
        binding.template_handle = handle;

        Check(TemplateRenderBinding::IsCurrent(binding, 77),
              "TB-1 身份仍解析到同一行号时必须成立");
        Check(!TemplateRenderBinding::IsCurrent(binding, 78),
              "TB-1 身份解析到别的行号必须判陈旧（行号已被复用给别人）");
        Check(!TemplateRenderBinding::IsCurrent(binding, 0),
              "TB-1 身份解析失败（表重建/已归还）必须判陈旧");

        FakeTemplateSlot *handed = nullptr;
        map.ReleaseSlot(handle, handed);
    }

    // ── TB-2 真实槽表：归还后复用必换代 ───────────────────────────────────
    void TestSlotGenerationalIdentity()
    {
        g_phase = 2;

        SlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        FakeTemplateSlot first;
        first.template_id = 500;

        const ModelTemplateHandle h_first = map.Acquire(&first);
        if (!Check(h_first.IsValid(), "TB-2 首次登记给出有效身份"))
            return;

        Check(map.PeekForDiagnostics(h_first) == &first, "TB-2 身份解析到登记对象");
        Check(map.PeekForDiagnostics(h_first)->template_id == 500,
              "TB-2 身份携带的行号可读");

        FakeTemplateSlot *handed = nullptr;
        Check(map.ReleaseSlot(h_first, handed) == SlotMap::ReleaseResult::Released
                  && handed == &first,
              "TB-2 释放时交出载荷");

        // 行号 500 归还后被另一个模板复用：身份必须换代。
        FakeTemplateSlot second;
        second.template_id = 777;

        const ModelTemplateHandle h_second = map.Acquire(&second);
        Check(h_second.IsValid() && h_second != h_first, "TB-2 复用槽位必须换代");
        Check(map.PeekForDiagnostics(h_first) == nullptr,
              "TB-2 旧身份不得解析到复用后的新对象（否则会读到别人的模板）");
        Check(map.PeekForDiagnostics(h_second) == &second, "TB-2 新身份解析到新对象");
        Check(map.PeekForDiagnostics(h_second)->template_id == 777,
              "TB-2 新身份携带新行号");

        FakeTemplateSlot *handed2 = nullptr;
        map.ReleaseSlot(h_second, handed2);
    }

    // ── TB-3 契约 ─────────────────────────────────────────────────────────
    void TestContract(const AnsiString &header, const AnsiString &impl)
    {
        g_phase = 3;

        Check(Contains(header, "hgl::ModelTemplateHandle template_handle"),
              "TB-3 绑定必须记录模板行号的身份");
        Check(Contains(header, "static bool IsCurrent(const TemplateRenderBinding &binding"),
              "TB-3 必须提供单点陈旧判据");
        Check(Contains(header, "uint32_t stale_binding_rejects"),
              "TB-3 必须统计陈旧命中（非 0 说明有残留绑定）");
        Check(Contains(header, "GetStaleBindingRejects"),
              "TB-3 陈旧计数必须可读");
        Check(Contains(header, "FindBindingRaw"),
              "TB-3 注册合并/注销必须走不经身份校验的原始命中");

        Check(Contains(impl, "identity->ResolveModelTemplateID((*ptr)->template_handle)"),
              "TB-3 命中时必须向注册表核对身份解析出的行号");
        Check(Contains(impl, "++stale_binding_rejects"),
              "TB-3 陈旧命中必须计数");
        Check(Contains(impl, "copy->template_handle = identity->GetModelTemplateHandle(binding.template_id)"),
              "TB-3 注册时必须在身份源可用的情况下补全身份");
        Check(Contains(impl, "const auto *previous = FindBindingRaw(binding.template_id)"),
              "TB-3 合并上一份绑定必须用原始命中（陈旧行也要能摘掉）");
        Check(Contains(impl, "stale_binding_rejects = 0"),
              "TB-3 Clear 必须归零陈旧计数");

        const int raw_lookup   = IndexOf(impl, "TemplateRenderBinding *const *ptr = bindings.GetValuePointer(template_id)");
        const int identity_chk = IndexOf(impl, "identity->ResolveModelTemplateID((*ptr)->template_handle)");
        Check(raw_lookup >= 0 && identity_chk > raw_lookup,
              "TB-3 必须先取原始命中再做身份核对");
    }
}

int main(int, char **)
{
    AnsiString header;
    AnsiString impl;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/material/ModelTemplateMaterialTable.h"), header)
     || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateMaterialTable.cpp"), impl))
    {
        GLogError(u8"TestTemplateBindingIdentity: 读取 ModelTemplateMaterialTable 源文件失败");
        return 9;
    }

    TestBindingCurrentRule();
    TestSlotGenerationalIdentity();
    TestContract(header, impl);

    if (g_failed > 0)
    {
        GLogError(u8"=== TestTemplateBindingIdentity: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestTemplateBindingIdentity.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestTemplateBindingIdentity: %d 项全部通过 ===", g_passed);
    return 0;
}
