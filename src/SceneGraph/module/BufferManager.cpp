#include<hgl/graph/module/BufferManager.h>
#include<hgl/vk/VKDevice.h>
#include <cstdint>

namespace hgl::graph{

void BufferManager::AddBuffer(const AnsiString &buf_name, BufferOwner *buf, const std::source_location &loc)
{
    rm_buffers.Add(buf);

    VulkanDevice *device = GetDevice();
    if (device)
        device->TrackBuffer(buf, buf_name, loc);
}

GRAPH_MODULE_CONSTRUCT(BufferManager)
{
}

VAB *BufferManager::CreateVAB(VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, const std::source_location &loc)
{
    VulkanDevice *device = GetDevice();
    if (!device)
        return nullptr;

    VAB *vb = device->CreateVAB(format, count, data, policy, sharing_mode, BufferUpdateClass::Default, loc);

    if (!vb)
        return nullptr;

    rm_buffers.Add(vb);

    AnsiString name = "VAB_" + AnsiString::numberOf(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vb)));
    device->TrackBuffer(vb, name, loc);

    return vb;
}

VAB *BufferManager::CreateVAB(const ObjectNameBuilder &name, VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sharing_mode, const std::source_location &loc)
{
    VulkanDevice *device = GetDevice();
    if (!device)
        return nullptr;

    VAB *vb = device->CreateVAB(name, format, count, data, policy, sharing_mode, BufferUpdateClass::Default, loc);

    if (!vb)
        return nullptr;

    rm_buffers.Add(vb);

    return vb;
}

#define BUFFER_MANAGER_CREATE_BUFFER(name)    DeviceBuffer *BufferManager::Create##name(const AnsiString &buf_name, VkDeviceSize size, void *data, SharingMode sharing_mode, const std::source_location &loc) \
                                              {   \
                                                  VulkanDevice *device = GetDevice(); \
                                                  DeviceBuffer *buf = device->Create##name(buf_name, size, data, BufferAllocPolicy::Auto, sharing_mode, BufferUpdateClass::Default, loc);   \
                                                  \
                                                  if (!buf) return(nullptr);    \
                                                  AddBuffer(#name ":" + buf_name, buf, loc);    \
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
    // 真正的身份/授权/设备代际准入仍在 ReserveRegistration 里裁决。
    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    IndexBuffer *buf = device->CreateIBO(name, index_type, count, data, policy, sharing_mode, BufferUpdateClass::Default, loc);

    if (!buf)
        return BufferHandle();

    const BufferSlotMap::RegistrationReservation reservation = buffer_slots->ReserveRegistration(buf);

    if (!reservation.valid)
    {
        // 登记失败 ⇒ 就地销毁刚建的 GPU 缓冲，绝不留下「已创建但未登记」的半登记。
        delete buf;
        return BufferHandle();
    }

    const BufferHandle handle = buffer_slots->CommitRegistration(reservation);

    if (!handle.IsValid())
    {
        buffer_slots->CancelRegistration(reservation);
        delete buf;
        return BufferHandle();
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

IndexBuffer *BufferManager::ResolveIBO(BufferHandle handle)
{
    if (!buffer_slots)
        return nullptr;

    BufferOwner *owner = buffer_slots->PeekForDiagnostics(handle);

    if (!owner || owner->GetBufferKind() != BufferKind::Index)
        return nullptr;

    return static_cast<IndexBuffer *>(owner);
}

BufferHandle BufferManager::HandleOfIBO(const IndexBuffer *buf) const
{
    if (!buffer_slots || !buf)
        return BufferHandle();

    return buffer_slots->FindHandle(buf);
}

BufferSlotMap::ReleaseResult BufferManager::ReleaseIBO(BufferHandle handle)
{
    if (!buffer_slots)
        return BufferSlotMap::ReleaseResult::Failed;

    BufferOwner *payload = nullptr;
    const BufferSlotMap::ReleaseResult result = buffer_slots->ReleaseSlot(handle, payload);

    if (result == BufferSlotMap::ReleaseResult::Released && payload)
        delete payload;

    // DeferredUses：身份已失效但仍有借用，载荷在最后一次归还后进入推迟表，
    // 由 DrainReleasedIBO() 销毁 —— 这里绝不提前 delete。
    return result;
}

uint32 BufferManager::DrainReleasedIBO()
{
    if (!buffer_slots)
        return 0;

    ValueArray<BufferOwner *> released;
    buffer_slots->TakePendingReleased(released);

    const int count = released.GetCount();

    for (int i = 0; i < count; i++)
        delete released[i];

    return static_cast<uint32>(count);
}

}//namespace hgl::graph
