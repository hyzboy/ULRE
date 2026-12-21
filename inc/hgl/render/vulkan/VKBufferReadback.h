#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
     * GPU 缓冲区读回（GPU → CPU）。
     *
     * 1. 若缓冲区已分配为 HostVisible 内存，可直接 Map 读回。
     * 2. 若缓冲区为 DeviceLocal，创建 Readback Staging 缓冲并提交拷贝命令同步读回。
     *
     * **源存活契约（L3-1b）**：
     * - `ReadbackBuffer(Buffer*, ...)` 会用该缓冲的本体身份登记 Read 用途，
     *   身份不可用即拒绝读回；在用途被证明完成前，源缓冲不能退休/销毁。
     * - `ReadbackBuffer(Device*, VkBuffer, ...)` 接收裸句柄，引擎无法从它取得
     *   权威身份，因此**调用方必须保证该 buffer 存活到本次读回队列证明完成**
     *   （成功返回即已完成；超时/未知返回时仍在飞，调用方必须自行等待或保持存活）。
     *   违反该契约属于调用方缺陷，读回路径不会伪造保活。
     */
    bool ReadbackBuffer(Device *device, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data);

    bool ReadbackBuffer(Buffer *buffer, VkDeviceSize offset, VkDeviceSize size, void *out_data);

    bool ReadbackBuffer(Buffer *buffer, void *out_data);
}

#include<hgl/render/vulkan/VkFwd.h>
