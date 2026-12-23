#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/Smart.h>

#include <climits>
#include <cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{

bool ArenaRangePool::Create(Device *device,
                            const AnsiString &name,
                            const uint32_t in_row_bytes,
                            const uint32_t in_capacity,
                            const uint32_t in_ssbo_id,
                            const uint32_t reserve_rows,
                            const bool bda_align16)
{
    if (buffer)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] Create rejected: pool already created (name={})", name.c_str());
        return false;
    }

    if (!device || in_row_bytes == 0 || in_capacity == 0)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] Create rejected: device={:p} row_bytes={} capacity={}",
                  (void *)device, in_row_bytes, in_capacity);
        return false;
    }

    const VkDeviceSize buffer_bytes = VkDeviceSize(in_row_bytes) * in_capacity;

    BufferAutoDelete<Buffer> new_buffer(device->CreateArenaBuffer(name, buffer_bytes));
    if (!new_buffer)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] buffer allocation failed: name={} row_bytes={} capacity={}",
                  name.c_str(), in_row_bytes, in_capacity);
        return false;
    }

    auto *gpu_buffer = new_buffer->GetGPUBuffer();
    if (!gpu_buffer)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] buffer has no GPU buffer: name={}", name.c_str());
        return false;
    }

    const uint64_t addr = bda_align16
        ? device->GetBufferDeviceAddressAligned16(new_buffer->GetBuffer())
        : device->GetBufferDeviceAddress(new_buffer->GetBuffer());
    if (addr == 0)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] buffer has no device address: name={}", name.c_str());
        return false;
    }

    void *cpu = gpu_buffer->Map(0, buffer_bytes);
    if (!cpu)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] buffer mapping failed: name={}", name.c_str());
        return false;
    }

    memset(cpu, 0, static_cast<size_t>(buffer_bytes));
    gpu_buffer->MarkDirty(0, buffer_bytes);

    buffer       = new_buffer.Finish();
    cpu_base     = cpu;
    gpu_base     = addr;
    host_backed  = false;
    ssbo_id      = in_ssbo_id;
    row_bytes    = in_row_bytes;
    row_capacity = in_capacity;

    reserved_rows = (reserve_rows < in_capacity) ? reserve_rows : in_capacity;
    watermark          = reserved_rows;
    active_row_count   = 0;
    pending_row_count  = 0;
    free_spans.Clear();
    pending_releases.Clear();
    latest_touch_serial = UnknownTouchSerial;
    touch_stamp_count   = 0;
    touch_reject_count  = 0;

    return true;
}

bool ArenaRangePool::CreateHostBacked(const AnsiString &name,
                                      const uint32_t in_row_bytes,
                                      const uint32_t in_capacity,
                                      const uint32_t in_ssbo_id,
                                      const uint32_t reserve_rows)
{
    if (buffer || host_backed)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] CreateHostBacked rejected: pool already created (name={})", name.c_str());
        return false;
    }

    if (in_row_bytes == 0 || in_capacity == 0)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] CreateHostBacked rejected: row_bytes={} capacity={}",
                  in_row_bytes, in_capacity);
        return false;
    }

    const uint64_t buffer_bytes = uint64_t(in_row_bytes) * in_capacity;
    if (buffer_bytes > uint64_t(INT_MAX))
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] CreateHostBacked rejected: bytes exceed host array (name={})", name.c_str());
        return false;
    }

    if (!host_storage.Resize(static_cast<int>(buffer_bytes)))
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] host storage allocation failed: name={} bytes={}",
                  name.c_str(), static_cast<unsigned long long>(buffer_bytes));
        return false;
    }
    memset(host_storage.GetData(), 0, static_cast<size_t>(buffer_bytes));

    host_backed  = true;
    buffer       = nullptr;
    cpu_base     = host_storage.GetData();
    gpu_base     = 0;
    ssbo_id      = in_ssbo_id;
    row_bytes    = in_row_bytes;
    row_capacity = in_capacity;

    reserved_rows = (reserve_rows < in_capacity) ? reserve_rows : in_capacity;
    watermark          = reserved_rows;
    active_row_count   = 0;
    pending_row_count  = 0;
    free_spans.Clear();
    pending_releases.Clear();
    latest_touch_serial = UnknownTouchSerial;
    touch_stamp_count   = 0;
    touch_reject_count  = 0;

    return true;
}

void ArenaRangePool::Reset()
{
    free_spans.Clear();
    pending_releases.Clear();
    reserved_rows      = 0;
    watermark          = 0;
    active_row_count   = 0;
    pending_row_count  = 0;
    latest_touch_serial = UnknownTouchSerial;
    touch_stamp_count   = 0;

    if (buffer)
    {
        auto *gpu_buffer = buffer->GetGPUBuffer();
        if (cpu_base && gpu_buffer)
            gpu_buffer->Unmap();

        BufferLifecycleAccess::Destroy(buffer);
        buffer = nullptr;
    }

    cpu_base     = nullptr;
    gpu_base     = 0;
    host_backed  = false;
    host_storage.Clear();
    ssbo_id      = 0;
    row_bytes    = 0;
    row_capacity = 0;

    ++layout_version;
    ++content_version;
}

bool ArenaRangePool::IsInFreeSpan(const uint32_t id) const
{
    int lo = 0;
    int hi = free_spans.GetCount() - 1;

    while (lo <= hi)
    {
        const int mid = lo + ((hi - lo) >> 1);
        const Span &span = free_spans[mid];

        if (id < span.first)
        {
            hi = mid - 1;
        }
        else if (uint64_t(id) >= uint64_t(span.first) + span.count)
        {
            lo = mid + 1;
        }
        else
        {
            return true;
        }
    }

    return false;
}

bool ArenaRangePool::RangeOverlapsFree(const uint32_t first, const uint32_t count) const
{
    const uint64_t end = uint64_t(first) + count;

    for (int i = 0; i < free_spans.GetCount(); ++i)
    {
        const Span &span = free_spans[i];
        const uint64_t span_end = uint64_t(span.first) + span.count;

        if (span.first >= end)
            break;
        if (span_end <= first)
            continue;

        return true;
    }

    return false;
}

bool ArenaRangePool::RangeOverlapsPending(const uint32_t first, const uint32_t count) const
{
    const uint64_t end = uint64_t(first) + count;

    for (int i = 0; i < pending_releases.GetCount(); ++i)
    {
        const PendingRange &pending = pending_releases[i];
        const uint64_t pending_end = uint64_t(pending.first) + pending.count;

        if (pending.first >= end)
            continue;
        if (pending_end <= first)
            continue;

        return true;
    }

    return false;
}

bool ArenaRangePool::IsAllocatedRange(const uint32_t first, const uint32_t count) const
{
    if (count == 0 || first == InvalidRowID || first < reserved_rows)
        return false;

    const uint64_t end = uint64_t(first) + count;
    if (end > watermark || end > row_capacity)
        return false;

    return !RangeOverlapsFree(first, count);
}

bool ArenaRangePool::IsReleasableRange(const uint32_t first, const uint32_t count) const
{
    if (!IsAllocatedRange(first, count))
        return false;

    return !RangeOverlapsPending(first, count);
}

bool ArenaRangePool::IsActive(const RowID id) const
{
    if (id == InvalidRowID || id < reserved_rows || id >= watermark || id >= row_capacity)
        return false;

    return !IsInFreeSpan(id);
}

bool ArenaRangePool::IsPendingRelease(const RowID id) const
{
    for (int i = 0; i < pending_releases.GetCount(); ++i)
    {
        const PendingRange &pending = pending_releases[i];
        if (id >= pending.first && uint64_t(id) < uint64_t(pending.first) + pending.count)
            return true;
    }

    return false;
}

ArenaRangePool::RowID ArenaRangePool::AcquireRange(const uint32_t count)
{
    if (!IsReady())
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] AcquireRange failed: pool not ready (ssbo_id={})", ssbo_id);
        return InvalidRowID;
    }

    if (count == 0 || count > row_capacity)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] AcquireRange rejected: ssbo_id={} count={} capacity={}",
                  ssbo_id, count, row_capacity);
        return InvalidRowID;
    }

    // First-fit over sorted free spans.
    for (int i = 0; i < free_spans.GetCount(); ++i)
    {
        Span &span = free_spans[i];
        if (span.count < count)
            continue;

        const RowID first = span.first;
        if (span.count == count)
            free_spans.Delete(i);
        else
        {
            span.first += count;
            span.count -= count;
        }

        active_row_count += count;
        ++layout_version;
        return first;
    }

    const uint64_t end = uint64_t(watermark) + count;
    if (end > row_capacity)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] AcquireRange exceeded capacity: ssbo_id={} watermark={} count={} capacity={}",
                  ssbo_id, watermark, count, row_capacity);
        return InvalidRowID;
    }

    const RowID first = watermark;
    watermark = static_cast<uint32_t>(end);
    active_row_count += count;
    ++layout_version;
    return first;
}

bool ArenaRangePool::AddPendingRange(const uint32_t first, const uint32_t count,
                                     const uint64_t ready_epoch, const void *owner)
{
    try
    {
        pending_releases.Add(PendingRange{first, count, ready_epoch, owner});
    }
    catch (...)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] AddPendingRange allocation failed: ssbo_id={} first={} count={}",
                  ssbo_id, first, count);
        return false;
    }

    pending_row_count += count;
    return true;
}

bool ArenaRangePool::ReleaseDeferred(const RowID first, const uint32_t count,
                                     const uint64_t ready_epoch, const void *owner)
{
    if (count == 0
     || first == InvalidRowID
     || uint64_t(first) + count > uint64_t(row_capacity)
     || first < reserved_rows)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseDeferred rejected: ssbo_id={} first={} count={} capacity={} reserved={}",
                  ssbo_id, first, count, row_capacity, reserved_rows);
        return false;
    }

    if (!IsReleasableRange(first, count))
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseDeferred rejected inactive/pending range: ssbo_id={} first={} count={}",
                  ssbo_id, first, count);
        return false;
    }

    return AddPendingRange(first, count, ready_epoch, owner);
}

bool ArenaRangePool::ReleaseRange(const RowID first, const uint32_t count, const uint64_t ready_epoch)
{
    if (count == 0
     || first == InvalidRowID
     || uint64_t(first) + count > uint64_t(row_capacity)
     || first < reserved_rows)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseRange rejected: ssbo_id={} first={} count={} capacity={} reserved={}",
                  ssbo_id, first, count, row_capacity, reserved_rows);
        return false;
    }

    if (!IsReleasableRange(first, count))
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseRange rejected inactive/pending range: ssbo_id={} first={} count={}",
                  ssbo_id, first, count);
        return false;
    }

    if (UINT64_MAX != ready_epoch)
    {
        if (nullptr == retire_gate)
        {
            MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseRange rejected bounded epoch without retire gate: ssbo_id={} first={} count={}",
                      ssbo_id, first, count);
            return false;
        }

        return ReleaseDeferred(first, count, ready_epoch, retire_gate);
    }

    if (IsRetirePinning())
    {
        if (!ReleaseDeferred(first, count, UINT64_MAX, retire_gate))
            return false;

        retire_gate->NoteRetireRefusal("ArenaRangePool::ReleaseRange");
        return true;
    }

    AddFreeSpan(first, count);
    active_row_count -= count;
    ++layout_version;
    return true;
}

bool ArenaRangePool::ReleaseRangeByEvidence(const RowID first, const uint32_t count)
{
    if (count == 0)
        return false;

    if (latest_touch_serial == UnknownTouchSerial)
        return ReleaseRange(first, count, UINT64_MAX);

    return ReleaseRange(first, count, latest_touch_serial);
}

bool ArenaRangePool::ReleaseRangeProven(const RowID first, const uint32_t count)
{
    if (count == 0
     || first == InvalidRowID
     || uint64_t(first) + count > uint64_t(row_capacity)
     || first < reserved_rows)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseRangeProven rejected: ssbo_id={} first={} count={} capacity={} reserved={}",
                  ssbo_id, first, count, row_capacity, reserved_rows);
        return false;
    }

    if (!IsReleasableRange(first, count))
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] ReleaseRangeProven rejected inactive/pending range: ssbo_id={} first={} count={}",
                  ssbo_id, first, count);
        return false;
    }

    // 证据已在调用方确证（或区间从未暴露）：清零防陈旧内容复用，整段归还。
    ClearRangeBytes(first, count);
    AddFreeSpan(first, count);
    active_row_count -= count;
    ++layout_version;
    ++content_version;
    return true;
}

uint32_t ArenaRangePool::GetFreeRowCount() const
{
    uint32_t total = uint32_t(uint64_t(row_capacity) - watermark);
    for (int i = 0; i < free_spans.GetCount(); ++i)
        total += free_spans[i].count;
    return total;
}

uint32_t ArenaRangePool::GetMaxContiguousFree() const
{
    // free_spans 按 first 排序插入且相邻合并，故与尾部相接的只可能是最后一段；
    // 合并后才是真正可分配的最大连续段（first-fit 会连用空闲段+watermark 余量）。
    uint64_t tail = uint64_t(row_capacity) - watermark;
    if (free_spans.GetCount() > 0)
    {
        const Span &last = free_spans[free_spans.GetCount() - 1];
        if (uint64_t(last.first) + last.count == watermark)
            tail += last.count;
    }

    uint32_t max_span = static_cast<uint32_t>(tail);
    for (int i = 0; i < free_spans.GetCount(); ++i)
        if (free_spans[i].count > max_span)
            max_span = free_spans[i].count;
    return max_span;
}

void ArenaRangePool::AddFreeSpan(const uint32_t first, const uint32_t count)
{
    if (count == 0)
        return;

    int insert = 0;
    while (insert < free_spans.GetCount() && free_spans[insert].first < first)
        ++insert;

    // Coalesce with the previous span.
    if (insert > 0)
    {
        Span &prev = free_spans[insert - 1];
        if (uint64_t(prev.first) + prev.count == first)
        {
            prev.count += count;

            if (insert < free_spans.GetCount()
                && uint64_t(prev.first) + prev.count == free_spans[insert].first)
            {
                prev.count += free_spans[insert].count;
                free_spans.Delete(insert);
            }
            return;
        }
    }

    // Coalesce with the next span.
    if (insert < free_spans.GetCount()
        && uint64_t(first) + count == free_spans[insert].first)
    {
        free_spans[insert].first = first;
        free_spans[insert].count += count;
        return;
    }

    try
    {
        free_spans.Insert(insert, Span{first, count});
    }
    catch (...)
    {
        MLogErrorF(Vulkan,"[ArenaRangePool] AddFreeSpan allocation failed: ssbo_id={} first={} count={}",
                  ssbo_id, first, count);
        ++commit_reject_count;
    }
}

void ArenaRangePool::ClearRangeBytes(const uint32_t first, const uint32_t count)
{
    if (!cpu_base || row_bytes == 0 || count == 0)
        return;

    const uint64_t offset = uint64_t(first) * row_bytes;
    const uint64_t length = uint64_t(count) * row_bytes;
    const uint64_t total  = uint64_t(row_capacity) * row_bytes;

    if (offset > total || length > total - offset)
        return;

    memset(static_cast<uint8_t *>(cpu_base) + size_t(offset), 0, static_cast<size_t>(length));
}

uint32_t ArenaRangePool::CollectRecyclable(const uint64_t completed_epoch,
                                           const void *owner,
                                           const uint32_t max_rows)
{
    uint32_t collected = 0;

    for (int i = 0; i < pending_releases.GetCount();)
    {
        const PendingRange pending = pending_releases[i];

        if (pending.owner != owner || pending.ready_epoch > completed_epoch)
        {
            ++i;
            continue;
        }

        // 成本护栏：单段是原子退休单位；首段即使大于预算也必须能推进，避免大区间永久饿死。
        if (collected > 0 && uint64_t(collected) + pending.count > max_rows)
            break;

        ClearRangeBytes(pending.first, pending.count);
        AddFreeSpan(pending.first, pending.count);

        if (active_row_count >= pending.count)
            active_row_count -= pending.count;
        else
            active_row_count = 0;

        if (pending_row_count >= pending.count)
            pending_row_count -= pending.count;
        else
            pending_row_count = 0;

        ++layout_version;
        ++content_version;
        collected += pending.count;

        pending_releases.Delete(i);
    }

    return collected;
}

bool ArenaRangePool::CommitRange(const RowID first, const uint32_t count)
{
    auto *gpu_buffer = GetGPUBuffer();

    if ((!gpu_buffer && !host_backed)
     || count == 0
     || first == InvalidRowID
     || uint64_t(first) + count > uint64_t(row_capacity)
     || !IsAllocatedRange(first, count))
    {
        ++commit_reject_count;
        MLogErrorF(Vulkan,"[ArenaRangePool] CommitRange rejected invalid/inactive range: ssbo_id={} first={} count={} capacity={}",
                  ssbo_id, first, count, row_capacity);
        return false;
    }

    if (gpu_buffer)
        gpu_buffer->MarkDirty(VkDeviceSize(first) * row_bytes, VkDeviceSize(count) * row_bytes);

    ++content_version;
    return true;
}

uint32_t ArenaRangePool::StampRangeTouch(const RowID first, const uint32_t count, const uint64_t serial)
{
    if (serial == UnknownTouchSerial || !IsAllocatedRange(first, count))
    {
        ++touch_reject_count;
        return 0;
    }

    if (serial > latest_touch_serial)
        latest_touch_serial = serial;

    touch_stamp_count += count;
    return count;
}

GPUBuffer *ArenaRangePool::GetGPUBuffer() const
{
    return buffer ? buffer->GetGPUBuffer() : nullptr;
}

} // namespace hgl::render::vulkan
