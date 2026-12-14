#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/type/String.h>
#include<hgl/mtl/DebugViewMode.h>
#include <hgl/vk/VkFwd.h>

namespace hgl::ecs
{
    class ECSContext;

    class DebugViewPass
    {
    public:
        static bool RequestMode(::hgl::mtl::DebugViewMode);
        static ::hgl::mtl::DebugViewMode GetRequestedMode();
        static ::hgl::mtl::DebugViewMode GetAppliedMode();
        static uint64_t GetTargetID();
        static uint32_t GetTrackedCount();
        static AnsiString GetStatusJSON();
        static void Record(ECSContext *,vk::RenderCmdBuffer *,vk::IRenderTarget *);
        static void ProcessSubmitted(vk::IRenderTarget *,uint64_t frame_id);
        static void SubmissionFailed(vk::IRenderTarget *,uint64_t frame_id);
        static void Reset(ECSContext *);
    };
}
