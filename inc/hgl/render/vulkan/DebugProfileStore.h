#pragma once

#include<hgl/type/ValueArray.h>

namespace hgl::profile
{
    class ProfileFrameStore;
}

namespace hgl::render::vulkan
{
    void SetDebugBridgeProfileFrameStore(const ::hgl::profile::ProfileFrameStore *store);
    void RegisterDebugBridgeProfileFrameStore(const ::hgl::profile::ProfileFrameStore *store);
    void UnregisterDebugBridgeProfileFrameStore(const ::hgl::profile::ProfileFrameStore *store);
    hgl::ValueArray<const ::hgl::profile::ProfileFrameStore *> GetDebugBridgeProfileFrameStores();
}
