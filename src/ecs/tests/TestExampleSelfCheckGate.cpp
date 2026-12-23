// TestExampleSelfCheckGate.cpp —— L05：示例自检门禁纯逻辑回归（无需设备/窗口）
//
// 覆盖：
//   · 自检开启但运行帧上限早于检查帧：退出必须失败，不能以 0 放行；
//   · 帧上限与检查帧同帧：渲染中的摘要钩子仍有机会完成，通过时退出 0；
//   · 同一帧多个必需检查（固定帧摘要 + 本地离屏检查）：全部执行且通过才成功；
//   · 任一检查失败或是仅部分检查完成：退出失败，且后续 RequestExit(0) 不能掩盖；
//   · 未开启自检的普通定帧运行不受影响。

#include "../../../example/Shared/ExampleRunBase.h"

#include <cstdio>
#include <cstdlib>

using namespace ulre_example;

namespace
{
    int g_failed = 0;

    void Expect(bool condition, const char *name)
    {
        printf("[GATE] %s: %s\n", condition ? "PASS" : "FAIL", name);
        if (!condition)
            ++g_failed;
    }

    class GateProbe final : public ExampleRunBase
    {
    public:
        bool        hook_result          = true;
        bool        hook_pending         = false;
        uint32_t    hook_installed_count = 0;
        uint32_t    hook_executed_count  = 0;

        bool        local_check_enabled  = false;
        uint32_t    local_check_frame    = 0;
        bool        local_result         = true;
        uint32_t    local_executed_count = 0;

        GateProbe(uint32_t frames, uint32_t check_frame, bool selfcheck, bool extra_requirement = false)
        {
            char frame_buf[32] = {};
            snprintf(frame_buf, sizeof(frame_buf), "%u", frames);
            _putenv_s("EXGATE_FRAMES", frame_buf);
            _putenv_s("EXGATE_SELFCHECK", selfcheck ? "1" : "");

            ExampleConfig cfg{};
            cfg.env_prefix      = "EXGATE";
            cfg.dump_prefix     = "exgate_dump";
            cfg.selfcheck_tag   = "EXGATESELF";
            cfg.selfcheck_frame = check_frame;
            SetupExampleConfig(cfg);

            _putenv_s("EXGATE_FRAMES", "");
            _putenv_s("EXGATE_SELFCHECK", "");

            if (extra_requirement)
                RequireExampleSelfCheck();
        }

        uint32_t Completed() const { return example_selfcheck_completed; }
        uint32_t Required() const { return example_selfcheck_required; }

        /// 模拟渲染提交末尾执行一次已安装的帧内摘要钩子（真实路径在 Tick 之后）。
        void RunRenderHook()
        {
            if (!hook_pending)
                return;

            hook_pending = false;
            ++hook_executed_count;
            NotifyExampleSelfCheckResult(hook_result);
            RequestExit(hook_result ? 0 : 1);
        }

    protected:
        hgl::render::vulkan::IRenderTarget * GetActiveRenderTarget() override
        {
            return nullptr;
        }

        void InstallExampleSelfCheckHook(hgl::render::vulkan::IRenderTarget *,
                                         bool should_install,
                                         const FrameDigest &,
                                         const char *) override
        {
            if (!should_install)
                return;

            ++hook_installed_count;
            hook_pending = true;
        }

        void OnTick(double) override
        {
            if (!local_check_enabled || !IsSelfCheckEnabled())
                return;
            if (GetCurrentFrame() != local_check_frame)
                return;

            ++local_executed_count;
            NotifyExampleSelfCheckResult(local_result);
            if (!local_result)
                RequestExit(1);
        }
    };

    void RunUntilExit(GateProbe &probe, uint32_t guard_frames = 64)
    {
        for (uint32_t i = 0; i < guard_frames && !probe.IsDestroy(); ++i)
        {
            probe.Tick(0.016);
            probe.RunRenderHook();
        }
    }

    void TestBudgetBeforeCheck()
    {
        GateProbe probe(4, 8, true);
        RunUntilExit(probe);

        Expect(probe.IsDestroy(), "4 帧预算早于检查帧仍会正常到达退出边界");
        Expect(probe.GetExitCode() != 0, "4 帧预算早于必需检查完成时退出失败");
        Expect(probe.Completed() == 0 && probe.Required() == 1, "漏检时未误记完成");
        Expect(probe.hook_executed_count == 0, "未到检查帧时钩子未执行");
    }

    void TestBudgetAfterCheck()
    {
        GateProbe probe(12, 8, true);
        RunUntilExit(probe);

        Expect(probe.IsDestroy(), "12 帧预算自检正常退出");
        Expect(probe.GetExitCode() == 0, "必需检查实际执行并通过后退出 0");
        Expect(probe.Completed() == 1 && probe.Required() == 1, "唯一必需检查已完成");
        Expect(probe.hook_executed_count == 1, "固定帧摘要钩子实际执行一次");
    }

    void TestOrdinaryRunUnaffected()
    {
        GateProbe probe(4, 8, false);
        RunUntilExit(probe);

        Expect(probe.IsDestroy(), "无自检普通定帧运行正常退出");
        Expect(probe.GetExitCode() == 0, "无自检普通定帧运行不因未等待检查而失败");
        Expect(probe.Required() == 0 && probe.Completed() == 0, "无自检不产生检查要求");
        Expect(probe.hook_executed_count == 0, "无自检不安装检查钩子");
    }

    void TestBudgetEqualsCheckFrame()
    {
        GateProbe probe(8, 8, true);
        RunUntilExit(probe);

        Expect(probe.IsDestroy(), "帧上限等于检查帧仍正常退出");
        Expect(probe.GetExitCode() == 0, "同帧渲染中完成的检查可满足帧上限退出");
        Expect(probe.hook_executed_count == 1 && probe.Completed() == 1,
               "同一帧请求退出后仍等待并确认真实检查完成");
    }

    void TestMultipleChecksSameFramePass()
    {
        GateProbe probe(12, 8, true, true);
        probe.local_check_enabled = true;
        probe.local_check_frame   = 8;
        probe.local_result        = true;
        RunUntilExit(probe);

        Expect(probe.GetExitCode() == 0, "同帧两项检查全部通过时退出 0");
        Expect(probe.Required() == 2 && probe.Completed() == 2, "两项必需检查均计入完成");
        Expect(probe.local_executed_count == 1 && probe.hook_executed_count == 1,
               "同帧的本地检查与摘要钩子各实际执行一次");
    }

    void TestMultipleChecksOneFails()
    {
        GateProbe probe(12, 8, true, true);
        probe.local_check_enabled = true;
        probe.local_check_frame   = 8;
        probe.local_result        = false;
        RunUntilExit(probe);

        Expect(probe.Completed() == 2 && probe.Required() == 2, "失败项也记录为已执行");
        Expect(probe.GetExitCode() != 0, "同帧任一检查失败时退出失败");

        probe.RequestExit(0);
        Expect(probe.GetExitCode() != 0, "后续成功退出请求不能掩盖自检失败");
    }

    void TestPartialCompletionFails()
    {
        GateProbe probe(4, 8, true, true);
        probe.local_check_enabled = true;
        probe.local_check_frame   = 4;
        probe.local_result        = true;
        RunUntilExit(probe);

        Expect(probe.Completed() == 1 && probe.Required() == 2, "仅完成一部分必需检查");
        Expect(probe.GetExitCode() != 0, "部分完成不得作为自检成功退出");
    }

    void TestHookFailure()
    {
        GateProbe probe(12, 8, true);
        probe.hook_result = false;
        RunUntilExit(probe);

        Expect(probe.Completed() == 1 && probe.Required() == 1, "摘要钩子失败仍算已执行");
        Expect(probe.GetExitCode() != 0, "摘要钩子失败时退出失败");

        probe.RequestExit(0);
        Expect(probe.GetExitCode() != 0, "摘要失败后成功退出请求不能清零失败码");
    }
}

int main()
{
    TestBudgetBeforeCheck();
    TestBudgetAfterCheck();
    TestOrdinaryRunUnaffected();
    TestBudgetEqualsCheckFrame();
    TestMultipleChecksSameFramePass();
    TestMultipleChecksOneFails();
    TestPartialCompletionFails();
    TestHookFailure();

    printf("[GATE] %s：%d 项失败\n", g_failed == 0 ? "PASS" : "FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}
