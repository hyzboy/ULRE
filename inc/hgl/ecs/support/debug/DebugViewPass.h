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
        enum class BatchRejectClass
        {
            Unsupported,    ///< 当前 DebugAttribute 不支持的场景内容，可被 Partial 跳过
            Failed          ///< 构建/内部/视图级失败，始终整帧失败
        };

        static bool RequestMode(::hgl::mtl::DebugViewMode);
        static ::hgl::mtl::DebugViewMode GetRequestedMode();
        static ::hgl::mtl::DebugViewMode GetAppliedMode();
        static bool SetPolicy(::hgl::mtl::DebugViewPolicy);
        static ::hgl::mtl::DebugViewPolicy GetPolicy();
        static BatchRejectClass ClassifyBatchReject(const char *reason) noexcept;
        static uint64_t GetTargetID();
        static uint32_t GetTrackedCount();
        static AnsiString GetStatusJSON();
        static void Record(ECSContext *,vk::RenderCmdBuffer *,vk::IRenderTarget *);
        static void ProcessSubmitted(vk::IRenderTarget *,uint64_t frame_id);
        static void SubmissionFailed(vk::IRenderTarget *,uint64_t frame_id);
        static void Reset(ECSContext *);
    };
}
