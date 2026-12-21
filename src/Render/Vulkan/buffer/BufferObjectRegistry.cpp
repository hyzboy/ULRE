#include<hgl/render/vulkan/buffer/BufferObjectRegistry.h>
#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/sync/Mutex.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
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

        /** 登记/释放的串行化边界：槽表本身遵守单写者契约，由这把锁提供。 */
        hgl::Mutex & RegistryLock()
        {
            static hgl::Mutex lock;
            return lock;
        }

        BufferObjectRegistryStats & StatsRef()
        {
            static BufferObjectRegistryStats stats;
            return stats;
        }

        /**
         * 让一个「已分配但没能绑定」的域进入可回收状态。
         *
         * 只在持有 `RegistryLock` 时调用；失败（域已被关闭）不是错误。
         */
        void RetireUnboundDomain(const ResourceDomainId domain)
        {
            if (domain == 0)
                return;

            ResourceDomainRegistry &domains = GetResourceDomainRegistry();
            domains.BeginClose(domain);
            domains.MarkClosed(domain);
        }

        /**
         * 确保本表已绑定身份域。返回值 false ⇒ 本次登记不可能成功。
         *
         * 失败路径必须把已分配的域关闭：域名录容量有限，泄漏会直接把后面的登记
         * 拖死；「分配成功但绑定失败」不能当成初始化成功。
         */
        bool EnsureDomain(BufferObjectSlotMap &slots)
        {
            if (slots.GetDomain() != 0)
                return true;

            ResourceDomainRegistry &domains = GetResourceDomainRegistry();

            const ResourceDomainId domain =
                domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

            if (domain == 0)
            {
                ++StatsRef().domain_allocation_failures;
                return false;
            }

            // IdentityOnly：本表只发身份，不登记可跨线程解析的活目录（见头文件契约）。
            if (!slots.BindDomain(domain, BufferObjectSlotMap::AuthorityMode::IdentityOnly))
            {
                RetireUnboundDomain(domain);
                return false;
            }

            return true;
        }
    }//namespace

    BufferObjectHandle RegisterBufferObjectIdentity(BufferOwner *payload)
    {
        if (!payload)
            return BufferObjectHandle();

        hgl::MutexLock lock(&RegistryLock());

        BufferObjectSlotMap &slots = ObjectSlots();

        if (!EnsureDomain(slots))
        {
            ++StatsRef().registration_failures;
            return BufferObjectHandle();
        }

        if (!slots.ReserveSlotCapacityForRegistration())
        {
            ++StatsRef().registration_failures;
            return BufferObjectHandle();
        }

        const BufferObjectSlotMap::RegistrationReservation reservation =
            slots.ReserveRegistration(payload);

        if (!reservation.valid)
        {
            ++StatsRef().registration_failures;
            return BufferObjectHandle();
        }

        const BufferObjectHandle handle = slots.CommitRegistration(reservation);

        if (!handle.IsValid())
        {
            slots.CancelRegistration(reservation);
            ++StatsRef().registration_failures;
            return BufferObjectHandle();
        }

        if (!payload->BindObjectHandle(handle))
        {
            // 载荷已绑定别的身份：不换绑，撤销本次登记（保证身份唯一来源）。
            BufferOwner *released = nullptr;
            slots.ReleaseSlotGuaranteed(handle, released);
            ++StatsRef().registration_failures;
            return BufferObjectHandle();
        }

        return handle;
    }

    void ReleaseBufferObjectIdentity(BufferOwner *payload)
    {
        if (!payload)
            return;

        bool deferred = false;

        {
            hgl::MutexLock lock(&RegistryLock());

            BufferObjectSlotMap &slots = ObjectSlots();

            if (slots.GetDomain() != 0)
            {
                BufferOwner *released = nullptr;

                // 不分配、不失败地让身份失效：空闲表收不下时封存槽位，而不是留下
                // 悬空身份。DeferredUses 表示仍有借用 —— 本表是 IdentityOnly 域，
                // 借用入口不对外暴露，因此这里只可能来自契约违反：如实计数，
                // 载荷指针留在槽位，由调用方按残留清单处置。
                const SlotReleaseResult result =
                    slots.ReleaseSlotGuaranteed(payload->GetObjectHandle(), released);

                if (result == SlotReleaseResult::Failed)
                    ++StatsRef().release_failures;
                else if (result == SlotReleaseResult::DeferredUses)
                {
                    ++StatsRef().release_deferred;
                    deferred = true;
                }
            }
        }

        // 日志不持锁：格式化可能触发分配/其它锁，避免与登记路径交叉。
        if (deferred)
            MLogErrorF(Vulkan,"[BufferObjectRegistry] identity release deferred: payload={:p}",
                      (void *)payload);
    }

    BufferObjectRegistryStats GetBufferObjectRegistryStats()
    {
        hgl::MutexLock lock(&RegistryLock());
        return StatsRef();
    }

    uint64 GetBufferObjectIdentityDomain()
    {
        hgl::MutexLock lock(&RegistryLock());
        return ObjectSlots().GetDomain();
    }

    uint32 GetBufferObjectIdentityLiveCount()
    {
        hgl::MutexLock lock(&RegistryLock());
        return ObjectSlots().GetStats().live_count;
    }
}//namespace hgl::render::vulkan
