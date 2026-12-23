#pragma once

/**
 * 统一退出请求路由（宿主侧）。
 *
 * 业务层与回调（渲染、读回、自检）只表达“请求退出”的意图，禁止在回调栈内
 * 直接调用 `std::exit`/`exit` 终结进程 —— 那会跳过设备静默、资源退休与关闭报告。
 *
 * 帧循环宿主（`WorkManager::Run` / `RunFrame`）负责在进入循环时绑定当前
 * `WorkObject`；`RequestAppExit()` 只把意图与返回码写到它上面，
 * `IsDestroy()` 随后在安全帧边界结束循环，`RunFramework` 再执行
 * `PrepareClose → 析构 WorkObject → Close` 的完整关闭仲裁。
 * 多次请求时，WorkObject 保留首个非零退出码；后续成功码不会抹掉失败结果。
 */

namespace hgl::app
{
    class WorkObject;

    /// 绑定退出请求目标（由帧循环宿主调用；重复绑定幂等）。
    void BindAppExitTarget(WorkObject *wo);

    /// 解绑退出请求目标（仅当当前目标就是该对象时生效）。
    void UnbindAppExitTarget(WorkObject *wo);

    /**
     * @brief 请求应用退出，只置位退出意图与返回码。
     *
     * @return true  = 已记录到绑定的 WorkObject；
     *         false = 当前没有绑定宿主（调用方必须报告错误，不得自行终结进程）。
     */
    bool RequestAppExit(int exit_code);
}//namespace hgl::app
