#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/core/AssetAdmissionGate.h>

#include <climits>
#include <cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{

class Buffer;
class GPUBuffer;
class Device;

/**
 * 连续区间分配器（ArenaRangePool）。
 *
 * 面向「整块分配、整块写入、整块退休」的不可变几何/Cluster 明细数据：
 * 仅维护按 offset 有序的空闲区间表与整段延迟退休队列，不建立逐行 active_bits /
 * idle_ids / last_touch_serials / pending_release_flags 等百万级逐行记账数组。
 *
 * 语义对应 ActiveRowPool 的区间接口：
 * - AcquireRange(count) 返回 [first, first+count) 连续区间；
 * - ReleaseRange(first, count, ready_epoch) 原子校验并整段归还（闸门未开时整段 pin）；
 * - CollectRecyclable 整段清零并归还空闲表（不拆成单行回收）。
 */
class ArenaRangePool
{
public:
    using RowID = uint32_t;
    static constexpr RowID InvalidRowID = ~RowID(0);
    static constexpr uint64_t UnknownTouchSerial = 0ull;

private:
    struct Span
    {
        uint32_t first = 0;
        uint32_t count = 0;
    };

    struct PendingRange
    {
        uint32_t    first      = 0;
        uint32_t    count      = 0;
        uint64_t    ready_epoch = 0;
        const void *owner      = nullptr;
    };

    Buffer *buffer       = nullptr;
    void   *cpu_base     = nullptr;
    uint64_t gpu_base    = 0;
    bool    host_backed  = false;
    ValueArray<uint8_t> host_storage;

    uint32_t ssbo_id      = 0;
    uint32_t row_bytes    = 0;
    uint32_t row_capacity = 0;
    uint32_t reserved_rows = 0;

    uint32_t watermark         = 0; // [0, watermark) 为曾经分配过的行；[reserved_rows, watermark) 中非空闲即占用
    uint32_t active_row_count  = 0; // 当前占用行数（含 pending 中的区间）
    uint32_t pending_row_count = 0; // 当前 pending_releases 中的行数

    ValueArray<Span>         free_spans;        // 按 first 升序、互不重叠
    ValueArray<PendingRange> pending_releases;  // 保序延迟退休队列

    AssetAdmissionGate *retire_gate = nullptr;
    uint64_t commit_reject_count = 0;
    uint64_t layout_version      = 0;
    uint64_t content_version     = 0;

    // 区间级保守触碰记账（无逐行数组）：整池最大值，保证不会低估任何范围的最后使用序号。
    uint64_t latest_touch_serial = UnknownTouchSerial;
    uint64_t touch_stamp_count   = 0;
    uint64_t touch_reject_count  = 0;

    bool IsInFreeSpan(const uint32_t id) const;
    bool RangeOverlapsFree(const uint32_t first, const uint32_t count) const;
    bool RangeOverlapsPending(const uint32_t first, const uint32_t count) const;
    bool IsAllocatedRange(const uint32_t first, const uint32_t count) const;
    bool IsReleasableRange(const uint32_t first, const uint32_t count) const;
    void AddFreeSpan(const uint32_t first, const uint32_t count);
    bool AddPendingRange(const uint32_t first, const uint32_t count,
                         const uint64_t ready_epoch, const void *owner);
    void ClearRangeBytes(const uint32_t first, const uint32_t count);

public:
    ArenaRangePool() = default;
    ~ArenaRangePool() { Reset(); }

    ArenaRangePool(const ArenaRangePool &) = delete;
    ArenaRangePool &operator=(const ArenaRangePool &) = delete;

    bool Create(Device *device,
                const AnsiString &name,
                uint32_t in_row_bytes,
                uint32_t in_capacity,
                uint32_t in_ssbo_id,
                uint32_t reserve_rows = 0,
                bool bda_align16 = false);

    bool CreateHostBacked(const AnsiString &name,
                          uint32_t in_row_bytes,
                          uint32_t in_capacity,
                          uint32_t in_ssbo_id,
                          uint32_t reserve_rows = 0);

    void Reset();

    bool IsReady() const
    {
        return cpu_base && row_bytes && row_capacity
            && (host_backed || (buffer && gpu_base));
    }

    template<typename T>
    bool MatchesRowSize() const { return row_bytes == sizeof(T); }

    RowID AcquireRange(uint32_t count);
    RowID AcquireRun(uint32_t count) { return AcquireRange(count); }

    bool ReleaseRange(RowID first, uint32_t count, uint64_t ready_epoch = UINT64_MAX);
    bool ReleaseRun(RowID first, uint32_t count, uint64_t ready_epoch = UINT64_MAX)
    {
        return ReleaseRange(first, count, ready_epoch);
    }

    bool ReleaseRangeByEvidence(RowID first, uint32_t count);
    bool ReleaseDeferred(RowID first, uint32_t count, uint64_t ready_epoch, const void *owner = nullptr);

    /**
     * 确证归还（sc-lease）：调用方必须已持有真实提交证据（用途台账确证收敛），
     * 或该区间从未对外暴露（构建期回滚）。原子校验 → 清零 → 整段归还空闲表，
     * 不询问退休闸门（证据即权威，关闭期 pin 不拦截确证归还）。
     * 任何校验失败整体拒绝、不产生部分副作用。
     */
    bool ReleaseRangeProven(RowID first, uint32_t count);

    uint32_t CollectRecyclable(uint64_t completed_epoch,
                               const void *owner = nullptr,
                               uint32_t max_rows = UINT32_MAX);

    /// 空闲行总数 / 最大连续空闲段（sc-lease 耗尽诊断与碎片度量）。
    uint32_t GetFreeRowCount() const;
    uint32_t GetMaxContiguousFree() const;

    bool IsActive(RowID id) const;
    bool IsRangeActive(RowID first, uint32_t count) const { return IsAllocatedRange(first, count); }
    bool IsPendingRelease(RowID id) const;

    bool CommitRange(RowID first, uint32_t count);
    bool CommitRun(RowID first, uint32_t count) { return CommitRange(first, count); }

    void *RowCPU(RowID id) const
    {
        return (cpu_base && row_bytes && id < row_capacity)
            ? static_cast<uint8_t *>(cpu_base) + size_t(id) * row_bytes
            : nullptr;
    }

    uint64_t RowGPU(RowID id) const
    {
        return (gpu_base && row_bytes && id < row_capacity)
            ? gpu_base + uint64_t(id) * row_bytes
            : 0;
    }

    void SetRetireGate(AssetAdmissionGate *gate) { retire_gate = gate; }
    AssetAdmissionGate *GetRetireGate() const { return retire_gate; }
    bool IsRetirePinning() const { return retire_gate && !retire_gate->IsGPURetireOpen(); }

    uint32_t StampRangeTouch(RowID first, uint32_t count, uint64_t serial);
    uint64_t GetRowTouchSerial(RowID id) const
    {
        return (IsActive(id) && latest_touch_serial != UnknownTouchSerial)
            ? latest_touch_serial
            : UnknownTouchSerial;
    }
    uint64_t GetTouchStampCount() const { return touch_stamp_count; }
    uint64_t GetTouchRejectCount() const { return touch_reject_count; }

    uint64_t GetCommitRejectCount() const { return commit_reject_count; }
    uint64_t GetLayoutVersion() const { return layout_version; }
    uint64_t GetContentVersion() const { return content_version; }
    uint32_t GetActiveCount() const { return active_row_count; }
    uint32_t GetReservedRowCount() const { return reserved_rows; }
    uint32_t GetPendingReleaseCount() const { return pending_row_count; }

    Buffer     *GetBuffer()      const { return buffer; }
    GPUBuffer  *GetGPUBuffer()   const;
    void       *GetCPUBase()     const { return cpu_base; }
    uint64_t    GetGPUBase()     const { return gpu_base; }
    uint32_t    GetSSBOId()      const { return ssbo_id; }
    uint32_t    GetRowBytes()    const { return row_bytes; }
    uint32_t    GetRowCapacity() const { return row_capacity; }
};

} // namespace hgl::render::vulkan
