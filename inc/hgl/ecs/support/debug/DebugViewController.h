#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/CoreType.h>
#include<hgl/render/contracts/DebugViewMode.h>

namespace hgl::ecs
{
    class ECSContext;

    /**
     * 调试视图兼容入口。绘制在独立离屏目标，不修改作者材质或主帧。
     * 默认按 Partial 策略跳过不支持的 Scene 批次并标记结果不完整；可通过
     * SetPolicy(Strict) 要求整帧失败。2D/Text/Line 等辅助层不进入调试目标与抓帧，
     * 但会在成功显示后保留在主交换链。支持范围见诊断文档。
     * Wireframe 使用真实 polygonMode=LINE（固定白色 1px 透视边线），设备不支持
     * fillModeNonSolid/动态 polygon mode 时报告 wireframe_raster_unavailable。
     */
    class DebugViewController
    {
    public:
        /// 任意线程：登记期望模式。返回 false = 模式未知（未做任何改动）。
        static bool RequestMode(::hgl::render::DebugViewMode mode);

        /// 任意线程：当前登记的模式。
        static ::hgl::render::DebugViewMode GetRequestedMode();

        /// 最近成功提交的离屏视图模式。
        static ::hgl::render::DebugViewMode GetAppliedMode();

        /// 不支持 Scene 批次的处理策略（默认 Partial）。
        static bool SetPolicy(::hgl::render::DebugViewPolicy policy);
        static ::hgl::render::DebugViewPolicy GetPolicy();

        /// 兼容旧调用：不再修改世界；离屏绘制由帧调度自动执行，恒返回 false。
        static bool Apply(ECSContext *world);

        /// 世界销毁前释放其离屏目标。
        static void Reset(ECSContext *world);

        /// 最近成功提交的视图包含的实体数量。
        static uint32 GetTrackedCount();
    };
}//namespace hgl::ecs
