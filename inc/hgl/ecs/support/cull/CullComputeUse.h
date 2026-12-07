#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/vk/VKCommandBuffer.h>

namespace hgl::graph
{
    class BufferManager;
    class BufferOwner;
}//namespace hgl::graph

/**
 * rh6-compute：compute dispatch 的**资源用途登记**入口（消费方统一走这里）。
 *
 * 做什么：把「本命令单元在 compute 阶段读了/写了哪块缓冲」记进命令缓冲自带的
 * `ResourceUseSet`，使提交后这些资源被用途**保活**，直到真实完成证据到达并被
 * 命令所有者确认收敛——这是 `rh8-retire-gate` 退休门禁在 compute 路径的输入。
 *
 * 为什么单独成文件：三个 compute 消费者（`GPUCullSystem` 的 HZB/cull 批、
 * `ClusterWorkItemGen`、`ClusterCutProbe`）需要的语义完全相同。语义只在本文件
 * 落地一次，接线处才能被源码钉逐字钉住；复刻三遍必然漂移。
 *
 * 不做什么：不解析句柄之外的东西（不猜 `VkBuffer`、不建租约给调用方长期持有、
 * 不代替调用方丢弃上一轮仍在飞的用途）；也不做提交（提交口径仍属队列）。
 *
 * 口径：
 *   * `cmd` / `owner`（或解析出的 owner）为空 ⇒ `Invalid`，reason 指名缺什么；
 *   * `BufferHandle` 重载经 `BufferManager::BorrowDeviceBuffer` 解析，借用失败
 *     ⇒ `Invalid`，reason=`compute-use-buffer-borrow-failed`；
 *   * 命令单元不在 `Recording` 态 ⇒ `Rejected`，reason 是**当前状态名**
 *     （`ResourceUseSetStateName`），调用方据此判断该走丢弃/关闭协议；
 *   * 其余交 `VulkanCmdBuffer::RecordDispatchUse` → `ResourceUseSet::AddUse`：
 *     同键去重由集合负责（去重返回 `Already` 并递增复用计数）。
 *
 * 注意：登记只覆盖「句柄可解析成 owner」的资源。经 `GetDeviceBufferAddress...`
 * 裸设备地址访问的资源同样受生命周期约束，接线处必须一并登记（见
 * `doc/resource-handle-r6-compute.md`）。
 */
namespace hgl::ecs
{
    /// 直接面向 owner 的重载（测试与已持有 owner 的调用方使用）。
    graph::FrameDiag RecordComputeUse(graph::RenderCmdBuffer *cmd,
                                      const graph::BufferOwner *owner,
                                      graph::ResourceUsage usage);

    /// 消费方主用入口：句柄 → BufferManager 解析 → 登记用途。
    graph::FrameDiag RecordComputeUse(graph::RenderCmdBuffer *cmd,
                                      graph::BufferManager *buffer_manager,
                                      const BufferHandle &handle,
                                      graph::ResourceUsage usage);
}//namespace hgl::ecs
