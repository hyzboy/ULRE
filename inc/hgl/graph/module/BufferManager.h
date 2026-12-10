#pragma once

#include<hgl/graph/module/GraphModule.h>
#include<hgl/graph/core/CredentialRetireBook.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/vk/VertexBufferAllocator.h>
#include<hgl/vk/ResourceRetirementRing.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/buffer/BufferOwner.h>
#include<hgl/vk/buffer/BufferAccess.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/VertexAttribBuffer.h>
#include<hgl/vk/buffer/IndexBuffer.h>
#include<hgl/log/Log.h>
#include<source_location>

namespace hgl::graph{

/// IBO 退休环：与句柄表同一对 Tag/Payload，直接绑上下文的值成员，无需适配层。
using BufferRetireRing = ResourceRetirementRing<BufferTag, BufferOwner>;

GRAPH_MODULE_CLASS(BufferManager), public VertexBufferAllocator
{
private:

    /// Buffer 句柄表。**非拥有**：寿命归 `GraphicsContext` 的值成员，本模块只是
    /// 唯一的创建/释放操作方。模块在 `ContributorRetireResources` 阶段即被销毁，
    /// 表若随模块析构就会在准入关闭之前落进违约兜底。为空 ⇒ IBO 创建一律失败。
    BufferSlotMap *buffer_slots = nullptr;

    /// IBO 退休环。**非拥有**：与句柄表一样归 `GraphicsContext` 的值成员。
    /// 为空 ⇒ 带凭据的退休与静默点释放一律失败（fail-closed，绝不裸 delete）。
    BufferRetireRing *buffer_retire_ring = nullptr;

    /// 凭据退休请求簿。**非拥有**：归 `GraphicsContext` 的值成员。为空 ⇒ 无凭据的
    /// `ReleaseXXX` 拒绝分支保持接线前行为（只拒绝，不留待办）。
    CredentialRetireBook *credential_retire_book = nullptr;

    /// 共享使用权益注册表。**非拥有**：归 `GraphicsContext` 的值成员，寿命长于本模块。
    /// 为空 ⇒ 不启用份额准入（接线前行为）。注册表只登记「谁还在用」，不是第二销毁
    /// 权威；份额计数不代替借用与提交证据。
    ResourceHolderRegistry<BufferTag> *buffer_holders = nullptr;

    // TODO: Split into specialized sub-managers (UBO/SSBO/VBO/IBO) while keeping BufferManager as the single entry point.

private:

    BufferManager(GraphicsContext *);
    ~BufferManager() = default;

    friend class GraphModuleManager;

public: //Release

    void            Release(BufferOwner *buf);

    /// 由 `GraphicsContext` 在模块创建后挂接句柄表（表归上下文所有）。
    void SetBufferSlots(BufferSlotMap *slots) { buffer_slots = slots; }
    BufferSlotMap *GetBufferSlots() const { return buffer_slots; }

    /// 由 `GraphicsContext` 挂接退休环（环归上下文所有，寿命短于句柄表）。
    void SetBufferRetireRing(BufferRetireRing *ring) { buffer_retire_ring = ring; }
    BufferRetireRing *GetBufferRetireRing() const { return buffer_retire_ring; }

    /// 由 `GraphicsContext` 挂接凭据退休请求簿（簿归上下文所有）。
    void SetCredentialRetireBook(CredentialRetireBook *book) { credential_retire_book = book; }
    CredentialRetireBook *GetCredentialRetireBook() const { return credential_retire_book; }

    /// 由 `GraphicsContext` 挂接共享权益注册表（表归上下文所有）。
    void SetBufferHolders(ResourceHolderRegistry<BufferTag> *holders) { buffer_holders = holders; }
    ResourceHolderRegistry<BufferTag> *GetBufferHolders() const { return buffer_holders; }

    /// 发行一份共享使用权益。未挂注册表 / 句柄无效 / 容量不足 / 身份已待交接 ⇒ false，
    /// 不改变任何计数（out_share 保持原状）。
    bool AcquireBufferShare(BufferHandle handle, ResourceHolderShare<BufferTag> &out_share);

    /// 该身份是否仍有在世份额（全局退休的准入判据）。未挂注册表 ⇒ false。
    bool HasLiveBufferShares(BufferHandle handle) const;

    // ── VertexBufferAllocator（下层契约；见 inc/hgl/vk/VertexBufferAllocator.h）──
    // 方法名刻意与既有 CreateVAB/CreateIBO/Release 区分：本类同时继承 GraphModule
    // 与契约，同名会让 `this->X()` 产生重载歧义。实现全部转发到既有入口，语义不变。

    VulkanDevice * GetAllocatorDevice() override { return GetDevice(); }

    VAB * CreateAllocatorVAB(VkFormat format, uint32_t vertex_count,
                             const std::source_location &loc) override
    { return CreateVAB(format, vertex_count, nullptr, SharingMode::Exclusive, loc); }

    BufferHandle CreateAllocatorIBO(IndexType index_type, uint32_t index_count, const void *data,
                                    const std::source_location &loc) override
    { return CreateIBO(index_type, index_count, data, SharingMode::Exclusive, loc); }

    VAB * CreateAllocatorNamedVAB(const AnsiString &name, VkFormat format, uint32_t vertex_count,
                                  const void *data, BufferAllocPolicy policy,
                                  const std::source_location &loc) override
    { return CreateVAB(ObjectNameBuilder(name), format, vertex_count, data, policy, SharingMode::Exclusive, loc); }

    BufferBorrow BorrowAllocatorIBO(BufferHandle handle) override { return BorrowIBO(handle); }

    bool ReleaseAllocatorIBO(BufferHandle handle) override
    { return ReleaseIBO(handle) == BufferSlotMap::ReleaseResult::Released; }

    void ReleaseAllocatedBuffer(BufferOwner *buffer) override
    {
        if (buffer) Release(buffer);
    }

public:

    void Release() override
    {
        // IBO/VAB 走句柄表 + 退休环：这里没有完成预言机可用（模块析构时上传队列可能
        // 已经先亡），所以只泵「无需 GPU 凭据」的那部分 —— 借用已归还的静默项。
        // 带凭据的记录由 GraphicsContext 在静默点用真实预言机泵；泵不掉的如实报告。
        PumpIBORetirement(nullptr);

        // 句柄表泄漏只**如实报告**，不在这里偷偷清空：句柄表的关闭由 GraphicsContext
        // 的准入关闭承担，模块析构里再加一层兜底就把违约证据抹掉了。
        if (buffer_slots)
        {
            const uint32 alive = buffer_slots->GetStats().live_count;
            if (alive != 0)
            {
                GLogWarning("[BufferManager::Release] WARNING: Found %u undestroyed buffers in the handle map.", alive);
            }
        }

        if (buffer_retire_ring)
        {
            const uint32 pending = buffer_retire_ring->PendingRetirementCount();
            const uint32 waiting_borrow = buffer_retire_ring->WaitingBorrowCount();

            if (pending != 0 || waiting_borrow != 0)
            {
                GLogWarning("[BufferManager::Release] WARNING: %u retirement records and %u borrow waits remain unconverged.",
                            pending, waiting_borrow);
            }
        }

        VulkanDevice *device = GetDevice();
        if (device && device->GetTrackedObjectCount() > 0)
        {
            GLogWarning("[BufferManager::Release] WARNING: Found tracked Vulkan objects still alive before cleanup.");
            device->DumpTrackedObjects();
        }
    }

public: // VAB/VAO

    VAB *CreateVAB(VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    VAB *CreateVAB(const ObjectNameBuilder &name, VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    VAB *CreateVAB(VkFormat format, uint32_t count, const void *data, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateVAB(format, count, data, BufferAllocPolicy::Auto, sm, loc); }
    VAB *CreateVAB(VkFormat format, uint32_t count, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateVAB(format, count, nullptr, BufferAllocPolicy::Auto, sm, loc); }

public: // Buffer creation methods

    #define BUFFER_MANAGER_CREATE_FUNC(name)  DeviceBuffer *Create##name(const AnsiString &buf_name, VkDeviceSize size, void *data, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());   \
                                              DeviceBuffer *Create##name(const AnsiString &buf_name, VkDeviceSize size, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return Create##name(buf_name, size, nullptr, sm, loc); }

    BUFFER_MANAGER_CREATE_FUNC(UBO)
    BUFFER_MANAGER_CREATE_FUNC(SSBO)
    BUFFER_MANAGER_CREATE_FUNC(INBO)

    #undef BUFFER_MANAGER_CREATE_FUNC

public: // Index Buffer creation（句柄入口）

    /**
     * 创建并登记一条 IBO。**唯一所有权**在 `buffer_slots` 指向的句柄表里。
     *
     * 失败（无设备 / 无表 / 类型不支持 / count==0 / GPU 分配失败 / 登记预留或提交失败）
     * 一律返回无效句柄，且**不留半登记**：已创建的 GPU 缓冲会被就地销毁，
     * 槽位身份与计数一字未动。
     *
     * 旧的裸指针 `CreateIBO` 家族与 `CreateIBO8/16/32` 便捷重载已随本次改造删除
     * （后三者要么零调用者，要么走 `IndexBuffer::IsSupport` 明确拒绝的 U8/U16）。
     */
    BufferHandle CreateIBO(const ObjectNameBuilder &name, IndexType index_type, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    BufferHandle CreateIBO(IndexType index_type, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    BufferHandle CreateIBO(IndexType index_type, uint32_t count, const void *data, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateIBO(index_type, count, data, BufferAllocPolicy::Auto, sm, loc); }
    BufferHandle CreateIBO(IndexType index_type, uint32_t count, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateIBO(index_type, count, nullptr, sm, loc); }

    /// 取带租约的 IBO 借用（RAII）。句柄失效 / 载荷不是 IBO ⇒ 空借用。
    BufferBorrow BorrowIBO(BufferHandle handle);

    // 无租约窥探入口 `ResolveIBO` 已删除：它零调用者，却是 buffer_slots 上唯一
    // 会累加 GetUnleasedPeekCount() 的生产入口。取 IBO 一律走 BorrowIBO（带租约）。

    /// 由 IBO 反查句柄；不在表中返回无效句柄。
    BufferHandle HandleOfIBO(const IndexBuffer *buf) const;

    /**
     * 静默点释放（**唯一**的无凭据入口）。
     *
     * 只有设备级静默已被证明（`VulkanDevice::IsQuiesceProven()`）才允许销毁：
     * 那时不可能还有 GPU 在读这块缓冲。未静默 ⇒ 返回 `Failed` 且**一字未改**
     * （句柄仍活、载荷仍在），调用方可以稍后重试；绝不提前 delete。
     *
     * 三态：Released=已交出并经授权表恰好销毁一次；DeferredUses=身份已失效但
     * 仍有 CPU 借用，载荷在最后一次归还后由 `PumpIBORetirement()` 销毁；
     * Failed=什么都没变。
     *
     * 带 GPU 凭据的退休请走 `RetireIBO`，不要指望本接口在飞行中释放。
     */
    BufferSlotMap::ReleaseResult ReleaseIBO(BufferHandle handle);

    /**
     * 带提交凭据的退休：身份立即失效，载荷等 GPU 完成证明后由授权表销毁。
     *
     * `token` 必须是**最后一次写这块缓冲**的真实提交凭据（禁止提交后重新组装）。
     * 无凭据 / 凭据不属于已登记队列 / 容量不足 ⇒ 拒绝且什么都没变，可重试。
     */
    BufferRetireRing::RetireResult RetireIBO(BufferHandle handle,
                                             const GpuSubmissionToken &token,
                                             const char *reason = nullptr);

    /// 泵一次退休环（IBO/VAB 共用）：先收「借用已归还」的载荷，再销毁已证明完成的载荷。返回销毁条数。
    uint32 PumpIBORetirement(const SubmissionCompletionOracle *oracle);

    /// 仍在等 GPU 完成证明的退休记录数（本环来源）。
    uint32 PendingIBORetirementCount() const;

    /// 仍在等 CPU 借用归还的退休项数。
    uint32 WaitingIBOBorrowCount() const;

    /// 退休环统计（诊断/验收对账）。环未挂接时返回全零。
    BufferRetireRing::Stats GetIBORetireStats() const;

public: // VAB 句柄入口（与 IBO 共用同一张表和同一个退休环）

    /// 取带租约的 VAB 借用（RAII）。句柄失效 / 载荷不是 VAB ⇒ 空借用。
    BufferBorrow BorrowVAB(BufferHandle handle);

    /// 静默点释放 VAB（语义同 ReleaseIBO：未静默 ⇒ Failed 且一字未改）。
    BufferSlotMap::ReleaseResult ReleaseVAB(BufferHandle handle);

    /// 带提交凭据的 VAB 退休（语义同 RetireIBO）。
    BufferRetireRing::RetireResult RetireVAB(BufferHandle handle,
                                             const GpuSubmissionToken &token,
                                             const char *reason = nullptr);

public: // DeviceBuffer（UBO/SSBO/INBO）句柄入口（与 IBO/VAB 共用同一张表和同一个退休环）

    /// 取带租约的 DeviceBuffer 借用（RAII）。句柄失效 / 载荷不是 Device ⇒ 空借用。
    BufferBorrow BorrowDeviceBuffer(BufferHandle handle);

    /// 静默点释放 DeviceBuffer（语义同 ReleaseIBO：未静默 ⇒ Failed 且一字未改）。
    BufferSlotMap::ReleaseResult ReleaseDeviceBuffer(BufferHandle handle);

    /// 带提交凭据的 DeviceBuffer 退休（语义同 RetireIBO）。
    BufferRetireRing::RetireResult RetireDeviceBuffer(BufferHandle handle,
                                                      const GpuSubmissionToken &token,
                                                      const char *reason = nullptr);

    /**
     * Device 家族门控访问面（rh4-buffer-family-device-access）。
     *
     * 消费者不再直接拿 `DeviceBuffer*` 调 Map/Write/GetBufferDeviceAddress：
     * 一律先借句柄，借用成功才铸出自校验值。缓冲销毁或同址重建后，
     * 旧 `BufferAddress::Resolve()` 给 0、旧 `MappedWindow::Resolve()` 给 nullptr，
     * 消费者无法把死地址/死指针交给 GPU 或写入已释放内存。
     */

    /// 铸出 BDA 自校验值。借用失败或设备不支持 BDA 时返回空值（Resolve()==0）。
    BufferAddress       GetDeviceBufferAddress(BufferHandle handle);

    /// 铸出映射窗口自校验值。借用失败时返回空值（Resolve()==nullptr）。
    /// 映射本身持续到 UnmapDeviceBuffer；令牌保证销毁后 Resolve() 立刻失效。
    MappedWindow        MapDeviceBuffer(BufferHandle handle, VkDeviceSize start, VkDeviceSize size);

    /// 解除映射。借用失败时静默无操作（缓冲已死，映射随销毁自动失效）。
    void                UnmapDeviceBuffer(BufferHandle handle);

    /// 门控写入。借用失败返回 false；成功路由到 DeviceBuffer::Write。
    bool                WriteDeviceBuffer(BufferHandle handle, const void *ptr, uint32_t start, uint32_t size);

    /// 门控 VkBuffer 取值（供 barrier / FillBuffer 等命令录制）。
    /// 借用失败返回 VK_NULL_HANDLE；调用方不得缓存返回值跨帧。
    VkBuffer            GetDeviceVkBuffer(BufferHandle handle);

    /// 16B 对齐校验版 BDA（buffer_reference_align=16 承诺）。
    BufferAddress       GetDeviceBufferAddressAligned16(BufferHandle handle);

public: // Indirect 家族门控访问（BufferKind::Indirect 类型守卫）

    /// 借用 Indirect 缓冲。类型不匹配或句柄失效返回空借用。
    BufferBorrow        BorrowIndirectBuffer(BufferHandle handle);

    /// 门控 VkBuffer 取值（供 FillBuffer / barrier / ReadbackBuffer）。
    /// 借用失败返回 VK_NULL_HANDLE；调用方不得缓存返回值跨帧。
    VkBuffer            GetIndirectVkBuffer(BufferHandle handle);

    /// 16B 对齐 BDA（Indirect 缓冲同样承诺 buffer_reference_align=16）。
    BufferAddress       GetIndirectBufferAddressAligned16(BufferHandle handle);

public: // DeviceBuffer 通用句柄工厂（任意 usage，供 cull/streaming 等外部消费者）

    /**
     * 创建并登记一条任意 usage 的 DeviceBuffer，返回句柄。
     * 失败（无设备/无表/GPU 分配失败/登记失败）返回无效句柄，不留半登记。
     * 所有权归 buffer_slots；销毁走 ReleaseDeviceBuffer / RetireDeviceBuffer。
     */
    BufferHandle CreateDeviceBuffer(const ObjectNameBuilder &name,
                                    VkBufferUsageFlags usage,
                                    VkDeviceSize size,
                                    const void *data,
                                    BufferAllocPolicy policy,
                                    SharingMode sm = SharingMode::Exclusive);

    BufferHandle CreateDeviceBuffer(VkBufferUsageFlags usage,
                                    VkDeviceSize size,
                                    const void *data,
                                    BufferAllocPolicy policy,
                                    SharingMode sm = SharingMode::Exclusive)
    { return CreateDeviceBuffer(ObjectNameBuilder("DeviceBuffer"), usage, size, data, policy, sm); }

    BufferHandle CreateDeviceBuffer(VkBufferUsageFlags usage,
                                    VkDeviceSize size,
                                    BufferAllocPolicy policy,
                                    SharingMode sm = SharingMode::Exclusive)
    { return CreateDeviceBuffer(ObjectNameBuilder("DeviceBuffer"), usage, size, nullptr, policy, sm); }

    /**
     * 登记一条外部创建的缓冲（如 VulkanDevice 类型化工厂的产物）。
     * 所有权移交 buffer_slots；销毁走 Release / ReleaseDeviceBuffer。
     * 失败返回无效句柄，不销毁载荷（调用方仍持有所有权）。
     */
    BufferHandle RegisterDeviceBuffer(BufferOwner *buf);

};//class BufferManager

}//namespace hgl::graph
