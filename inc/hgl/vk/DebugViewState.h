#pragma once

#include<hgl/mtl/MtlCompat.h>

#include<hgl/type/String.h>
#include<hgl/mtl/DebugViewMode.h>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk
{
    // Thread-safe bridge state; owner is an opaque identity, never dereferenced.
    class DebugViewState
    {
    public:
        static bool RequestMode(::hgl::mtl::DebugViewMode);
        static ::hgl::mtl::DebugViewMode GetRequestedMode();
        static ::hgl::mtl::DebugViewMode GetAppliedMode();
        static uint64_t GetTargetID();
        static uint32_t GetTrackedCount();
        /// 最近一次失败原因；在下一次成功 SetStatus 之前一直保留，
        /// 不会被 ClearStatus 抹掉（防止逐帧 Off 清理吞掉首错证据）。
        static const char * GetLastError();
        static AnsiString GetStatusJSON();
        static void SetStatus(const void *owner,::hgl::mtl::DebugViewMode,uint64_t target_id,
                              uint32_t batches,const char *error,uint32_t entities=0);
        static void ClearStatus(const void *owner,bool reset_requested);
    };
}

#include<hgl/vk/VkCompat.h>
