#pragma once

#include <hgl/core/ResourceHandle.h>

namespace hgl
{
    /**
     * 资源生命周期操作事件类型（统一跟踪规范）。
     * 便于通过统一格式输出日志，使自动化工具或 grep 可以按资源句柄秒级还原其全生命周期。
     */
    enum class ResourceTraceOp : uint8
    {
        Acquire = 0,
        Register,
        Borrow,
        ReturnBorrow,
        Retire,
        Drain,
        Release,
        Destroy,
        Leak
    };

    inline const char *GetResourceTraceOpName(const ResourceTraceOp op) noexcept
    {
        switch (op)
        {
            case ResourceTraceOp::Acquire:      return "Acquire";
            case ResourceTraceOp::Register:     return "Register";
            case ResourceTraceOp::Borrow:       return "Borrow";
            case ResourceTraceOp::ReturnBorrow: return "ReturnBorrow";
            case ResourceTraceOp::Retire:       return "Retire";
            case ResourceTraceOp::Drain:        return "Drain";
            case ResourceTraceOp::Release:      return "Release";
            case ResourceTraceOp::Destroy:      return "Destroy";
            case ResourceTraceOp::Leak:         return "Leak";
            default:                            return "Unknown";
        }
    }

#ifdef _DEBUG
    /**
     * 统一资源生命周期事件跟踪接口。
     * 当前保留轻量空接口/桩实现，便于后续扩展集中存储与遥测。
     * 输出规范标签形如：
     * [RH_TRACE] handle=<domain:index:gen> op=<OP> ptr=<ptr> ref=<count> detail=<text>
     */
    inline void TraceResourceHandleEvent([[maybe_unused]] const ResourceTraceOp op,
                                         [[maybe_unused]] const ResourceHandle &handle,
                                         [[maybe_unused]] const void *payload = nullptr,
                                         [[maybe_unused]] const uint32 ref_count = 0,
                                         [[maybe_unused]] const char *detail = nullptr) noexcept
    {
    }
#else
    /**
     * Release 发行版：编译为空（零指令、零运行时开销）。
     * 标准 inline 空函数配合 [[maybe_unused]] 参数，由编译器优化器彻底消除。
     */
    inline void TraceResourceHandleEvent([[maybe_unused]] const ResourceTraceOp op,
                                         [[maybe_unused]] const ResourceHandle &handle,
                                         [[maybe_unused]] const void *payload = nullptr,
                                         [[maybe_unused]] const uint32 ref_count = 0,
                                         [[maybe_unused]] const char *detail = nullptr) noexcept
    {
    }
#endif

    #define RH_TRACE(op, handle, payload, ref, detail) \
        ::hgl::TraceResourceHandleEvent(::hgl::ResourceTraceOp::op, handle, payload, ref, detail)
}
