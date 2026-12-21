#include<hgl/render/vulkan/DebugProfileStore.h>
#include<hgl/core/ProfileFrameStore.h>
#include<hgl/sync/Mutex.h>

namespace hgl::render::vulkan
{
    namespace
    {
        Mutex g_profile_frame_store_mutex;
        ValueArray<const profile::ProfileFrameStore *> g_profile_frame_stores;
    }

    void SetDebugBridgeProfileFrameStore(const profile::ProfileFrameStore *store)
    {
        MutexLock lock(&g_profile_frame_store_mutex);
        g_profile_frame_stores.Clear();
        if(store)
            g_profile_frame_stores.Add(store);
    }

    void RegisterDebugBridgeProfileFrameStore(const profile::ProfileFrameStore *store)
    {
        if(!store)
            return;
        MutexLock lock(&g_profile_frame_store_mutex);
        for(int i=0;i<g_profile_frame_stores.GetCount();++i)
        {
            if(g_profile_frame_stores[i]==store)
                return;
        }
        g_profile_frame_stores.Add(store);
    }

    void UnregisterDebugBridgeProfileFrameStore(const profile::ProfileFrameStore *store)
    {
        if(!store)
            return;
        MutexLock lock(&g_profile_frame_store_mutex);
        for(int i=g_profile_frame_stores.GetCount()-1;i>=0;--i)
        {
            if(g_profile_frame_stores[i]==store)
                g_profile_frame_stores.DeleteSwap(i);
        }
    }

    ValueArray<const profile::ProfileFrameStore *> GetDebugBridgeProfileFrameStores()
    {
        MutexLock lock(&g_profile_frame_store_mutex);
        return g_profile_frame_stores;
    }
}
