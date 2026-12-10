#include<hgl/vk/buffer/BufferObjectRegistry.h>
#include<hgl/vk/buffer/BufferOwner.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceDomain.h>

namespace hgl::graph
{
    namespace
    {
        using BufferObjectSlotMap = GenerationalSlotMap<BufferObjectTag, BufferOwner>;

        /**
         * 进程级缓冲本体槽表。
         *
         * 为什么是函数内静态：缓冲对象可能在图形上下文之前/之后创建（离线工具、
         * 单元台架、设备工厂），而身份必须在**首次用途前**就存在，因此不能挂在
         * 上下文生命周期上。域只分配一次；不主动关闭（进程退出即结束）。
         */
        BufferObjectSlotMap & ObjectSlots()
        {
            static BufferObjectSlotMap slots;
            return slots;
        }

        bool EnsureDomain(BufferObjectSlotMap &slots)
        {
            if (slots.GetDomain() != 0)
                return true;

            const ResourceDomainId domain =
                GetResourceDomainRegistry().Allocate(
                    ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

            if (domain == 0)
                return false;

            return slots.BindDomain(domain);
        }
    }//namespace

    BufferObjectHandle RegisterBufferObjectIdentity(BufferOwner *payload)
    {
        if (!payload)
            return BufferObjectHandle();

        BufferObjectSlotMap &slots = ObjectSlots();

        if (!EnsureDomain(slots))
            return BufferObjectHandle();

        if (!slots.ReserveSlotCapacityForRegistration())
            return BufferObjectHandle();

        const BufferObjectSlotMap::RegistrationReservation reservation =
            slots.ReserveRegistration(payload);

        if (!reservation.valid)
            return BufferObjectHandle();

        const BufferObjectHandle handle = slots.CommitRegistration(reservation);

        if (!handle.IsValid())
        {
            slots.CancelRegistration(reservation);
            return BufferObjectHandle();
        }

        if (!payload->BindObjectHandle(handle))
        {
            // 载荷已绑定别的身份：不换绑，撤销本次登记。
            BufferOwner *released = nullptr;
            slots.ReleaseSlot(handle, released);
            return BufferObjectHandle();
        }

        return handle;
    }

    void ReleaseBufferObjectIdentity(BufferOwner *payload)
    {
        if (!payload)
            return;

        BufferObjectSlotMap &slots = ObjectSlots();

        if (slots.GetDomain() == 0)
            return;

        BufferOwner *released = nullptr;
        slots.ReleaseSlot(payload->GetObjectHandle(), released);
    }
}//namespace hgl::graph
