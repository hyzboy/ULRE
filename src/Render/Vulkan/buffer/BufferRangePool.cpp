#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/render/vulkan/buffer/BufferRangeRegistry.h>
#include <hgl/type/RangeAllocator.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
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

#include <cstring>
#include <limits>

namespace hgl::vulkan
{
    namespace
    {
        bool AlignSizeUp(const VkDeviceSize value,
                         const VkDeviceSize alignment,
                         VkDeviceSize &out)
        {
            if (alignment == 0)
                return false;
            if (value == 0)
            {
                out = 0;
                return true;
            }
            const VkDeviceSize rem = value % alignment;
            if (rem == 0)
            {
                out = value;
                return true;
            }
            const VkDeviceSize add = alignment - rem;
            if (value > (std::numeric_limits<VkDeviceSize>::max)() - add)
                return false;
            out = value + add;
            return true;
        }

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
    }

    struct BufferRangePoolCore
    {
        struct Block
        {
            Buffer *buffer = nullptr;
            GPUBuffer *gpu = nullptr;
            void *mapped = nullptr;
            uint64_t gpu_address = 0;
            VkDeviceSize capacity = 0;
            ResourceIdentity physical_identity;
            bool physical_coverage = false;
            hgl::RangeAllocator allocator;
        };

        struct Entry
        {
            bool used = false;
            bool published = false;
            bool retire_requested = false;
            bool identity_closed = false;
            bool external_alive = false;
            bool blocked = false;
            uint32_t token = 0;
            uint32_t block_index = 0;
            hgl::RangeAllocation allocation;
            VkDeviceSize offset = 0;
            VkDeviceSize size = 0;
            ResourceIdentity identity;
            hgl::BufferRangeHandleId identity_handle;
            char debug_name[64]{};

            Entry() = default;
            Entry(const Entry &) = default;
            Entry &operator=(const Entry &) = default;
        };

        Device *device = nullptr;
        BufferRangePoolConfig config{};
        AnsiString pool_name;
        VkDeviceSize alignment = 16;
        VkDeviceSize next_block_bytes = 16ull * 1024ull * 1024ull;
        VkDeviceSize total_bytes = 0;
        uint32_t next_token = 1;
        bool initialized = false;
        bool closing = false;
        bool shutdown_done = false;

        mutable hgl::Mutex lock;
        hgl::ValueArray<Block *> blocks;
        hgl::ValueArray<Entry> entries;
        BufferRangePoolStats stats{};

        ~BufferRangePoolCore();

        bool Init(Device *in_device,
                  const BufferRangePoolConfig &in_config,
                  const AnsiString &name);
        bool CreateBlock(const VkDeviceSize required_bytes);
        bool EnsureEntrySlot(uint32_t &out_index);
        bool AcquireRange(const hgl::SharedPtr<BufferRangePoolCore> &self,
                          const VkDeviceSize bytes,
                          const AnsiString &debug_name,
                          hgl::SharedPtr<BufferRangeControl> &out_control);
        bool WriteBytes(const uint32_t entry_index,
                        const uint32_t token,
                        const VkDeviceSize offset,
                        const void *data,
                        const VkDeviceSize size);
        bool ZeroBytes(const uint32_t entry_index,
                       const uint32_t token,
                       const VkDeviceSize offset,
                       const VkDeviceSize size);
        bool CommitRange(const uint32_t entry_index,
                         const uint32_t token,
                         BufferRangeHandle &out_handle);
        void AbortBuilding(const uint32_t entry_index, const uint32_t token);
        void NotifyControlGone(const uint32_t entry_index, const uint32_t token);
        bool RequestRetire(const hgl::SharedPtr<BufferRangeControl> &control);
        bool BindRange(const hgl::SharedPtr<BufferRangeControl> &control,
                       RenderCmdBuffer *cmd,
                       const ResourceUsage usage,
                       const VkDeviceSize slice_offset,
                       const VkDeviceSize slice_size,
                       uint64_t *out_device_address,
                       VkDescriptorBufferInfo *out_descriptor);
        bool ValidateControlLocked(const hgl::SharedPtr<BufferRangeControl> &control,
                                   const Entry **out_entry) const;
        void FreeEntryLocked(const uint32_t index, const bool recycle_count);
        void CollectInternal(const bool proof_all);
        void FillStatsLocked();
        bool DestroyBlocksIfSafe(const bool proof_all);
        void DestroyBlocksUnchecked();
    };

    struct BufferRangeControl
    {
        hgl::SharedPtr<BufferRangePoolCore> core;
        uint32_t entry_index = 0;
        uint32_t token = 0;

        ~BufferRangeControl()
        {
            if (core)
                core->NotifyControlGone(entry_index, token);
        }
    };

    namespace
    {
        bool ProofAll(Device *device)
        {
            return device && (device->IsQuiesceProven() || device->IsDeviceLost());
        }
    }

    BufferRangePoolCore::~BufferRangePoolCore()
    {
        if (blocks.GetCount() != 0)
        {
            // 未完成安全 Shutdown 的 Pool 不得在析构时猜测 GPU 已完成；
            // 保留 Block（leak-and-report），由关闭流程显式证明静默/设备丢失后销毁。
            MLogErrorF(Vulkan,
                       "[BufferRangePool] destructor: {} block(s) remain without safe Shutdown (leak reported, not destroying GPU buffers)",
                       blocks.GetCount());
            for (int i = 0; i < blocks.GetCount(); ++i)
            {
                if (blocks[i])
                    blocks[i]->buffer = nullptr; // 有意不交给析构销毁
                delete blocks[i];
            }
            blocks.Clear();
        }
    }

    bool BufferRangePoolCore::Init(Device *in_device,
                                   const BufferRangePoolConfig &in_config,
                                   const AnsiString &name)
    {
        hgl::MutexLock guard(&lock);

        if (initialized || !in_device)
            return false;

        device = in_device;
        config = in_config;
        pool_name = name.Length() > 0 ? name : AnsiString("BufferRangePool");

        if (config.initial_block_bytes == 0)
            config.initial_block_bytes = 16ull * 1024ull * 1024ull;
        if (config.max_ranges == 0)
            config.max_ranges = 4096;

        VkDeviceSize align = config.alignment ? config.alignment : 16;
        if (align < 16)
            align = 16;

        if (DeviceRuntimeState *attr = device->GetDevAttr())
        {
            if (attr->physical_device)
            {
                const VkPhysicalDeviceLimits &limits =
                    attr->physical_device->GetLimits();
                if (limits.minStorageBufferOffsetAlignment > align)
                    align = limits.minStorageBufferOffsetAlignment;
                if (limits.nonCoherentAtomSize > align)
                    align = limits.nonCoherentAtomSize;
            }
        }

        if (align == 0)
            align = 16;
        alignment = align;
        next_block_bytes = config.initial_block_bytes;

        initialized = true;
        closing = false;
        shutdown_done = false;
        FillStatsLocked();
        return true;
    }

    bool BufferRangePoolCore::CreateBlock(const VkDeviceSize required_bytes)
    {
        VkDeviceSize block_bytes = next_block_bytes;
        if (block_bytes < required_bytes)
            block_bytes = required_bytes;

        if (config.max_total_bytes != 0)
        {
            if (total_bytes >= config.max_total_bytes)
                return false;
            const VkDeviceSize remain = config.max_total_bytes - total_bytes;
            if (remain < required_bytes)
                return false;
            if (block_bytes > remain)
            {
                block_bytes = remain;
                VkDeviceSize aligned_remain = 0;
                if (!AlignSizeUp(required_bytes, alignment, aligned_remain)
                 || aligned_remain > block_bytes)
                    return false;
                block_bytes = (block_bytes / alignment) * alignment;
                if (block_bytes < aligned_remain)
                    return false;
            }
        }

        VkDeviceSize aligned_block_bytes = 0;
        if (!AlignSizeUp(block_bytes, alignment, aligned_block_bytes))
            return false;
        block_bytes = aligned_block_bytes;

        AnsiString block_name = pool_name;
        block_name += ".Block";
        BufferAutoDelete<Buffer> new_buffer(
            device->CreateArenaBuffer(block_name, block_bytes));
        if (!new_buffer)
            return false;

        GPUBuffer *gpu = new_buffer->GetGPUBuffer();
        if (!gpu)
            return false;

        void *mapped = gpu->Map(0, block_bytes);
        if (!mapped)
            return false;

        const uint64_t address = device->GetBufferDeviceAddressAligned16(new_buffer->GetBuffer());
        if (address == 0)
        {
            gpu->Unmap();
            return false;
        }

        const ResourceIdentity identity = new_buffer->GetResourceIdentity();
        if (!IsUsableResourceIdentity(identity)
         || !DeclareIdentityCoverage(device, identity))
        {
            gpu->Unmap();
            return false;
        }

        Block *block = new Block;
        block->buffer = new_buffer.Finish();
        block->gpu = gpu;
        block->mapped = mapped;
        block->gpu_address = address;
        block->capacity = block_bytes;
        block->physical_identity = identity;
        block->physical_coverage = true;
        if (!block->allocator.Initialize(block_bytes, alignment))
        {
            gpu->Unmap();
            ForgetIdentity(device, identity);
            BufferLifecycleAccess::Destroy(block->buffer);
            delete block;
            return false;
        }

        if (blocks.Add(block) < 0)
        {
            gpu->Unmap();
            ForgetIdentity(device, identity);
            BufferLifecycleAccess::Destroy(block->buffer);
            delete block;
            return false;
        }

        total_bytes += block_bytes;
        ++stats.block_creations;

        // 下一块按 2 倍增长，但不超过 max_total_bytes。
        if (next_block_bytes <= ((std::numeric_limits<VkDeviceSize>::max)() / 2))
            next_block_bytes *= 2;
        if (config.max_total_bytes != 0 && next_block_bytes > config.max_total_bytes)
            next_block_bytes = config.max_total_bytes;
        return true;
    }

    bool BufferRangePoolCore::EnsureEntrySlot(uint32_t &out_index)
    {
        for (int i = 0; i < entries.GetCount(); ++i)
        {
            if (!entries[i].used)
            {
                out_index = static_cast<uint32_t>(i);
                return true;
            }
        }

        if (static_cast<uint32_t>(entries.GetCount()) >= config.max_ranges)
            return false;

        if (entries.Add(Entry()) < 0)
            return false;

        out_index = static_cast<uint32_t>(entries.GetCount() - 1);
        return true;
    }

    bool BufferRangePoolCore::AcquireRange(const hgl::SharedPtr<BufferRangePoolCore> &self,
                                           const VkDeviceSize bytes,
                                           const AnsiString &debug_name,
                                           hgl::SharedPtr<BufferRangeControl> &out_control)
    {
        hgl::MutexLock guard(&lock);

        if (!initialized || closing || shutdown_done || !self)
            return false;

        VkDeviceSize reserved_bytes = 0;
        if (!AlignSizeUp(bytes, alignment, reserved_bytes) || reserved_bytes == 0)
        {
            ++stats.allocation_failures;
            return false;
        }

        uint32_t entry_index = 0;
        if (!EnsureEntrySlot(entry_index))
        {
            ++stats.allocation_failures;
            return false;
        }

        int chosen_block = -1;
        hgl::RangeAllocation chosen_allocation;
        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            if (blocks[i] && blocks[i]->allocator.AcquireRange(reserved_bytes, chosen_allocation))
            {
                chosen_block = i;
                break;
            }
        }

        if (chosen_block < 0)
        {
            if (!CreateBlock(reserved_bytes))
            {
                ++stats.allocation_failures;
                return false;
            }

            Block *new_block = blocks[blocks.GetCount() - 1];
            if (!new_block || !new_block->allocator.AcquireRange(reserved_bytes, chosen_allocation))
            {
                ++stats.allocation_failures;
                return false;
            }
            chosen_block = blocks.GetCount() - 1;
        }

        Entry &entry = entries[entry_index];
        entry = Entry();
        entry.used = true;
        entry.published = false;
        entry.external_alive = true;
        entry.block_index = static_cast<uint32_t>(chosen_block);
        entry.allocation = chosen_allocation;
        entry.offset = chosen_allocation.GetOffset();
        entry.size = chosen_allocation.GetSize();
        { const char *src = debug_name.Length() > 0 ? debug_name.c_str() : "Range"; size_t n = 0; while(src[n] && n + 1 < sizeof(entry.debug_name)) { entry.debug_name[n] = src[n]; ++n; } entry.debug_name[n] = 0; }
        entry.token = next_token++;
        if (next_token == 0)
            next_token = 1;

        hgl::SharedPtr<BufferRangeControl> control(new BufferRangeControl);
        control->core = self;
        control->entry_index = entry_index;
        control->token = entry.token;

        ++stats.allocations;
        out_control = control;
        return true;
    }

    bool BufferRangePoolCore::ValidateControlLocked(const hgl::SharedPtr<BufferRangeControl> &control,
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

    bool BufferRangePoolCore::WriteBytes(const uint32_t entry_index,
                                         const uint32_t token,
                                         const VkDeviceSize offset,
                                         const void *data,
                                         const VkDeviceSize size)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return false;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token || entry.published || closing)
            return false;
        if (!data && size != 0)
            return false;
        if (size == 0)
            return true;
        if (offset > entry.size || size > entry.size - offset)
            return false;
        if (entry.block_index >= static_cast<uint32_t>(blocks.GetCount()))
            return false;

        Block *block = blocks[entry.block_index];
        if (!block || !block->mapped)
            return false;

        std::memcpy(static_cast<uint8_t *>(block->mapped) + entry.offset + offset,
                    data,
                    static_cast<size_t>(size));
        if (block->gpu)
            block->gpu->MarkDirty(entry.offset + offset, size);
        return true;
    }

    bool BufferRangePoolCore::ZeroBytes(const uint32_t entry_index,
                                        const uint32_t token,
                                        const VkDeviceSize offset,
                                        const VkDeviceSize size)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return false;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token || entry.published || closing)
            return false;
        if (offset > entry.size || size > entry.size - offset)
            return false;
        if (entry.block_index >= static_cast<uint32_t>(blocks.GetCount()))
            return false;

        Block *block = blocks[entry.block_index];
        if (!block || !block->mapped)
            return false;

        std::memset(static_cast<uint8_t *>(block->mapped) + entry.offset + offset, 0,
                    static_cast<size_t>(size));
        if (block->gpu)
            block->gpu->MarkDirty(entry.offset + offset, size);
        return true;
    }

    bool BufferRangePoolCore::CommitRange(const uint32_t entry_index,
                                          const uint32_t token,
                                          BufferRangeHandle &out_handle)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return false;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token || entry.published || closing)
            return false;

        const hgl::BufferRangeHandleId id_handle = RegisterBufferRangeIdentity();
        const ResourceIdentity identity = MakeResourceIdentity(id_handle);
        if (!id_handle.IsValid() || !IsUsableResourceIdentity(identity))
        {
            ReleaseBufferRangeIdentity(id_handle);
            return false;
        }

        if (!DeclareIdentityCoverage(device, identity))
        {
            ReleaseBufferRangeIdentity(id_handle);
            return false;
        }

        entry.identity_handle = id_handle;
        entry.identity = identity;
        entry.published = true;
        entry.retire_requested = false;
        entry.identity_closed = false;
        entry.blocked = false;
        ++stats.published_ranges;

        // 处理函数持有控制块；Commit 调用方必须把返回的 handle 保存起来。
        // 这里由调用方写入 out_handle，控制块在 CommitRange 上层赋值。
        return true;
    }

    void BufferRangePoolCore::AbortBuilding(const uint32_t entry_index, const uint32_t token)
    {
        hgl::MutexLock guard(&lock);

        if (entry_index >= static_cast<uint32_t>(entries.GetCount()))
            return;
        Entry &entry = entries[entry_index];
        if (!entry.used || entry.token != token || entry.published)
            return;

        if (entry.block_index < static_cast<uint32_t>(blocks.GetCount()) && blocks[entry.block_index])
            blocks[entry.block_index]->allocator.ReleaseRange(entry.allocation);
        entry = Entry();
    }

    void BufferRangePoolCore::NotifyControlGone(const uint32_t entry_index, const uint32_t token)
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
            if (entry.block_index < static_cast<uint32_t>(blocks.GetCount()) && blocks[entry.block_index])
                blocks[entry.block_index]->allocator.ReleaseRange(entry.allocation);
            entry = Entry();
        }
    }

    bool BufferRangePoolCore::RequestRetire(const hgl::SharedPtr<BufferRangeControl> &control)
    {
        hgl::MutexLock guard(&lock);

        const Entry *existing = nullptr;
        if (!ValidateControlLocked(control, &existing))
            return false;

        Entry &entry = entries[control->entry_index];
        entry.retire_requested = true;
        if (!entry.identity_closed)
            entry.identity_closed = CloseIdentityIfPossible(device, entry.identity);
        return entry.identity_closed;
    }

    bool BufferRangePoolCore::BindRange(const hgl::SharedPtr<BufferRangeControl> &control,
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
             || !found->published || found->retire_requested)
                return false;

            const Entry &entry = *found;
            if (!entry.external_alive)
                return false;
            if (slice_offset > entry.size || slice_size > entry.size - slice_offset)
                return false;
            if (slice_size == 0)
                return false;
            if ((slice_offset % alignment) != 0)
                return false;
            if (entry.block_index >= static_cast<uint32_t>(blocks.GetCount()))
                return false;

            Block *block = blocks[entry.block_index];
            if (!block || !block->buffer)
                return false;

            range_identity = entry.identity;
            physical_identity = block->physical_identity;
            vk_buffer = block->buffer->GetBuffer();
            address = block->gpu_address + entry.offset + slice_offset;
            range_offset = entry.offset + slice_offset;
            range_size = slice_size;
        }

        // 先登记逻辑生命周期身份，再登记物理 Block 身份；两者任一失败都拒绝本次绑定。
        // 已登记的第一项会随命令 reset/discard 一起收敛，属于保守保活，不会提前释放。
        {
            ResourceLease lease;
            const FrameDiag diag = cmd->RecordResourceUse(range_identity, usage, lease);
            if (!diag.Ok() && diag.status != FrameSubmitStatus::Already)
                return false;
        }
        {
            ResourceLease lease;
            const FrameDiag diag = cmd->RecordResourceUse(physical_identity, usage, lease);
            if (!diag.Ok() && diag.status != FrameSubmitStatus::Already)
                return false;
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

    void BufferRangePoolCore::FreeEntryLocked(const uint32_t index, const bool recycle_count)
    {
        if (index >= static_cast<uint32_t>(entries.GetCount()))
            return;
        Entry &entry = entries[index];
        if (!entry.used)
            return;

        if (entry.identity_handle.IsValid())
        {
            ForgetIdentity(device, entry.identity);
            ReleaseBufferRangeIdentity(entry.identity_handle);
            entry.identity_handle = hgl::BufferRangeHandleId();
            entry.identity = ResourceIdentity();
        }

        if (entry.block_index < static_cast<uint32_t>(blocks.GetCount()) && blocks[entry.block_index])
            blocks[entry.block_index]->allocator.ReleaseRange(entry.allocation);

        if (recycle_count)
        {
            ++stats.retired_ranges;
            ++stats.recycled_ranges;
        }
        entry = Entry();
    }

    void BufferRangePoolCore::CollectInternal(const bool proof_all)
    {
        ResourceUseIndexAccess access;
        ResourceUseIndex *index = proof_all ? nullptr : AcquireUseIndex(device, access);

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry &entry = entries[i];
            if (!entry.used)
                continue;

            if (!entry.published)
                continue;

            if (!entry.retire_requested && !entry.external_alive)
                entry.retire_requested = true;

            if (!entry.retire_requested || entry.external_alive)
                continue;

            bool release = proof_all;

            if (!release)
            {
                if (!entry.identity_closed)
                    entry.identity_closed = index ? index->CloseIdentity(entry.identity) : false;

                if (entry.identity_closed && index)
                {
                    UseIndexReport report{};
                    const UseIndexVerdict verdict = index->Query(entry.identity, report);
                    release = (verdict == UseIndexVerdict::Empty
                            || verdict == UseIndexVerdict::Complete)
                           && report.fully_covered
                           && !report.coverage_lost;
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

    bool BufferRangePoolCore::DestroyBlocksIfSafe(const bool proof_all)
    {
        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            Block *block = blocks[i];
            if (!block)
                continue;
            if (!IsUsableResourceIdentity(block->physical_identity))
                continue;

            if (!proof_all)
            {
                if (!CloseIdentityIfPossible(device, block->physical_identity))
                    return false;

                ResourceUseIndexAccess access;
                ResourceUseIndex *index = AcquireUseIndex(device, access);
                if (!index)
                    return false;

                UseIndexReport report{};
                const UseIndexVerdict verdict = index->Query(block->physical_identity, report);
                if (!((verdict == UseIndexVerdict::Empty || verdict == UseIndexVerdict::Complete)
                   && report.fully_covered && !report.coverage_lost))
                    return false;
            }
        }

        DestroyBlocksUnchecked();
        return true;
    }

    void BufferRangePoolCore::DestroyBlocksUnchecked()
    {
        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            Block *block = blocks[i];
            if (!block)
                continue;
            if (block->gpu)
                block->gpu->Unmap();
            ForgetIdentity(device, block->physical_identity);
            if (block->buffer)
                BufferLifecycleAccess::Destroy(block->buffer);
            delete block;
        }
        blocks.Clear();
        total_bytes = 0;
        shutdown_done = true;
    }

    void BufferRangePoolCore::FillStatsLocked()
    {
        stats.block_count = static_cast<uint32_t>(blocks.GetCount());
        stats.total_bytes = total_bytes;
        stats.active_ranges = 0;
        stats.building_ranges = 0;
        stats.retiring_ranges = 0;
        stats.blocked_retire_ranges = 0;
        stats.allocated_bytes = 0;
        stats.free_bytes = 0;

        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            if (!blocks[i])
                continue;
            const hgl::RangeAllocatorStats a = blocks[i]->allocator.GetAllocatorStats();
            stats.allocated_bytes += a.allocated;
            stats.free_bytes += a.free_units;
        }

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
        }
    }

    // ── 公开句柄方法 ────────────────────────────────────────────────────

    bool BufferRangeHandle::IsValid() const
    {
        return control_ && control_->core;
    }

    bool BufferRangeHandle::IsRetiring() const
    {
        if (!control_ || !control_->core)
            return true;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return true;
        const BufferRangePoolCore::Entry &entry = control_->core->entries[control_->entry_index];
        return !entry.used || entry.token != control_->token || entry.retire_requested;
    }

    VkDeviceSize BufferRangeHandle::GetOffset() const
    {
        if (!control_ || !control_->core)
            return 0;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return 0;
        const BufferRangePoolCore::Entry &entry = control_->core->entries[control_->entry_index];
        return entry.used ? entry.offset : 0;
    }

    VkDeviceSize BufferRangeHandle::GetSize() const
    {
        if (!control_ || !control_->core)
            return 0;
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return 0;
        const BufferRangePoolCore::Entry &entry = control_->core->entries[control_->entry_index];
        return entry.used ? entry.size : 0;
    }

    ResourceIdentity BufferRangeHandle::GetResourceIdentity() const
    {
        if (!control_ || !control_->core)
            return ResourceIdentity();
        hgl::MutexLock guard(&control_->core->lock);
        if (control_->entry_index >= static_cast<uint32_t>(control_->core->entries.GetCount()))
            return ResourceIdentity();
        const BufferRangePoolCore::Entry &entry = control_->core->entries[control_->entry_index];
        return entry.used ? entry.identity : ResourceIdentity();
    }

    ResourceIdentity BufferRangeHandle::GetPhysicalIdentity() const
    {
        if (!control_ || !control_->core)
            return ResourceIdentity();
        hgl::MutexLock guard(&control_->core->lock);
        const BufferRangePoolCore *core = control_->core.get();
        if (control_->entry_index >= static_cast<uint32_t>(core->entries.GetCount()))
            return ResourceIdentity();
        const BufferRangePoolCore::Entry &entry = core->entries[control_->entry_index];
        if (!entry.used || entry.block_index >= static_cast<uint32_t>(core->blocks.GetCount()))
            return ResourceIdentity();
        const BufferRangePoolCore::Block *block = core->blocks[entry.block_index];
        return block ? block->physical_identity : ResourceIdentity();
    }

    bool BufferRangeHandle::Retire() const
    {
        if (!control_ || !control_->core)
            return false;
        return control_->core->RequestRetire(control_);
    }

    bool BufferRangeHandle::BindBda(RenderCmdBuffer *cmd,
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

    bool BufferRangeHandle::BindDescriptor(RenderCmdBuffer *cmd,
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

    BufferRangeWriteLease::~BufferRangeWriteLease()
    {
        if (!committed_)
            Abort();
    }

    bool BufferRangeWriteLease::IsValid() const
    {
        if (!control_ || !control_->core)
            return false;
        hgl::MutexLock guard(&control_->core->lock);
        const BufferRangePoolCore::Entry *entry = nullptr;
        return control_->core->ValidateControlLocked(control_, &entry)
            && !entry->published;
    }

    VkDeviceSize BufferRangeWriteLease::GetSize() const
    {
        if (!control_ || !control_->core)
            return 0;
        hgl::MutexLock guard(&control_->core->lock);
        const BufferRangePoolCore::Entry *entry = nullptr;
        if (!control_->core->ValidateControlLocked(control_, &entry))
            return 0;
        return entry->size;
    }

    uint8_t *BufferRangeWriteLease::GetData() const
    {
        if (!control_ || !control_->core)
            return nullptr;
        hgl::MutexLock guard(&control_->core->lock);
        const BufferRangePoolCore::Entry *entry = nullptr;
        if (!control_->core->ValidateControlLocked(control_, &entry)
         || entry->published || entry->block_index >= static_cast<uint32_t>(control_->core->blocks.GetCount()))
            return nullptr;
        BufferRangePoolCore::Block *block = control_->core->blocks[entry->block_index];
        if (!block || !block->mapped)
            return nullptr;
        return static_cast<uint8_t *>(block->mapped) + entry->offset;
    }

    bool BufferRangeWriteLease::Write(const VkDeviceSize offset,
                                      const void *data,
                                      const VkDeviceSize size)
    {
        if (!control_ || !control_->core || !data)
            return false;
        return control_->core->WriteBytes(control_->entry_index, control_->token,
                                          offset, data, size);
    }

    bool BufferRangeWriteLease::Zero(const VkDeviceSize offset, const VkDeviceSize size)
    {
        if (!control_ || !control_->core)
            return false;
        return control_->core->ZeroBytes(control_->entry_index, control_->token, offset, size);
    }

    bool BufferRangeWriteLease::Commit(BufferRangeHandle &out_handle)
    {
        if (!control_ || !control_->core || committed_)
            return false;

        if (!control_->core->CommitRange(control_->entry_index, control_->token, out_handle))
            return false;

        out_handle.control_ = control_;
        committed_ = true;
        return true;
    }

    void BufferRangeWriteLease::Abort()
    {
        if (committed_)
            return;
        if (control_ && control_->core)
            control_->core->AbortBuilding(control_->entry_index, control_->token);
        committed_ = true; // 防止重复 Abort；控制块仍可正常析构
    }

    // ── BufferRangePool 包装 ───────────────────────────────────────────

    BufferRangePool::~BufferRangePool()
    {
        if (core_)
        {
            Shutdown(false);
            core_ = nullptr;
        }
    }

    void BufferRangePool::Release()
    {
        if (!core_)
            return;
        if (Shutdown(false))
            core_ = nullptr;
    }

    bool BufferRangePool::Init(Device *device,
                               const BufferRangePoolConfig &config,
                               const AnsiString &name)
    {
        if (core_)
            return false;

        core_ = hgl::SharedPtr<BufferRangePoolCore>(new BufferRangePoolCore);
        if (!core_->Init(device, config, name))
        {
            core_ = nullptr;
            return false;
        }
        return true;
    }

    bool BufferRangePool::IsReady() const
    {
        return core_ && core_->initialized && !core_->shutdown_done;
    }

    VkDeviceSize BufferRangePool::GetAlignment() const
    {
        return core_ ? core_->alignment : 0;
    }

    VkDeviceSize BufferRangePool::GetCapacity() const
    {
        return core_ ? core_->total_bytes : 0;
    }

    Device *BufferRangePool::GetDevice() const
    {
        return core_ ? core_->device : nullptr;
    }

    BufferRangeWriteLease BufferRangePool::Acquire(const VkDeviceSize bytes,
                                                   const AnsiString &debug_name)
    {
        BufferRangeWriteLease lease;
        if (!core_)
            return lease;

        hgl::SharedPtr<BufferRangeControl> control;
        if (!core_->AcquireRange(core_, bytes, debug_name, control))
            return lease;

        lease.control_ = control;
        return lease;
    }

    void BufferRangePool::Collect()
    {
        if (!core_)
            return;
        hgl::MutexLock guard(&core_->lock);
        if (core_->shutdown_done)
            return;
        core_->CollectInternal(ProofAll(core_->device));
        core_->FillStatsLocked();
    }

    void BufferRangePool::BeginClose()
    {
        if (!core_)
            return;
        hgl::MutexLock guard(&core_->lock);
        core_->closing = true;
    }

    bool BufferRangePool::IsDrained() const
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

    bool BufferRangePool::Shutdown(const bool proof_all)
    {
        if (!core_)
            return true;

        {
            hgl::MutexLock guard(&core_->lock);
            if (core_->shutdown_done)
                return true;

            core_->closing = true;
            for (int i = 0; i < core_->entries.GetCount(); ++i)
            {
                if (core_->entries[i].used && core_->entries[i].published)
                    core_->entries[i].retire_requested = true;
            }

            core_->CollectInternal(proof_all || ProofAll(core_->device));

            for (int i = 0; i < core_->entries.GetCount(); ++i)
            {
                if (core_->entries[i].used)
                {
                    core_->FillStatsLocked();
                    return false;
                }
            }

            if (!core_->DestroyBlocksIfSafe(proof_all || ProofAll(core_->device)))
            {
                core_->FillStatsLocked();
                return false;
            }
            core_->FillStatsLocked();
        }
        return true;
    }

    BufferRangePoolStats BufferRangePool::GetStats() const
    {
        if (!core_)
            return BufferRangePoolStats{};
        hgl::MutexLock guard(&core_->lock);
        core_->FillStatsLocked();
        return core_->stats;
    }
}//namespace hgl::vulkan
