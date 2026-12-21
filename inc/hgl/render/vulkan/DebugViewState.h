#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/type/String.h>
#include<hgl/mtl/DebugViewMode.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /// 单条跳过原因的有界统计；文本由 DebugViewState 自有存储。
    struct DebugViewSkipReason
    {
        char reason[96]{};
        uint32_t batches=0;
        uint32_t items=0;
    };

    /// Partial 策略下本次调试视图的覆盖报告。
    struct DebugViewReport
    {
        static constexpr uint32_t kMaxSkipReasons=16;

        bool complete=true;
        uint32_t skipped_batches=0;
        uint32_t skipped_items=0;
        uint32_t skipped_reason_count=0;
        DebugViewSkipReason skipped_reasons[kMaxSkipReasons]{};
    };

    // Thread-safe bridge state; owner is an opaque identity, never dereferenced.
    class DebugViewState
    {
    public:
        static bool RequestMode(::hgl::mtl::DebugViewMode);
        static ::hgl::mtl::DebugViewMode GetRequestedMode();
        static ::hgl::mtl::DebugViewMode GetAppliedMode();
        static bool SetPolicy(::hgl::mtl::DebugViewPolicy);
        static ::hgl::mtl::DebugViewPolicy GetPolicy();
        /// 返回 nullptr 表示 Wireframe 光栅可用；否则返回稳定不可用原因。
        static const char *EvaluateWireframeRaster(bool fill_mode_non_solid,
                                                   bool polygon_mode_dynamic) noexcept;
        static void SetWireRasterCapability(bool available,const char *reason);
        static uint64_t GetTargetID();
        static uint32_t GetTrackedCount();
        /// 最近一次失败原因（深拷贝返回；不会被 ClearStatus 抹掉）。
        static AnsiString GetLastError();
        static AnsiString GetStatusJSON();
        static void SetStatus(const void *owner,::hgl::mtl::DebugViewMode,uint64_t target_id,
                              uint32_t batches,const char *error,uint32_t entities=0,
                              const char *error_detail=nullptr,
                              const DebugViewReport *report=nullptr);
        static void ClearStatus(const void *owner,bool reset_requested);
    };
}

#include<hgl/render/vulkan/VkFwd.h>
