#include <hgl/render/vulkan/buffer/SharedRangeRegistry.h>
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
        struct SharedRangeRegistryPayload
        {
            uint64_t serial = 0;
        };

        using SharedRangeSlotMap = hgl::GenerationalSlotMap<hgl::SharedRangeTag, SharedRangeRegistryPayload>;

        SharedRangeSlotMap &SharedRangeSlots()
        {
            static SharedRangeSlotMap slots;
            return slots;
        }

        hgl::Mutex &SharedRangeRegistryLock()
        {
            static hgl::Mutex lock;
            return lock;
        }

        uint64_t &SharedRangeSerial()
        {
            static uint64_t serial = 0;
            return serial;
        }

        bool EnsureSharedRangeDomain(SharedRangeSlotMap &slots)
        {
            if (slots.GetDomain() != 0)
                return true;

            hgl::ResourceDomainRegistry &domains = hgl::GetResourceDomainRegistry();
            const hgl::ResourceDomainId domain =
                domains.Allocate(hgl::ResourceDomainDesc::CpuOnly(hgl::ResourceKind::Buffer));

            if (domain == 0)
                return false;

            if (!slots.BindDomain(domain, SharedRangeSlotMap::AuthorityMode::IdentityOnly))
            {
                domains.BeginClose(domain);
                domains.MarkClosed(domain);
                return false;
            }
            return true;
        }
    }//namespace

    SharedRangeHandleId RegisterSharedRangeIdentity()
    {
        hgl::MutexLock guard(&SharedRangeRegistryLock());

        auto &slots = SharedRangeSlots();
        if (!EnsureSharedRangeDomain(slots))
            return {};

        if (!slots.ReserveSlotCapacityForRegistration())
            return {};

        SharedRangeRegistryPayload *payload = new SharedRangeRegistryPayload;
        payload->serial = ++SharedRangeSerial();

        const SharedRangeSlotMap::RegistrationReservation reservation =
            slots.ReserveRegistration(payload);

        if (!reservation.valid)
        {
            delete payload;
            return {};
        }

        SharedRangeHandleId handle = slots.CommitRegistration(reservation);
        if (!handle.IsValid())
        {
            slots.CancelRegistration(reservation);
            delete payload;
            return {};
        }

        return handle;
    }

    void ReleaseSharedRangeIdentity(SharedRangeHandleId handle)
    {
        if (!handle.IsValid())
            return;

        SharedRangeRegistryPayload *released = nullptr;
        {
            hgl::MutexLock guard(&SharedRangeRegistryLock());

            auto &slots = SharedRangeSlots();
            if (slots.GetDomain() != 0)
                slots.ReleaseSlotGuaranteed(handle, released);
        }

        delete released;
    }
}//namespace hgl::render::vulkan