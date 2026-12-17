#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/vk/ResourceIdentity.h>

namespace hgl::vk
{
    /// 为 BufferRangePool 的一个生命周期区间登记独立身份。
    /// 句柄必须由注册返回，失败时返回空身份/无效句柄。
    BufferRangeHandleId RegisterBufferRangeIdentity();
    void ReleaseBufferRangeIdentity(const BufferRangeHandleId handle);
}//namespace hgl::vk
