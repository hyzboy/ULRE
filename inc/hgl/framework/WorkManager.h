#pragma once

#include<hgl/framework/WorkObject.h>
#include<hgl/framework/AppFramework.h>
#include<hgl/framework/AppExit.h>
#include<hgl/time/Time.h>
#include<hgl/type/Smart.h>
#include<stdlib.h>

namespace hgl
{
    /**
    * 工作管理器，驱动单个 WorkObject 的帧循环。<br>
    *
    * 原生路径由 RunFramework 托管（内部创建并 Run）；外部事件循环
    * （Qt/GTK）路径由外壳每帧调用 RunFrame。
    */
    class WorkManager
    {
    private:

        AppFramework *app_framework = nullptr;

        uint fps = 60;
        double frame_time = 1.0 / double(fps);

        double last_frame_time = -1;
        double cur_time = 0;

        WorkObject *cur_work_object = nullptr;

    public:

        WorkManager(AppFramework *af)
            : app_framework(af)
        {
        }

        ~WorkManager();

        /**
         * 外部事件循环（Qt/GTK 等）驱动的单帧推进：
         * 更新节流 → Tick → Render。
         * 由外部定时器每帧调用；wo 需先 Init()。
         */
        void RunFrame(WorkObject *wo);

        /**
         * 原生阻塞式帧循环：内部反复 RunFrame 直到窗口关闭。
         * 窗口最小化/隐藏时跳过整帧。
         */
        void Run(WorkObject *wo);
    };//class WorkManager

    template<typename WO> int RunFramework(const OSString &title,int argc,os_char **argv,uint width=1280,uint height=720)
    {
        int result = 0;

        // 显式作用域：保证 AppFramework/WorkObject 析构先于返回码结算
        {
            AppFramework app(title);

            if(!app.Init(width,height,argc,argv))
            {
                result = -1;
            }
            else
            {
                WorkManager wm(&app);

                // 所有权：RunFramework 创建 ⇒ RunFramework 必须销毁，且**必须早于 app**。
                // WorkObject 常持有它自己建的世界（如 OffscreenWorld 内的子 ECSContext，
                // 其系统持有 VkFence / VkBuffer / 设备内存）。原先正常退出路径没有
                // delete wo，这些设备对象就活到 app 析构之后 ⇒ 子世界资源越过
                // vkDestroyDevice，被校验层报成 "<Device> has N leaked objects"
                //（DualWorldShadows 实测 30 个：8 × VkFence + 子世界 cull 缓冲的设备内存）。
                // 退出循环后先 PrepareClose 证明静默；wo 再析构，最后 Close 完成宿主拆除。
                hgl::AutoDelete<WO> wo(new WO());
                wo->SetECSContext(app.GetECSContext());

                // 绑定必须早于 Init：工具自检等在 Init 内就请求退出（RequestAppExit），
                // 而 `WorkManager::Run` 的绑定发生在帧循环入口，那时已经太晚。
                BindAppExitTarget(wo);

                if(!wo->Init())
                {
                    // Init 失败不等于 -2：若失败原因是「已请求退出」，结算应取退出码。
                    result = wo->IsExitRequested() ? wo->GetExitCode() : -2;
                }
                else
                {
                    wm.Run(wo);

                    // 退出意图记录在 WorkObject 上（RequestExit）；正常结束同样按它结算。
                    if (result == 0)
                        result = wo->GetExitCode();
                }

                UnbindAppExitTarget(wo);

                // Keep host resources alive until work-object dependents have retired.
                const graph::DeviceCloseReport prepared = app.PrepareClose();
                if (prepared.status != graph::DeviceCloseStatus::GatePrepared
                    && !prepared.IsTerminalSuccess())
                {
                    GLogFatal(u8"[RunFramework] close preparation failed; cannot destroy work object: %s",
                              prepared.ToString().c_str());
                    ::abort();
                }

                // 设备已证明静默：先做显式作用域收尾（子世界/外部树），再让 WorkObject 析构。
                {
                    hgl::AnsiString reason;
                    if (!wo->ReleaseOwnedTrees(reason))
                        GLogError(u8"[RunFramework] owned trees retained (leak_and_report): %s",
                                  reason.c_str());
                }
            }

            const graph::DeviceCloseReport close_report=app.Close();
            if(!close_report.IsTerminalSuccess())
            {
                GLogError(u8"[RunFramework] close failed: %s",close_report.ToString().c_str());
                if(result==0)
                    result=-3;
            }
        }

        return result;
    }
}//namespace hgl
