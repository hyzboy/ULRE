#pragma once

#include<hgl/type/String.h>
#include<hgl/render/contracts/DebugViewMode.h>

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
        static bool RequestMode(::hgl::render::DebugViewMode);
        static ::hgl::render::DebugViewMode GetRequestedMode();
        static ::hgl::render::DebugViewMode GetAppliedMode();
        static bool SetPolicy(::hgl::render::DebugViewPolicy);
        static ::hgl::render::DebugViewPolicy GetPolicy();
        /// 返回 nullptr 表示 Wireframe 光栅可用；否则返回稳定不可用原因。
        static const char *EvaluateWireframeRaster(bool fill_mode_non_solid,
                                                   bool polygon_mode_dynamic) noexcept;
        static void SetWireRasterCapability(bool available,const char *reason);
        static uint64_t GetTargetID();
        static uint32_t GetTrackedCount();
        /// 最近一次失败原因（深拷贝返回；不会被 ClearStatus 抹掉）。
        static AnsiString GetLastError();
        static AnsiString GetStatusJSON();
        static void SetStatus(const void *owner,::hgl::render::DebugViewMode,uint64_t target_id,
                              uint32_t batches,const char *error,uint32_t entities=0,
                              const char *error_detail=nullptr,
                              const DebugViewReport *report=nullptr);
        static void ClearStatus(const void *owner,bool reset_requested);
    };
}
