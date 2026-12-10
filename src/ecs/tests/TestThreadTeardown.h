#pragma once

/**
 * 测试线程收尾的统一入口。
 *
 * 规则：请求停止 → 两次有界等待；仍无法结束就硬终止测试进程。
 * 理由：测试对象（夹具/管理器/簿/索引/槽表）在函数返回时析构，若工作线程
 * 还在访问它们，继续往下跑就是「带着运行线程离开作用域」——真实 UAF，
 * 比一次测试失败更糟。`_Exit` 不跑静态析构，也不回到可能已失效的栈。
 *
 * 硬终止分支本身需要子进程隔离才能自动覆盖；这里只保证「不会静默 UB」。
 */

#include <hgl/thread/Thread.h>
#include <hgl/log/Log.h>
#include <stdlib.h>

namespace hgl
{
    namespace test
    {
        inline void StopThreadOrExit(hgl::Thread &thread, const char *what)
        {
            thread.RequestStop();

            if (thread.Join(10.0))
                return;

            if (thread.Join(10.0))
                return;

            GLogError(u8"%s：工作线程在限时内未能结束，硬终止测试进程以避免悬垂访问",
                      what ? what : "unspecified");

            ::_Exit(3);
        }
    }//namespace test
}//namespace hgl
