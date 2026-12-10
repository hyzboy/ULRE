#include<hgl/graph/module/BufferManager.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/log/Log.h>
#include <cstdint>

namespace hgl::graph{

GRAPH_MODULE_CONSTRUCT(BufferManager)
{
}

VAB *BufferManager::CreateVAB(VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, const std::source_location &loc)
{
    VulkanDevice *device = GetDevice();
    if (!device || !buffer_slots)
        return nullptr;

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return nullptr;

    VAB *vb = device->CreateVAB(format, count, data, policy, sharing_mode, BufferUpdateClass::Default, loc);

    if (!vb)
        return nullptr;

    const BufferHandle handle = CommitBufferRegistration(*buffer_slots, vb);

    if (!handle.IsValid())
    {
        delete vb;
        return nullptr;
    }

    return vb;
}

VAB *BufferManager::CreateVAB(const ObjectNameBuilder &name, VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, const std::source_location &loc)
{
    VulkanDevice *device = GetDevice();
    if (!device || !buffer_slots)
        return nullptr;

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return nullptr;

    VAB *vb = device->CreateVAB(name, format, count, data, policy, sharing_mode, BufferUpdateClass::Default, loc);

    if (!vb)
        return nullptr;

    const BufferHandle handle = CommitBufferRegistration(*buffer_slots, vb);

    if (!handle.IsValid())
    {
        delete vb;
        return nullptr;
    }

    return vb;
}

#define BUFFER_MANAGER_CREATE_BUFFER(name)    DeviceBuffer *BufferManager::Create##name(const AnsiString &buf_name, VkDeviceSize size, void *data, SharingMode sharing_mode, const std::source_location &loc) \
                                              {   \
                                                  VulkanDevice *device = GetDevice(); \
                                                  if (!device || !buffer_slots) return(nullptr);    \
                                                  if (!buffer_slots->ReserveSlotCapacityForRegistration()) return(nullptr);    \
                                                  DeviceBuffer *buf = device->Create##name(buf_name, size, data, BufferAllocPolicy::Auto, sharing_mode, BufferUpdateClass::Default, loc);   \
                                                  if (!buf) return(nullptr);    \
                                                  const BufferHandle handle = CommitBufferRegistration(*buffer_slots, buf);    \
                                                  if (!handle.IsValid()) { delete buf; return(nullptr); }    \
                                                  device->TrackBuffer(buf, #name ":" + buf_name, loc);    \
                                                  return(buf);    \
                                              }

BUFFER_MANAGER_CREATE_BUFFER(UBO)
BUFFER_MANAGER_CREATE_BUFFER(SSBO)
BUFFER_MANAGER_CREATE_BUFFER(INBO)

#undef BUFFER_MANAGER_CREATE_BUFFER

BufferHandle BufferManager::CreateIBO(const ObjectNameBuilder &name, IndexType index_type, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, const std::source_location &loc)
{
    VulkanDevice *device = GetDevice();

    if (!device || !buffer_slots)
        return BufferHandle();

    if (count == 0 || !device->IsSupport(index_type))
        return BufferHandle();

    // 容量预检前移：把可失败的扩容放在 GPU 分配之前，缩小「建了又拆」的窗口。
    // 真正的身份/授权/设备代际准入仍在 ReserveRegistration 里裁决；登记事务内部
    // 的同名调用在容量已够时是空操作（`Reserve` 只在不足时才扩容）。
    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    IndexBuffer *buf = device->CreateIBO(name, index_type, count, data, policy, sharing_mode, BufferUpdateClass::Default, loc);

    if (!buf)
        return BufferHandle();

    // 登记事务（含把提交成功的句柄回填给载荷）统一走 CommitBufferRegistration ——
    // 工厂与测试用的是同一份代码，句柄身份与载荷身份不会各说各话。
    const BufferHandle handle = CommitBufferRegistration(*buffer_slots, buf);

    if (!handle.IsValid())
    {
        // 登记失败 ⇒ 就地销毁刚建的 GPU 缓冲，绝不留下「已创建但未登记」的半登记。
        delete buf;
        return BufferHandle();
    }

    // 内容来源：IndexBuffer 不保留索引字节，试点（C11/C12）需要可恢复的最新内容。
    // 只在创建时确实提交了数据才捕获；未提交数据必须保持 NoSource，绝不假装可重建。
    const uint32 stride = buf->GetStride();

    // 共享池段（偏移非零或范围大于本缓冲）不得把区段字节当成整条分配的内容。
    if (data && stride != 0 && buf->IsWholeAllocation())
    {
        if (!buf->CaptureContent(data, uint64_t(stride) * uint64_t(count),
                                 buf->GetContentSource().NextVersion()))
            GLogWarning(u8"[BufferManager] IBO 内容镜像捕获失败，该缓冲不得无损卸载: count=%u stride=%u",
                        count, stride);
    }

    return handle;
}

BufferHandle BufferManager::CreateIBO(IndexType index_type, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, const std::source_location &loc)
{
    return CreateIBO(ObjectNameBuilder("IBO"), index_type, count, data, policy, sharing_mode, loc);
}

BufferBorrow BufferManager::BorrowIBO(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return BufferBorrow();

    BufferBorrow borrow = BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return BufferBorrow();

    // 载荷取基类，句柄里没有子类字段：错类型必须在这里拒绝，否则下游的
    // static_cast<IndexBuffer *> 就是把 VAB/DeviceBuffer 当 IBO 用的类型混淆。
    if (borrow->GetBufferKind() != BufferKind::Index)
        return BufferBorrow();   // 析构自动归还租约

    return borrow;
}

BufferHandle BufferManager::HandleOfIBO(const IndexBuffer *buf) const
{
    if (!buffer_slots || !buf)
        return BufferHandle();

    return buffer_slots->FindHandle(buf);
}

BufferSlotMap::ReleaseResult BufferManager::ReleaseIBO(BufferHandle handle)
{
    if (!buffer_slots || !buffer_retire_ring)
        return BufferSlotMap::ReleaseResult::Failed;

    if (HasLiveBufferShares(handle))
    {
        // 仍有人持份额：这不是「可以销毁」。拒绝且一字未改，也不 park ——
        // 份额归还会给出后续真实事件，park 只会让簿里堆满暂时无法受理的请求。
        GLogWarning("[BufferManager::ReleaseIBO] refused: live holder shares remain; handle kept.");
        return BufferSlotMap::ReleaseResult::Failed;
    }

    VulkanDevice *device = GetDevice();
    const bool quiesce_proven = device && device->IsQuiesceProven();

    if (!quiesce_proven)
    {
        // 设备还在飞：此刻 delete 就是 GPU 使用中的资源被提前销毁。
        // 拒绝且一字未改 —— 调用方保留句柄，等静默点重试（或改走 RetireIBO）。
        // rh7-production-retire-wiring：拒绝之后不再无人接管 —— park 进凭据退休请求簿，
        // 由 GraphicsContext 在真实提交成功的帧边界带 token 调 RetireIBO。
        // 未挂簿 / 容量满时 park 失败，行为与接线前完全一致（仍只拒绝）。
        if (credential_retire_book)
            credential_retire_book->ParkIBO(handle);

        GLogWarning("[BufferManager::ReleaseIBO] refused: device quiesce not proven; handle kept for retry.");
        return BufferSlotMap::ReleaseResult::Failed;
    }

    const BufferRetireRing::RetireResult result =
        buffer_retire_ring->RetireQuiesced(handle, quiesce_proven, "ibo-quiesced-release");

    switch (result)
    {
        case BufferRetireRing::RetireResult::Retired:            return BufferSlotMap::ReleaseResult::Released;
        case BufferRetireRing::RetireResult::RetiredPendingUses: return BufferSlotMap::ReleaseResult::DeferredUses;
        default:                                                 return BufferSlotMap::ReleaseResult::Failed;
    }
}

BufferRetireRing::RetireResult BufferManager::RetireIBO(BufferHandle handle,
                                                        const GpuSubmissionToken &token,
                                                        const char *reason)
{
    if (!buffer_retire_ring)
        return BufferRetireRing::RetireResult::RejectedQueue;

    if (HasLiveBufferShares(handle))
        return BufferRetireRing::RetireResult::RejectedDependents;

    return buffer_retire_ring->RetireDetailed(handle, token, reason);
}

uint32 BufferManager::PumpIBORetirement(const SubmissionCompletionOracle *oracle)
{
    if (!buffer_retire_ring)
        return 0;

    // 份额已归还、身份也已被证明失效的待交接记录不再承担任何责任：顺手清掉，
    // 避免长期占用注册表容量（容量满会让后续 Acquire 失败）。
    if (buffer_holders)
        buffer_holders->ReapStalePendingReturns();

    const int released = buffer_retire_ring->Pump(oracle);

    return released > 0 ? static_cast<uint32>(released) : 0;
}

uint32 BufferManager::PendingIBORetirementCount() const
{
    return buffer_retire_ring ? buffer_retire_ring->PendingRetirementCount() : 0;
}

uint32 BufferManager::WaitingIBOBorrowCount() const
{
    return buffer_retire_ring ? buffer_retire_ring->WaitingBorrowCount() : 0;
}

BufferRetireRing::Stats BufferManager::GetIBORetireStats() const
{
    return buffer_retire_ring ? buffer_retire_ring->GetStats() : BufferRetireRing::Stats();
}

// ── 共享使用权益（阶段 C02 buffer-shares）──────────────────────────────────
//
// 份额只表达「谁还在用」，不拥有载荷、不销毁、也不是完成证据。它在这里唯一的作用
// 是给**全局退休**加一道准入：仍有人在用的缓冲不得因为某一次 Release/Retire 请求
// 就整体退休。真正能否物理销毁仍由退休环的借用计数与提交凭据裁决。

bool BufferManager::AcquireBufferShare(BufferHandle handle, ResourceHolderShare<BufferTag> &out_share)
{
    if (!buffer_holders || !handle.IsValid())
        return false;

    return buffer_holders->Acquire(handle, out_share) == HolderAcquireStatus::Ok;
}

bool BufferManager::HasLiveBufferShares(BufferHandle handle) const
{
    return BufferRetirementBlockedByShares(buffer_holders, handle);
}

// ── VAB 句柄入口（与 IBO 共用同一张表和同一个退休环）─────────────────────

BufferBorrow BufferManager::BorrowVAB(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return BufferBorrow();

    BufferBorrow borrow = BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return BufferBorrow();

    if (borrow->GetBufferKind() != BufferKind::VertexAttrib)
        return BufferBorrow();

    return borrow;
}

BufferSlotMap::ReleaseResult BufferManager::ReleaseVAB(BufferHandle handle)
{
    if (!buffer_slots || !buffer_retire_ring)
        return BufferSlotMap::ReleaseResult::Failed;

    if (HasLiveBufferShares(handle))
    {
        GLogWarning("[BufferManager::ReleaseVAB] refused: live holder shares remain; handle kept.");
        return BufferSlotMap::ReleaseResult::Failed;
    }

    VulkanDevice *device = GetDevice();
    const bool quiesce_proven = device && device->IsQuiesceProven();

    if (!quiesce_proven)
    {
        // 同 ReleaseIBO：拒绝分支内 park，返回值与日志不变。
        if (credential_retire_book)
            credential_retire_book->ParkVAB(handle);

        GLogWarning("[BufferManager::ReleaseVAB] refused: device quiesce not proven; handle kept for retry.");
        return BufferSlotMap::ReleaseResult::Failed;
    }

    const BufferRetireRing::RetireResult result =
        buffer_retire_ring->RetireQuiesced(handle, quiesce_proven, "vab-quiesced-release");

    switch (result)
    {
        case BufferRetireRing::RetireResult::Retired:            return BufferSlotMap::ReleaseResult::Released;
        case BufferRetireRing::RetireResult::RetiredPendingUses: return BufferSlotMap::ReleaseResult::DeferredUses;
        default:                                                 return BufferSlotMap::ReleaseResult::Failed;
    }
}

BufferRetireRing::RetireResult BufferManager::RetireVAB(BufferHandle handle,
                                                        const GpuSubmissionToken &token,
                                                        const char *reason)
{
    if (!buffer_retire_ring)
        return BufferRetireRing::RetireResult::RejectedQueue;

    if (HasLiveBufferShares(handle))
        return BufferRetireRing::RetireResult::RejectedDependents;

    return buffer_retire_ring->RetireDetailed(handle, token, reason);
}

// ── DeviceBuffer（UBO/SSBO/INBO）句柄入口（与 IBO/VAB 共用同一张表和同一个退休环）──

BufferBorrow BufferManager::BorrowDeviceBuffer(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return BufferBorrow();

    BufferBorrow borrow = BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return BufferBorrow();

    if (borrow->GetBufferKind() != BufferKind::Device)
        return BufferBorrow();

    return borrow;
}

BufferSlotMap::ReleaseResult BufferManager::ReleaseDeviceBuffer(BufferHandle handle)
{
    if (!buffer_slots || !buffer_retire_ring)
        return BufferSlotMap::ReleaseResult::Failed;

    if (HasLiveBufferShares(handle))
    {
        GLogWarning("[BufferManager::ReleaseDeviceBuffer] refused: live holder shares remain; handle kept.");
        return BufferSlotMap::ReleaseResult::Failed;
    }

    VulkanDevice *device = GetDevice();
    const bool quiesce_proven = device && device->IsQuiesceProven();

    if (!quiesce_proven)
    {
        // 同 ReleaseIBO：拒绝分支内 park，返回值与日志不变。
        if (credential_retire_book)
            credential_retire_book->ParkDeviceBuffer(handle);

        GLogWarning("[BufferManager::ReleaseDeviceBuffer] refused: device quiesce not proven; handle kept for retry.");
        return BufferSlotMap::ReleaseResult::Failed;
    }

    const BufferRetireRing::RetireResult result =
        buffer_retire_ring->RetireQuiesced(handle, quiesce_proven, "device-buffer-quiesced-release");

    switch (result)
    {
        case BufferRetireRing::RetireResult::Retired:            return BufferSlotMap::ReleaseResult::Released;
        case BufferRetireRing::RetireResult::RetiredPendingUses: return BufferSlotMap::ReleaseResult::DeferredUses;
        default:                                                 return BufferSlotMap::ReleaseResult::Failed;
    }
}

BufferRetireRing::RetireResult BufferManager::RetireDeviceBuffer(BufferHandle handle,
                                                                 const GpuSubmissionToken &token,
                                                                 const char *reason)
{
    if (!buffer_retire_ring)
        return BufferRetireRing::RetireResult::RejectedQueue;

    if (HasLiveBufferShares(handle))
        return BufferRetireRing::RetireResult::RejectedDependents;

    return buffer_retire_ring->RetireDetailed(handle, token, reason);
}

// ── Device 家族门控访问面 ─────────────────────────────────────────────────────

BufferAddress BufferManager::GetDeviceBufferAddress(BufferHandle handle)
{
    BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return BufferAddress();

    VulkanDevice *dev = GetDevice();
    if (!dev)
        return BufferAddress();

    const uint64_t addr = dev->GetBufferDeviceAddress(borrow->GetBuffer());
    return BufferAddress(addr, borrow.Get());
}

MappedWindow BufferManager::MapDeviceBuffer(BufferHandle handle, VkDeviceSize start, VkDeviceSize size)
{
    BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return MappedWindow();

    DeviceBuffer *db = static_cast<DeviceBuffer *>(borrow.Get());
    void *ptr = db->Map(start, size);
    if (!ptr)
        return MappedWindow();

    return MappedWindow(ptr, size, db);
}

void BufferManager::UnmapDeviceBuffer(BufferHandle handle)
{
    BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return;

    static_cast<DeviceBuffer *>(borrow.Get())->Unmap();
}

bool BufferManager::WriteDeviceBuffer(BufferHandle handle, const void *ptr, uint32_t start, uint32_t size)
{
    BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return false;

    return static_cast<DeviceBuffer *>(borrow.Get())->Write(ptr, start, size);
}

VkBuffer BufferManager::GetDeviceVkBuffer(BufferHandle handle)
{
    BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return VK_NULL_HANDLE;

    return borrow->GetBuffer();
}

BufferAddress BufferManager::GetDeviceBufferAddressAligned16(BufferHandle handle)
{
    BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return BufferAddress();

    VulkanDevice *dev = GetDevice();
    if (!dev)
        return BufferAddress();

    const uint64_t addr = dev->GetBufferDeviceAddressAligned16(borrow->GetBuffer());
    return BufferAddress(addr, borrow.Get());
}

// ── Indirect 家族门控访问 ─────────────────────────────────────────────────────

BufferBorrow BufferManager::BorrowIndirectBuffer(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return BufferBorrow();

    BufferBorrow borrow = BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return BufferBorrow();

    if (borrow->GetBufferKind() != BufferKind::Indirect)
        return BufferBorrow();

    return borrow;
}

VkBuffer BufferManager::GetIndirectVkBuffer(BufferHandle handle)
{
    BufferBorrow borrow = BorrowIndirectBuffer(handle);
    if (!borrow)
        return VK_NULL_HANDLE;

    return borrow->GetBuffer();
}

BufferAddress BufferManager::GetIndirectBufferAddressAligned16(BufferHandle handle)
{
    BufferBorrow borrow = BorrowIndirectBuffer(handle);
    if (!borrow)
        return BufferAddress();

    VulkanDevice *dev = GetDevice();
    if (!dev)
        return BufferAddress();

    const uint64_t addr = dev->GetBufferDeviceAddressAligned16(borrow->GetBuffer());
    return BufferAddress(addr, borrow.Get());
}

// ── DeviceBuffer 通用句柄工厂 ─────────────────────────────────────────────────

BufferHandle BufferManager::CreateDeviceBuffer(const ObjectNameBuilder &name,
                                               VkBufferUsageFlags usage,
                                               VkDeviceSize size,
                                               const void *data,
                                               BufferAllocPolicy policy,
                                               SharingMode sm)
{
    VulkanDevice *device = GetDevice();
    if (!device || !buffer_slots)
        return BufferHandle();

    if (size == 0)
        return BufferHandle();

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    DeviceBuffer *buf = device->CreateBuffer(name, usage, size, size, data, policy, sm);
    if (!buf)
        return BufferHandle();

    const BufferHandle handle = CommitBufferRegistration(*buffer_slots, buf);
    if (!handle.IsValid())
    {
        delete buf;
        return BufferHandle();
    }

    device->TrackBuffer(buf, "DeviceBuffer:" + name.ToString(), std::source_location::current());
    return handle;
}

BufferHandle BufferManager::RegisterDeviceBuffer(BufferOwner *buf)
{
    if (!buf || !buffer_slots)
        return BufferHandle();

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    return CommitBufferRegistration(*buffer_slots, buf);
}

// ── 通用 Release：有句柄走静默门控，无句柄拒绝（所有 BM 创建的缓冲均已登记）──

void BufferManager::Release(BufferOwner *buf)
{
    if (!buf)
        return;

    const BufferHandle h = buf->GetHandle();

    if (h.IsValid() && buffer_slots && buffer_retire_ring)
    {
        VulkanDevice *device = GetDevice();
        const bool quiesce_proven = device && device->IsQuiesceProven();

        if (quiesce_proven)
        {
            buffer_retire_ring->RetireQuiesced(h, true, "buffer-quiesced-release");
        }
        else
        {
            // 与 ReleaseIBO/ReleaseVAB/ReleaseDeviceBuffer 同规格：拒绝之后必须有人接管。
            // 通用入口此前只告警不 park —— 几何在飞退休时 `~GeometryData` 走的就是这里，
            // 那些 VAB 句柄于是再没有第二个退休入口，一路活到 vkDestroyDevice（VUID-05137）。
            // 句柄位布局里没有子类字段，故按载荷判别位分列 park，不做类型擦除。
            // 未挂簿时行为与接线前完全一致（仍只拒绝，绝不裸销毁）。
            if (credential_retire_book)
            {
                switch (buf->GetBufferKind())
                {
                    case BufferKind::Index:        credential_retire_book->ParkIBO(h);          break;
                    case BufferKind::VertexAttrib: credential_retire_book->ParkVAB(h);          break;
                    case BufferKind::Device:
                    case BufferKind::Indirect:     credential_retire_book->ParkDeviceBuffer(h); break;
                    default: break;   // Unknown：未纳入句柄表所有权语义，保持原行为
                }
            }

            GLogWarning("[BufferManager::Release] device quiesce not proven; buffer kept in handle map for later pump.");
        }
    }
    else
    {
        GLogWarning("[BufferManager::Release] buffer has no valid handle; not managed by this module.");
    }
}

}//namespace hgl::graph
