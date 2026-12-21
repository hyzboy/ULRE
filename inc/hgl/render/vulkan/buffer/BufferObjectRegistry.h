#pragma once

/**
 * 缓冲**对象身份**注册表。
 *
 * 为什么需要它：Vulkan 缓冲对象并不只由 `BufferManager` 创建 ——
 * `Device::CreateBuffer`（staging / 回读 / 内部缓冲）以及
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
 * 并发与解析契约（决定了本表的线程安全边界）：
 *   - 本表是**进程级**设施，登记与释放可来自任意线程；两者都在同一把互斥锁内
 *     完成域初始化、槽位登记与释放，调用方无需另加同步；
 *   - 本表绑定 `IdentityOnly` 域：**不**向进程级活目录登记解析后端。这样其他
 *     线程无法按句柄读取槽位内容，槽位读不会与这里的写交错；代价是
 *     `ResolveLiveResource<BufferObjectTag>` 一律返回空 —— 与「结构有效 ≠ 存活」
 *     的既有契约一致，用途账本本来也不解析载荷。
 *   - 释放走 `ReleaseSlotGuaranteed`：不分配内存，空闲表收不下时封存槽位，
 *     绝不会留下「载荷已销毁、身份仍存活」的悬空槽位。
 */

#include<hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class BufferOwner;

    /// 注册表的可观测计数（登记/释放失败必须可见，不能静默吞掉）。
    struct BufferObjectRegistryStats
    {
        uint64 registration_failures      = 0;  ///< 域初始化/容量/提交失败导致的无身份对象
        uint64 release_failures           = 0;  ///< 释放时槽位已不可解析（重复释放/越权）
        uint64 release_deferred           = 0;  ///< 释放时有借用：载荷未交出，调用方须保留所有权
        uint64 domain_allocation_failures = 0;  ///< 域目录耗尽
    };

    /// 为缓冲载荷登记对象身份并回填到载荷。失败 ⇒ 无效句柄（调用方失败，不重试伪造）。
    BufferObjectHandle RegisterBufferObjectIdentity(BufferOwner *payload);

    /// 释放载荷的对象身份（销毁路径调用；未登记或无槽位时无操作，结果计入统计）。
    void ReleaseBufferObjectIdentity(BufferOwner *payload);

    /// 注册表计数快照（诊断与测试用）。
    BufferObjectRegistryStats GetBufferObjectRegistryStats();

    /// 本表绑定的身份域（0 = 尚未初始化）。仅用于诊断与测试。
    uint64 GetBufferObjectIdentityDomain();

    /// 仍在世的本体身份数量（只读；用于验证登记/释放成对）。
    uint32 GetBufferObjectIdentityLiveCount();
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
