#include<hgl/log/LogModules.h>
#include<hgl/common/RenderOptions.h>   // 编译期开关台帐（§2：HGL_VK_DESCRIPTOR_POOL_FALLBACK）
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/Surface.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/DeviceMemoryPool.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/sync/Atomic.h>
#include<hgl/time/Time.h>
#include<iostream>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
namespace
{
    hgl::atom_uint64 next_device_generation{1};
}

void SavePipelineCacheData(VkDevice device,VkPipelineCache cache,const VkPhysicalDeviceProperties &pdp);

DeviceRuntimeState::DeviceRuntimeState(Instance *inst,const PhysicalDevice *pd,Surface *s)
{
    instance=inst;
    physical_device=pd;
    surface=s;
    device_generation=next_device_generation++;

    // 提交追踪器与设备实例同生命周期：所有 Queue wrapper 的提交记录、
    // fence 环所有权、物理队列同步域都由它托管（方案 A §4.1 / R1-1）。
    submission_tracker=new SubmissionTracker(device_generation);
    submission_tracker->SetSubmitEpochCounter(&submit_epoch);

    // C03 用途索引：与设备实例同生命周期。缺失 ⇒ 退休侧一律保守等待（fail-closed）。
    // 门与索引放在独立控制块：设备属性析构后，仍持有 acquire 窗口/访问租约的
    // 调用者继续使用有效状态，而不是踩到已析构的锁。
    use_index_control=new ResourceUseIndexControl(new ResourceUseIndex());
}

DeviceRuntimeState::~DeviceRuntimeState()
{
    // 方案 A §5 护栏：析构不作安全机制。走到这里意味着宿主没有把 Close() 推到终态，
    // 因此只记一条错误并走「兜底终态拆除」，不做任何等待或补救。
    if(!vk_closed)
    {
        MLogErrorF(Vulkan,"[CLOSE] DeviceRuntimeState 未经 Close 即析构（gen={}）：进入兜底终态拆除",
                  (unsigned long long)device_generation);

        // 非阻塞尝试：关闭准入并检查是否已无访问者。未排空 ⇒ 不拆除任何对象，
        // 整组保留（索引/tracker/VkDevice）而不是留下仍有访问者的部分拆卸。
        DeviceCloseReport fallback;
        if(!CloseVkObjects(fallback,true,0.0))
        {
            MLogErrorF(Vulkan,"[CLOSE] 兜底关闭未完成（gen={}）：{}",
                      (unsigned long long)device_generation,
                      fallback.reason.IsEmpty() ? "unknown" : fallback.reason.c_str());
        }
    }

    // 只交还所有者引用：控制块可能仍被 acquire 窗口/访问租约持有，销毁由
    // 最后一个引用负责。这里既不能等待，也不能把「索引泄漏」当成保活 ——
    // 门、锁与索引必须在同一个控制块里一起存活。
    if(use_index_control)
    {
        use_index_control->ReleaseOwner();
        use_index_control=nullptr;
    }
}

void DeviceRuntimeState::ReleaseLifetime() const noexcept
{
    if (lifetime_refs.fetch_sub(1) != 1)
        return;

    if (!heap_owned)
        return;                 // 栈/宿主自有对象由创建方负责，引用计数不越权删除

    if (!vk_closed)
    {
        // 仍有 Vk 上下文：此处可能是任意线程（最后一个令牌的析构线程），
        // 不能进入兜底 Vk 拆除。整组保留并如实记录，而不是制造跨线程 Vk 调用。
        MLogErrorF(Vulkan,"[CLOSE] DeviceRuntimeState 寿命归零但 Vk 上下文未拆除（gen={}）：整组保留，交由创建方处置",
                  (unsigned long long)device_generation);
        return;
    }

    delete const_cast<DeviceRuntimeState *>(this);
}

ResourceUseIndexAccess DeviceRuntimeState::AcquireUseIndex() const noexcept
{
    // 控制块指针在本对象寿命内**恒定**：所有者引用只在本对象析构时归还。
    // 因此这里读到的一定是有效控制块；关闭后 `Acquire()` 自己返回空租约。
    return use_index_control ? use_index_control->Acquire() : ResourceUseIndexAccess();
}

ResourceUseIndexPin DeviceRuntimeState::PinUseIndex(const bool require_open) const noexcept
{
    return use_index_control ? use_index_control->Pin(require_open) : ResourceUseIndexPin();
}

ResourceUseIndexAccess DeviceRuntimeState::AcquireUseIndexForRetirement() const noexcept
{
    return use_index_control ? use_index_control->AcquireForRetirement()
                             : ResourceUseIndexAccess();
}

void DeviceRuntimeState::SetUseIndexAcquireBarrierForTesting(void (*fn)(void *),void *user) noexcept
{
    if(use_index_control)
        use_index_control->SetAcquireBarrierForTesting(fn,user);
}

bool DeviceRuntimeState::ShutdownUseIndex(const double timeout_sec) noexcept
{
    return use_index_control ? use_index_control->Shutdown(timeout_sec) : true;
}

bool DeviceRuntimeState::CloseUseIndexRetirement(const double timeout_sec) noexcept
{
    return use_index_control ? use_index_control->CloseRetirementAdmissionAndWait(timeout_sec)
                             : true;
}

bool DeviceRuntimeState::IsUseIndexRetirementOpen() const noexcept
{
    return use_index_control && use_index_control->IsRetirementOpen();
}

bool DeviceRuntimeState::IsUseIndexRetirementSealed() const noexcept
{
    return use_index_control && !use_index_control->IsRetirementOpen() &&
           use_index_control->IsQuiescent();
}

bool DeviceRuntimeState::BeginSubmitAdmission() const noexcept
{
    hgl::MutexLock guard(&submit_admission_gate);

    if (submit_admission_closed)
        return false;

    ++submit_admitters;
    return true;
}

void DeviceRuntimeState::EndSubmitAdmission() const noexcept
{
    hgl::MutexLock guard(&submit_admission_gate);

    if (submit_admitters > 0)
        --submit_admitters;

    if (submit_admitters == 0)
        submit_admission_cond.Broadcast();
}

void DeviceRuntimeState::CloseSubmitAdmission() const noexcept
{
    hgl::MutexLock guard(&submit_admission_gate);
    submit_admission_closed = true;
}

bool DeviceRuntimeState::WaitSubmitAdmitters(const double timeout_sec) const noexcept
{
    const bool   bounded  = timeout_sec > 0.0;
    const double deadline = bounded ? hgl::GetMonotonicSec() + timeout_sec : 0.0;

    hgl::MutexLock guard(&submit_admission_gate);

    while (submit_admitters != 0)
    {
        if (!bounded)
            return false;

        const double remaining = deadline - hgl::GetMonotonicSec();

        if (remaining <= 0.0)
            return false;

        submit_admission_cond.Wait(&submit_admission_gate, remaining);
    }

    return true;
}

bool DeviceRuntimeState::IsSubmitAdmissionClosed() const noexcept
{
    hgl::MutexLock guard(&submit_admission_gate);
    return submit_admission_closed;
}

bool DeviceRuntimeState::IsSubmitAdmissionDrained() const noexcept
{
    hgl::MutexLock guard(&submit_admission_gate);
    return submit_admitters == 0;
}

uint32 DeviceRuntimeState::UseIndexInFlightQueries() const noexcept
{
    return use_index_control ? use_index_control->InFlightQueryCount() : 0u;
}

uint32 DeviceRuntimeState::UseIndexAccessCount() const noexcept
{
    return use_index_control ? use_index_control->AccessCount() : 0u;
}

bool DeviceRuntimeState::HasUseIndex() const noexcept
{
    return use_index_control && use_index_control->HasIndex();
}

bool DeviceRuntimeState::IsUseIndexQuiescent() const noexcept
{
    return !use_index_control || use_index_control->IsQuiescent();
}

bool DeviceRuntimeState::CloseVkObjects(DeviceCloseReport &io,bool force_tracker,
                                   double use_index_timeout_sec)
{
    if(vk_closed)
        return true;                                        // 幂等：已拆除

    // 用途索引先封准入再排空：新租约/新查询从此刻起一律保守失败。只有访问租约
    // 与在飞查询都归零，集合、锁、tracker 与设备才不再被查询依赖。
    bool use_index_drained = true;

    if(use_index_control)
    {
        // 先永久关闭管理侧证据访问：走到销毁设备上下文时，任何仍需管理访问的
        // 上层都已错过自己的关闭阶段，继续放行只会制造悬垂访问。
        const double retirement_budget = force_tracker ? 0.0 : use_index_timeout_sec;

        if(!CloseUseIndexRetirement(retirement_budget) && !force_tracker)
        {
            io.use_index_leases    = UseIndexAccessCount();
            io.use_index_in_flight = UseIndexInFlightQueries();
            io.reason = AnsiString("use-index retirement access not drained: leases=") +
                        AnsiString::numberOf(io.use_index_leases) +
                        AnsiString(" in_flight=") + AnsiString::numberOf(io.use_index_in_flight);
            MLogErrorF(Vulkan,"[CLOSE] 退休期管理访问未排空（gen={}）：{}；保留设备上下文",
                      (unsigned long long)device_generation,io.reason.c_str());
            return false;
        }

        use_index_drained = ShutdownUseIndex(force_tracker ? 0.0 : use_index_timeout_sec);

        if(!use_index_drained)
        {
            const uint32 leases   = UseIndexAccessCount();
            const uint32 in_flight = UseIndexInFlightQueries();

            io.use_index_leases    = leases;
            io.use_index_in_flight = in_flight;

            if(!force_tracker)
            {
                // 保留索引与全部设备上下文：在飞查询可能仍在访问集合/锁。
                io.reason = AnsiString("use-index not drained: leases=") +
                            AnsiString::numberOf(leases) +
                            AnsiString(" in_flight=") +
                            AnsiString::numberOf(in_flight);

                MLogErrorF(Vulkan,"[CLOSE] 用途索引未排空（gen={}）：{}；保留索引与设备上下文",
                          (unsigned long long)device_generation,io.reason.c_str());
                return false;
            }

            // 兜底路径（析构未经 Close）：不能等待，也绝不能 delete 仍有访问者的
            // 索引。索引的访问者同时依赖集合/锁，而集合登记挂在命令单元/依赖树上；
            // 只保留索引、继续拆 tracker 与 VkDevice 仍会制造悬垂访问，因此这里
            // 整体保留（索引/tracker/VkDevice 一起泄漏），并以 vk_closed=false
            // 如实报告「没有拆除」。
            MLogErrorF(Vulkan,"[CLOSE] 兜底路径：用途索引仍未排空（leases={} in_flight={}），保留索引、tracker 与 VkDevice，不做部分拆除（gen={}）",
                      leases,in_flight,(unsigned long long)device_generation);
            io.reason = AnsiString("destructor fallback: use-index not drained: leases=") +
                        AnsiString::numberOf(leases) +
                        AnsiString(" in_flight=") + AnsiString::numberOf(in_flight);
            return false;
        }
    }

    // 必须最先处理：tracker 析构会释放各环移交的 fence（vkDestroyFence 需要活着的
    // VkDevice），因此只能晚于全部 Queue wrapper 注销、早于 vkDestroyDevice。
    if(submission_tracker)
    {
        /* 两个口径必须分开：未注销的 wrapper 才是生命周期违规；已注销但仍保活的环
         * 是 tracker 的设计行为（记录/fence 保活到环回收或设备销毁），不是泄漏。 */
        const RingTeardownVerdict ring_verdict=
            EvaluateRingTeardown(submission_tracker->GetRegisteredRingCount(),
                                 submission_tracker->GetRingCount());

        // R2-A 闸门：可判定、可重试。未过闸且非兜底路径时，一个 Vk 句柄都不销毁（§3.3-3）。
        if(!submission_tracker->TryBeginShutdown(&io.blockage))
        {
            if(!force_tracker)
            {
                io.rings_left   = ring_verdict.registered;
                io.domains_left = submission_tracker->GetDomainCount();
                io.records_left = submission_tracker->GetRecordCount();
                io.leases_left  = submission_tracker->GetOutstandingLeaseCount();
                io.untracked_ops= submission_tracker->GetUntrackedQueueOpCount();

                io.reason = AnsiString("tracker gate rejected close: unproven=") +
                            AnsiString::numberOf(io.blockage.unproven_submitted) +
                            AnsiString(" reserved=") +
                            AnsiString::numberOf(io.blockage.unresolved_reserved) +
                            AnsiString(" leases=") +
                            AnsiString::numberOf(io.blockage.outstanding_leases) +
                            AnsiString(" device_lost_records=") +
                            AnsiString::numberOf(io.blockage.device_lost_records);

                MLogErrorF(Vulkan,"[CLOSE] 提交追踪器拒绝关闭（gen={}）：{}",
                          (unsigned long long)device_generation,io.reason.c_str());
                return false;
            }

            MLogErrorF(Vulkan,"[CLOSE] 兜底路径：追踪器未过闸仍强行终态关闭（gen={}）：{}",
                      (unsigned long long)device_generation,io.reason.c_str());
            submission_tracker->BeginShutdown();
        }

        if(ring_verdict.wrapper_leak)
        {
            MLogWarningF(Vulkan,"设备销毁时仍有 {} 个提交环未注销（wrapper 生命周期必须短于设备）",ring_verdict.registered);
        }
        else if(ring_verdict.kept_alive!=0u)
        {
            MLogInfoF(Vulkan,"设备销毁时 {} 个提交环已注销，记录/fence 由追踪器保活至设备销毁（非泄漏）",ring_verdict.kept_alive);
        }

        // 追踪器可能被其它线程读取（`DeviceRuntimeState::WithTracker`）：销毁必须与
        // 那些读取互斥，不能只依赖「命令单元一定先于设备拆除」的约定。
        {
            hgl::MutexLock guard(&context_lock);
            delete submission_tracker;
            submission_tracker=nullptr;
        }
    }

    // 所有资源域已退休、tracker 闸门已通过：在销毁 VkDevice 之前回收显存池 Chunk。
    if(Device *owner=Device::FromDevice(device))
        if(DeviceMemoryPool *pool=owner->GetMemoryPool())
            pool->Shutdown();

    // 控制块的所有者引用**不在这里**归还：只有属性对象析构时才归还。原因是
    // 调用方先读 `use_index_control` 指针、之后才进入控制块的门；若这里把指针
    // 置空并释放所有者引用，读到旧指针的线程会踩到已销毁的门与索引。指针在
    // 本对象寿命内恒定后，关闭只是让 `Acquire()`/`Pin()` 返回空值。
    // 索引对象本身由寿命引用保活到最后一个访问租约/引脚归还。

#ifdef _DEBUG
    if(debug_utils)
    {
        delete debug_utils;
        debug_utils=nullptr;
    }
#endif//_DEBUG

    if(pipeline_cache)
    {
        SavePipelineCacheData(device,pipeline_cache,physical_device->GetProperties());
        vkDestroyPipelineCache(device,pipeline_cache,nullptr);
        pipeline_cache=VK_NULL_HANDLE;
    }

    // 先记下原值：两个池可能是同一个句柄，销毁 cmd_pool 后必须仍能识别这一点，
    // 否则会对同一 VkCommandPool 二次 vkDestroyCommandPool。
    const VkCommandPool primary_pool=cmd_pool;

    if(primary_pool)
    {
        Device *owner = Device::FromDevice(device);
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_COMMAND_POOL, (uint64_t)(uintptr_t)primary_pool);
        vkDestroyCommandPool(device,primary_pool,nullptr);
        cmd_pool=VK_NULL_HANDLE;
    }

    if(transfer_cmd_pool && transfer_cmd_pool != primary_pool)
    {
        Device *owner = Device::FromDevice(device);
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_COMMAND_POOL, (uint64_t)(uintptr_t)transfer_cmd_pool);
        vkDestroyCommandPool(device,transfer_cmd_pool,nullptr);
        transfer_cmd_pool=VK_NULL_HANDLE;
    }

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if(desc_pool)
    {
        vkDestroyDescriptorPool(device,desc_pool,nullptr);
        desc_pool = VK_NULL_HANDLE;
    }
#endif

    if(device)
    {
        vkDestroyDevice(device,nullptr);
        device=VK_NULL_HANDLE;
    }

    if(surface)
    {
        delete surface;
        surface=nullptr;
    }

    vk_closed=true;
    return true;
}

int DeviceRuntimeState::GetMemoryType(uint32_t typeBits,MemoryPropertyFlags properties) const
{
    return physical_device->GetMemoryType(typeBits,properties);
}

}//namespace hgl::render::vulkan
