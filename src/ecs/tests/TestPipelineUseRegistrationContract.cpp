// TestPipelineUseRegistrationContract.cpp —— c03-pipeline-use-registration：管线用途登记的调用点覆盖
//
// 背景：`Pipeline` 不持自身句柄，`CommandBuffer::BindPipeline` 也拿不到管理器，
// 所以「这条管线被哪次绘制/派发读过」只能由**已经持有 `PipelineHandle` 的调用点**
// 主动登记。漏掉任何一个绑定点，退休侧就看不到那条在飞流：管线可能在命令仍在飞时
// 被销毁（UAF），而所有单点测试仍然全绿。
//
// 本测试钉住的是**覆盖面**而不是某个路径的行为：
//   PUC-1 每个 `BindPipeline(` 之前必须有一条 `RecordPipelineReadUse(`
//   PUC-2 门本身 fail-closed（无命令缓冲 / 无效句柄 / 身份不可用 / 登记被拒）
//   PUC-3 句柄在建管线处取得（`HandleOfPipeline` / `HandleOfComputePipeline`）
//
// 纯 CPU：只读源码，不建设备。
//
// 运行：`TestPipelineUseRegistrationContract`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (ok)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"TestPipelineUseRegistrationContract 失败（阶段 %d）: %s", g_phase, what);

        g_fail_log += AnsiString("[phase ");
        g_fail_log += AnsiString::numberOf(g_phase);
        g_fail_log += "] ";
        g_fail_log += what;
        g_fail_log += "\n";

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

    /// 从 `from`（含）向后找子串；返回 -1 表示没有。
    int FindFrom(const AnsiString &text, const int from, const char *needle)
    {
        if (from < 0 || from >= text.Length())
            return -1;

        const char *hit = strstr(text.c_str() + from, needle);
        return hit ? static_cast<int>(hit - text.c_str()) : -1;
    }

    /**
     * 绑定点覆盖判据（PUC-1）。
     *
     * 对每一处 `BindPipeline(`：
     *   · 它之前**最近**的一条 `RecordPipelineReadUse(` 必须存在；
     *   · 两者之间不得出现块收尾 `\n    }`（否则说明登记在别的函数里，本次绑定没被覆盖）。
     * 这条判据会把「新增绑定点忘了登记」变成红灯，同时允许一个登记覆盖同函数内的连续绑定。
     */
    bool EveryBindHasRegistration(const AnsiString &src, const char *file_label,
                                  AnsiString &diagnostics)
    {
        constexpr int kMaxSpan = 4096;   ///< 登记与绑定之间的最大字符跨度（超过即视为不同函数）

        bool ok = true;
        int  cursor = 0;

        for (;;)
        {
            const int bind = FindFrom(src, cursor, "BindPipeline(");

            if (bind < 0)
                break;

            cursor = bind + 1;

            // `BindPipeline` 的定义/声明不是调用点（`VKCommandBuffer.h` 的成员函数签名）。
            const int r = FindFrom(src, 0, "RecordPipelineReadUse(");

            int nearest = -1;

            for (int at = r; at >= 0 && at < bind; at = FindFrom(src, at + 1, "RecordPipelineReadUse("))
                nearest = at;

            if (nearest < 0 || (bind - nearest) > kMaxSpan)
            {
                ok = false;
                diagnostics += AnsiString(file_label);
                diagnostics += AnsiString(": offset ");
                diagnostics += AnsiString::numberOf(bind);
                diagnostics += AnsiString(" 前无 RecordPipelineReadUse\n");
                continue;
            }

            const AnsiString between(src.c_str() + nearest, bind - nearest);

            if (strstr(between.c_str(), "\n    }") != nullptr)
            {
                ok = false;
                diagnostics += AnsiString(file_label);
                diagnostics += AnsiString(": offset ");
                diagnostics += AnsiString::numberOf(bind);
                diagnostics += AnsiString(" 的登记在别的块里（跨函数不成立）\n");
            }
        }

        return ok;
    }

    /// 门必须 fail-closed：四条拒绝路径逐字存在（顺序无关）。
    void TestGateFailClosed(const AnsiString &gate)
    {
        Check(strstr(gate.c_str(), "if (!cmd)") != nullptr,
              "PUC-2 无命令缓冲必须拒绝");
        Check(strstr(gate.c_str(), "if (!handle.IsValid())") != nullptr,
              "PUC-2 无效句柄必须拒绝");
        Check(strstr(gate.c_str(), "if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))") != nullptr,
              "PUC-2 身份不可用必须拒绝");
        Check(strstr(gate.c_str(), "if (!diag.Ok() && diag.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)") != nullptr,
              "PUC-2 登记被拒必须放弃（Already 幂等不算失败）");
        Check(strstr(gate.c_str(), "return false;") != nullptr,
              "PUC-2 门必须返回 false 让调用方放弃");
    }

    /// 句柄必须在建管线处取得，不能靠事后按指针反查（反查会允许指针复用误命中）。
    void TestHandleAcquiredAtCreation(const AnsiString &cull_cpp,
                                      const AnsiString &probe_cpp,
                                      const AnsiString &gen_cpp,
                                      const AnsiString &line_cpp,
                                      const AnsiString &simple_line_cpp,
                                      const AnsiString &text_cpp)
    {
        Check(strstr(cull_cpp.c_str(), "shader_manager->HandleOfComputePipeline(compute_pipeline_)") != nullptr,
              "PUC-3 主剔除核建管线后必须取本体身份");
        Check(strstr(cull_cpp.c_str(), "shader_manager->HandleOfComputePipeline(hzb_compute_pipeline_)") != nullptr,
              "PUC-3 HZB 归约核建管线后必须取本体身份");

        Check(strstr(probe_cpp.c_str(), "HandleOfComputePipeline(pipeline_nf_)") != nullptr
              && strstr(probe_cpp.c_str(), "HandleOfComputePipeline(pipeline_closure_)") != nullptr
              && strstr(probe_cpp.c_str(), "HandleOfComputePipeline(pipeline_)") != nullptr,
              "PUC-3 探针三核都必须取本体身份");

        Check(strstr(gen_cpp.c_str(), "HandleOfComputePipeline(pipeline_)") != nullptr,
              "PUC-3 work item 生成核必须取本体身份");

        Check(strstr(line_cpp.c_str(), "HandleOfPipeline(pipeline_)") != nullptr,
              "PUC-3 Line 通道管线必须取本体身份");
        Check(strstr(simple_line_cpp.c_str(), "HandleOfPipeline(pipeline_)") != nullptr,
              "PUC-3 SimpleLine 通道管线必须取本体身份");
        Check(strstr(text_cpp.c_str(), "HandleOfPipeline(resources->pipeline)") != nullptr,
              "PUC-3 Text 通道管线必须取本体身份");
    }
    /**
     * PUC-4：登记只有被**退休侧**使用才有意义。
     *
     * 图形管线归 `RenderPass`、compute 管线归 `ShaderProgramManager`，两边的
     * 立即销毁入口都必须先问用途证据、之后摘除登记。缺任一条，登记就退化成
     * 「只记账不执法」，管线仍能在在飞用途下被销毁。
     */
    void TestEvidenceActuallyGatesRetirement(const AnsiString &render_pass_cpp,
                                             const AnsiString &spm_cpp,
                                             const AnsiString &spm_hdr)
    {
        Check(strstr(render_pass_cpp.c_str(), "if (HasUnprovenPipelineUses(handle))") != nullptr,
              "PUC-4 RenderPass::ReleasePipeline 必须先查在飞用途");
        Check(strstr(render_pass_cpp.c_str(), "DeclarePipelineFullUseCoverage(pipeline_handle") != nullptr,
              "PUC-4 建管线处必须声明覆盖完整");
        Check(strstr(render_pass_cpp.c_str(), "ForgetPipelineUses(handle);") != nullptr,
              "PUC-4 释放成功后必须摘除用途登记");

        Check(strstr(spm_cpp.c_str(), "if (HasUnprovenComputePipelineUses(handle))") != nullptr,
              "PUC-4 ReleaseComputePipeline 必须先查在飞用途");
        Check(strstr(spm_cpp.c_str(), "DeclareComputePipelineFullUseCoverage(HandleOfComputePipeline(cp)") != nullptr,
              "PUC-4 compute 建管线处必须声明覆盖完整");
        Check(strstr(spm_cpp.c_str(), "ForgetComputePipelineUses(handle);") != nullptr,
              "PUC-4 compute 释放后必须摘除用途登记");

        // 模块由 GraphModuleManager 以空上下文构造 ⇒ 令牌只能在上下文变更时取。
        Check(strstr(spm_hdr.c_str(), "OnGraphicsContextChanged(GraphicsContext *gc) override;") != nullptr,
              "PUC-4 ShaderProgramManager 必须在上下文变更时取设备令牌");
        Check(strstr(spm_cpp.c_str(), "dev_attr_lifetime = ::hgl::render::vulkan::DeviceRuntimeLease(dev->GetDevAttr());") != nullptr,
              "PUC-4 设备令牌必须由 GetDevAttr 取得");
    }
}//namespace

int main(int, char **)
{
    AnsiString gate, cull_cpp, probe_cpp, gen_cpp, line_cpp, simple_line_cpp, text_cpp,
              debug_view_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/lifecycle/PipelineUseGate.h"), gate)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterCutProbe.cpp"), probe_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterWorkItemGen.cpp"), gen_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/line/LineRenderPipeline.cpp"), line_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/line/SimpleLineRenderPipeline.cpp"), simple_line_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), text_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/debug/DebugViewPass.cpp"), debug_view_cpp))
    {
        GLogError(u8"TestPipelineUseRegistrationContract: 读取源文件失败");
        return 9;
    }

    g_phase = 1;

    AnsiString diagnostics;

    Check(EveryBindHasRegistration(cull_cpp, "GPUCullSystem.cpp", diagnostics),
          "PUC-1 GPUCullSystem 每个绑定点前必须有登记");
    Check(EveryBindHasRegistration(probe_cpp, "ClusterCutProbe.cpp", diagnostics),
          "PUC-1 ClusterCutProbe 每个绑定点前必须有登记");
    Check(EveryBindHasRegistration(gen_cpp, "ClusterWorkItemGen.cpp", diagnostics),
          "PUC-1 ClusterWorkItemGen 每个绑定点前必须有登记");
    Check(EveryBindHasRegistration(line_cpp, "LineRenderPipeline.cpp", diagnostics),
          "PUC-1 Line 绑定前必须有登记");
    Check(EveryBindHasRegistration(simple_line_cpp, "SimpleLineRenderPipeline.cpp", diagnostics),
          "PUC-1 SimpleLine 绑定前必须有登记");
    Check(EveryBindHasRegistration(text_cpp, "TextRenderPipeline.cpp", diagnostics),
          "PUC-1 Text 绑定前必须有登记");

    if (!diagnostics.IsEmpty())
        GLogError(u8"绑定覆盖诊断：\n%s", diagnostics.c_str());

    g_phase = 2; TestGateFailClosed(gate);
    g_phase = 3; TestHandleAcquiredAtCreation(cull_cpp, probe_cpp, gen_cpp,
                                              line_cpp, simple_line_cpp, text_cpp);

    // DebugView 的离屏绘制同样经过 `PipelineMaterialRenderer`：管线在建好后必须取
    // 本体身份，并原样交给渲染器。漏传时门只打印「无可用本体身份」并静默丢弃绘制，
    // 视图状态却可能仍是成功 —— 曾经就是这种「请求成功、画面为空」的形态。
    Check(strstr(debug_view_cpp.c_str(), "pass->HandleOfPipeline(pipeline)") != nullptr,
          "PUC-3 DebugView 离屏通道管线必须取本体身份");
    Check(strstr(debug_view_cpp.c_str(),
                 "PipelineMaterialRenderer renderer(entry.program,entry.pipeline,entry.pipeline_handle)")
              != nullptr,
          "PUC-1 DebugView 绘制必须携带管线身份");

    AnsiString render_pass_cpp, spm_cpp, spm_hdr;

    if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"), render_pass_cpp)
        || !ReadSource(OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"), spm_cpp)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/ShaderProgramManager.h"), spm_hdr))
    {
        GLogError(u8"TestPipelineUseRegistrationContract: 读取退休侧源文件失败");
        return 9;
    }

    g_phase = 4; TestEvidenceActuallyGatesRetirement(render_pass_cpp, spm_cpp, spm_hdr);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestPipelineUseRegistrationContract 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestPipelineUseRegistrationContract 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);
    return g_phase;
}
