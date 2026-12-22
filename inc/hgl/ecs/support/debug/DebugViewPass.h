#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/type/String.h>
#include<hgl/render/contracts/DebugViewMode.h>
#include <hgl/render/vulkan/VkFwd.h>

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

        static bool RequestMode(::hgl::render::DebugViewMode);
        static ::hgl::render::DebugViewMode GetRequestedMode();
        static ::hgl::render::DebugViewMode GetAppliedMode();
        static bool SetPolicy(::hgl::render::DebugViewPolicy);
        static ::hgl::render::DebugViewPolicy GetPolicy();
        static BatchRejectClass ClassifyBatchReject(const char *reason) noexcept;
        static uint64_t GetTargetID();
        static uint32_t GetTrackedCount();
        static AnsiString GetStatusJSON();
        static void Record(ECSContext *,::hgl::render::vulkan::RenderCmdBuffer *,::hgl::render::vulkan::IRenderTarget *);
        static void ProcessSubmitted(::hgl::render::vulkan::IRenderTarget *,uint64_t frame_id);
        static void SubmissionFailed(::hgl::render::vulkan::IRenderTarget *,uint64_t frame_id);
        static void Reset(ECSContext *);
    };
}
