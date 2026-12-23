#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/render/vulkan/ResourceIdentity.h>

namespace hgl::render::vulkan
{
    /**
     * 共享缓冲子区间（SharedRangeTag）身份域登记（设备级，独立于 BufferRangePool 的
     * BufferRangeTag 域）。
     *
     * 用于外部拥有 VkBuffer 的连续行区间（如双 Spline 池的曲线描述/截面/实例表）：
     * 物理 Buffer 身份仍由拥有者注册与声明覆盖，本域只为每个连续行区间发放独立的
     * 逻辑身份。登记失败返回空句柄；释放保证归还槽位（幂等）。
     */
    SharedRangeHandleId RegisterSharedRangeIdentity();
    void ReleaseSharedRangeIdentity(SharedRangeHandleId handle);
}//namespace hgl::render::vulkan