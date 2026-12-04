#pragma once

#include<hgl/graph/module/GraphModule.h>
#include<hgl/vk/VertexBufferAllocator.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/buffer/BufferOwner.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/VertexAttribBuffer.h>
#include<hgl/vk/buffer/IndexBuffer.h>
#include<hgl/type/ObjectManager.h>
#include<hgl/log/Log.h>
#include<source_location>

namespace hgl::graph{

using BufferID = int;

GRAPH_MODULE_CLASS(BufferManager), public VertexBufferAllocator
{
private:

    AutoIdObjectManager<BufferID, BufferOwner> rm_buffers;                 ///<缓冲区合集（VAB/UBO/SSBO/INBO；IBO 已迁出）

    /// Buffer 句柄表。**非拥有**：寿命归 `GraphicsContext` 的值成员，本模块只是
    /// 唯一的创建/释放操作方。模块在 `ContributorRetireResources` 阶段即被销毁，
    /// 表若随模块析构就会在准入关闭之前落进违约兜底。为空 ⇒ IBO 创建一律失败。
    BufferSlotMap *buffer_slots = nullptr;

    // TODO: Split into specialized sub-managers (UBO/SSBO/VBO/IBO) while keeping BufferManager as the single entry point.

    void AddBuffer(const AnsiString &buf_name, BufferOwner *buf, const std::source_location &loc);

private:

    BufferManager(GraphicsContext *);
    ~BufferManager() = default;

    friend class GraphModuleManager;

public: //Add/Get/Release

    BufferID        Add(BufferOwner *buf) { return rm_buffers.Add(buf); }
    BufferOwner * Get(const BufferID &id) { return rm_buffers.Get(id); }
    void            Release(BufferOwner *buf) { rm_buffers.Release(buf, true); }

    /// 由 `GraphicsContext` 在模块创建后挂接句柄表（表归上下文所有）。
    void SetBufferSlots(BufferSlotMap *slots) { buffer_slots = slots; }
    BufferSlotMap *GetBufferSlots() const { return buffer_slots; }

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

    void ReleaseAllocatedBuffer(BufferOwner *buffer) override { Release(buffer); }

    /**
     * @brief 清理所有残留的缓冲区，防止销毁设备时出现资源泄漏
     * 此方法由GraphModuleManager自动调用，用于清理模块持有的所有GPU资源
     * @warning 必须在销毁设备之前调用
     */
    void            ClearAllBuffers() { rm_buffers.Clear(); }

public:

    void Release() override
    {
        // IBO 走句柄表：先把「借用已归还」的推迟载荷收干净。这一步是正常回收，
        // 不是兜底 —— 真正的违约判定由 GraphicsContext 的准入关闭承担。
        DrainReleasedIBO();

        // IBO 泄漏只**如实报告**，不在这里偷偷清空：句柄表的关闭由 GraphicsContext
        // 的准入关闭承担，模块析构里再加一层兜底就把违约证据抹掉了。
        if (buffer_slots)
        {
            const uint32 ibo_alive = buffer_slots->GetStats().live_count;
            if (ibo_alive != 0)
            {
                GLogWarning("[BufferManager::Release] WARNING: Found %u undestroyed index buffers in the handle map.", ibo_alive);
            }
        }

        // 清理所有残留的缓冲区
        // 如果Release()被调用时还有缓冲区未清理，说明有资源泄漏
        VulkanDevice *device = GetDevice();
        const int buffer_count = rm_buffers.GetCount();

        if (device && device->GetTrackedObjectCount() > 0)
        {
            GLogWarning("[BufferManager::Release] WARNING: Found tracked Vulkan objects still alive before cleanup.");
            device->DumpTrackedObjects();
        }

        if (buffer_count > 0)
        {
            GLogWarning("[BufferManager::Release] WARNING: Found %d undestroyed buffers, cleaning up...", buffer_count);
            ClearAllBuffers();
            GLogWarning("[BufferManager::Release] Cleanup complete");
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

    /// 诊断用无租约窥探：**不得跨帧/跨调用持有**，每次调用都计入未租约窥探计数。
    IndexBuffer *ResolveIBO(BufferHandle handle);

    /// 由 IBO 反查句柄；不在表中返回无效句柄。
    BufferHandle HandleOfIBO(const IndexBuffer *buf) const;

    /// 三态释放：Released=已交出并销毁；DeferredUses=身份已失效但仍有借用，
    /// 载荷在最后一次归还后由 `DrainReleasedIBO()` 销毁；Failed=什么都没变。
    BufferSlotMap::ReleaseResult ReleaseIBO(BufferHandle handle);

    /// 取走并销毁「借用已全部归还」的推迟载荷。返回销毁条数。
    uint32 DrainReleasedIBO();

};//class BufferManager

}//namespace hgl::graph
