#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/type/String.h>
#include<cstdint>
#include<source_location>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class Device;
    class BufferOwner;

    /**
     * Buffer 句柄表与借用的**唯一**类型口径。
     *
     * 载荷取基类 `BufferOwner`，因此 VertexAttribBuffer / 索引缓冲 / Buffer / 间接缓冲共用同一张表、
     * 同一个域；子类由 `BufferOwner::GetBufferKind()` 判别。表的寿命归 `GraphicsContext`
     * （值成员），`BufferManager` 只是唯一的创建/释放操作方 —— 模块在
     * `ContributorRetireResources` 阶段就被销毁，表若随模块析构会在准入关闭之前
     * 落进 `~GenerationalSlotMap` 的违约兜底。
     */
    using BufferSlotMap = GenerationalSlotMap<BufferTag, BufferOwner>;
    using BufferBorrow  = ResourceBorrow<BufferTag, BufferOwner>;

    /**
     * 全局退休的份额准入：仍有在世共享份额 ⇒ 不得整体退休。
     *
     * 只回答问题「还有人在用吗」。份额不是完成证明、不是借用租约、也不是销毁
     * 授权；清零只说明准入放开，真正能否销毁仍由退休环的借用计数与提交凭据裁决。
     * 未挂注册表（旧行为）一律不阻塞。
     */
    inline bool BufferRetirementBlockedByShares(const ResourceHolderRegistry<BufferTag> *holders,
                                               const BufferHandle handle) noexcept
    {
        return holders && handle.IsValid() && holders->Count(handle) != 0;
    }

    /**
     * 缓冲登记事务的**唯一实现**：把已创建的载荷提交进 Buffer 句柄表，并把提交成功的
     * 句柄回填给载荷（`BufferOwner::BindHandle`），使「表里的身份」与「载荷自报的身份」同源。
     *
     * 为什么需要它：`BufferManager::CreateIndexBuffer` 原先只做「容量预留 → Reserve → Commit」，
     * 提交后从不回填句柄，于是生产路径上每个载荷的 `handle_` 恒为无效句柄、
     * `GetBufferVersion()` 恒为 0；视图侧的绑定身份判据（版本、代际、同址重建）只在
     * 「测试自带一份登记代码」时成立，与生产不同源。把整段事务收进本函数后，工厂与
     * 测试调用的是同一份代码，这个缺口无法再悄悄回来。
     *
     * 失败语义与调用方原有约定一致：容量预留/预留凭据/提交任一步失败 ⇒ 就地取消预留并返回
     * 无效句柄，既有身份与计数一字未动。**载荷所有权始终属于调用方**（本函数绝不销毁它），
     * 工厂失败后自行 `delete`；已登记过句柄的载荷不允许重复进表（否则旧句柄的持有者会被
     * 静默指向新槽位），此时取消预留并返回失败。
     *
     * @param slots   Buffer 句柄表（已绑定设备代际域）。
     * @param payload 待登记的载荷，非空。
     * @return 登记成功且已回填给载荷的句柄；失败 ⇒ 无效句柄。
     */
    inline BufferHandle CommitBufferRegistration(BufferSlotMap &slots, BufferOwner *payload)
    {
        if (!payload || payload->HasHandle())
            return BufferHandle();

        // 兼容入口：只保证空闲表有多余容量，不分配身份、不占槽位，失败无需回滚。
        if (!slots.ReserveSlotCapacityForRegistration())
            return BufferHandle();

        const BufferSlotMap::RegistrationReservation reservation = slots.ReserveRegistration(payload);

        if (!reservation.valid)
            return BufferHandle();

        const BufferHandle handle = slots.CommitRegistration(reservation);

        if (!handle.IsValid())
        {
            slots.CancelRegistration(reservation);
            return BufferHandle();
        }

        // 提交成功后绑定必然成立：无效句柄与「载荷已绑定」两种失败条件已在上面排除。
        // （`CancelRegistration` 只认预留态，提交后已无回滚入口，故此处不再判返回值。）
        payload->BindHandle(handle);

        // 身份绑定之后再把控制存储挂上，视图才有条不解引用载荷就能借到租约的路
        // （rh4-buffer-access-contract：`BufferView::BeginAccess()` 只经存活令牌取存储）。
        // 顺序不能反：BindHandle 失败时句柄无效，租约本就不该能用。
        payload->BindControlStore(slots.ShareControlStore());
        return handle;
    }

    /**
     * 顶点/索引缓冲的**分配契约**（下层需要、上层实现）。
     *
     * 为什么需要它：`GeometryBufferPool`（顶点数据池）与几何数据装配都需要
     * 「创建 VertexAttribBuffer/索引缓冲并在析构时归还」，但它们的实现分别位于 Vulkan 层与几何装配层。
     * 直接持有 `BufferManager*` 会让 Vulkan 层反向 include 上层模块。
     *
     * 本接口只暴露下层真正需要的那几件事，由 `BufferManager` 实现。传入
     * `std::source_location` 是为了保留原有的「按调用点记录分配来源」诊断口径 ——
     * 若在此处吞掉位置信息，泄漏告警会全部指到本层而非真正的调用点。
     */
    class GeometryBufferAllocator
    {
    public:
        virtual ~GeometryBufferAllocator() = default;

        virtual Device *GetAllocatorDevice() = 0;

        /// 无名 VertexAttribBuffer（顶点属性缓冲）
        virtual VertexAttribBuffer *CreateAllocatorVertexAttribBuffer(VkFormat format, uint32_t vertex_count,
                                        const std::source_location &loc = std::source_location::current()) = 0;

        /// 无名索引缓冲。返回句柄而非裸指针：所有权在分配器的句柄表里，
        /// 调用方要拿载荷必须经 `BorrowAllocatorIndexBuffer` 取带租约的借用。
        virtual BufferHandle CreateAllocatorIndexBuffer(IndexType index_type, uint32_t index_count, const void *data,
                                                const std::source_location &loc = std::source_location::current()) = 0;

        /// 具名 VertexAttribBuffer（几何装配用；名字进调试标记）
        virtual VertexAttribBuffer *CreateAllocatorNamedVertexAttribBuffer(const AnsiString &name, VkFormat format, uint32_t vertex_count,
                                             const void *data, BufferAllocPolicy policy,
                                             const std::source_location &loc = std::source_location::current()) = 0;

        /// 取一份索引缓冲的带租约借用（RAII，析构自动归还）。失效句柄 ⇒ 空借用。
        virtual BufferBorrow BorrowAllocatorIndexBuffer(BufferHandle handle) = 0;

        /// 归还一条索引缓冲。仍有借用未归还时不销毁，返回 false（调用方可稍后重试）。
        virtual bool ReleaseAllocatorIndexBuffer(BufferHandle handle) = 0;

        /// 归还一条由本分配器创建的 **VertexAttribBuffer**（索引缓冲走 `ReleaseAllocatorIndexBuffer`）。
        virtual void ReleaseAllocatedBuffer(BufferOwner *buffer) = 0;
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
