/**
 * TestRetirementCredentialClock —— 行退休/回收的**凭据时钟**契约（R3-G）。
 *
 * ── 为什么是源码契约 ────────────────────────────────────────────────────────
 *
 * ActiveRowPool::Create 需要真实 VkDevice，`src/ecs/tests` 下没有图形设备
 * （同 `TestGlobalSSBORowRange` 的限制），所以「到期先于 GPU 完成」这种缺陷
 * 无法在无设备环境直接复现。本测试用源码契约钉死修复后的口径，防止日后被
 * 改回帧计数（F1/B-1 回归）：
 *
 * 1. 凭据时钟源：WorldRenderEnvironment::GetGraphicsSubmitSerial 必须走
 *    `DeviceQueue::GetSubmitCount`（只由成功提交推进），无队列时返回 0；
 * 2. WorldRenderData 镜像必须透传 environment，缺失时返回 0（fail-closed）；
 * 3. 危险 API `AdvanceRenderSubmissionSerial` 必须保持删除；
 * 4. 全部退休/回收调用点禁止出现 `GetRenderSubmissionSerial`（帧计数），
 *    一律以 `GetGraphicsSubmitSerial` 为基准；
 * 5. 两个 CollectRetiredMaterialTextureConfigurations 调用点必须被
 *    IsGPUQuiescent 门控（非静默点不回收）；
 * 6. ActiveRowPool.h 必须携带时钟契约注释（防文档漂移）。
 */

#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>

namespace
{
    using namespace hgl;

    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRetirementCredentialClock 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    /// 在 [begin_needle, end_needle) 这段源码里找 needle（用于「某调用点内必须门控 X」）。
    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    struct LoadedSource
    {
        const char *path;
        AnsiString text;
        bool ok = false;
    };

    bool Load(LoadedSource &src)
    {
        src.ok = ReadSource(ToOSString(AnsiString(src.path)), src.text);
        if (!src.ok)
            GLogError(u8"TestRetirementCredentialClock: 无法读取源文件（需在仓库根目录运行）");
        return src.ok;
    }

    bool TestCredentialClockSources()
    {
        LoadedSource env{ "src/ecs/support/render/WorldRenderEnvironment.cpp" };
        LoadedSource data{ "src/ecs/support/render/WorldRenderData.cpp" };
        LoadedSource runner{ "inc/hgl/ecs/support/render/WorldRenderRunner.h" };
        LoadedSource pool{ "inc/hgl/vk/buffer/ActiveRowPool.h" };
        if (!Load(env) || !Load(data) || !Load(runner) || !Load(pool))
            return false;

        bool ok = true;

        // 1) 凭据时钟源 = 主队列成功提交数，fail-closed 0。
        if (!Check(SegmentContains(env.text,
                     "WorldRenderEnvironment::GetGraphicsSubmitSerial", "}",
                     "GetSubmitCount"),
                   "GetGraphicsSubmitSerial 必须走 DeviceQueue::GetSubmitCount"))
            ok = false;
        if (!Check(SegmentContains(env.text,
                     "WorldRenderEnvironment::GetGraphicsSubmitSerial", "}",
                     "nullptr"),
                   "无队列分支必须 fail-closed（返回 0）"))
            ok = false;

        // 2) WorldRenderData 镜像透传 environment。
        if (!Check(SegmentContains(data.text,
                     "WorldRenderData::GetGraphicsSubmitSerial", "}",
                     "environment->GetGraphicsSubmitSerial"),
                   "WorldRenderData::GetGraphicsSubmitSerial 必须透传 environment"))
            ok = false;

        // 3) 危险 API 保持删除；帧计数口径注释在场。
        if (!Check(!ContainsToken(runner.text, "AdvanceRenderSubmissionSerial"),
                   "AdvanceRenderSubmissionSerial 必须保持删除（零调用者的计数器推进口）"))
            ok = false;
        if (!Check(ContainsToken(runner.text, "非 GPU 完成凭据"),
                   "Get/SetRenderSubmissionSerial 必须携带帧计数口径警告注释"))
            ok = false;

        // 4) 池层时钟契约注释在场。
        if (!Check(ContainsToken(pool.text, "GetSubmitCount"),
                   "ActiveRowPool.h 必须携带 epoch 时钟契约（成功提交数口径）"))
            ok = false;
        if (!Check(ContainsToken(pool.text, "禁止使用帧计数"),
                   "ActiveRowPool.h 契约必须点名禁止帧计数"))
            ok = false;

        return ok;
    }

    bool TestRetireCallSites()
    {
        LoadedSource collect{ "src/ecs/systems/render/collect/RenderCollect_Materialize.cpp" };
        LoadedSource text{ "src/ecs/support/text/TextRenderPipeline.cpp" };
        LoadedSource runtime{ "src/ecs/support/material/MaterialRuntimeTable.cpp" };
        LoadedSource table{ "src/ecs/support/material/ModelTemplateMaterialTable.cpp" };
        LoadedSource builder{ "src/ecs/support/material/ModelTemplateBuilder.cpp" };
        if (!Load(collect) || !Load(text) || !Load(runtime) || !Load(table) || !Load(builder))
            return false;

        bool ok = true;

        // 5) 六个退休/回收站点全部禁止帧计数。
        if (!Check(!ContainsToken(collect.text, "GetRenderSubmissionSerial"),
                   "RenderCollect_Materialize 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(text.text, "GetRenderSubmissionSerial"),
                   "TextRenderPipeline 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(runtime.text, "GetRenderSubmissionSerial"),
                   "MaterialRuntimeTable 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(table.text, "GetRenderSubmissionSerial"),
                   "ModelTemplateMaterialTable 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(builder.text, "GetRenderSubmissionSerial"),
                   "ModelTemplateBuilder 禁止使用帧计数"))
            ok = false;

        // 6) 两个 CollectRetired 调用点必须被 IsGPUQuiescent 门控。
        if (!Check(SegmentContains(collect.text,
                     "const uint64_t graphics_submit_serial =",
                     "CollectRetiredMaterialTextureConfigurations",
                     "IsGPUQuiescent"),
                   "RenderCollect 的收集调用必须由 IsGPUQuiescent 门控"))
            ok = false;
        if (!Check(SegmentContains(text.text,
                     "const uint64_t graphics_submit_serial =",
                     "CollectRetiredMaterialTextureConfigurations",
                     "IsGPUQuiescent"),
                   "TextRenderPipeline 的收集调用必须由 IsGPUQuiescent 门控"))
            ok = false;

        // 7) 退休基准必须是凭据时钟。
        if (!Check(ContainsToken(collect.text,
                     "world->Environment().GetGraphicsSubmitSerial()"),
                   "RenderCollect 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;
        if (!Check(ContainsToken(runtime.text,
                     "render_data->GetGraphicsSubmitSerial()"),
                   "MaterialRuntimeTable 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;
        if (!Check(ContainsToken(table.text,
                     "render_data->GetGraphicsSubmitSerial()"),
                   "ModelTemplateMaterialTable 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;
        if (!Check(ContainsToken(builder.text,
                     "context->RenderData().GetGraphicsSubmitSerial()"),
                   "ModelTemplateBuilder 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;

        // 8) UINT64_MAX 收集（正确模式）必须仍然受静默门保护。
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::CollectRetiredTemplates",
                     "FindSinglePrimitiveTemplate",
                     "if (!IsGPUQuiescent())"),
                   "CollectRetiredTemplates 的 UINT64_MAX 收集必须由静默门保护"))
            ok = false;
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::Clear",
                     "CollectRetiredTemplates();",
                     "GLogError"),
                   "Clear() 非静默时必须拒绝而不是带病退休"))
            ok = false;

        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRetirementCredentialClock"));

    Check(TestCredentialClockSources(), "凭据时钟源与禁止项契约");
    Check(TestRetireCallSites(), "退休/回收调用点口径契约");

    if (g_failed > 0)
    {
        GLogError(u8"=== TestRetirementCredentialClock: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRetirementCredentialClock: 全部测试通过 ===");
    return 0;
}
