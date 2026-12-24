#pragma once

/**
 * 测试线程收尾的统一入口。
 *
 * 两种意图必须分开，否则「测试通过」可能是假绿：
 *   · `WaitThreadOrExit`：只等待自然结束，**不发停止请求**。有界一次任务
 *     （跑满 N 轮 / 单次调用）只能用这个；用错会把任务截断在中间。
 *   · `StopThreadOrExit`：先请求协作式停止，再等待。只适用于工作体检查
 *     `IsStopRequested()` 或由 `OnStopRequested` 解除阻塞的循环任务。
 *
 * 两者等待策略相同：两次有界等待；仍无法结束就硬终止测试进程。理由：测试对象
 * （夹具/管理器/簿/索引/槽表）在函数返回时析构，若工作线程还在访问它们，继续
 * 往下跑就是「带着运行线程离开作用域」——真实 UAF，比一次测试失败更糟。
 * `_Exit` 不跑静态析构，也不回到可能已失效的栈。
 *
 * 硬终止分支本身需要子进程隔离才能自动覆盖（见 `p9-subprocess-harness`）；
 * 这里只保证「不会静默 UB」。
 */

#include <hgl/thread/Thread.h>
#include <hgl/log/Log.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>
#include <stdlib.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <limits.h>
#endif
#endif

#include <string.h>

namespace hgl
{
    namespace test
    {
        /// 只等待自然结束；不改变停止请求状态。
        inline void WaitThreadOrExit(hgl::Thread &thread, const char *what,
                                     const double &wait_seconds = 10.0)
        {
            if (thread.Join(wait_seconds))
                return;

            if (thread.Join(wait_seconds))
                return;

            GLogError(u8"%s：工作线程在限时内未能结束，硬终止测试进程以避免悬垂访问",
                      what ? what : "unspecified");

            ::_Exit(3);
        }

        /// 先请求协作式停止，再等待。仅用于检查停止标记的循环任务。
        inline void StopThreadOrExit(hgl::Thread &thread, const char *what,
                                     const double &wait_seconds = 10.0)
        {
            thread.RequestStop();

            WaitThreadOrExit(thread, what, wait_seconds);
        }

        /**
         * 子进程隔离探针：只服务「线程无法结束」这类必须硬终止的负例。
         *
         * 在父进程里运行会杀死测试进程，因此只能在独立子进程里观察。
         * 实现只做三件事：带参数重启自身、有界等待、超时按 PID 强制终止。
         */
        struct ChildProbeResult
        {
            bool launched  = false;   ///< 子进程是否成功创建
            bool timed_out = false;   ///< 超时并被强制终止
            int  exit_code = -1;      ///< 子进程退出码（timed_out 时无意义）
        };

        /**
         * 用**显式可执行文件路径**启动探针（测试启动失败分支时使用）。
         *
         * 与 `RunSelfProbe` 相同的等待与终止语义；路径不存在时必须返回
         * `launched=false`，不得把启动失败当成子进程已退出。
         */
        inline ChildProbeResult RunProbeExecutable(const char *exe_path, const char *argument,
                                                   const double &timeout_sec)
        {
            ChildProbeResult result;

            if (!exe_path || !*exe_path || !argument)
                return result;

#if defined(_WIN32)
            // 路径必须加引号：未加引号的空格会被 CreateProcess 拆成两个参数，
            // 测试在含空格的构建目录下会直接启动失败。arg 同样加引号以防后续
            // 参数含空格；本探针的参数不含空格，但契约按通用形式保留。
            AnsiString cmdline_text("\"");
            cmdline_text += exe_path;
            cmdline_text += "\" \"";
            cmdline_text += argument;
            cmdline_text += "\"";

            char cmdline[32768] = {};

            const size_t cmd_len = strlen(cmdline_text.c_str());

            if (cmd_len == 0 || cmd_len >= sizeof(cmdline))
                return result;

            memcpy(cmdline, cmdline_text.c_str(), cmd_len + 1);

            STARTUPINFOA si = {};
            si.cb = sizeof(si);

            PROCESS_INFORMATION pi = {};

            if (!::CreateProcessA(nullptr, cmdline, nullptr, nullptr,
                                  FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                return result;

            result.launched = true;

            const DWORD wait_ms = static_cast<DWORD>(timeout_sec * 1000.0);

            if (::WaitForSingleObject(pi.hProcess, wait_ms) == WAIT_TIMEOUT)
            {
                result.timed_out = true;
                ::TerminateProcess(pi.hProcess, 4);   // 按 PID 终止，不用名称匹配

                // 终止必须被确认：未回收的子进程会继续占用测试资源。
                if (::WaitForSingleObject(pi.hProcess, 5000) != WAIT_OBJECT_0)
                    GLogError(u8"子进程探针超时后未能在限时内终止");
            }
            else
            {
                DWORD code = 0;

                if (::GetExitCodeProcess(pi.hProcess, &code))
                    result.exit_code = static_cast<int>(code);
            }

            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);

            return result;
#else
            const pid_t pid = ::fork();

            if (pid < 0)
                return result;

            if (pid == 0)
            {
                ::execl(exe_path, exe_path, argument, static_cast<char *>(nullptr));
                ::_exit(5);
            }

            result.launched = true;

            const double deadline = GetTimeSec() + timeout_sec;

            for (;;)
            {
                int status = 0;
                const pid_t done = ::waitpid(pid, &status, WNOHANG);

                if (done == pid)
                {
                    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                    return result;
                }

                if (GetTimeSec() >= deadline)
                {
                    result.timed_out = true;
                    ::kill(pid, SIGKILL);
                    ::waitpid(pid, &status, 0);
                    return result;
                }

                SleepSecond(0.01);
            }
#endif
        }

        /**
         * 当前测试可执行文件的路径。
         *
         * Linux 用 `/proc/self/exe`；macOS 用 `_NSGetExecutablePath`；其它 POSIX
         * 平台**未验证**，返回空（测试应报告 SKIPPED，而不是假装通过）。
         */
        inline bool GetSelfExecutablePath(char *out_path, const size_t out_size)
        {
            if (!out_path || out_size == 0)
                return false;

#if defined(_WIN32)
            return ::GetModuleFileNameA(nullptr, out_path, static_cast<DWORD>(out_size)) != 0;
#elif defined(__APPLE__)
            uint32_t size = static_cast<uint32_t>(out_size);

            if (::_NSGetExecutablePath(out_path, &size) != 0)
                return false;

            char resolved[4096] = {};

            if (!::realpath(out_path, resolved))
                return false;

            const size_t len = strlen(resolved);

            if (len + 1 > out_size)
                return false;

            memcpy(out_path, resolved, len + 1);
            return true;
#elif defined(__linux__)
            const ssize_t len = ::readlink("/proc/self/exe", out_path, out_size - 1);

            if (len <= 0)
                return false;

            out_path[len] = '\0';
            return true;
#else
            (void)out_path;
            (void)out_size;
            return false;
#endif
        }

        /// 以给定命令行参数重启当前测试可执行文件，并在有界时间内取回退出码。
        inline ChildProbeResult RunSelfProbe(const char *argument, const double &timeout_sec)
        {
            char exe_path[4096] = {};

            if (!GetSelfExecutablePath(exe_path, sizeof(exe_path)))
                return ChildProbeResult();

            return RunProbeExecutable(exe_path, argument, timeout_sec);
        }
    }//namespace test
}//namespace hgl
