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
#include <stdlib.h>

namespace hgl
{
    namespace test
    {
        /// 只等待自然结束；不改变停止请求状态。
        inline void WaitThreadOrExit(hgl::Thread &thread, const char *what)
        {
            if (thread.Join(10.0))
                return;

            if (thread.Join(10.0))
                return;

            GLogError(u8"%s：工作线程在限时内未能结束，硬终止测试进程以避免悬垂访问",
                      what ? what : "unspecified");

            ::_Exit(3);
        }

        /// 先请求协作式停止，再等待。仅用于检查停止标记的循环任务。
        inline void StopThreadOrExit(hgl::Thread &thread, const char *what)
        {
            thread.RequestStop();

            WaitThreadOrExit(thread, what);
        }
    }//namespace test
}//namespace hgl
