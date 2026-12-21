#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/contracts/AssetAdmissionGate.h>

#include <climits>
#include <cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{

class Buffer;
class GPUBuffer;
class Device;

/**
 * 行池专用的行号空间。
 *
 * 语义与 ActiveIDManager 的 active/idle 集合一致（新号从水位连续发放、空闲复用 FIFO），
 * 但用位图 + 顺序空闲队列代替逐行 btree_set 插入/删除：Meshlet 明细池一次申请/归还
 * 数十万到百万行时，逐行树操作会把加载与关闭拖到秒级。
 */
class ActiveRowIdSpace
{
    ValueArray<uint64_t> active_bits;
    ValueArray<int>      idle_ids;
    int idle_head    = 0;
    int id_count     = 0;
    int active_count = 0;

    void EnsureBits(const int count)
    {
        if (count <= 0)
            return;

        const int words = (count + 63) >> 6;
        const int old_words = active_bits.GetCount();

        if (words <= old_words)
            return;

        active_bits.Resize(words);
        uint64_t *bits = active_bits.GetData();
        if (!bits)
            return;

        for (int i = old_words; i < words; ++i)
            bits[i] = 0;
    }

    void SetActiveRange(const int start, const int end)
    {
        if (start >= end)
            return;

        EnsureBits(end);

        uint64_t *bits = active_bits.GetData();
        if (!bits)
            return;

        const int first_word = start >> 6;
        const int last_word  = (end - 1) >> 6;
        const int start_bit  = start & 63;
        const int end_bit    = end & 63;

        if (first_word == last_word)
        {
            const int n = end - start;
            const uint64_t mask = (n == 64 ? ~0ull : ((1ull << n) - 1ull)) << start_bit;
            bits[first_word] |= mask;
            return;
        }

        bits[first_word] |= (~0ull << start_bit);
        for (int w = first_word + 1; w < last_word; ++w)
            bits[w] = ~0ull;

        const uint64_t tail_mask = (end_bit == 0) ? ~0ull : ((1ull << end_bit) - 1ull);
        bits[last_word] |= tail_mask;
    }

    void CompactIdle()
    {
        if (idle_head >= idle_ids.GetCount())
        {
            idle_ids.Clear();
            idle_head = 0;
            return;
        }

        if (idle_head <= 1024 || idle_head * 2 < idle_ids.GetCount())
            return;

        const int remaining = idle_ids.GetCount() - idle_head;
        int *data = idle_ids.GetData();
        if (data)
        {
            for (int i = 0; i < remaining; ++i)
                data[i] = data[idle_head + i];
        }
        idle_ids.Resize(remaining);
        idle_head = 0;
    }

    bool TestActiveBit(const int id) const
    {
        if (id < 0 || id >= id_count)
            return false;

        const int word = id >> 6;
        if (word >= active_bits.GetCount())
            return false;

        return ((active_bits[word] >> (id & 63)) & 1ull) != 0;
    }

    void SetActiveBit(const int id)
    {
        EnsureBits(id + 1);
        uint64_t *bits = active_bits.GetData();
        if (bits)
            bits[id >> 6] |= (1ull << (id & 63));
    }

    void ClearActiveBit(const int id)
    {
        const int word = id >> 6;
        if (word >= active_bits.GetCount())
            return;

        uint64_t *bits = active_bits.GetData();
        if (bits)
            bits[word] &= ~(1ull << (id & 63));
    }

public:
    ActiveRowIdSpace() = default;
    ~ActiveRowIdSpace() = default;

    ActiveRowIdSpace(const ActiveRowIdSpace &) = delete;
    ActiveRowIdSpace &operator=(const ActiveRowIdSpace &) = delete;

    int GetActiveCount() const { return active_count; }
    int GetIdleCount() const
    {
        const int count = idle_ids.GetCount() - idle_head;
        return count > 0 ? count : 0;
    }
    int GetTotalCount() const { return active_count + GetIdleCount(); }
    int GetHistoryMaxId() const { return id_count; }

    int GetRemainingCapacity() const
    {
        if (id_count >= INT_MAX)
            return 0;
        return INT_MAX - id_count;
    }

    bool HasIdleID() const { return idle_head < idle_ids.GetCount(); }
    bool IsActive(const int id) const { return TestActiveBit(id); }
    bool IsValid(const int id) const { return id >= 0 && id < id_count; }

    bool IsRangeActive(const int first, const int count) const
    {
        if (first < 0 || count <= 0)
            return false;

        const int64_t end = static_cast<int64_t>(first) + static_cast<int64_t>(count);
        if (end > static_cast<int64_t>(id_count))
            return false;

        const int words = (static_cast<int>(end) + 63) >> 6;
        if (words > active_bits.GetCount())
            return false;

        int v = first;
        int remaining = count;
        while (remaining > 0)
        {
            const int word_index = v >> 6;
            const int bit = v & 63;
            int take = 64 - bit;
            if (take > remaining)
                take = remaining;

            const uint64_t mask = (take == 64 ? ~0ull : ((1ull << take) - 1ull)) << bit;
            if ((active_bits[word_index] & mask) != mask)
                return false;

            v += take;
            remaining -= take;
        }

        return true;
    }

    void Clear(const bool reset_counter = false)
    {
        active_bits.Clear();
        idle_ids.Clear();
        idle_head = 0;
        active_count = 0;
        if (reset_counter)
            id_count = 0;
    }

    int CreateActive(int *id, const int count = 1)
    {
        if (!id || count <= 0 || count > GetRemainingCapacity())
            return 0;

        const int start = id_count;
        SetActiveRange(start, start + count);
        id_count = start + count;
        active_count += count;

        for (int i = 0; i < count; ++i)
            id[i] = start + i;

        return count;
    }

    int CreateActive(const int count = 1)
    {
        if (count <= 0 || count > GetRemainingCapacity())
            return 0;

        const int start = id_count;
        SetActiveRange(start, start + count);
        id_count = start + count;
        active_count += count;
        return count;
    }

    bool Get(int *id, const int count = 1)
    {
        if (!id || count <= 0 || GetIdleCount() < count)
            return false;

        EnsureBits(id_count);

        for (int i = 0; i < count; ++i)
        {
            const int v = idle_ids[idle_head++];
            SetActiveBit(v);
            ++active_count;
            id[i] = v;
        }

        CompactIdle();
        return true;
    }

    int GetIdle()
    {
        int id = -1;
        return Get(&id, 1) ? id : -1;
    }

    int Release(const int *id, const int count = 1)
    {
        if (!id || count <= 0)
            return 0;

        int result = 0;
        for (int i = 0; i < count; ++i)
        {
            const int v = id[i];
            if (!TestActiveBit(v))
                continue;

            ClearActiveBit(v);
            if (active_count > 0)
                --active_count;
            idle_ids.Add(v);
            ++result;
        }

        return result;
    }

    int ReleaseRange(const int first, const int count)
    {
        if (first < 0 || count <= 0 || first >= id_count)
            return 0;

        int64_t end = static_cast<int64_t>(first) + static_cast<int64_t>(count);
        if (end > static_cast<int64_t>(id_count))
            end = static_cast<int64_t>(id_count);

        idle_ids.Reserve(GetIdleCount() + static_cast<int>(end - first));

        uint64_t *bits = active_bits.GetData();
        if (!bits)
            return 0;

        int result = 0;
        for (int v = first; v < static_cast<int>(end); ++v)
        {
            const int word = v >> 6;
            if (word >= active_bits.GetCount())
                break;

            const uint64_t mask = 1ull << (v & 63);
            if ((bits[word] & mask) == 0)
                continue;

            bits[word] &= ~mask;
            if (active_count > 0)
                --active_count;
            idle_ids.Add(v);
            ++result;
        }

        return result;
    }
};

/**
 * ActiveRowPool —— 「一种数据类型的行池」通用件（类型擦除）。
 *
 * 包含原则：Buffer 创建与 BufferView 创建分离。
 *   1. 创建期：只按 (行距, 容量) 建 Buffer（HOST_VISIBLE 直写 + BDA 寻址），
 *      **类型 T 在此不出现** —— 故可放进数组按枚举/键遍历创建；
 *   2. 使用期：由 ActiveRowView 把视图关联到本池，按行字节访问（需要结构体时在使用点强转）。
 *
 * 池持有：Buffer + 元数据（CPU/GPU 基址、行距、容量、ssbo_id）+ 行号空间（ActiveIDManager）。
 * 池【不持有】任何视图；行号生命周期 = Acquire/Release。
 *
 * 复用面：材质字段行池、纹理引用行池、L2W/UBO 行池等「固定容量缓冲 + 行号」场景。
 */
class ActiveRowPool
{
public:
    using RowID = uint32_t;
    static constexpr RowID InvalidRowID = ~RowID(0);

protected:

    Buffer *buffer       = nullptr;
    void         *cpu_base     = nullptr;   ///< 持久映射的宿主基址（行直写）
    uint64_t      gpu_base     = 0;         ///< 设备地址基址（shader 侧 BDA 寻址）

    // ── 离屏测试支点（CreateHostBacked）─────────────────────────────────────
    // 无 VkDevice 时用 CPU 宿主字节存储承载行内容；行生命周期 / 身份 / 延迟退休 /
    // 收割逻辑与真机**完全同源**（同一套 ids / pending_releases / ReleaseDeferred /
    // CollectRecyclable）。仅 CommitRow/CommitRun 跳过 MarkDirty（无 GPU 缓冲）。
    bool                host_backed = false;
    ValueArray<uint8_t> host_storage;
    uint32_t      ssbo_id      = 0;
    uint32_t      row_bytes    = 0;
    uint32_t      row_capacity = 0;
    uint32_t      reserved_rows = 0;        ///< 创建期预留行数（如 行0=零行），不参与分配
    ActiveRowIdSpace ids;                   ///< 行号空间（位图 + FIFO 复用；上限 = row_capacity）

    /**
     * @brief 退休闸门（非拥有，可选）。R4-pre-b。
     *
     * 挂上后，`Release` / `ReleaseRun` 在闸门「GPU 退休未开闸」期间**不再立即归还行号**，
     * 而是转成 pin（`ReleaseDeferred(id, UINT64_MAX, gate)`）：行保持 Active、
     * 不会被别人抢走，直到某个**已证明 GPU 静默**的调用点用同一 owner 调
     * `CollectRecyclable(UINT64_MAX, nullptr, gate)` 才真正清零回收。
     *
     * ready_epoch 固定用 UINT64_MAX：这些归还点（几何析构、租约析构、回滚）本身
     * 拿不到可靠的「已成功提交」计数，也无法证明设备静默 —— 用帧号是 F1/B-1 的
     * 原缺陷口径，宁可不回收也不能假回收。开闸点由持有闸门的注册表/关闭流程决定。
     *
     * 不挂闸门（默认 nullptr）时行为与本特性引入前完全一致，故材质/纹理等
     * 世界级行池不受影响。
     */
    AssetAdmissionGate *retire_gate = nullptr;
    uint64_t      commit_reject_count = 0;  ///< CommitRow 被拒次数（越界/行未 Active）；契约用，正常恒为 0

    /**
     * @brief 行**占用**代数：任何 `Acquire/AcquireRun/Release/ReleaseRun/Reset/ActivateAllRows`
     *        成功改变「哪一行归谁」时自增。
     *
     * 语义是「行号空间布图变了」⇒ 所有以行号为键的缓存（材质批、模板键、图元→行映射）
     * 都可能失效。**不**在 `CommitRow` 时自增：提交只改字节，不改归属。
     *
     * 用途：`hgl::ecs::PrimitiveTopologyLedger` 轮询它来覆盖那些无法逐点加固写入口的
     * 全局池（模板池、部件池、材质行…）。它是**诊断/失效信号**，不参与分配决策，
     * 回绕在 2^64 次操作之后，实际不可能发生。
     */
    uint64_t      layout_version = 0;

    /**
     * @brief 行**内容**代数：任何 `CommitRow/CommitRun/ActivateAllRows` 成功标脏时自增。
     *
     * 语义是「同一行的字节变了」⇒ 拓扑（键、容量、桶划分）可复用，但必须重新发布/重传。
     * 与 `layout_version` 分开记，是为了让消费者区分「要重建批」和「只要重发事实」。
     */
    uint64_t      content_version = 0;

    /**
     * @brief 行「最后触碰提交序号」记账（R5-b）。长度 = row_capacity，下标 = RowID。
     *
     * `UnknownTouchSerial`（0）= **没有证据**；非 0 = 「该行最近一次被写/被引用时，
     * 主图形队列的『已成功提交』序号至少是这个值」。
     *
     * 为什么要它：`ReleaseDeferred` 需要 `ready_epoch`，而 `CollectRecyclable` 需要
     * `completed_epoch`（= R5-a 的 `GetProvenCompletedSerial`）。二者同域后可比较，
     * 于是「GPU 是否还可能引用此行」第一次变成了**可证明**的问题，而不是只能
     * 一律 `UINT64_MAX` 永久 pin（= geometry 退休至今无法解除的现状）。
     *
     * 安全方向（唯一允许的方向）：
     *   · 记账只**取 max**，绝不把序号往回改 —— 往回改 = 提前判定静默 = UAF 方向；
     *   · 行号**归属变更时必须归零**（Acquire/AcquireRun/回收生效）—— 新占用者
     *     绝不能继承上一任留下的过期值（过期小值同样会提前回收）；
     *   · 消费端读到 0 必须**退回 `UINT64_MAX`**（维持 pin），即"宁可不回收"。
     *
     * 时钟口径与 `ReleaseDeferred` 契约（R3-G）一致：serial 来自
     * `WorldRenderEnvironment::GetGraphicsSubmitSerial()`，**禁止**帧计数。
     *
     * 与 `layout_version`/`content_version` 无关：记账既不改变归属也不改字节，
     * 因此标脏/记账都不自增这两个代数。
     */
    ValueArray<uint64_t> last_touch_serials;

    uint64_t      touch_stamp_count = 0;    ///< 成功记账的**行数**累计（R5-d 成本护栏口径）
    uint64_t      touch_reject_count = 0;   ///< 记账被拒次数；契约：正常恒为 0
    uint32_t      touched_row_count = 0;    ///< 当前持有记账的行数（受归属变更失效影响）

    struct PendingRelease
    {
        RowID    row_id = InvalidRowID;
        uint64_t ready_epoch = 0;           ///< completed_epoch >= ready_epoch 后放回可分配
        const void *owner = nullptr;       ///< Completion domains must not collect each other's rows.
    };

    ValueArray<PendingRelease> pending_releases;    ///< 延迟回收队列（retire 语义，保序）
    ValueArray<uint8_t> pending_release_flags;      ///< 待回收入队标记（O(1) 去重/幂等判定）

    void MarkPendingRelease(const RowID id)
    {
        if (static_cast<int>(id) < pending_release_flags.GetCount())
            pending_release_flags[static_cast<int>(id)] = 1;
    }

    void ClearPendingReleaseFlag(const RowID id)
    {
        if (static_cast<int>(id) < pending_release_flags.GetCount())
            pending_release_flags[static_cast<int>(id)] = 0;
    }

    /// 抹掉一行的触碰记账（行归属变更 / 回收生效时）。只在行号合法且数组已建立时生效。
    void ClearRowTouch(RowID id);

public:

    ActiveRowPool() = default;
    ~ActiveRowPool() { Reset(); }

    ActiveRowPool(const ActiveRowPool &) = delete;
    ActiveRowPool &operator=(const ActiveRowPool &) = delete;

    /**
     * 创建期入口：只建 Buffer（不涉及 T）。
     * 缓冲 = HOST_VISIBLE 整块可持久映射 + DEVICE_ADDRESS（Device::CreateArenaBuffer），
     * 建后清零并整块标脏，行号空间重置。
     *
     * @param reserve_rows  创建期预留的行数（从 0 起，例如「行 0 恒为零行」），不参与分配
     * @param bda_align16   取 16 字节对齐的设备地址（纹理引出行用；材质字段行不需要）
     */
    bool Create(Device *device,
                const AnsiString &name,
                uint32_t in_row_bytes,
                uint32_t in_capacity,
                uint32_t in_ssbo_id,
                uint32_t reserve_rows = 0,
                bool bda_align16 = false);

    /**
     * 离屏测试支点：无 VkDevice 的 CPU 宿主行池。
     *
     * 行号空间 / 身份 / 延迟退休 / 收割与 `Create` 完全同源（同一套 ids /
     * pending_releases / ReleaseDeferred / CollectRecyclable），仅以 CPU 字节存储
     * 替代 VkBuffer，`CommitRow/CommitRun` 跳过 MarkDirty。**不创建任何 GPU 资源**，
     * 仅供离屏测试构造真实注册表、驱动真实退休/登记逻辑使用。
     */
    bool CreateHostBacked(const AnsiString &name,
                          uint32_t in_row_bytes,
                          uint32_t in_capacity,
                          uint32_t in_ssbo_id,
                          uint32_t reserve_rows = 0);

    /** 释放 Buffer + 行号空间（回到未创建状态）。 */
    void Reset();

    bool IsReady() const
    {
        return cpu_base && row_bytes && row_capacity
            && (host_backed || (buffer && gpu_base));
    }

    template<typename T>
    bool MatchesRowSize() const { return row_bytes == sizeof(T); }

    // ---- 行号空间 ----

    RowID Acquire();

    /**
     * 归还单行。挂了退休闸门且退休未开闸时转为 pin（见 SetRetireGate），
     * 返回 true 表示「归还已受理」，不代表行号已可复用。
     *
     * @param ready_epoch 最早可回收的主图形队列**已成功提交**计数（R3-G 时钟口径）。
     *        默认 `UINT64_MAX` = 旧语义（pin 模式转 pin / 否则立即归还）。
     *        传有限值 ⇒ **无论闸门是否已开**都转入延迟回收队列（owner = 本池的退休闸门），
     *        由 `CollectRecyclable(completed_epoch)` 在水印追平后统一回收 —— 这就是 R5-c
     *        的「有界退休」：不需要打开全局退休闸，只要调用方能给出可信的完成阈值。
     *        有限阈值**必须**有退休闸门（否则无人认领该 pin），缺失按失败处理。
     */
    bool  Release(RowID id, uint64_t ready_epoch = UINT64_MAX);
    bool  IsActive(RowID id) const;

    /**
     * 连续行批量申请：成功返回首行号，区间 `[first, first+count)` **保证连续**。
     *
     * 优先复用已经回收的连续 Idle 区间；不存在足够大的空闲段时才推进水位。
     * PendingRelease 行仍 Active，不能在 GPU 使用结束前复用。
     *
     * 全有或全无：容量不足或编号偏移时整段回滚，绝不留下半截区间。
     */
    RowID AcquireRun(uint32_t count);

    /// 批量归还一个连续区间。**原子**：先整体校验（容量、预留行、每行 Active 且未挂起），
    /// 任一不满足即整段拒绝且不改动任何行；全部通过才逐行归还。
    /// 退休 pin 模式下逐行转为 pin（已是 pin 状态的行不重复记账）。
    /// 预留行（行 0 等哨兵）永不参与分配，也不可归还。
    /// `ready_epoch` 语义与单行 `Release` 完全一致：有限值 ⇒ 走有界延迟回收。
    bool  ReleaseRun(RowID first, uint32_t count, uint64_t ready_epoch = UINT64_MAX);

    // ---- 按触碰记账退休（R7-buffer：行区间的有界退休入口）----

    /**
     * 用 R5-b 的触碰记账推导 `ready_epoch` 后归还单行。
     *
     * `GetRowTouchSerial(id)` 非 0 ⇒ 以该「已成功提交」序号为最早可回收阈值，
     * 走 `Release` 的有界分支（与闸门是否开闸无关），由 `CollectRecyclable` 在
     * **已证明完成**水位追平后回收；读到 `UnknownTouchSerial` ⇒ **退回 `UINT64_MAX`**
     * 维持 pin。因此「没有任何记账」时本入口与 `Release(id)` 完全等价 ——
     * 缺证据只会退化成不回收，绝不会变成提前回收。
     */
    bool ReleaseByEvidence(RowID id);

    /**
     * 区间版：阈值取区间内**最大**触碰序号（任一行的最后触碰未被证明完成前，
     * 整段都不回收）；**任一行**没有记账 ⇒ 整段退回 `UINT64_MAX`（fail-closed）。
     *
     * 校验与原子性完全复用 `ReleaseRun`：先整体校验再变更，不留半截区间。
     */
    bool ReleaseRunByEvidence(RowID first, uint32_t count);

    // ---- 退休 pin（R4-pre-b）----

    /// 挂上退休闸门（非拥有；生命周期由闸门持有者保证长于本池）。
    void SetRetireGate(AssetAdmissionGate *gate) { retire_gate = gate; }

    /// 当前挂着的退休闸门（nullptr = 不 pin，归还即时生效）。
    AssetAdmissionGate *GetRetireGate() const { return retire_gate; }

    /// 是否处于 pin 模式（挂了闸门且 GPU 退休未开闸）。
    bool IsRetirePinning() const { return retire_gate && !retire_gate->IsGPURetireOpen(); }

    /// 整段标脏（提交粒度从「一行」放大到「count 行」，一次 MarkDirty）。
    /// 判据与 CommitRow 一致：越界 / 任一行未 Active ⇒ 拒绝并计入拒绝数。
    bool  CommitRun(RowID first, uint32_t count);

    /**
     * 把行号空间 [0, row_capacity) 全部置为 Active。
     *
     * 用于**行空间完全由调用方静态划分**的池（如 ::hgl::graph::CameraInfo：相机 × 帧槽）。
     * 目的：CommitRow 的行校验恒成立；行号只由调用方算术决定，不依赖
     * Acquire/Release —— Acquire 优先复用 idle 列表，行号并不保证连续。
     *
     * 必须在 Create() 之后、任何其它行号操作之前调用。
     */
    bool ActivateAllRows();

    /// CommitRow 被拒次数（行越界 / 行未 Active）。契约判据：正常运行恒为 0。
    uint64_t GetCommitRejectCount() const { return commit_reject_count; }

    /// 行占用代数（见 `layout_version`）。消费者只做「与上次采样是否相等」的比较。
    uint64_t GetLayoutVersion() const { return layout_version; }

    /// 行内容代数（见 `content_version`）。
    uint64_t GetContentVersion() const { return content_version; }

    uint32_t GetActiveCount() const { return uint32_t(ids.GetActiveCount()); }
    uint32_t GetReservedRowCount() const { return reserved_rows; }

    /**
     * 延迟回收（retire 语义）：该行保持占用，直到 CollectRecyclable(completed_epoch)
     * 且 completed_epoch >= ready_epoch 才清零并放回可分配。
     *
     * **epoch 时钟契约（R3-G）**：ready_epoch/completed_epoch 必须是主图形队列的
     * 「已成功提交」计数（`Queue::GetSubmitCount`，未提交/提交失败的帧不推进），
     * 或仅在调用点已证明 GPU 静默（IsGPUQuiescent）时传 UINT64_MAX。
     * 禁止使用帧计数（如 WorldRenderRunner::GetRenderSubmissionSerial）——
     * 它在录制尾推进、先于提交，会虚增导致行在 GPU 仍引用时被清零复用。
     */
    bool ReleaseDeferred(RowID id, uint64_t ready_epoch, const void *owner = nullptr);

    /** 回收所有到期的延迟释放行（帧边界调用）；返回回收数。
     *  completed_epoch 口径见 ReleaseDeferred 的时钟契约（R3-G）。
     *  @param out_recycled 非空时收集被回收的行号（持有者据此清自己的生成号/计数）
     *  @param owner 回收域：只回收同一 owner 登记的 pin。退休 pin 用闸门地址
     *         （ActiveRowPool::retire_gate），因此注册表泵不会误收别处的延迟行
     *  @param max_rows 单次回收上限（R5-d 成本护栏）。到上限即停，剩下的留在队列里
     *         等下一帧 —— 宁可晚一帧回收，也不要在一次帧末里清零上千行造成卡顿。
     *         默认 `UINT32_MAX` = 不限（关闭期排空与单测用）。 */
    uint32_t CollectRecyclable(uint64_t completed_epoch,
                               ValueArray<RowID> *out_recycled = nullptr,
                               const void *owner = nullptr,
                               uint32_t max_rows = UINT32_MAX);

    /** 该行是否已在延迟回收队列中（仍占用，但即将失效）。 */
    bool IsPendingRelease(RowID id) const
    {
        if (static_cast<int>(id) >= pending_release_flags.GetCount())
            return false;

        return pending_release_flags[static_cast<int>(id)] != 0;
    }

    uint32_t GetPendingReleaseCount() const
    {
        return static_cast<uint32_t>(pending_releases.GetCount());
    }

    // ---- 行触碰记账（R5-b）----

    /**
     * @brief 「未记账」哨兵，同时是数组的初始值。
     *
     * 合法提交序号从 1 起（`ReserveSubmission` 赋 `submit_count + 1`），故 0 恒可作未知值。
     * 消费端拿到它时**必须**退回 `UINT64_MAX`（pin），不得当成「第 0 帧就已静默」。
     */
    static constexpr uint64_t UnknownTouchSerial = 0ull;

    /**
     * @brief 记一行「在本提交序号仍可能被 GPU 引用」。
     *
     * 取 max 语义：已记录更大的值时不回退（返回 true 表示「状态已满足」，非「本次写入」）。
     * `serial == UnknownTouchSerial`、越界、未建数组 ⇒ 拒绝并计入 `GetTouchRejectCount()`，
     * 返回 false。不校验行是否 Active：行可能已转入延迟回收队列，其记账仍需保留。
     *
     * 无内部锁（与 `RowCPU`/`CommitRow` 等写入口同规格）：必须在写该行的同一线程调用。
     */
    bool NoteRowTouch(RowID id, uint64_t serial);

    /**
     * @brief 区间版（候选集一次下发多行，避免逐行调用）。返回**实际记账行数**。
     *
     * 范围校验失败时整段拒绝，拒绝计数按调用计一次；`serial` 未知（0）时同样整段拒绝。
     */
    uint32_t StampRangeTouch(RowID first, uint32_t count, uint64_t serial);

    /// 该行最后触碰序号；未记账 / 越界 / 未建数组 ⇒ `UnknownTouchSerial`。
    uint64_t GetRowTouchSerial(RowID id) const
    {
        if (id == InvalidRowID
         || id > static_cast<RowID>(INT_MAX)
         || static_cast<int>(id) >= last_touch_serials.GetCount())
            return UnknownTouchSerial;

        return last_touch_serials[static_cast<int>(id)];
    }

    /// 该行是否已有可用记账（false ⇒ 消费端退回 pin）。
    bool HasRowTouch(RowID id) const { return GetRowTouchSerial(id) != UnknownTouchSerial; }

    /// 成功记账的行数累计（成本护栏：R5-d 用它把每帧记账量约束在 O(候选行)）。
    uint64_t GetTouchStampCount() const { return touch_stamp_count; }

    /// 记账被拒次数。契约：正常运行恒为 0（非 0 = 调用方给出了未知序号或越界行号）。
    uint64_t GetTouchRejectCount() const { return touch_reject_count; }

    /// 当前仍持有记账的行数（归属变更后下降）。诊断用。
    uint32_t GetTouchedRowCount() const { return touched_row_count; }

    // ---- 行数据 ----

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

    /** 按行标脏（提交粒度 = 一行，不整池）。 */
    bool CommitRow(RowID id);

    // ---- 元数据 ----

    Buffer     *GetBuffer()       const { return buffer; }
    GPUBuffer       *GetGPUBuffer()    const;
    void             *GetCPUBase()      const { return cpu_base; }
    uint64_t          GetGPUBase()      const { return gpu_base; }
    uint32_t          GetSSBOId()       const { return ssbo_id; }
    uint32_t          GetRowBytes()     const { return row_bytes; }
    uint32_t          GetRowCapacity()  const { return row_capacity; }
};

} // namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
