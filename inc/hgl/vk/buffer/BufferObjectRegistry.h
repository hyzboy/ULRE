#pragma once

/**
 * 缓冲**对象身份**注册表。
 *
 * 为什么需要它：Vulkan 缓冲对象并不只由 `BufferManager` 创建 ——
 * `VulkanDevice::CreateBuffer`（staging / 回读 / 内部缓冲）以及
 * `DeviceBufferFactory` / `IndexBuffer` / `VertexAttribBuffer` 的工厂都会直接
 * `new` 出载荷，它们同样会被命令单元登记用途。若身份只来自 `BufferManager`
 * 的托管句柄，这些缓冲就没有权威身份，用途账本只能拒绝（fail-closed）——
 * 上传、compute、间接绘制这些真实链路会整条失效。
 *
 * 因此把「缓冲对象是谁」定义为一个独立的注册域（`BufferObjectTag`）：
 *   - 每个 `BufferOwner` 构造时登记一次，析构时释放；
 *   - 槽位复用必然换代际，旧身份不再命中；
 *   - 与 `BufferManager` 的**托管访问句柄**（借用/释放/退休表）是不同职责，
 *     但资源身份只有一个来源：本体注册表。
 *
 * 线程契约：与创建方一致（设备创建通常单线程），内部由槽表自身加锁。
 */

#include<hgl/core/ResourceHandle.h>

namespace hgl::graph
{
    class BufferOwner;

    /// 为缓冲载荷登记对象身份并回填到载荷。失败 ⇒ 无效句柄（调用方失败，不重试伪造）。
    BufferObjectHandle RegisterBufferObjectIdentity(BufferOwner *payload);

    /// 释放载荷的对象身份（析构路径调用；未登记或无槽位时无操作）。
    void ReleaseBufferObjectIdentity(BufferOwner *payload);
}//namespace hgl::graph
