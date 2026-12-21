#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class BufferManager;
}


/**
 * rh6-compute：compute dispatch 的**资源用途登记**入口（消费方统一走这里）。
 *
 * 做什么：把「本命令单元在 compute 阶段读了/写了哪块缓冲」记进命令缓冲自带的
 * `::hgl::render::vulkan::ResourceUseSet`，使提交后这些资源被用途**保活**，直到真实完成证据到达并被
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
 *   * 其余交 `::hgl::render::vulkan::CommandBuffer::RecordDispatchUse` → `::hgl::render::vulkan::ResourceUseSet::AddUse`：
 *     同一录制内同一完整身份只保留一份持有；合法 Read/Write 重复登记合并进访问
 *     掩码并返回 `Already`/`hold-reused`（读读可保留 `read-reused`）。真实依赖环
 *     报 `dependency-cycle`，Snapshot/Present 混用报 `exclusive-usage-conflict`。
 *   * 显式 `RequireComputeUse` / `RequireComputeIndirectUse` 对空句柄、失效代际、
 *     类型不符与借用失败返回错误；只有调用点确认功能未启用才可走可选入口跳过。
 *   * `RecordComputeIndirectUse` 只接受 BufferKind::Indirect；General 与 Indirect
 *     各自经对应的受保护借用解析，不得混用或盲试。
 *
 * 注意：登记只覆盖「句柄可解析成 owner」的资源。经 `GetDeviceBufferAddress...`
 * 裸设备地址访问的资源同样受生命周期约束，接线处必须一并登记（见
 * `doc/resource-handle-r6-compute.md`）。
 */
namespace hgl::ecs
{
    /// 直接面向 owner 的重载（测试与已持有 owner 的调用方使用）。
    ::hgl::render::vulkan::FrameDiag RecordComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                      const ::hgl::render::vulkan::BufferOwner *owner,
                                      ::hgl::render::vulkan::ResourceUsage usage);

    /// 消费方主用入口：GENERAL 句柄 → BufferManager 解析 → 登记用途。
    /// 空句柄仍视为可选缓冲未创建（兼容旧调用点）；新调用点应使用 RequireComputeUse
    /// 表达“功能已启用则必需”。
    ::hgl::render::vulkan::FrameDiag RecordComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                      scene::BufferManager *buffer_manager,
                                      const BufferHandle &handle,
                                      ::hgl::render::vulkan::ResourceUsage usage);

    /// R1：显式 Indirect 类型入口（仅接受 BufferKind::Indirect）。
    ::hgl::render::vulkan::FrameDiag RecordComputeIndirectUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                           scene::BufferManager *buffer_manager,
                                           const BufferHandle &handle,
                                           ::hgl::render::vulkan::ResourceUsage usage);

    /// R1：必需 General / Indirect 入口。空句柄、失效代际、类型不符或借用失败均返回错误。
    ::hgl::render::vulkan::FrameDiag RequireComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                    scene::BufferManager *buffer_manager,
                                    const BufferHandle &handle,
                                    ::hgl::render::vulkan::ResourceUsage usage);
    ::hgl::render::vulkan::FrameDiag RequireComputeIndirectUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                            scene::BufferManager *buffer_manager,
                                            const BufferHandle &handle,
                                            ::hgl::render::vulkan::ResourceUsage usage);

    /**
     * c24a-texture-use-reg：登记「本 compute 命令单元采样了这张纹理」。
     *
     * 为什么必须单独有它：采样是 bindless 间接寻址，CPU 在录制期看不到「哪次 dispatch
     * 实际采了哪张图」，但每处 compute 站点**自己知道**它把哪张纹理当输入（HZB 归约的
     * 深度图就是典型）。这些是唯一可判定的纹理用途来源；不登记，纹理退休门就只剩
     * 设备静默一条证据。
     *
     * 口径与缓冲版一致：
     *   * `cmd` 为空 / 纹理无本体身份 ⇒ `Invalid`（fail-closed，调用方放弃本次派发）；
     *   * 不在 `Recording` ⇒ `Rejected`，reason 为当前状态名；
     *   * 其余交 `RecordDispatchUse`（同键读共享、重复读返回 `Already`）。
     */
    ::hgl::render::vulkan::FrameDiag RecordComputeTextureUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                             ::hgl::render::vulkan::Texture2D *texture,
                                             ::hgl::render::vulkan::ResourceUsage usage);

    /**
     * 收敛「一次已提交的 compute 命令单元」的用途登记。
     *
     * 做什么：拿提交凭据 `token` 向队列求证完成，成功后把结论回报给该命令单元的
     * `::hgl::render::vulkan::ResourceUseSet`（`ReportCompletion(..., Complete)`）并清空 `token`，使被保活
     * 的资源随槽位复用自然释放；命令单元自己的 `Begin()` 会完成 reset 确认。
     *
     * 为什么需要：`Submit` 只把用途标成「已提交」，**不代替所有者判断完成**。缺这一步
     * 时槽位环上的旧用途永远悬挂，`rh8-retire-gate` 拿不到干净的退休输入——这正是
     * `rh6-compute` 要关闭的缺口。做成 cull 层自由函数而非 `GPUCullSystem` 私有成员，
     * 是为了让 `ClusterWorkItemGen` / `ClusterCutProbe` 迁移到引擎命令缓冲后能直接复用。
     *
     * 口径：
     *   * `cmd` / `queue` 为空 ⇒ `Invalid`（reason 指名缺什么），不动 `token`；
     *   * `token` 无效：本命令单元仍持有活跃用途 ⇒ `Invalid`，
     *     reason=`settle-token-missing`（说明提交凭据丢了，必须排查，不能静默放过）；
     *     无活跃用途 ⇒ `Ok`，reason=`settle-nothing`（幂等空操作）；
     *   * 统一通过 `::hgl::render::vulkan::DeviceQueueCompletionOracle` 判定；历史记录已回收时，仅在身份
     *     结构合法且已证明水位覆盖该提交后收敛，不把「记录缺失」误判为仍在飞；
     *   * `wait_for_completion=true`（槽位复用/关闭路径）时有限等待该提交完成；
     *     `false`（热路径）时只查非阻塞状态；仍在飞 ⇒ `Rejected`，
     *     reason=`settle-in-flight`（等待超时则为 `settle-wait-failed`），
     *     `token` 保留待下次收敛；
     *   * 完成证据不可用（含伪造槽位/无权威/设备丢失）⇒ `Rejected`，
     *     reason=`settle-proof-unavailable`，不得等待或释放用途；
     *   * token 的队列身份或设备代际不匹配 ⇒ `Rejected`，
     *     reason=`settle-unknown-submission`，`token` 保留；
     *   * 其余交 `::hgl::render::vulkan::ResourceUseSet::ReportCompletion`，其去重/隔离语义原样返回。
     *
     * 不做什么：不 `WaitIdle`、不销毁命令缓冲、不代替调用方决定是否重录该槽位。
     */
    ::hgl::render::vulkan::FrameDiag SettleComputeSubmission(::hgl::render::vulkan::CommandBuffer *cmd,
                                             ::hgl::render::vulkan::Queue *queue,
                                             ::hgl::render::vulkan::GpuSubmissionToken &token,
                                             bool wait_for_completion);
}//namespace hgl::ecs
