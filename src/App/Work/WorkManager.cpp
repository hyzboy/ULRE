#include<hgl/app/WorkManager.h>
#include<hgl/app/AppExit.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/time/Time.h>
#include<hgl/scene/vulkan/GraphicsContext.h>

namespace hgl::app
{
    namespace
    {
        /// 进程内唯一的退出请求目标。帧循环或外部事件循环宿主在推进帧时绑定。
        WorkObject *app_exit_target = nullptr;
    }

    void BindAppExitTarget(WorkObject *wo)
    {
        app_exit_target = wo;
    }

    void UnbindAppExitTarget(WorkObject *wo)
    {
        if (app_exit_target == wo)
            app_exit_target = nullptr;
    }

    bool RequestAppExit(int exit_code)
    {
        if (!app_exit_target)
        {
            MLogError(App, u8"[EXIT] 退出请求没有宿主目标（未绑定 WorkObject），忽略请求");
            return false;
        }

        app_exit_target->RequestExit(exit_code);
        return true;
    }

    WorkManager::~WorkManager()
    {
        // WorkObject 所有权归创建方（RunFramework 的 delete wo / Qt 外壳），此处只解引用。
        cur_work_object = nullptr;
    }

    void WorkManager::RunFrame(WorkObject *wo)
    {
        if (!wo)
            return;

        // 外部事件循环（Qt/GTK）路径也在这里绑定，保证回调里的 RequestAppExit 有落点。
        BindAppExitTarget(wo);

        if (!wo->GetECSContext())
            return;

        cur_time = GetTimeSec();

        // 更新节流：首帧 delta 为 0，其后按实际间隔累计。
        double delta_time;

        if (last_frame_time < 0)
        {
            delta_time = 0;
            last_frame_time = cur_time;
        }
        else
            delta_time = cur_time - last_frame_time;

        if (delta_time >= frame_time)
        {
            last_frame_time = cur_time;

            auto *context = wo->GetECSContext();
            if (auto *graphics = context ? context->Environment().GetGraphicsContext() : nullptr)
                graphics->BeginImpostorHostFrame();

            // wo->Tick 默认转发 ECSContext::Tick；子类覆写后须尾调基类。
            wo->Tick(delta_time);

            context->Render(static_cast<float>(delta_time),
                            [wo](float dt){ wo->OnRenderPass(static_cast<double>(dt)); });
        }
    }

    void WorkManager::Run(WorkObject *wo)
    {
        if (!wo)
            return;

        cur_work_object = wo;
        last_frame_time = -1;

        BindAppExitTarget(wo);

        Window *win = app_framework ? app_framework->GetWindow() : nullptr;
        const bool has_window = win != nullptr;

        while (!cur_work_object->IsDestroy())
        {
            // 窗口最小化/隐藏时跳过整帧
            if (!has_window || win->IsVisible())
                RunFrame(cur_work_object);

            if (has_window)
            {
                if (!win->Update())
                    break;
            }
            else
                SleepSecond(0.001);
        }

        cur_work_object = nullptr;
        UnbindAppExitTarget(wo);
    }
}//namespace hgl::app