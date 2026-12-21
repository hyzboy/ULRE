#include<hgl/render/vulkan/DebugBridgeHook.h>
#include<hgl/sync/Mutex.h>

namespace hgl::render::vulkan
{
    namespace
    {
        Mutex g_debug_bridge_hook_mutex;
        DebugBridgeStartFn g_debug_bridge_start = nullptr;
        DebugBridgeStopFn g_debug_bridge_stop = nullptr;
    }

    void SetDebugBridgeLifecycleHooks(DebugBridgeStartFn start, DebugBridgeStopFn stop)
    {
        MutexLock lock(&g_debug_bridge_hook_mutex);
        g_debug_bridge_start = start;
        g_debug_bridge_stop = stop;
    }

    bool StartDebugBridge()
    {
        DebugBridgeStartFn start = nullptr;
        {
            MutexLock lock(&g_debug_bridge_hook_mutex);
            start = g_debug_bridge_start;
        }
        return start ? start() : false;
    }

    void StopDebugBridge()
    {
        DebugBridgeStopFn stop = nullptr;
        {
            MutexLock lock(&g_debug_bridge_hook_mutex);
            stop = g_debug_bridge_stop;
        }
        if(stop)
            stop();
    }
}
