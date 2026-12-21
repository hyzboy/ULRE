#pragma once

namespace hgl::render::vulkan
{
    using DebugBridgeStartFn = bool(*)();
    using DebugBridgeStopFn = void(*)();

    void SetDebugBridgeLifecycleHooks(DebugBridgeStartFn start, DebugBridgeStopFn stop);
    bool StartDebugBridge();
    void StopDebugBridge();
}
