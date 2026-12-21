#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>

#include <climits>
#include <cstdlib>
#include <cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{

bool ActiveRowPool::Create(Device *device,
                           const AnsiString &name,
                           const uint32_t in_row_bytes,
                           const uint32_t in_capacity,
                           const uint32_t in_ssbo_id,
                           const uint32_t reserve_rows,
                           const bool bda_align16)
{
    if (buffer)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] Create rejected: pool already created (name={})", name.c_str());
        return false;
    }

    if (!device || in_row_bytes == 0 || in_capacity == 0)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] Create rejected: device={:p} row_bytes={} capacity={}",
                  (void *)device, in_row_bytes, in_capacity);
        return false;
    }

    const VkDeviceSize buffer_bytes = VkDeviceSize(in_row_bytes) * in_capacity;

    BufferAutoDelete<Buffer> new_buffer(
        device->CreateArenaBuffer(name, buffer_bytes));
    if (!new_buffer)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] buffer allocation failed: name={} row_bytes={} capacity={}",
                  name.c_str(), in_row_bytes, in_capacity);
        return false;
    }

    auto *gpu_buffer = new_buffer->GetGPUBuffer();
    if (!gpu_buffer)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] buffer has no GPU buffer: name={}", name.c_str());
        return false;
    }

    const uint64_t addr = bda_align16
        ? device->GetBufferDeviceAddressAligned16(new_buffer->GetBuffer())
        : device->GetBufferDeviceAddress(new_buffer->GetBuffer());
    if (addr == 0)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] buffer has no device address: name={}", name.c_str());
        return false;
    }

    void *cpu = gpu_buffer->Map(0, buffer_bytes);
    if (!cpu)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] buffer mapping failed: name={}", name.c_str());
        return false;
    }

    memset(cpu, 0, static_cast<size_t>(buffer_bytes));
    gpu_buffer->MarkDirty(0, buffer_bytes);

    buffer       = new_buffer.Finish();
    cpu_base     = cpu;
    gpu_base     = addr;
    ssbo_id      = in_ssbo_id;
    row_bytes    = in_row_bytes;
    row_capacity = in_capacity;

    ids.Clear(true);
    pending_releases.Clear();
    pending_release_flags.Clear();
    pending_release_flags.Resize(static_cast<int>(in_capacity));
    if (void *flag_base = pending_release_flags.GetData())
        memset(flag_base, 0, static_cast<size_t>(in_capacity));

    // 触碰记账随行号空间一起建立，初值恒为「未知」。
    last_touch_serials.Clear();
    last_touch_serials.Resize(static_cast<int>(in_capacity));
    if (void *touch_base = last_touch_serials.GetData())
        memset(touch_base, 0, sizeof(uint64_t) * static_cast<size_t>(in_capacity));
    touched_row_count = 0;

    // 预留行（从 0 起）：直接占住行号，永不进入 Idle —— 典型用途 = 行 0 恒为零行。
    reserved_rows = (reserve_rows < in_capacity) ? reserve_rows : in_capacity;
    for (uint32_t i = 0; i < reserved_rows; ++i)
    {
        int reserved_id = -1;
        if (ids.CreateActive(&reserved_id) != 1)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] reserve row failed: name={} i={}", name.c_str(), i);
            Reset();
            return false;
        }
    }

    return true;
}

bool ActiveRowPool::CreateHostBacked(const AnsiString &name,
                                     const uint32_t in_row_bytes,
                                     const uint32_t in_capacity,
                                     const uint32_t in_ssbo_id,
                                     const uint32_t reserve_rows)
{
    if (buffer || host_backed)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] CreateHostBacked rejected: pool already created (name={})", name.c_str());
        return false;
    }

    if (in_row_bytes == 0 || in_capacity == 0)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] CreateHostBacked rejected: row_bytes={} capacity={}",
                  in_row_bytes, in_capacity);
        return false;
    }

    const uint64_t buffer_bytes = uint64_t(in_row_bytes) * in_capacity;
    if (buffer_bytes > uint64_t(INT_MAX))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] CreateHostBacked rejected: bytes exceed host array (name={})", name.c_str());
        return false;
    }

    if (!host_storage.Resize(static_cast<int>(buffer_bytes)))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] host storage allocation failed: name={} bytes={}",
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

    ids.Clear(true);
    pending_releases.Clear();
    pending_release_flags.Clear();
    pending_release_flags.Resize(static_cast<int>(in_capacity));
    if (void *flag_base = pending_release_flags.GetData())
        memset(flag_base, 0, static_cast<size_t>(in_capacity));

    last_touch_serials.Clear();
    last_touch_serials.Resize(static_cast<int>(in_capacity));
    if (void *touch_base = last_touch_serials.GetData())
        memset(touch_base, 0, sizeof(uint64_t) * static_cast<size_t>(in_capacity));
    touched_row_count = 0;

    reserved_rows = (reserve_rows < in_capacity) ? reserve_rows : in_capacity;
    for (uint32_t i = 0; i < reserved_rows; ++i)
    {
        int reserved_id = -1;
        if (ids.CreateActive(&reserved_id) != 1)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] host-backed reserve row failed: name={} i={}", name.c_str(), i);
            Reset();
            return false;
        }
    }

    return true;
}

void ActiveRowPool::Reset()
{
    ids.Clear(true);
    pending_releases.Clear();
    pending_release_flags.Clear();
    reserved_rows = 0;

    // 行号空间被抹掉 ⇒ 记账一并作废（新池的行号可能重合，但归属是全新的）。
    last_touch_serials.Clear();
    touched_row_count = 0;

    if (buffer)
    {
        auto *gpu_buffer = buffer->GetGPUBuffer();
        if (cpu_base && gpu_buffer)
            gpu_buffer->Unmap();

        BufferLifecycleAccess::Destroy(buffer); buffer=nullptr;
    }

    buffer       = nullptr;
    cpu_base     = nullptr;
    gpu_base     = 0;
    host_backed  = false;
    host_storage.Clear();
    ssbo_id      = 0;
    row_bytes    = 0;
    row_capacity = 0;

    // 行号空间与内容都被抹掉 ⇒ 两个代数都要前进，避免消费者把「重建后的池」
    // 当成「和上一帧一样」。
    ++layout_version;
    ++content_version;
}

bool ActiveRowPool::ActivateAllRows()
{
    if (!IsReady())
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ActivateAllRows failed: pool not ready (ssbo_id={})", ssbo_id);
        return false;
    }

    if (ids.GetHistoryMaxId() != 0)
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ActivateAllRows: 行号空间非空 (ssbo_id={} watermark={})",
                  ssbo_id, ids.GetHistoryMaxId());
        return false;
    }

    if (ids.CreateActive(static_cast<int>(row_capacity)) != static_cast<int>(row_capacity))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ActivateAllRows failed: CreateActive(count={} ssbo_id={})",
                  row_capacity, ssbo_id);
        return false;
    }

    // 上方契约要求行号空间为空（新建池），此时触碰记账恒为「未知」，无需逐行作废。
    ++layout_version;
    return true;
}

ActiveRowPool::RowID ActiveRowPool::Acquire()
{
    if (!IsReady())
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] Acquire failed: pool not ready (ssbo_id={})", ssbo_id);
        return InvalidRowID;
    }

    if (row_capacity > static_cast<uint32_t>(INT_MAX))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] Acquire rejected invalid capacity: ssbo_id={} capacity={}",
                  ssbo_id, row_capacity);
        return InvalidRowID;
    }

    int id = -1;
    if (ids.HasIdleID())
    {
        id = ids.GetIdle();
    }
    else
    {
        if (ids.GetHistoryMaxId() >= static_cast<int>(row_capacity))
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] Acquire exceeded capacity: ssbo_id={} capacity={}",
                      ssbo_id, row_capacity);
            return InvalidRowID;
        }

        if (ids.CreateActive(&id) != 1)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] Acquire failed: ssbo_id={}", ssbo_id);
            return InvalidRowID;
        }
    }

    if (id < 0 || static_cast<uint32_t>(id) >= row_capacity)
    {
        if (id >= 0 && ids.IsActive(id))
            ids.Release(&id);

        MLogErrorF(Vulkan,"[ActiveRowPool] Acquire produced an invalid ID: ssbo_id={} id={} capacity={}",
                  ssbo_id, id, row_capacity);
        return InvalidRowID;
    }

    // 新占用者不得继承上一任的过期记账（过期小值 ⇒ 提前判静默 ⇒ UAF 方向）。
    ClearRowTouch(static_cast<RowID>(id));

    ++layout_version;   // 行归属改变
    return static_cast<RowID>(id);
}

bool ActiveRowPool::Release(const RowID id, const uint64_t ready_epoch)
{
    if (id == InvalidRowID
     || id > static_cast<RowID>(INT_MAX)
     || !ids.IsActive(static_cast<int>(id)))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] Release rejected inactive ID: ssbo_id={} id={}",
                  ssbo_id, id);
        return false;
    }

    // 预留行（行 0 等哨兵）永不参与分配，也不得被归还；放回 Idle 会被再发放。
    if (id < static_cast<RowID>(reserved_rows))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] Release rejected reserved row: ssbo_id={} id={} reserved={}",
                  ssbo_id, id, reserved_rows);
        return false;
    }

    // 有界退休（R5-c）：调用方按提交时钟算出了「最早可回收」的阈值 ⇒ 直接进延迟队列，
    // 与闸门是否已开无关。回收仍只发生在 CollectRecyclable，由 completed_epoch 与
    // ready_epoch 的比较决定 —— 阈值不可信时行照样留在池里（安全侧不变）。
    if (UINT64_MAX != ready_epoch)
    {
        if (nullptr == retire_gate)
        {
            // 没有闸门就没有认领这批 pin 的回收域，登记进去等于永久泄漏：
            // 明确报错而不是假装受理。
            MLogErrorF(Vulkan,"[ActiveRowPool] Release rejected bounded epoch without retire gate: ssbo_id={} id={}",
                      ssbo_id, id);
            return false;
        }

        if (IsPendingRelease(id))
            return true;                       // 已挂起，幂等（保留首次登记的阈值）

        return ReleaseDeferred(id, ready_epoch, retire_gate);
    }

    // 退休 pin：闸门关闭 ⇒ 无法证明 GPU 不再引用该行，行号保持占用并转入延迟回收队列，
    // 由持有闸门的注册表在证明静默后统一 CollectRecyclable(UINT64_MAX, nullptr, gate)。
    if (IsRetirePinning())
    {
        if (IsPendingRelease(id))
            return true;                       // 已 pin，幂等

        if (!ReleaseDeferred(id, UINT64_MAX, retire_gate))
            return false;

        retire_gate->NoteRetireRefusal("ActiveRowPool::Release");
        return true;                           // 「归还已受理」，非「已可复用」
    }

    const int raw_id = static_cast<int>(id);

    if (ids.Release(&raw_id) != 1)
        return false;

    // 立即归还（未 pin）= 该行不再有任何可依据的触碰史；pin 路径保留记账供退休点取用。
    ClearRowTouch(id);

    ++layout_version;   // 行归还后可能被他人复用，行号→归属映射已变
    return true;
}

ActiveRowPool::RowID ActiveRowPool::AcquireRun(const uint32_t count)
{
    if (!IsReady())
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] AcquireRun failed: pool not ready (ssbo_id={})", ssbo_id);
        return InvalidRowID;
    }

    if (count == 0 || count > row_capacity || row_capacity > static_cast<uint32_t>(INT_MAX))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] AcquireRun rejected: ssbo_id={} count={} capacity={}",
                  ssbo_id, count, row_capacity);
        return InvalidRowID;
    }

    const int idle_count = ids.GetIdleCount();
    if (idle_count >= static_cast<int>(count))
    {
        ValueArray<int> idle;
        idle.Resize(idle_count);
        if (!ids.Get(idle.GetData(), idle_count))
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] AcquireRun could not acquire idle rows: ssbo_id={}", ssbo_id);
            return InvalidRowID;
        }
        qsort(idle.GetData(), size_t(idle_count), sizeof(int),
              [](const void *a, const void *b) -> int
              {
                  const int lhs = *static_cast<const int *>(a);
                  const int rhs = *static_cast<const int *>(b);
                  return (lhs > rhs) - (lhs < rhs);
              });
        int first = -1;
        uint32_t length = 0;
        for (int i = 0; i < idle_count; ++i)
        {
            length = i && idle[i] == idle[i - 1] + 1 ? length + 1u : 1u;
            if (length == count)
            {
                first = i + 1 - int(count);
                break;
            }
        }
        const int before = first < 0 ? idle_count : first;
        const int after = first < 0 ? idle_count : first + int(count);
        if (before)
            ids.Release(idle.GetData(), before);
        if (after < idle_count)
            ids.Release(idle.GetData() + after, idle_count - after);
        if (first >= 0)
        {
            const RowID run = static_cast<RowID>(idle[first]);
            for (uint32_t i = 0; i < count; ++i)
                ClearRowTouch(run + i);   // 复用行同样作废旧记账

            ++layout_version;
            return run;
        }
    }

    // No sufficiently large free run: allocate a fresh contiguous range.
    const int64_t watermark = static_cast<int64_t>(ids.GetHistoryMaxId());
    if (watermark + static_cast<int64_t>(count) > static_cast<int64_t>(row_capacity))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] AcquireRun exceeded capacity: ssbo_id={} watermark={} count={} capacity={}",
                  ssbo_id, static_cast<long long>(watermark), count, row_capacity);
        return InvalidRowID;
    }

    const RowID first = static_cast<RowID>(watermark);

    if (ids.CreateActive(static_cast<int>(count)) != static_cast<int>(count))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] AcquireRun failed: CreateActive(ssbo_id={} first={} count={})",
                  ssbo_id, static_cast<uint32_t>(first), count);
        return InvalidRowID;
    }

    for (uint32_t i = 0; i < count; ++i)
        ClearRowTouch(first + i);

    ++layout_version;   // 整段新行号进入占用
    return first;
}

bool ActiveRowPool::ReleaseRun(const RowID first, const uint32_t count, const uint64_t ready_epoch)
{
    if (count == 0
     || first == InvalidRowID
     || static_cast<uint64_t>(first) + count > static_cast<uint64_t>(row_capacity))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseRun rejected: ssbo_id={} first={} count={} capacity={}",
                  ssbo_id, static_cast<uint32_t>(first), count, row_capacity);
        return false;
    }

    // 预留行永不参与分配，也不允许被归还：行 0 这类哨兵一旦进入 Idle，
    // 下一次 Acquire/AcquireRun 就会把它发给普通消费者，哨兵语义当场失效。
    if (first < static_cast<RowID>(reserved_rows))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseRun rejected reserved range: ssbo_id={} first={} count={} reserved={}",
                  ssbo_id, static_cast<uint32_t>(first), count, reserved_rows);
        return false;
    }

    // 原子性：**先整体校验、再变更**。区间里任何一行越界、非活跃或已挂起延迟
    // 回收，都整段拒绝；旧实现逐行释放，遇到坏行时已经把前面的行放回 Idle，
    // 却仍返回 false —— 调用方看到失败，行号却已经被别人拿走。
    for (uint32_t i = 0; i < count; ++i)
    {
        const RowID id = first + i;

        if (id > static_cast<RowID>(INT_MAX)
         || !ids.IsActive(static_cast<int>(id))
         || IsPendingRelease(id))
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseRun rejected range with unusable row: ssbo_id={} first={} count={} bad_row={}",
                      ssbo_id, static_cast<uint32_t>(first), count, static_cast<uint32_t>(id));
            return false;
        }
    }

    // 有界退休（R5-c）：逐行进延迟队列，阈值由调用方给出（口径见单行 Release）。
    if (UINT64_MAX != ready_epoch)
    {
        if (nullptr == retire_gate)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseRun rejected bounded epoch without retire gate: ssbo_id={} first={} count={}",
                      ssbo_id, static_cast<uint32_t>(first), count);
            return false;
        }

        uint32_t deferred = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const RowID id = first + i;
            if (id > static_cast<RowID>(INT_MAX))
                break;

            if (IsPendingRelease(id))
            {
                ++deferred;
                continue;
            }

            if (ReleaseDeferred(id, ready_epoch, retire_gate))
                ++deferred;
        }

        // 有界回收是**合法排期**，不是退休拒绝 ⇒ 不计 NoteRetireRefusal。
        return deferred == count;
    }

    // 退休 pin：逐行转入延迟回收（已 pin 的行按受理计），语义与 Release 一致。
    if (IsRetirePinning())
    {
        uint32_t pinned = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const RowID id = first + i;
            if (id > static_cast<RowID>(INT_MAX))
                break;

            if (IsPendingRelease(id))
            {
                ++pinned;
                continue;
            }

            if (ReleaseDeferred(id, UINT64_MAX, retire_gate))
                ++pinned;
        }

        if (pinned == count)
            retire_gate->NoteRetireRefusal("ActiveRowPool::ReleaseRun");

        return pinned == count;
    }

    if (first > static_cast<RowID>(INT_MAX)
     || count > static_cast<uint32_t>(INT_MAX))
        return false;

    if (ids.IsRangeActive(static_cast<int>(first), static_cast<int>(count)))
    {
        const int released = ids.ReleaseRange(static_cast<int>(first), static_cast<int>(count));
        if (released == static_cast<int>(count))
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                const RowID id = first + i;
                ClearRowTouch(id);   // 与 Release 单行路径同规格
            }

            ++layout_version;   // 只有整段归还成功才算布图变更
            return true;
        }
    }

    // 混合有效性区间：只有原本 Active 的行被归还，只为它们清记账；保持旧路径的部分归还语义。
    uint32_t released = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const RowID id = first + i;
        if (ids.ReleaseRange(static_cast<int>(id), 1) == 1)
        {
            ++released;
            ClearRowTouch(id);
        }
    }

    return released == count;
}

bool ActiveRowPool::ReleaseByEvidence(const RowID id)
{
    const uint64_t touch = GetRowTouchSerial(id);

    // 无证据 ⇒ 维持旧语义（pin 模式转 pin / 否则立即归还），绝不猜测阈值。
    return Release(id, touch == UnknownTouchSerial ? UINT64_MAX : touch);
}

bool ActiveRowPool::ReleaseRunByEvidence(const RowID first, const uint32_t count)
{
    if (count == 0)
        return false;

    // 越界/编号溢出交给 ReleaseRun 统一拒绝并出声，避免两处校验口径漂移。
    if (first > static_cast<RowID>(INT_MAX)
     || static_cast<uint64_t>(first) + count > static_cast<uint64_t>(row_capacity))
        return ReleaseRun(first, count, UINT64_MAX);

    uint64_t ready_epoch = 0;

    for (uint32_t i = 0; i < count; ++i)
    {
        const uint64_t touch = GetRowTouchSerial(first + i);

        // 区间里只要有一行没证据，整段就没有「可证明静默」这回事。
        if (touch == UnknownTouchSerial)
            return ReleaseRun(first, count, UINT64_MAX);

        if (touch > ready_epoch)
            ready_epoch = touch;
    }

    return ReleaseRun(first, count, ready_epoch);
}

bool ActiveRowPool::CommitRun(const RowID first, const uint32_t count)
{
    auto *gpu_buffer = GetGPUBuffer();

    if ((!gpu_buffer && !host_backed)
     || count == 0
     || first == InvalidRowID
     || static_cast<uint64_t>(first) + count > static_cast<uint64_t>(row_capacity))
    {
        ++commit_reject_count;

        MLogErrorF(Vulkan,"[ActiveRowPool] CommitRun rejected invalid range: ssbo_id={} first={} count={} capacity={}",
                  ssbo_id, static_cast<uint32_t>(first), count, row_capacity);
        return false;
    }

    bool all_active = true;
    if (ids.GetIdleCount() == 0)
    {
        all_active = (static_cast<int64_t>(first) + count <= static_cast<int64_t>(ids.GetHistoryMaxId()));
    }
    else if (first > static_cast<RowID>(INT_MAX)
          || count > static_cast<uint32_t>(INT_MAX))
    {
        all_active = false;
    }
    else
    {
        all_active = ids.IsRangeActive(static_cast<int>(first), static_cast<int>(count));
    }

    if (!all_active)
    {
        ++commit_reject_count;

        MLogErrorF(Vulkan,"[ActiveRowPool] CommitRun rejected inactive row: ssbo_id={} (first={} count={})",
                  ssbo_id, static_cast<uint32_t>(first), count);
        return false;
    }

    if (gpu_buffer)
        gpu_buffer->MarkDirty(VkDeviceSize(first) * row_bytes, VkDeviceSize(count) * row_bytes);
    ++content_version;   // 行字节已变，但归属不变
    return true;
}

bool ActiveRowPool::IsActive(const RowID id) const
{
    return id != InvalidRowID
        && id <= static_cast<RowID>(INT_MAX)
        && ids.IsActive(static_cast<int>(id));
}

bool ActiveRowPool::CommitRow(const RowID id)
{
    auto *gpu_buffer = GetGPUBuffer();
    if ((!gpu_buffer && !host_backed)
     || id >= row_capacity
     || !IsActive(id))
    {
        ++commit_reject_count;

        MLogErrorF(Vulkan,"[ActiveRowPool] CommitRow rejected invalid row: ssbo_id={} id={}",
                  ssbo_id, id);
        return false;
    }

    if (gpu_buffer)
        gpu_buffer->MarkDirty(VkDeviceSize(id) * row_bytes, row_bytes);
    ++content_version;   // 行字节已变，但归属不变
    return true;
}

// ---- 行触碰记账（R5-b）----

void ActiveRowPool::ClearRowTouch(const RowID id)
{
    if (id == InvalidRowID
     || id > static_cast<RowID>(INT_MAX)
     || static_cast<int>(id) >= last_touch_serials.GetCount())
    {
        return;
    }

    uint64_t &slot = last_touch_serials[static_cast<int>(id)];
    if (slot != UnknownTouchSerial)
    {
        slot = UnknownTouchSerial;
        if (touched_row_count > 0u)
            --touched_row_count;
    }
}

bool ActiveRowPool::NoteRowTouch(const RowID id, const uint64_t serial)
{
    if (serial == UnknownTouchSerial)
    {
        // 调用方拿不到有效提交序号（例如本帧之前从未提交）：不得写成「第 0 帧已静默」。
        ++touch_reject_count;
        if (touch_reject_count == 1ull)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] NoteRowTouch rejected unknown serial: ssbo_id={} id={}",
                      ssbo_id, id);
        }
        return false;
    }

    if (id == InvalidRowID
     || id > static_cast<RowID>(INT_MAX)
     || static_cast<int>(id) >= last_touch_serials.GetCount())
    {
        ++touch_reject_count;
        if (touch_reject_count == 1ull)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] NoteRowTouch rejected out-of-range row: ssbo_id={} id={} count={}",
                      ssbo_id, id, last_touch_serials.GetCount());
        }
        return false;
    }

    uint64_t &slot = last_touch_serials[static_cast<int>(id)];

    if (slot == UnknownTouchSerial)
    {
        slot = serial;
        ++touched_row_count;
    }
    else if (serial > slot)
    {
        slot = serial;   // 只前进不回退：回退等于「提前判定 GPU 已静默」
    }

    ++touch_stamp_count;
    return true;
}

uint32_t ActiveRowPool::StampRangeTouch(const RowID first, const uint32_t count, const uint64_t serial)
{
    if (count == 0u)
        return 0u;

    // 整段预检：未建池（capacity=0）/ 越界 / 越过可索引上界 / 未知序号
    // ⇒ 一次性拒绝，绝不半段生效（可索引上界 = INT_MAX，与 NoteRowTouch 一致；
    //   否则尾部区间会「部分记账」并把静默区间当成已证明完成）。
    const uint64_t end = static_cast<uint64_t>(static_cast<uint32_t>(first)) + static_cast<uint64_t>(count);
    if (serial == UnknownTouchSerial
     || first == InvalidRowID
     || first > static_cast<RowID>(INT_MAX)
     || end > static_cast<uint64_t>(row_capacity)
     || end > static_cast<uint64_t>(INT_MAX) + 1ull)
    {
        ++touch_reject_count;
        if (touch_reject_count == 1ull)
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] StampRangeTouch rejected: ssbo_id={} first={} count={} capacity={} serial={}",
                      ssbo_id, static_cast<uint32_t>(first), count, row_capacity,
                      static_cast<unsigned long long>(serial));
        }
        return 0u;
    }

    uint32_t stamped = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (NoteRowTouch(first + i, serial))
            ++stamped;
    }

    return stamped;
}

bool ActiveRowPool::ReleaseDeferred(const RowID id, const uint64_t ready_epoch, const void *owner)
{
    if (!IsActive(id))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseDeferred rejected inactive ID: ssbo_id={} id={}",
                  ssbo_id, id);
        return false;
    }

    // 预留行不允许进入延迟回收：回收后同样会被再发放。
    if (id < static_cast<RowID>(reserved_rows))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseDeferred rejected reserved row: ssbo_id={} id={} reserved={}",
                  ssbo_id, id, reserved_rows);
        return false;
    }

    if (IsPendingRelease(id))
    {
        MLogErrorF(Vulkan,"[ActiveRowPool] ReleaseDeferred rejected duplicated ID: ssbo_id={} id={}",
                  ssbo_id, id);
        return false;
    }

    MarkPendingRelease(id);
    pending_releases.Add(PendingRelease{id, ready_epoch, owner});
    return true;
}

uint32_t ActiveRowPool::CollectRecyclable(const uint64_t completed_epoch,
                                          ValueArray<RowID> *out_recycled, const void *owner,
                                          const uint32_t max_rows)
{
    uint32_t collected = 0;

    for (int i = 0; i < pending_releases.GetCount();)
    {
        if (collected >= max_rows)
            break;                          //成本护栏：剩下的留到下一帧

        const PendingRelease pending = pending_releases[i];
        if (pending.owner != owner || pending.ready_epoch > completed_epoch)
        {
            ++i;
            continue;
        }

        if (void *row = RowCPU(pending.row_id))
            memset(row, 0, row_bytes);      // 复用前清零（字节行：避免残留旧内容）

        const int raw_id = static_cast<int>(pending.row_id);
        if (ids.Release(&raw_id) == 1)
        {
            ++collected;
            ClearRowTouch(pending.row_id);   // 回收生效 = 记账到此为止

            // R5-d：回收 = 行内容与行归属**同时**改变。任何按代数缓存本池派生数据
            // （如 TemplateFactCache 的 slot_geometry）的消费者必须看到这两个代数发生变化，
            // 否则「行被清零后复用」这一形态会绕过它的失效判据。
            // 有界退休让这件事在运行期真的会发生（此前只在关闭期，没有消费者还活着）。
            ++content_version;
            ++layout_version;

            if (out_recycled)
                out_recycled->Add(pending.row_id);
        }
        else
        {
            MLogErrorF(Vulkan,"[ActiveRowPool] CollectRecyclable failed to release: ssbo_id={} id={}",
                      ssbo_id, pending.row_id);
        }

        ClearPendingReleaseFlag(pending.row_id);

        // 保序删除：队列顺序即登记顺序，DeleteSwap 会打乱 epoch 语义与段序契约。
        pending_releases.Delete(i);
    }

    return collected;
}

GPUBuffer *ActiveRowPool::GetGPUBuffer() const
{
    return buffer ? buffer->GetGPUBuffer() : nullptr;
}

} // namespace hgl::render::vulkan
