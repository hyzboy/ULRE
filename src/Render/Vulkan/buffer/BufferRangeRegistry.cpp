#include <hgl/render/vulkan/buffer/BufferRangeRegistry.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/sync/Mutex.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    namespace
    {
        struct BufferRangeRegistryPayload
        {
            uint64_t serial = 0;
        };

        using BufferRangeSlotMap =
            hgl::GenerationalSlotMap<hgl::BufferRangeTag, BufferRangeRegistryPayload>;

        BufferRangeSlotMap &RangeSlots()
        {
            static BufferRangeSlotMap slots;
            return slots;
        }

        hgl::Mutex &RangeRegistryLock()
        {
            static hgl::Mutex lock;
            return lock;
        }

        uint64_t &RangeSerial()
        {
            static uint64_t serial = 0;
            return serial;
        }

        bool EnsureRangeDomain(BufferRangeSlotMap &slots)
        {
            if (slots.GetDomain() != 0)
                return true;

            hgl::ResourceDomainRegistry &domains = hgl::GetResourceDomainRegistry();
            const hgl::ResourceDomainId domain =
                domains.Allocate(hgl::ResourceDomainDesc::CpuOnly(hgl::ResourceKind::Buffer));

            if (domain == 0)
                return false;

            if (!slots.BindDomain(domain, BufferRangeSlotMap::AuthorityMode::IdentityOnly))
            {
                domains.BeginClose(domain);
                domains.MarkClosed(domain);
                return false;
            }
            return true;
        }
    }

    BufferRangeHandleId RegisterBufferRangeIdentity()
    {
        hgl::MutexLock lock(&RangeRegistryLock());

        BufferRangeSlotMap &slots = RangeSlots();
        if (!EnsureRangeDomain(slots))
            return BufferRangeHandleId();

        if (!slots.ReserveSlotCapacityForRegistration())
            return BufferRangeHandleId();

        auto *payload = new BufferRangeRegistryPayload;
        payload->serial = ++RangeSerial();

        const BufferRangeSlotMap::RegistrationReservation reservation =
            slots.ReserveRegistration(payload);

        if (!reservation.valid)
        {
            delete payload;
            return BufferRangeHandleId();
        }

        const BufferRangeHandleId handle = slots.CommitRegistration(reservation);
        if (!handle.IsValid())
        {
            slots.CancelRegistration(reservation);
            delete payload;
            return BufferRangeHandleId();
        }
        return handle;
    }

    void ReleaseBufferRangeIdentity(const BufferRangeHandleId handle)
    {
        if (!handle.IsValid())
            return;

        BufferRangeRegistryPayload *released = nullptr;
        {
            hgl::MutexLock lock(&RangeRegistryLock());
            BufferRangeSlotMap &slots = RangeSlots();
            if (slots.GetDomain() != 0)
                slots.ReleaseSlotGuaranteed(handle, released);
        }

        delete released;
    }
}//namespace hgl::render::vulkan
