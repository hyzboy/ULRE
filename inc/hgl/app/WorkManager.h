#pragma once

#include<hgl/log/LogModules.h>
#include<hgl/app/WorkObject.h>
#include<hgl/app/AppFramework.h>
#include<hgl/app/AppExit.h>
#include<hgl/render/vulkan/VKDeviceClose.h>
#include<hgl/time/Time.h>
#include<hgl/type/Smart.h>
#include<stdlib.h>
#include<hgl/app/AppIncludes.h>

namespace hgl::app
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

    /**
     * 原生宿主入口：Init → 帧循环 → PrepareClose → ReleaseOwnedTrees → 析构 WorkObject → Close。
     *
     * 返回值：
     *   ≥0  ：WorkObject 请求的退出码；
     *   -1  ：AppFramework::Init 失败；
     *   -2  ：WorkObject::Init 失败（且未请求退出）；
     *   -3  ：关闭未达终态（宿主按 O1 保留）；
     *   -4  ：关闭被 Blocked / 依赖树未拆完 —— 宿主与依赖树**故意保留**，不再 abort；
     *   -5  ：PrepareClose（或 Init 失败后的 Close）不可恢复 —— 宿主保留；
     *   -6  ：最终 Close() 非终态 —— 宿主保留。
     *
     * 关闭失败的共同语义：不销毁任何未证明安全的对象，向上传播可判定状态。
     */
    template<typename WO> int RunFramework(const OSString &title,int argc,os_char **argv,uint width=1280,uint height=720)
    {
        int result = 0;

        // 宿主必须堆持有：关闭仲裁无法达到终态时，唯一安全动作是**故意保留**整棵
        // 依赖树与设备（O1 = leak_and_report）。栈对象在作用域结束时必然运行
        // `~AppFramework`，而它在非终态下会再次 Close() 并 ::abort() —— 那等于把
        // 「保留」重新变成「拆掉」。Discard() 让析构器根本不运行。
        hgl::AutoDelete<AppFramework> app_holder(new AppFramework(title));
        AppFramework *app = app_holder;

        {
            if(!app->Init(width,height,argc,argv))
            {
                result = -1;

                // Init 可能已创建部分资源：显式走一次仲裁，避免析构器 abort。
                const ::hgl::render::vulkan::DeviceCloseReport init_close = app->Close();
                if(!init_close.IsTerminalSuccess())
                {
                    MLogErrorF(ECSCore,"[RunFramework] init failure close not terminal; host retained: {}",
                              init_close.ToString().c_str());
                    app_holder.Discard();
                    return -5;
                }

                return result;
            }
            else
            {
                WorkManager wm(app);

                // 所有权：RunFramework 创建 ⇒ RunFramework 必须销毁，且**必须早于 app**。
                // WorkObject 常持有它自己建的世界（如 OffscreenWorld 内的子 ECSContext，
                // 其系统持有 VkFence / VkBuffer / 设备内存）。原先正常退出路径没有
                // delete wo，这些设备对象就活到 app 析构之后 ⇒ 子世界资源越过
                // vkDestroyDevice，被校验层报成 "<Device> has N leaked objects"
                //（DualWorldShadows 实测 30 个：8 × VkFence + 子世界 cull 缓冲的设备内存）。
                // 退出循环后先 PrepareClose 证明静默；wo 再析构，最后 Close 完成宿主拆除。
                // 内层作用域：wo 必须在 app->Close() 之前析构（见上方所有权注释）。
                {
                    hgl::AutoDelete<WO> wo(new WO());
                    wo->SetECSContext(app->GetECSContext());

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
                    const ::hgl::render::vulkan::DeviceCloseReport prepared = app->PrepareClose();
                    if (prepared.status != ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared
                        && !prepared.IsTerminalSuccess())
                    {
                        // Blocked/Error 都意味着「未销毁任何东西」：保留宿主与整棵依赖树，
                        // 向上传播可判定的状态，而不是用 abort 把未证明的资源拆掉。
                        MLogErrorF(ECSCore,"[RunFramework] close preparation not terminal ({}); host and owned trees retained (leak_and_report): {}",
                                  ::hgl::render::vulkan::DeviceCloseStatusName(prepared.status),
                                  prepared.ToString().c_str());
                        wo.Discard();
                        app_holder.Discard();
                        return prepared.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked ? -4 : -5;
                    }

                    // 设备已证明静默：先做显式作用域收尾（子世界/外部树），再让 WorkObject 析构。
                    // 有界重试：静默点之后失败通常来自 CPU 侧异步依赖尚未收尾。
                    hgl::AnsiString reason;
                    bool released = false;
                    for (int attempt = 0; attempt < 3 && !released; ++attempt)
                    {
                        released = wo->ReleaseOwnedTrees(reason);
                        if (!released && attempt + 1 < 3)
                            SleepSecond(0.05);
                    }

                    if (!released)
                    {
                        // 依赖树仍有未拆完的节点：绝不进入 wo 析构，也绝不 Close 宿主。
                        MLogErrorF(ECSCore,"[RunFramework] owned trees retained; host kept alive (leak_and_report): {}", reason.c_str());
                        wo.Discard();
                        app_holder.Discard();
                        return -4;
                    }
                }//inner scope: wo destroyed here, before app->Close()
            }

            const ::hgl::render::vulkan::DeviceCloseReport close_report=app->Close();
            if(!close_report.IsTerminalSuccess())
            {
                MLogErrorF(ECSCore,"[RunFramework] close not terminal ({}); host retained (leak_and_report): {}",
                          ::hgl::render::vulkan::DeviceCloseStatusName(close_report.status),
                          close_report.ToString().c_str());
                if(result==0)
                    result=-3;
                app_holder.Discard();
                return -6;
            }
        }

        return result;
    }
}//namespace hgl
