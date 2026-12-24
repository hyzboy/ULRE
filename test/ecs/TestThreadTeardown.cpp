/**
 * TestThreadTeardown —— 测试线程收尾语义（设备无关，快速回路）。
 *
 * 判据：收尾助手必须区分两种意图
 *   · 等待自然结束（有界一次任务）——不得发停止请求，否则任务被截断；
 *   · 请求停止后等待（循环任务）——可以截断，且必须真的收敛。
 *
 * 历史缺陷：`StopThreadOrExit` 先 `RequestStop()` 再等待，被用在有界一次任务
 * （C26/C30/U5）上时语义错误：任务一旦检查 `IsStopRequested()` 就会提前收束，
 * 测试断言「已完成」可能是假绿。
 */

#include <hgl/thread/Thread.h>
#include <hgl/sync/Atomic.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>

#include "TestThreadTeardown.h"

using namespace hgl;
using hgl::test::WaitThreadOrExit;
using hgl::test::StopThreadOrExit;
using hgl::test::RunSelfProbe;
using hgl::test::RunProbeExecutable;
using hgl::test::ChildProbeResult;

#include <string.h>

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(bool condition, const char *message)
    {
        if (condition)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"[FAIL] %s", message);
        return false;
    }

    /// 有界一次任务：跑满 limit 轮自然结束；一旦收到停止请求就提前收束
    /// （这正是「用错收尾助手会假绿」的可观察行为）。
    ///
    /// `park_before_first` 是可选的确定性同步点：工作线程在首轮前停下等 `gate`，
    /// 父线程因此可以在**任何一轮执行之前**发出停止请求，不需要靠睡眠窗口
    /// 与 500 轮赛跑。
    class BoundedLoop : public hgl::Thread
    {
    public:
        int limit = 500;

        atom_bool park_before_first{false};
        atom_bool parked{false};
        atom_bool gate{false};

        atom_int  iterations{0};
        atom_bool stop_observed{false};

        bool Execute() override
        {
            if (IsStopRequested())
            {
                stop_observed = true;
                return false;
            }

            if (park_before_first.load() && !parked.load())
            {
                parked = true;

                while (!gate.load())
                    hgl::SleepSecond(0.002);
            }

            if (IsStopRequested())
            {
                stop_observed = true;
                return false;
            }

            const int n = iterations.fetch_add(1) + 1;

            return n < limit;
        }
    };
}//namespace

int main(int argc, char **argv)
{
    // 子进程探针模式：故意让工作线程无法结束，验证收尾助手会硬终止而非继续运行。
    if (argc > 1 && argv[1] && strcmp(argv[1], "--probe-unstoppable-thread") == 0)
    {
        class UnstoppableThread : public hgl::Thread
        {
        public:
            bool Execute() override
            {
                for (;;)
                    hgl::SleepSecond(0.02);

                return true;
            }
        };

        static UnstoppableThread stuck;

        if (!stuck.Start())
            return 6;

        // 有界等待按探针缩短：生产默认仍是 10 秒两次。
        StopThreadOrExit(stuck, "探针：不可结束线程", 0.2);

        return 7;   // 不可达：收尾助手必须先 _Exit(3)
    }

    GLogInfo(u8"=== TestThreadTeardown ===");

    // ── T1：等待自然结束不得发停止请求，有界任务必须跑满 ─────────────────────
    {
        BoundedLoop worker;
        worker.limit = 500;

        if (!Check(worker.Start(), "T1 有界任务线程必须启动"))
        {
            // 启动失败不能继续等一个不存在的线程。
        }
        else
        {
            WaitThreadOrExit(worker, "T1 有界任务必须自然跑满");

            Check(worker.iterations.load() == worker.limit,
                  "T1 等待自然结束时不得截断有界任务");
            Check(!worker.stop_observed.load(),
                  "T1 等待自然结束不得留下停止请求");
            Check(!worker.IsStopRequested(),
                  "T1 收尾后停止标记必须保持未设置");
        }
    }

    // ── T2：请求停止的语义必须能截断循环任务（对照 T1，证明两者不同）─────────
    //
    // 确定性交错：工作线程在首轮前停在 `gate` 上，父线程此时请求停止并开门。
    // 若换成"起跑后立刻 RequestStop"，500 轮可能在请求到达前就跑完 —— 那是
    // 时序碰运气，不是语义证明。
    {
        BoundedLoop worker;
        worker.limit = 500;
        worker.park_before_first = true;

        if (!Check(worker.Start(), "T2 循环任务线程必须启动"))
        {
        }
        else
        {
            const double deadline = GetTimeSec() + 10.0;

            while (!worker.parked.load() && GetTimeSec() < deadline)
                hgl::SleepSecond(0.002);

            Check(worker.parked.load(), "T2 工作线程必须停在首轮之前（同步点）");

            worker.RequestStop();
            worker.gate = true;

            WaitThreadOrExit(worker, "T2 循环任务必须在限时内收束");

            Check(worker.stop_observed.load(), "T2 请求停止必须被工作体观察到");
            Check(worker.iterations.load() < worker.limit,
                  "T2 请求停止后循环任务必须提前收束（与 T1 形成对照）");
            Check(worker.iterations.load() == 0,
                  "T2 同步点之前的停止请求不得执行任何一轮");
            Check(worker.IsStopRequested(), "T2 停止标记必须已设置");
        }
    }

    // ── T3：未启动线程的收尾必须立即返回（部分启动失败路径）─────────────────
    {
        BoundedLoop never_started;

        const double t0 = GetTimeSec();
        WaitThreadOrExit(never_started, "T3 未启动线程必须立即返回");
        const double elapsed = GetTimeSec() - t0;

        Check(elapsed < 5.0, "T3 未启动线程的收尾不得退化为两次完整超时");
        Check(never_started.iterations.load() == 0, "T3 未启动线程不得执行工作体");
    }

    // ── T4：重复 Start 必须失败且不影响在跑线程的收尾 ─────────────────────────
    {
        BoundedLoop worker;
        worker.limit = 300;

        if (!Check(worker.Start(), "T4 首次启动必须成功"))
        {
        }
        else
        {
            Check(!worker.Start(), "T4 未 Join 前重复启动必须被拒绝");

            WaitThreadOrExit(worker, "T4 在跑线程仍必须可正常收尾");

            Check(worker.iterations.load() == worker.limit,
                  "T4 重复启动失败不得干扰在跑线程的完整执行");
        }
    }

    // ── T5：已 Join 的线程可再次等待，且不触发硬终止 ─────────────────────────
    {
        BoundedLoop worker;
        worker.limit = 10;

        if (!Check(worker.Start(), "T5 线程必须启动"))
        {
        }
        else
        {
            WaitThreadOrExit(worker, "T5 首次等待");
            WaitThreadOrExit(worker, "T5 已结束线程的重复等待");

            Check(worker.iterations.load() == worker.limit,
                  "T5 重复等待不得重复执行工作体");
        }
    }

    // ── T6/T8：子进程负例（硬终止与父进程超时终止）────────────────────────
    //
    // 只在本机验证过的平台运行：Linux（/proc/self/exe）、macOS
    // （_NSGetExecutablePath）、Windows（GetModuleFileNameA）。其它 POSIX
    // 平台没有可靠的自身可执行路径来源，如实 SKIPPED，不假装通过。
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    {
        const ChildProbeResult probe =
            RunSelfProbe("--probe-unstoppable-thread", 60.0);

        Check(probe.launched, "T6 必须能启动自身子进程");
        Check(!probe.timed_out, "T6 子进程必须在父进程超时前自行结束");
        Check(probe.exit_code == 3,
              "T6 收尾助手必须在限时后以退出码 3 硬终止（避免悬垂访问）");
    }

    // ── T8：父进程超时分支必须真的强制终止并回收 ───────────────────────────
    {
        // 探针内部按 0.2s 等待后才硬终止；父进程只给 0.05s，必然先走超时路径。
        const ChildProbeResult probe =
            RunSelfProbe("--probe-unstoppable-thread", 0.05);

        Check(probe.launched, "T8 必须能启动自身子进程");
        Check(probe.timed_out, "T8 父进程超时必须捕获并终止子进程");
    }

    // ── T7：启动失败必须与"子进程已结束"区分 ──────────────────────────────
    {
#if defined(_WIN32)
        const ChildProbeResult probe =
            RunProbeExecutable("Z:\\ulre-nonexistent-probe\\missing.exe",
                               "--probe-unstoppable-thread", 5.0);

        Check(!probe.launched, "T7 不存在的可执行文件必须报告启动失败");
        Check(!probe.timed_out, "T7 启动失败不得被当成超时");
        Check(probe.exit_code == -1, "T7 启动失败不得伪造退出码");
#else
        // POSIX fork 成功后由子进程 exec 失败以 5 退出：这是可观察的启动失败，
        // 与"父进程无法创建子进程"分开断言。
        const ChildProbeResult probe =
            RunProbeExecutable("/nonexistent/ulre-probe", "--probe-unstoppable-thread", 5.0);

        Check(probe.launched, "T7 POSIX 必须先 fork 成功才能观察 exec 失败");
        Check(!probe.timed_out, "T7 exec 失败不得被当成超时");
        Check(probe.exit_code == 5, "T7 exec 失败必须由子进程以 5 退出");
#endif
    }
#else
    GLogWarning(u8"T6/T7/T8 SKIPPED：当前 POSIX 平台没有已验证的自身可执行路径来源");
#endif

    if (g_failed != 0)
    {
        GLogError(u8"=== TestThreadTeardown: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestThreadTeardown: %d 项全部通过 ===", g_passed);
    return 0;
}
