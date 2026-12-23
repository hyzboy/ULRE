#include <hgl/render/vulkan/buffer/SharedRangeProofRegistry.h>
#include <hgl/render/vulkan/buffer/SharedRangeRegistry.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VkContractAliases.h>
#include <hgl/type/ValueArray.h>
#include <hgl/sync/Mutex.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

namespace hgl::render::vulkan
{
    namespace
    {
        ResourceUseIndex *AcquireUseIndex(Device *device, ResourceUseIndexAccess &access)
        {
            if (!device)
                return nullptr;
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (!attr)
                return nullptr;
            access = attr->AcquireUseIndexForRetirement();
            return access.Get();
        }

        bool DeclareIdentityCoverage(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return false;
            ResourceUseIndexAccess access;
            ResourceUseIndex *index = AcquireUseIndex(device, access);
            return index && index->DeclareFullCoverage(identity);
        }

        bool CloseIdentityIfPossible(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return false;
            ResourceUseIndexAccess access;
            ResourceUseIndex *index = AcquireUseIndex(device, access);
            return index && index->CloseIdentity(identity);
        }

        void ForgetIdentity(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return;
            ResourceUseIndexAccess access;
            ResourceUseIndex *index = AcquireUseIndex(device, access);
            if (index)
                index->Forget(identity);
        }

        bool ProofAll(Device *device)
        {
            return device && (device->IsQuiesceProven() || device->IsDeviceLost());
        }
    }

    struct SharedRangeProofCore
    {
        struct Entry
        {
            bool used = false;
            bool published = false;
            bool retire_requested = false;
            bool identity_closed = false;
            bool external_alive = false;
            bool blocked = false;
            bool quarantined = false;
            uint32_t token = 0;
            uint64_t generation = 0;    // sc-lease：单调代际号（永不复用；0=无效）
            VkBuffer vk_buffer = VK_NULL_HANDLE;
            ResourceIdentity physical_identity;
            uint64_t base_gpu_address = 0;
            VkDeviceSize offset = 0;
            VkDeviceSize size = 0;
            ResourceIdentity identity;
            hgl::SharedRangeHandleId identity_handle;
            char debug_name[64]{};

            Entry() = default;
            Entry(const Entry &) = default;
            Entry &operator=(const Entry &) = default;
        };

        Device *device = nullptr;
        SharedRangeProofConfig config{};
        AnsiString registry_name;
        VkDeviceSize alignment = 16;
        uint32_t max_ranges = 4096;
        uint32_t next_token = 1;
        uint64_t next_generation = 1;   // sc-lease：代际单调递增，永不复用（无 ABA）
        bool initialized = false;
        bool closing = false;
        bool shutdown_done = false;
        mutable hgl::Mutex lock;
        hgl::ValueArray<Entry> entries;
        SharedRangeProofStats stats{};

        ~SharedRangeProofCore();

        bool Init(Device *dev, const SharedRangeProofConfig &cfg, const AnsiString &name);
        bool ValidateControlLocked(const hgl::SharedPtr<SharedRangeControl> &control,
                                   const Entry **out_entry = nullptr) const;
        bool PublishEntry(const uint32_t entry_index, const uint32_t token);
        bool AbortBuilding(const uint32_t entry_index, const uint32_t token);
        void NotifyControlGone(const uint32_t entry_index, const uint32_t token);
        bool RequestRetire(const hgl::SharedPtr<SharedRangeControl> &control);
        bool BindRange(const hgl::SharedPtr<SharedRangeControl> &control,
                       RenderCmdBuffer *cmd,
                       ResourceUsage usage,
                       VkDeviceSize slice_offset,
                       VkDeviceSize slice_size,
                       uint64_t *out_device_address,
                       VkDescriptorBufferInfo *out_descriptor);
        void FreeEntryLocked(const uint32_t index, const bool recycle_count);
        void CollectInternal(const bool proof_all);
        void FillStatsLocked();
    };

    // 控制块析构要解引用 Core（NotifyControlGone），因此定义必须在 Core 之后。
    struct SharedRangeControl
    {
        hgl::SharedPtr<SharedRangeProofCore> core;
        uint32_t entry_index = 0;
        uint32_t token = 0;
        bool borrowed = false;   // sc-lease：借用控制块不拥有生命周期（析构不触发 NotifyControlGone）

        ~SharedRangeControl()
        {
            if (core && !borrowed)
                core->NotifyControlGone(entry_index, token);
        }
    };

    SharedRangeProofCore::~SharedRangeProofCore()
    {
        // 本设施不拥有任何 VkBuffer：残留条目只可能是「用途未收敛/隔离」的 CPU 记录。
        // 逻辑身份是 CPU-only 域槽位，析构时保证归还；物理 Buffer 的销毁归拥有者。
        uint32_t residual = 0;
        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry &entry = entries[i];
            if (!entry.used)
                continue;
            ++residual;
            if (entry.identity_handle.IsValid())
            {
                ReleaseSharedRangeIdentity(entry.identity_handle);
                entry.identity_handle = hgl::SharedRangeHandleId();
            }
        }
        if (residual)
        {
            ++stats.residual_reports;
            MLogErrorF(Vulkan,"SharedRangeProofRegistry[{}]：析构仍有 {} 条未收敛/隔离子区间记录（leak-and-report，不触碰物理 Buffer）",
                       registry_name.Length() > 0 ? registry_name.c_str() : "?", residual);
        }
    }

    bool SharedRangeProofCore::Init(Device *dev, const SharedRangeProofConfig &cfg, const AnsiString &name)
    {
        hgl::MutexLock guard(&lock);

        if (initialized)
            return false;

        device = dev;
        config = cfg;
        registry_name = name;
        max_ranges = config.max_ranges ? config.max_ranges : 4096;

        VkDeviceSize align = config.alignment ? config.alignment : 16;
        if (align < 16)
            align = 16;
        if (device)
        {
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (attr && attr->physical_device)
            {
                const VkPhysicalDeviceLimits &limits = attr->physical_device->GetLimits();
                if (align < limits.minStorageBufferOffsetAlignment)
                    align = limits.minStorageBufferOffsetAlignment;
                if (align < limits.nonCoherentAtomSize)
                    align = limits.nonCoherentAtomSize;
            }
        }
        alignment = align;
        initialized = true;
        return true;
    }

    bool SharedRangeProofCore::ValidateControlLocked(const hgl::SharedPtr<SharedRangeControl> &control,
                                                     const Entry **out_entry) const
    {
        if (!control || !control->core || control->core.get() != this)
            return false;
        if (control->entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return false;
        const Entry &entry = entries[control->entry_index];
        if (!entry.used || entry.token != control->token)
            return false;
        if (out_entry)
            *out_entry = &entry;
        return true;
    }

    bool SharedRangeProofCore::PublishEntry(const uint32_t entry_index, const uint32_t token)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return false;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token || entry.published || closing || shutdown_done)
            return false;

        const hgl::SharedRangeHandleId id_handle = RegisterSharedRangeIdentity();
        const ResourceIdentity identity = MakeResourceIdentity(id_handle);
        if (!id_handle.IsValid() || !IsUsableResourceIdentity(identity))
        {
            ReleaseSharedRangeIdentity(id_handle);
            ++stats.publish_failures;
            return false;
        }

        if (!DeclareIdentityCoverage(device, identity))
        {
            ReleaseSharedRangeIdentity(id_handle);
            ++stats.publish_failures;
            return false;
        }

        entry.identity_handle = id_handle;
        entry.identity = identity;
        entry.published = true;
        entry.retire_requested = false;
        entry.identity_closed = false;
        entry.blocked = false;
        entry.quarantined = false;
        ++stats.published_ranges;
        return true;
    }

    bool SharedRangeProofCore::AbortBuilding(const uint32_t entry_index, const uint32_t token)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return false;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token || entry.published)
            return false;

        // 构建期条目从未暴露给命令单元：直接整条移除即可，无需任何用途证据。
        entry = Entry();
        return true;
    }

    void SharedRangeProofCore::NotifyControlGone(const uint32_t entry_index, const uint32_t token)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token)
            return;

        entry.external_alive = false;
        if (entry.published && !entry.retire_requested)
        {
            entry.retire_requested = true;
            if (!entry.identity_closed)
                entry.identity_closed = CloseIdentityIfPossible(device, entry.identity);
        }
        else if (!entry.published)
        {
            entry = Entry();
        }
    }

    bool SharedRangeProofCore::RequestRetire(const hgl::SharedPtr<SharedRangeControl> &control)
    {
        hgl::MutexLock guard(&lock);

        const Entry *existing = nullptr;
        if (!ValidateControlLocked(control, &existing))
            return false;

        Entry &entry = entries[control->entry_index];
        if (!entry.published)
            return false;
        entry.retire_requested = true;
        if (!entry.identity_closed)
            entry.identity_closed = CloseIdentityIfPossible(device, entry.identity);
        return entry.identity_closed;
    }

    bool SharedRangeProofCore::BindRange(const hgl::SharedPtr<SharedRangeControl> &control,
                                         RenderCmdBuffer *cmd,
                                         const ResourceUsage usage,
                                         const VkDeviceSize slice_offset,
                                         const VkDeviceSize slice_size,
                                         uint64_t *out_device_address,
                                         VkDescriptorBufferInfo *out_descriptor)
    {
        if (!cmd)
            return false;

        ResourceIdentity range_identity;
        ResourceIdentity physical_identity;
        VkBuffer vk_buffer = VK_NULL_HANDLE;
        uint64_t address = 0;
        VkDeviceSize range_offset = 0;
        VkDeviceSize range_size = 0;

        {
            hgl::MutexLock guard(&lock);

            const Entry *found = nullptr;
            if (closing || shutdown_done || !ValidateControlLocked(control, &found)
             || !found->published || found->retire_requested || found->quarantined)
            {
                ++stats.bind_failures;
                return false;
            }

            const Entry &entry = *found;
            if (!entry.external_alive
             || entry.vk_buffer == VK_NULL_HANDLE
             || !IsUsableResourceIdentity(entry.physical_identity)
             || slice_offset > entry.size || slice_size > entry.size - slice_offset
             || slice_size == 0
             || (slice_offset % alignment) != 0
             || (out_device_address && entry.base_gpu_address == 0))
            {
                ++stats.bind_failures;
                return false;
            }

            range_identity = entry.identity;
            physical_identity = entry.physical_identity;
            vk_buffer = entry.vk_buffer;
            address = entry.base_gpu_address + entry.offset + slice_offset;
            range_offset = entry.offset + slice_offset;
            range_size = slice_size;
        }

        // 先登记逻辑生命周期身份，再登记物理 Buffer 身份；两者任一失败都拒绝本次绑定。
        // 已登记的第一项会随命令 reset/discard 一起收敛，属于保守保活，不会提前释放。
        {
            ResourceLease lease;
            const FrameDiag diag = cmd->RecordResourceUse(range_identity, usage, lease);
            if (!diag.Ok() && diag.status != FrameSubmitStatus::Already)
            {
                hgl::MutexLock guard(&lock);
                ++stats.bind_failures;
                return false;
            }
        }
        {
            ResourceLease lease;
            const FrameDiag diag = cmd->RecordResourceUse(physical_identity, usage, lease);
            if (!diag.Ok() && diag.status != FrameSubmitStatus::Already)
            {
                hgl::MutexLock guard(&lock);
                ++stats.bind_failures;
                return false;
            }
        }

        if (out_device_address)
            *out_device_address = address;
        if (out_descriptor)
        {
            VkDescriptorBufferInfo info{};
            info.buffer = vk_buffer;
            info.offset = range_offset;
            info.range = range_size;
            *out_descriptor = info;
        }
        return true;
    }

    void SharedRangeProofCore::FreeEntryLocked(const uint32_t index, const bool recycle_count)
    {
        if (index >= static_cast<uint32_t>(entries.GetCount()))
            return;
        Entry &entry = entries[index];
        if (!entry.used)
            return;

        if (entry.identity_handle.IsValid())
        {
            ForgetIdentity(device, entry.identity);
            ReleaseSharedRangeIdentity(entry.identity_handle);
            entry.identity_handle = hgl::SharedRangeHandleId();
            entry.identity = ResourceIdentity();
        }

        if (recycle_count)
        {
            ++stats.retired_ranges;
            ++stats.recycled_ranges;
        }
        entry = Entry();
    }

    void SharedRangeProofCore::CollectInternal(const bool proof_all)
    {
        ResourceUseIndexAccess access;
        ResourceUseIndex *index = proof_all ? nullptr : AcquireUseIndex(device, access);

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry &entry = entries[i];
            if (!entry.used)
                continue;

            if (!entry.published)
            {
                // 构建期条目从未暴露给命令：终局关闭时直接移除（控制块析构已
                // 即时清掉无句柄的构建期条目，这里兜底）。
                if (proof_all && !entry.external_alive)
                    FreeEntryLocked(i, false);
                continue;
            }

            if (!entry.retire_requested && !entry.external_alive)
                entry.retire_requested = true;

            if (!entry.retire_requested || entry.external_alive)
                continue;

            bool release = proof_all;

            if (!release && !entry.quarantined)
            {
                if (!entry.identity_closed)
                    entry.identity_closed = index ? index->CloseIdentity(entry.identity) : false;

                if (entry.identity_closed && index)
                {
                    UseIndexReport report{};
                    const UseIndexVerdict verdict = index->Query(entry.identity, report);

                    if (verdict == UseIndexVerdict::Unknown || report.coverage_lost)
                    {
                        // 未知提交/覆盖丢失：隔离。拒绝复用、计数上报；正常 Collect
                        // 永不回收，仅证明静默/设备丢失的终局 Shutdown(true) 才释放。
                        entry.quarantined = true;
                        ++stats.quarantined_total;
                        MLogWarningF(Vulkan,"SharedRangeProofRegistry[{}]：子区间 {} 用途证明不可判定（verdict={} coverage_lost={}），已隔离",
                                     registry_name.Length() > 0 ? registry_name.c_str() : "?",
                                     entry.debug_name,
                                     GetUseIndexVerdictName(verdict),
                                     report.coverage_lost ? 1 : 0);
                    }
                    else
                    {
                        release = (verdict == UseIndexVerdict::Empty
                                || verdict == UseIndexVerdict::Complete)
                               && report.fully_covered
                               && !report.coverage_lost;
                    }
                }
            }

            if (!release)
            {
                if (!entry.blocked)
                {
                    entry.blocked = true;
                    ++stats.retire_blocked_checks;
                }
                continue;
            }

            entry.blocked = false;
            FreeEntryLocked(i, true);
        }
    }

    void SharedRangeProofCore::FillStatsLocked()
    {
        stats.active_ranges = 0;
        stats.building_ranges = 0;
        stats.retiring_ranges = 0;
        stats.blocked_retire_ranges = 0;
        stats.quarantined_ranges = 0;

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            const Entry &entry = entries[i];
            if (!entry.used)
                continue;
            ++stats.active_ranges;
            if (!entry.published)
                ++stats.building_ranges;
            if (entry.retire_requested)
                ++stats.retiring_ranges;
            if (entry.blocked)
                ++stats.blocked_retire_ranges;
            if (entry.quarantined)
                ++stats.quarantined_ranges;
        }
    }

    // ── 公开句柄方法 ────────────────────────────────────────────────────

    bool SharedRangeHandle::IsValid() const
    {
        return control_ && control_->core;
    }

    bool SharedRangeHandle::IsRetiring() const
    {
        if (!control_ || !control_->core)
            return true;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return true;
        const SharedRangeProofCore::Entry &entry = control_->core->entries[control_->entry_index];
        return !entry.used || entry.token != control_->token || entry.retire_requested;
    }

    bool SharedRangeHandle::IsQuarantined() const
    {
        if (!control_ || !control_->core)
            return false;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return false;
        const SharedRangeProofCore::Entry &entry = control_->core->entries[control_->entry_index];
        return entry.used && entry.token == control_->token && entry.quarantined;
    }

    VkDeviceSize SharedRangeHandle::GetOffset() const
    {
        if (!control_ || !control_->core)
            return 0;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return 0;
        const SharedRangeProofCore::Entry &entry = control_->core->entries[control_->entry_index];
        if (!entry.used || entry.token != control_->token)
            return 0;
        return entry.offset;
    }

    VkDeviceSize SharedRangeHandle::GetSize() const
    {
        if (!control_ || !control_->core)
            return 0;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return 0;
        const SharedRangeProofCore::Entry &entry = control_->core->entries[control_->entry_index];
        if (!entry.used || entry.token != control_->token)
            return 0;
        return entry.size;
    }

    ResourceIdentity SharedRangeHandle::GetResourceIdentity() const
    {
        if (!control_ || !control_->core)
            return {};
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return {};
        const SharedRangeProofCore::Entry &entry = control_->core->entries[control_->entry_index];
        if (!entry.used || entry.token != control_->token || !entry.published)
            return {};
        return entry.identity;
    }

    ResourceIdentity SharedRangeHandle::GetPhysicalIdentity() const
    {
        if (!control_ || !control_->core)
            return {};
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return {};
        const SharedRangeProofCore::Entry &entry = control_->core->entries[control_->entry_index];
        if (!entry.used || entry.token != control_->token)
            return {};
        return entry.physical_identity;
    }

    bool SharedRangeHandle::Retire() const
    {
        if (!control_ || !control_->core)
            return false;
        return control_->core->RequestRetire(control_);
    }

    bool SharedRangeHandle::BindBda(RenderCmdBuffer *cmd,
                                    const ResourceUsage usage,
                                    const VkDeviceSize slice_offset,
                                    const VkDeviceSize slice_size,
                                    uint64_t &out_device_address) const
    {
        if (!control_ || !control_->core)
            return false;
        out_device_address = 0;
        return control_->core->BindRange(control_, cmd, usage, slice_offset, slice_size,
                                         &out_device_address, nullptr);
    }

    bool SharedRangeHandle::BindDescriptor(RenderCmdBuffer *cmd,
                                           const ResourceUsage usage,
                                           const VkDeviceSize slice_offset,
                                           const VkDeviceSize slice_size,
                                           VkDescriptorBufferInfo &out_buffer_info) const
    {
        if (!control_ || !control_->core)
            return false;
        out_buffer_info = VkDescriptorBufferInfo{};
        return control_->core->BindRange(control_, cmd, usage, slice_offset, slice_size,
                                         nullptr, &out_buffer_info);
    }

    // ── 注册表包装 ──────────────────────────────────────────────────────

    SharedRangeProofRegistry::~SharedRangeProofRegistry()
    {
        if (core_)
        {
            Shutdown(false);
            core_ = nullptr;
        }
    }

    bool SharedRangeProofRegistry::Init(Device *device, const SharedRangeProofConfig &config, const AnsiString &name)
    {
        if (core_)
            return false;
        core_ = hgl::SharedPtr<SharedRangeProofCore>(new SharedRangeProofCore);
        if (!core_->Init(device, config, name))
        {
            core_ = nullptr;
            return false;
        }
        return true;
    }

    bool SharedRangeProofRegistry::IsReady() const
    {
        if (!core_)
            return false;
        hgl::MutexLock guard(&core_->lock);
        return core_->initialized && !core_->shutdown_done;
    }

    VkDeviceSize SharedRangeProofRegistry::GetAlignment() const
    {
        if (!core_)
            return 0;
        hgl::MutexLock guard(&core_->lock);
        return core_->alignment;
    }

    Device *SharedRangeProofRegistry::GetDevice() const
    {
        if (!core_)
            return nullptr;
        hgl::MutexLock guard(&core_->lock);
        return core_->device;
    }

    SharedRangeHandle SharedRangeProofRegistry::Register(VkBuffer buffer,
                                                         const ResourceIdentity &physical_identity,
                                                         const uint64_t base_gpu_address,
                                                         const VkDeviceSize offset,
                                                         const VkDeviceSize size,
                                                         const AnsiString &debug_name)
    {
        SharedRangeHandle handle;
        if (!core_)
            return handle;

        hgl::MutexLock guard(&core_->lock);
        SharedRangeProofCore &core = *core_.get();

        if (!core.initialized || core.closing || core.shutdown_done
         || buffer == VK_NULL_HANDLE || !IsUsableResourceIdentity(physical_identity)
         || size == 0)
        {
            ++core.stats.registration_failures;
            return handle;
        }

        uint32_t index = static_cast<uint32_t>(core.entries.GetCount());
        for (int i = 0; i < core.entries.GetCount(); ++i)
        {
            if (!core.entries[i].used)
            {
                index = static_cast<uint32_t>(i);
                break;
            }
        }
        if (index >= static_cast<uint32_t>(core.entries.GetCount()))
        {
            if (index >= core.max_ranges || core.entries.Add(SharedRangeProofCore::Entry()) < 0)
            {
                ++core.stats.registration_failures;
                return handle;
            }
        }

        SharedRangeProofCore::Entry &entry = core.entries[index];
        entry = SharedRangeProofCore::Entry();
        entry.used = true;
        entry.published = false;
        entry.external_alive = true;
        entry.vk_buffer = buffer;
        entry.physical_identity = physical_identity;
        entry.base_gpu_address = base_gpu_address;
        entry.offset = offset;
        entry.size = size;
        {
            const char *src = debug_name.Length() > 0 ? debug_name.c_str() : "SharedRange";
            size_t n = 0;
            while (src[n] && n + 1 < sizeof(entry.debug_name))
            {
                entry.debug_name[n] = src[n];
                ++n;
            }
            entry.debug_name[n] = 0;
        }
        entry.token = core.next_token++;
        if (core.next_token == 0)
            core.next_token = 1;
        entry.generation = core.next_generation++;
        if (core.next_generation == 0)
            core.next_generation = 1;

        hgl::SharedPtr<SharedRangeControl> control(new SharedRangeControl);
        control->core = core_;
        control->entry_index = index;
        control->token = entry.token;
        handle.control_ = control;
        ++core.stats.registrations;
        return handle;
    }

    bool SharedRangeProofRegistry::Publish(const SharedRangeHandle &handle)
    {
        if (!core_ || !handle.control_ || handle.control_->core.get() != core_.get())
            return false;
        return core_->PublishEntry(handle.control_->entry_index, handle.control_->token);
    }

    bool SharedRangeProofRegistry::Abort(const SharedRangeHandle &handle)
    {
        if (!core_ || !handle.control_ || handle.control_->core.get() != core_.get())
            return false;
        return core_->AbortBuilding(handle.control_->entry_index, handle.control_->token);
    }

    SharedRangeHandle SharedRangeProofRegistry::RegisterWithGeneration(VkBuffer buffer,
                                                                       const ResourceIdentity &physical_identity,
                                                                       const uint64_t base_gpu_address,
                                                                       const VkDeviceSize offset,
                                                                       const VkDeviceSize size,
                                                                       const AnsiString &debug_name,
                                                                       uint64_t &out_generation)
    {
        out_generation = 0;
        SharedRangeHandle handle = Register(buffer, physical_identity, base_gpu_address,
                                            offset, size, debug_name);
        if (!handle.IsValid() || !handle.control_ || handle.control_->core.get() != core_.get())
            return handle;

        hgl::MutexLock guard(&core_->lock);
        const uint32_t index = handle.control_->entry_index;
        if (index < static_cast<uint32_t>(core_->entries.GetCount()))
        {
            const SharedRangeProofCore::Entry &entry = core_->entries[index];
            if (entry.used && entry.token == handle.control_->token)
                out_generation = entry.generation;
        }
        return handle;
    }

    SharedRangeState SharedRangeProofRegistry::QueryState(const uint64_t generation) const
    {
        if (!core_ || generation == 0)
            return SharedRangeState::NotFound;
        hgl::MutexLock guard(&core_->lock);
        for (int i = 0; i < core_->entries.GetCount(); ++i)
        {
            const SharedRangeProofCore::Entry &entry = core_->entries[i];
            if (!entry.used || entry.generation != generation)
                continue;
            if (entry.quarantined)
                return SharedRangeState::Quarantined;
            if (!entry.published)
                return SharedRangeState::Building;
            if (entry.retire_requested)
                return SharedRangeState::Retiring;
            return SharedRangeState::Published;
        }
        return SharedRangeState::NotFound;
    }

    bool SharedRangeProofRegistry::RetireByGeneration(const uint64_t generation)
    {
        if (!core_ || generation == 0)
            return false;
        hgl::MutexLock guard(&core_->lock);
        SharedRangeProofCore &core = *core_.get();
        if (core.shutdown_done)
            return false;
        for (int i = 0; i < core.entries.GetCount(); ++i)
        {
            SharedRangeProofCore::Entry &entry = core.entries[i];
            if (!entry.used || entry.generation != generation || !entry.published)
                continue;
            entry.retire_requested = true;
            if (!entry.identity_closed)
                entry.identity_closed = CloseIdentityIfPossible(core.device, entry.identity);
            // 受理即成功：身份闭包失败时 Collect 每轮重试 CloseIdentity，收敛不依赖此刻。
            return true;
        }
        return false;
    }

    SharedRangeHandle SharedRangeProofRegistry::HandleByGeneration(const uint64_t generation) const
    {
        SharedRangeHandle handle;
        if (!core_ || generation == 0)
            return handle;
        hgl::MutexLock guard(&core_->lock);
        if (core_->shutdown_done)
            return handle;
        for (int i = 0; i < core_->entries.GetCount(); ++i)
        {
            const SharedRangeProofCore::Entry &entry = core_->entries[i];
            if (!entry.used || entry.generation != generation)
                continue;
            hgl::SharedPtr<SharedRangeControl> control(new SharedRangeControl);
            control->core = core_;
            control->entry_index = static_cast<uint32_t>(i);
            control->token = entry.token;
            control->borrowed = true;   // 借用观察/操作句柄：析构不得改写条目生命周期
            handle.control_ = control;
            return handle;
        }
        return handle;
    }

    void SharedRangeProofRegistry::Collect()
    {
        if (!core_)
            return;
        hgl::MutexLock guard(&core_->lock);
        if (core_->shutdown_done)
            return;
        core_->CollectInternal(ProofAll(core_->device));
        core_->FillStatsLocked();
    }

    void SharedRangeProofRegistry::BeginClose()
    {
        if (!core_)
            return;
        hgl::MutexLock guard(&core_->lock);
        core_->closing = true;
    }

    bool SharedRangeProofRegistry::IsDrained() const
    {
        if (!core_)
            return true;
        hgl::MutexLock guard(&core_->lock);
        for (int i = 0; i < core_->entries.GetCount(); ++i)
        {
            if (core_->entries[i].used)
                return false;
        }
        return true;
    }

    bool SharedRangeProofRegistry::Shutdown(const bool proof_all)
    {
        if (!core_)
            return true;
        hgl::MutexLock guard(&core_->lock);
        SharedRangeProofCore &core = *core_.get();
        if (core.shutdown_done)
            return true;

        core.closing = true;
        for (int i = 0; i < core.entries.GetCount(); ++i)
        {
            SharedRangeProofCore::Entry &entry = core.entries[i];
            if (entry.used && entry.published && !entry.retire_requested)
            {
                entry.retire_requested = true;
                if (!entry.identity_closed)
                    entry.identity_closed = CloseIdentityIfPossible(core.device, entry.identity);
            }
        }

        core.CollectInternal(proof_all || ProofAll(core.device));

        for (int i = 0; i < core.entries.GetCount(); ++i)
        {
            if (core.entries[i].used)
            {
                core.FillStatsLocked();
                return false;
            }
        }

        core.FillStatsLocked();
        core.shutdown_done = true;
        return true;
    }

    SharedRangeProofStats SharedRangeProofRegistry::GetStats() const
    {
        if (!core_)
            return {};
        hgl::MutexLock guard(&core_->lock);
        core_->FillStatsLocked();
        return core_->stats;
    }
}//namespace hgl::render::vulkan