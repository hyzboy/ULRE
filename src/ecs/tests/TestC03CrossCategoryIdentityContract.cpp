// TestC03CrossCategoryIdentityContract.cpp —— c03-key-mapping：C03 证据闭环的跨类别收口
//
// 背景：Buffer / Texture / Pipeline 三类资源各自接入了「用途证据门」，但它们是三步
// 分开落地的（c03-unindexed-tightening → c03-texture-evidence-gate →
// c03-shader-pipeline-evidence-gate）。三类必须遵守**同一套闭环**，否则会出现
// 「某一类只记不查」「某一类用别的键登记」「某一类不声明覆盖」这种半接线状态，
// 而每一类的单点测试仍然全绿。
//
// 本测试钉住三类共同遵守的三条：
//   KM-1 身份派生单点：登记侧与退休侧都用 `MakeResourceIdentity(句柄)`，不另造键
//   KM-2 闭环三角：覆盖声明 + 在飞查询 + 释放后遗忘，三者齐全
//   KM-3 判定口径一致：只把 `Pending`/`Unknown` 当作「有未证明用途」
//
// 纯 CPU：只读源码。
//
// 运行：`TestC03CrossCategoryIdentityContract`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    bool Check(const bool ok, const char *what)
    {
        if (ok)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"TestC03CrossCategoryIdentityContract 失败（阶段 %d）: %s", g_phase, what);
        return false;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool Has(const AnsiString &text, const char *needle)
    {
        return strstr(text.c_str(), needle) != nullptr;
    }

    /// 一类资源的闭环断言（KM-1/KM-2/KM-3 的同一套判据）。
    ///
    /// `coverage_required` 为 false 只用于 Texture：采样绑定尚未逐次登记（归
    /// `c24-texture`），此刻声明覆盖就会把「只被采样的纹理」永久判成无用途；
    /// 在采样用途接线之前，纹理保持 `Unindexed` 过渡放行，但**遗忘**必须做——
    /// 否则每张销毁的纹理都会永久占住一个索引键。
    void CheckCategoryClosure(const char *label, const AnsiString &src,
                              const char *identity_call,      ///< 身份派生点（MakeResourceIdentity(...) 片段）
                              const char *coverage_call,      ///< 覆盖声明调用
                              const char *query_call,         ///< 在飞查询调用
                              const char *forget_call,        ///< 释放后遗忘调用
                              const bool coverage_required = true)
    {
        Check(Has(src, identity_call), "KM-1 身份必须由 MakeResourceIdentity 单点派生");

        if (coverage_required)
            Check(Has(src, coverage_call), "KM-2 必须声明覆盖完整");

        if (query_call && *query_call)
            Check(Has(src, query_call), "KM-2 必须查询在飞用途");

        if (forget_call && *forget_call)
            Check(Has(src, forget_call), "KM-2 释放后必须摘除登记");

        // KM-3：两种等价写法都接受——黑名单（Pending/Unknown 拦）与白名单
        // （只放 Complete/Empty）。不接受的是「一个裁决都没写」：那等于门形同虚设。
        if (query_call && *query_call)
        {
            const bool blacklist = Has(src, "UseIndexVerdict::Pending")
                                && Has(src, "UseIndexVerdict::Unknown");
            const bool whitelist = Has(src, "UseIndexVerdict::Complete")
                                && Has(src, "UseIndexVerdict::Empty");

            Check(blacklist || whitelist, "KM-3 必须以 Pending/Unknown 或 Complete/Empty 显式裁决");
        }

        if (g_failed != 0)
            GLogError(u8"TestC03CrossCategoryIdentityContract：类别 '%s' 闭环不完整", label);
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestC03CrossCategoryIdentityContract"));

    AnsiString buffer_mgr, texture_table, texture_mgr, render_pass_cpp, spm_cpp, gate;

    if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), buffer_mgr)
        || !ReadSource(OS_TEXT("src/Scene/module/TextureAssetTable.cpp"), texture_table)
        || !ReadSource(OS_TEXT("src/Scene/module/TextureManager.cpp"), texture_mgr)
        || !ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"), render_pass_cpp)
        || !ReadSource(OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"), spm_cpp)
        || !ReadSource(OS_TEXT("inc/hgl/ecs/support/lifecycle/PipelineUseGate.h"), gate))
    {
        GLogError(u8"TestC03CrossCategoryIdentityContract: 读取源文件失败");
        return 9;
    }

    g_phase = 1;

    // Buffer：身份来自 BufferOwner::GetResourceIdentity（由槽表句柄派生）。
    CheckCategoryClosure("Buffer", buffer_mgr,
                         "payload->GetResourceIdentity()",
                         "DeclareFullCoverage(",
                         "Query(",
                         "Forget(");

    // Texture：身份来自 TextureAsset 里纹理本体句柄；退休查询在资产表，遗忘在
    // 纹理管理器的身份释放路径（两处都用同一个派生函数 ⇒ KM-1 成立）。
    CheckCategoryClosure("Texture", texture_table,
                         "MakeResourceIdentity(texture->GetHandle())",
                         "DeclareFullCoverage(",
                         "->Query(",
                         "",     // 遗忘在 TextureManager 的身份释放路径（见下一个类别）
                         false);
    CheckCategoryClosure("Texture(Forget)", texture_mgr,
                         "MakeResourceIdentity(tex->GetHandle())",
                         "",
                         "",
                         "index->Forget(identity)",
                         false);

    // Pipeline（图形）：身份来自管线句柄。
    CheckCategoryClosure("Pipeline(Graphics)", render_pass_cpp,
                         "MakeResourceIdentity(handle)",
                         "DeclareFullCoverage(",
                         "->Query(",
                         "Forget(");

    // Pipeline（compute）：同上，句柄归 ShaderProgramManager。
    CheckCategoryClosure("Pipeline(Compute)", spm_cpp,
                         "MakeResourceIdentity(handle)",
                         "DeclareFullCoverage(",
                         "->Query(",
                         "Forget(");

    g_phase = 2;

    // 登记侧与退休侧必须是同一个派生函数：PipelineUseGate 是唯一登记入口。
    Check(Has(gate, "::hgl::render::vulkan::MakeResourceIdentity(handle)"),
          "KM-1 管线登记侧必须用同一派生函数");
    Check(Has(gate, "::hgl::render::vulkan::IsUsableResourceIdentity(identity)"),
          "KM-1 登记前必须校验身份可用");

    g_phase = 3;

    // 门未接线（空租约）时不得声称有证据：四类都必须显式短路。
    Check(Has(buffer_mgr, "dev_attr_lifetime ?"),
          "KM-3 Buffer 未接线时必须退化为无线索");
    Check(Has(texture_table, "if (!index)"),
          "KM-3 Texture 未接线时必须退化为无线索");
    Check(Has(render_pass_cpp, "if (!index)"),
          "KM-3 Pipeline(Graphics) 未接线时必须退化为无线索");
    Check(Has(spm_cpp, "if (!index)"),
          "KM-3 Pipeline(Compute) 未接线时必须退化为无线索");

    if (g_failed == 0)
    {
        GLogInfo(u8"TestC03CrossCategoryIdentityContract 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestC03CrossCategoryIdentityContract 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);
    return g_phase;
}
