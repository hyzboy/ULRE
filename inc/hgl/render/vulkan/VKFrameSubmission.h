#pragma once

#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/render/vulkan/ResourceIdentity.h>
#include<hgl/sync/Mutex.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/String.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/*
 * 方案 A / R3-A：帧提交事务（§4.2）+ GPU 资源引用租约（§4.5 第 3 类）。
 *
 * 目标：把「一次提交」从分散在 RT/Runner 的若干布尔量，收敛为一个显式状态机，
 * 使「哪个资源代际能被退休」成为可判定、可审计、且在故障注入下仍然保守的事实。
 *
 * 刻意保持**设备无关**：本类不调用 `SubmissionTracker`、不触碰 `VkQueue`/`VkDevice`，
 * 只做簿记与判定。真实 token 由调用方（`Queue::Submit` / RenderTarget）在
 * 成功提交的那一瞬间原样交付（§4.2「不得事后读取 `GetQueue()` 或一份会被清空的
 * last-token」）；完成证明由调用方查询 tracker 后回报（见三阶段流程）。因此
 *   - 提交点不需要持有任何设备锁（§4.6：`CommitSubmitted` 无堆分配、无容器增长、
 *     无可失败回调、无不受控锁等待）；
 *   - 全部语义可在纯 CPU 台架验证，不需要真实 GPU（R3-A 的 `TestFrameSubmission`）。
 *
 * 三阶段完成收敛（避免持锁回调，也避免锁嵌套）：
 *   ① `CollectDependencies(snap)`  —— 持本锁快照仍需证明的提交，随后立即释放锁；
 *   ② 调用方对每个快照项查询 tracker（`SubmissionEvidence::Wait` / `QueryToken`）；
 *   ③ `ReportCompletion(queue, serial, result)` —— 再取本锁收敛引用并打开退休门。
 *
 * 锁顺序（与 `src/Render/Vulkan/VKSubmissionTracker.cpp:31-34` 的既有约束合并生效）：
 *   - 本类**从不**在持锁期间调用外部代码；
 *   - 调用方不得持有 tracker `state_lock` 或 fence 锁时进入本类；
 *   - 因此本锁与 tracker 锁、fence 锁之间不存在任何嵌套关系。
 *
 * 序号纪律：本类不产生自己的提交序号，一律使用 `GpuSubmissionToken::submit_serial`，
 * 以免出现「两套各自递增提交序号的来源」（§5 R3 红线）。
 */

constexpr uint32_t kFrameSubmissionDefaultMaxRefs = 128u;  ///< 历史默认参考值；默认事务已改为按需增长，不是硬上限
constexpr uint32_t kFrameSubmissionMaxRefs        = 0x7fffffffu;  ///< 可寻址槽上限（不是默认预算）
constexpr uint32_t kFrameSubmissionMaxDeps        = 4u;    ///< 单资源最多绑定的提交数
constexpr uint32_t kFrameSubmissionMaxConsumers   = 4u;    ///< 单资源最多消费者（物理队列）数

/**
 * 事务状态（§4.2 状态链）。
 *
 * `Blocked` = 本次操作因容量/预留不足被拒，稍后可重试；
 * `Quarantined` = 已冻结（提交结果不可判定或设备丢失），只能走终态协议。
 */
enum class FrameSubmissionState:uint8_t
{
    Invalid = 0,
    Open,             ///< 已建立，尚未开始收集/录制
    Recording,        ///< CPU 收集或命令录制进行中
    Recorded,         ///< 录制完成，尚未提交
    SubmitPrepared,   ///< 预留成功，等待真实 token
    Submitted,        ///< 已提交（present 失败/RT 替换/resize 都不改变此事实）
    Retired,          ///< 全部引用已释放或已退休
    DiscardPending,   ///< 请求丢弃，等待命令所有者确认（A5）
    DiscardConfirmed, ///< 命令已确认丢弃，录制引用已释放
    Blocked,          ///< 可重试的拒绝（容量/预留不足）
    Quarantined,      ///< 冻结：结果不可判定或 device lost
};

inline const char * FrameSubmissionStateName(const FrameSubmissionState state)
{
    switch(state)
    {
        case FrameSubmissionState::Invalid:          return "Invalid";
        case FrameSubmissionState::Open:             return "Open";
        case FrameSubmissionState::Recording:        return "Recording";
        case FrameSubmissionState::Recorded:         return "Recorded";
        case FrameSubmissionState::SubmitPrepared:   return "SubmitPrepared";
        case FrameSubmissionState::Submitted:        return "Submitted";
        case FrameSubmissionState::Retired:          return "Retired";
        case FrameSubmissionState::DiscardPending:   return "DiscardPending";
        case FrameSubmissionState::DiscardConfirmed: return "DiscardConfirmed";
        case FrameSubmissionState::Blocked:          return "Blocked";
        case FrameSubmissionState::Quarantined:      return "Quarantined";
    }
    return "Unknown";
}

/// 操作结果（§4.6：状态返回必须带可审计原因与关联身份，不得用 nullptr/默认值编码错误）。
enum class FrameSubmitStatus:uint8_t
{
    Ok = 0,       ///< 成功
    Already,      ///< 幂等重复（如已 Closing）
    Blocked,      ///< 容量/预留不足 ⇒ **不得**调用 `vkQueueSubmit*`（A1）
    Rejected,     ///< 状态或身份不允许（顺序错误、同键冲突、非所有者）
    NotSubmitted, ///< 确定性证据：驱动调用未发生
    Failed,       ///< 驱动返回失败：可能已发出 ⇒ 按不可判定处理
    Unknown,      ///< 无法判定 ⇒ 冻结
    DeviceLost,   ///< 设备/队列丢失 ⇒ 转终态协议
    Invalid,      ///< 句柄/代际不匹配（lease 或 reservation 已过期）
};

inline const char * FrameSubmitStatusName(const FrameSubmitStatus status)
{
    switch(status)
    {
        case FrameSubmitStatus::Ok:          return "Ok";
        case FrameSubmitStatus::Already:     return "Already";
        case FrameSubmitStatus::Blocked:     return "Blocked";
        case FrameSubmitStatus::Rejected:    return "Rejected";
        case FrameSubmitStatus::NotSubmitted:return "NotSubmitted";
        case FrameSubmitStatus::Failed:      return "Failed";
        case FrameSubmitStatus::Unknown:     return "Unknown";
        case FrameSubmitStatus::DeviceLost:  return "DeviceLost";
        case FrameSubmitStatus::Invalid:     return "Invalid";
    }
    return "Unknown";
}

/**
 * 资源用途（§4.5 三类租约中的「资源/快照租约」维度之一）。
 *
 * `Write`/`Snapshot`/`Present` 具有独占性：同一资源代际上后到者一律拒绝，
 * 先取得者计入依赖（§4.2）；`Read` 可与已存在的记录复用同一槽位并计数。
 */
enum class ResourceUsage:uint8_t
{
    Read = 0,
    Write,
    Snapshot,
    Present,
};

inline const char * ResourceUsageName(const ResourceUsage usage)
{
    switch(usage)
    {
        case ResourceUsage::Read:     return "Read";
        case ResourceUsage::Write:    return "Write";
        case ResourceUsage::Snapshot: return "Snapshot";
        case ResourceUsage::Present:  return "Present";
    }
    return "Unknown";
}

/// 调用方回报的完成结论（由 `SubmissionQueryResult` 映射而来；本类不查 tracker）。
enum class DependencyCompletion:uint8_t
{
    Pending = 0,    ///< 尚未证明完成：引用保持不变
    Complete,       ///< 已证明完成：解除该条依赖
    Invalid,        ///< 身份/记录不匹配：该引用永久不可退休（保守）
    DeviceLost,     ///< 设备丢失：事务冻结并转终态协议
};

/// 依赖快照项：阶段 ② 用它去 tracker 查询一次。
struct DependencySnapshot
{
    uint64_t           queue_instance = 0;
    GpuSubmissionToken token;
};

/*
 * 资源身份的唯一口径：核心 128 位 `hgl::ResourceRef`（注册域 + kind + 槽位 + 代际），
 * 见 `hgl/render/vulkan/ResourceIdentity.h`。
 *
 * 旧 `(owner_id, generation)` 双字段键已删除：buffer 对象序号、纹理 unique_id、
 * 同步注册表描述 id 三套计数器共用同一数字空间，键相等只比两个字段，跨来源碰撞
 * 与同槽复用都无法区分（误去重、错误独占冲突、互相代替完成证明）。
 */

/// 命令缓冲/录制的所有者身份（`ConfirmDiscard` 的授权依据，§4.6）。
struct CommandOwner
{
    uint64_t id         = 0;
    uint32_t generation = 0;
};

/// 资源引用租约（值凭据）：`slot`==0 表示无效；`epoch` 防槽位复用 ABA。
/// 复制租约只是复制一个值凭据，**不**增加引用（§4.5：值凭据 ≠ 完成证明租约 ≠ 资源租约）。
struct ResourceLease
{
    uint32_t slot  = 0;
    uint32_t epoch = 0;

    bool IsValid() const { return slot!=0u; }
    void Clear() { slot=0u; epoch=0u; }
};

/// 提交预留：`PrepareSubmit` 成功后的凭据，交给 `CommitSubmitted`/`CancelReservation`。
struct SubmitReservation
{
    uint32_t index     = 0;
    uint32_t epoch     = 0;
    uint32_t ref_count = 0;

    bool IsValid() const { return index!=0u; }
    void Clear() { index=0u; epoch=0u; ref_count=0u; }
};

/// 退休门判定结果（§4.5：`Complete` 只说明某提交完成，还要所有依赖证明后才可复用）。
enum class RetireGateStatus:uint8_t
{
    Invalid = 0,
    NotClosing,                  ///< 未进入 `Closing`，本问题不适用
    BlockedByUnprovenSubmit,     ///< 已录制但没有任何已证明的提交（A4）
    BlockedByPendingCompletion,  ///< 仍有依赖未证明完成
    Ready,                       ///< 全部依赖已证明 ⇒ 允许 GPU 载荷物理释放
    Quarantined,                 ///< 依赖被判 Invalid/设备丢失 ⇒ 只能走终态协议
};

inline const char * RetireGateStatusName(const RetireGateStatus status)
{
    switch(status)
    {
        case RetireGateStatus::Invalid:                   return "Invalid";
        case RetireGateStatus::NotClosing:                return "NotClosing";
        case RetireGateStatus::BlockedByUnprovenSubmit:   return "BlockedByUnprovenSubmit";
        case RetireGateStatus::BlockedByPendingCompletion:return "BlockedByPendingCompletion";
        case RetireGateStatus::Ready:                     return "Ready";
        case RetireGateStatus::Quarantined:               return "Quarantined";
    }
    return "Unknown";
};

struct RetireGateResult
{
    RetireGateStatus status            = RetireGateStatus::Invalid;
    uint32_t         pending_deps      = 0;
    uint32_t         bound_count       = 0;
    uint64_t         first_pending_serial = 0;
    const char*      reason            = "";

    bool IsReady() const { return status==RetireGateStatus::Ready; }
};

/// 结构化诊断返回：`reason` 一律指向静态字面量，不产生分配。
struct FrameDiag
{
    FrameSubmitStatus status   = FrameSubmitStatus::Ok;
    const char*       reason   = "ok";
    uint64_t          identity = 0;      ///< 相关身份：owner_id / queue_instance / (slot<<32|epoch)

    bool Ok() const { return status==FrameSubmitStatus::Ok || status==FrameSubmitStatus::Already; }
};

/// 事务级可审计汇总（供关闭报告与 sync-trace 导出）。
struct FrameSubmissionReport
{
    uint64_t frame_serial       = 0;
    uint64_t world_id           = 0;
    const char* label           = "";
    FrameSubmissionState state  = FrameSubmissionState::Invalid;

    uint32_t refs_active        = 0;   ///< 仍持有 GPU 资源引用的槽位数
    uint32_t refs_acquired      = 0;   ///< 成功取得租约次数
    uint32_t refs_rejected      = 0;   ///< 被拒的租约请求数
    uint32_t refs_released      = 0;   ///< 提交前主动释放数
    uint32_t refs_retired       = 0;   ///< 已证明完成并物理释放数
    uint32_t refs_unproven      = 0;   ///< 依赖不可证明（永久阻塞退休）
    uint32_t reuse_max          = 0;   ///< 单槽最大复用计数（Read-after-Write）
    uint32_t submits_prepared   = 0;   ///< 预留成功次数
    uint32_t submits_bound      = 0;   ///< 绑定真实 token 次数（A6：逐次计数）
    uint32_t submit_blocked     = 0;   ///< 预留被拒（容量不足）次数
    uint32_t deps_live          = 0;   ///< 仍需完成证明的依赖条数
    uint32_t pending_discards   = 0;   ///< 等待确认丢弃的事务数（0/1）
    uint32_t coverage_merges    = 0;   ///< 显式证明覆盖后合并掉的依赖数
    uint32_t consumers          = 0;   ///< 已记录的消费者（队列）数

    bool Clean() const { return refs_active==0u && deps_live==0u && pending_discards==0u; }

    AnsiString ToString() const;
};

/**
 * 帧提交事务。
 *
 * 用法（RT/Runner 侧）：
 * ```text
 * Open → AcquireResource* → MarkRecording → (录制) → MarkRecorded(owner)
 *      → PrepareSubmit → [vkQueueSubmit*] → CommitSubmitted(res, token)
 *      → CollectDependencies / 查询 / ReportCompletion
 *      → BeginRetire → QueryRetireGate → ConfirmPayloadReleased → Close
 * 失败：确定未提交 → CancelReservation；已录制未提交 → RequestDiscard → ConfirmDiscard(owner)
 * 不可判定：MarkSubmitUnknown / MarkDeviceLost ⇒ Quarantined
 * ```
 *
 * 全部方法在同一锁域内线性化：引用增减与退休门共用 `state_lock`，因此
 * 「先取得者计入依赖、后取得者拒绝」是原子的，不存在检查-使用竞态（§4.2/§4.5）。
 */
class FrameSubmission
{
    OBJECT_LOGGER

public:
    /// 一条已绑定真实 token 的依赖。
    struct DependencyBinding
    {
        GpuSubmissionToken token;
        uint8_t            live = 0;    ///< 1 = 仍需完成证明
    };

    /// 单个资源代际的引用记录（POD，可放进 `ValueArray`）。
    struct ResourceRef
    {
        ResourceIdentity   key;
        CommandOwner       acquirer;                    ///< 取得租约的组件（审计用）
        ResourceUsage      usage       = ResourceUsage::Read;
        uint32_t           epoch       = 0;             ///< 槽位代际（lease 校验）
        uint32_t           reuse_count = 0;             ///< 同槽复用次数（Read 复用 Write）
        uint32_t           untagged_holders = 0;        ///< R1-C：经旧 AcquireResource 取得的直接持有者
        uint32_t           bound_count = 0;             ///< 已绑定提交数（A6）
        uint32_t           dep_count   = 0;             ///< deps[] 已用项
        uint32_t           consumer_count = 0;
        uint32_t           merged_count   = 0;          ///< 覆盖合并次数
        bool               active          = false;
        bool               closing         = false;     ///< `BeginRetire` 已接受
        bool               payload_released= false;
        bool               discard_pending = false;
        bool               discarded       = false;
        bool               unproven        = false;     ///< 依赖不可证明 ⇒ 永不放行
        uint64_t           consumers[kFrameSubmissionMaxConsumers];
        DependencyBinding  deps[kFrameSubmissionMaxDeps];
    };

private:
    struct BoundHolder
    {
        ResourceIdentity key;
        uint32_t           epoch = 0;
        uint64_t           token = 0;
        uint8_t            usage_mask = 0;
    };

    hgl::ValueArray<ResourceRef> refs;
    hgl::ValueArray<uint32_t>    slot_epochs;   ///< 跨 Open 保留的槽位代际，独立于当前事务的 refs
    hgl::ValueArray<BoundHolder> bound_holders;

    int      FindBoundHolderLocked(const ResourceRef &ref,int slot_idx,uint64_t token) const;
    uint32_t CountBoundHoldersLocked(const ResourceRef &ref,int slot_idx) const;
    int      IndexOfKeyLocked(const ResourceIdentity &key) const;

    mutable hgl::Mutex state_lock;

    FrameSubmissionState state = FrameSubmissionState::Invalid;
    uint64_t             frame_serial = 0;
    uint64_t             world_id     = 0;
    const char*          label        = "";

    CommandOwner recorded_owner;
    CommandOwner build_owner;
    bool         has_recorded_owner = false;
    bool         has_build_owner    = false;

    uint32_t max_refs = 0u;   ///< 0 = 默认可扩展；>0 = 显式硬预算（仅测试/调用方显式设定）

    // 预留槽：同一时刻只允许一个未落地的预留（强制「预留⇒提交/取消」成对）。
    SubmitReservation pending_reservation;
    uint32_t          reservation_epoch = 0;
    uint32_t          reserved_refs     = 0;

    uint64_t consumer_queue[kFrameSubmissionMaxConsumers];
    uint32_t consumer_count = 0;

    bool frozen           = false;    ///< Quarantined 后禁止一切状态推进
    bool discard_requested= false;

    // 统计（与 FrameSubmissionReport 对应）
    uint32_t stat_acquired = 0, stat_rejected = 0, stat_released = 0, stat_retired = 0;
    uint32_t stat_unproven = 0, stat_reuse_max = 0;
    uint32_t stat_prepared = 0, stat_bound = 0, stat_blocked = 0;
    uint32_t stat_merges   = 0;

    FrameDiag last_diag;

    FrameSubmission(const FrameSubmission &)=delete;
    FrameSubmission & operator=(const FrameSubmission &)=delete;

public:
    /// 只读访问第 `index` 个引用槽（越界返回 nullptr）。用于台架与关闭报告核对。
    const ResourceRef * PeekSlot(int index) const;
    /// 当前事务已分配的引用槽数（动态扩容后必须按实际槽数迭代）。
    uint32_t GetSlotCount() const;

private:
    // ── 内部：调用方必须已持锁 ──
    int         FindSlotLocked(const ResourceIdentity &key) const;
    int         FindFreeSlotLocked() const;
    void        ReleaseSlotLocked(ResourceRef &ref);
    void        FreezeLocked(const char *reason);
    void        BuildReportLocked(FrameSubmissionReport &out) const;
    FrameDiag   RejectLocked(FrameSubmitStatus status,const char *reason,uint64_t identity);
    uint32_t    ActiveRefCountLocked() const;

public:
    FrameSubmission();
    ~FrameSubmission();

    /* ── 事务生命周期 ─────────────────────────────────────────────── */

    /**
     * 建立事务。`max_resources == 0` 表示默认可扩展（按需分配，无硬预算）；
     * `max_resources > 0` 表示显式并发引用硬预算，仅用于调用方显式小预算场景。
     * 提交前不得重建容器（PrepareSubmit 后提交期零分配）。
     *
     * 仅 `Invalid`/`Retired`/`DiscardConfirmed` 可重开；冻结事务必须整体丢弃。
     * 槽位代际（epoch）跨事务保留：上一帧的旧租约在新事务中永远判为 `stale-lease`。
     */
    bool Open(uint64_t frame_serial,uint64_t world_id,uint32_t max_resources,const char *label);

    /// `Open → Recording`：CPU 收集/录制开始（幂等）。
    void MarkRecording();

    /// `Recording → Recorded`：录制结束，绑定命令所有者身份（`ConfirmDiscard` 的授权依据）。
    FrameDiag MarkRecorded(const CommandOwner &owner);

    /// 结束事务并汇总；仍有未收敛引用时只记警告，不隐式释放（§4.5）。
    void Close();

    /* ── 资源引用租约（§4.5 第 3 类）─────────────────────────────── */

    /**
     * 取得资源引用。必须在 CPU 收集或首次可能触碰资源之前调用。
     *
     * 冲突规则（同一锁域线性化）：
     *   - 同键已有 `Write`/`Snapshot`/`Present` ⇒ 后到者 `Rejected`（先取得者已计入依赖）；
     *   - 同键 `Read` 复用既有槽位并累加 `reuse_count`，返回 `Already`（引用按资源键计一份）；
     *   - 该代际已 `BeginRetire`（`Closing`）⇒ `Rejected`，不得开始新录制；
     *   - 状态不在 `Open`/`Recording`（含 `frozen`）⇒ `Rejected`；槽位用满 ⇒ `Blocked`。
     */
    FrameDiag AcquireResource(const ResourceIdentity &key,const CommandOwner &acquirer,
                              ResourceUsage usage,ResourceLease &out_lease);

    /// R1-C：绑定命令单元按唯一 holder_token 取得/共享/原位升级持有。
    /// 只有同一 holder 已唯一持有 Read 时才允许原地升级为 Write；共享或归属不明则拒绝，
    /// 保留其他持有与既有租约。跨持有者的旧 AcquireResource 独占契约不变。
    FrameDiag AcquireHeldResource(const ResourceIdentity &key,const CommandOwner &acquirer,
                                  uint64_t holder_token,ResourceUsage usage,ResourceLease &out_lease);
    /// R1-C：仅移除该 holder 的来源；最后一份来源离开时才释放底层槽位。
    FrameDiag ReleaseHeldResource(const ResourceLease &lease,uint64_t holder_token);
    /// R1-C：撤销一次原位升级，把该唯一 holder 的用途恢复为 Read（回滚用）。
    FrameDiag RestoreHeldRead(const ResourceLease &lease,uint64_t holder_token);

    /// 提交前主动释放引用（尚未进入提交路径才允许）。已绑定提交的引用只能由完成证明释放；
    /// 丢弃协议期间的引用由 `ConfirmDiscard` 释放，此处返回 `Rejected`。
    FrameDiag ReleaseResource(const ResourceLease &lease);

    /// `BeginRetire`：请求退休该代际（对象销毁/registry 移除的时刻）。阻止与新租约获取竞态。
    /// 事务已冻结（Unknown/DeviceLost/未收敛关闭）⇒ `Rejected`，只能走终态协议。
    FrameDiag BeginRetire(const ResourceIdentity &key);

    /// 退休门查询：能否物理释放 GPU 载荷。
    RetireGateResult QueryRetireGate(const ResourceLease &lease) const;

    /// 三个命名时刻中的最后一个：GPU 载荷物理释放（要求退休门已 `Ready`）。
    FrameDiag ConfirmPayloadReleased(const ResourceIdentity &key);

    /* ── 提交边界（§4.6）─────────────────────────────────────────── */

    /**
     * 预留本次提交所需容量：**唯一可失败点**。容量不足时返回 `Blocked` 且不产生预留，
     * 调用方因此不会走到 `vkQueueSubmit*`（A1 硬阻塞）。
     * 同一时刻只允许一个未落地的预留。
     */
    FrameDiag PrepareSubmit(SubmitReservation &out_reservation);

    /**
     * 提交成功瞬间绑定真实 token。契约：不可失败、无分配、不增长容器、
     * 不重读 `GetQueue()` 或「最后一个 token」——token 必须来自本次提交（禁双采样）。
     *
     * 违反契约（预留过期/状态不符/token 无效）视为调用方缺陷：记录错误并**冻结**事务，
     * 不假装提交成功，也不假装未提交。
     */
    void CommitSubmitted(const SubmitReservation &reservation,const GpuSubmissionToken &token);

    /// 确定未提交（参数非法、CB 为空、预留后主动放弃）：释放预留，保持 `Recorded`。
    FrameDiag CancelReservation(const SubmitReservation &reservation,const char *reason);

    /// 记录一个消费者（物理队列身份）。多次提交/跨队列消费者分别计数（A6）。
    ///
    /// 注意：`CommitSubmitted` 只为 `Present` 用量的引用顺带登记 tx 级消费者，因此
    /// 离屏 RT（Write/Read）与「本帧没有 Present 引用」的事务必须由提交点显式调用一次，
    /// 否则活账本上 `consumers` 恒为 0（R4-pre-c 已接：`VKRenderTargetData` / `SwapchainRenderTarget`）。
    /// 重复登记返回 `Already`（`FrameDiag::Ok()` 视为正常）。
    FrameDiag AddConsumer(uint64_t queue_instance);

    /// 显式证明「后一次提交覆盖了前一次」后才允许合并依赖；否则保持两条（§4.2）。
    ///
    /// 这是 `coverage_merges` 的唯一来源，而本引擎**一帧只有一次 `vkQueueSubmit`**
    /// （4 个 pass 录进同一 CB），所以不存在合法的调用者：活账本上 `coverage_merges=0`
    /// 是正确状态，不是「覆盖没做」。R4-pre-c 的覆盖增量走 `AcquireResource`，
    /// 记在 merged/refused 计数上，不借用这个字段。
    FrameDiag ProveCoverage(const ResourceLease &lease,
                            uint64_t earlier_queue,uint64_t earlier_serial,
                            uint64_t later_queue,uint64_t later_serial);

    /* ── 完成证明（三阶段的 ①③）────────────────────────────────── */

    /// 阶段 ①：快照仍需证明的提交（按 (queue,serial) 去重）。返回项数。
    int CollectDependencies(hgl::ValueArray<DependencySnapshot> &out) const;

    /// 阶段 ③：回报某提交的结论并收敛引用。
    /// `Pending` 保持阻塞；`Complete` 解除该依赖；`Invalid` 立即隔离事务（不冻结）；
    /// `DeviceLost` 冻结事务但保留全部提交事实。身份不被本事务认识的回报一律 `Invalid` 拒绝。
    FrameDiag ReportCompletion(uint64_t queue_instance,uint64_t submit_serial,
                               DependencyCompletion result);

    /* ── 丢弃与终态 ─────────────────────────────────────────────── */

    /// 请求丢弃（仅限确定未提交路径）。已绑定任何提交 ⇒ `Rejected`（已提交绝不能 Cancel）。
    FrameDiag RequestDiscard(const char *reason);

    /// 命令所有者确认丢弃（§4.6：Scheduler 标 Aborted ≠ 命令已丢弃）。
    FrameDiag ConfirmDiscard(const CommandOwner &owner,const char *reason);

    /// `vkQueueSubmit*` 返回失败但无法证明未执行 ⇒ 冻结事务与资源。
    void MarkSubmitUnknown(const char *reason);

    /// 提交时发现 device lost ⇒ 冻结并转设备终态协议（R2 已建协议）。
    void MarkDeviceLost(const char *reason);

    /* ── 查询与审计 ─────────────────────────────────────────────── */

    FrameSubmissionState GetState() const;
    bool IsFrozen() const;
    bool IsSubmitted() const;
    uint64_t GetFrameSerial() const;
    uint64_t GetWorldId() const;
    const char * GetLabel() const;

    uint32_t GetActiveRefCount() const;
    uint32_t GetLiveDependencyCount() const;
    uint32_t GetPendingDiscardCount() const;
    uint32_t GetUnprovenRefCount() const;
    uint32_t GetConsumerCount() const;
    FrameDiag GetLastDiag() const;

    /// 该租约当前是否持有已绑定的提交（A2/A3 判定用）。
    bool HasBoundSubmission(const ResourceLease &lease) const;

    /// 该资源键当前被本事务持有时的用途（未持有返回 false）。只读查询，供「建议性合并」
    /// 跳过已独占覆盖的键：对已独占持有的键重复请求只会得到 `exclusive-*`，那不是异常。
    bool QueryReferenceUsage(const ResourceIdentity &key,ResourceUsage &out_usage) const;

    void GetReport(FrameSubmissionReport &out) const;
    void AppendReportLine(AnsiString &out) const;
};//class FrameSubmission

/* ── R3-D：进程级事务审计计数（离屏与交换链共用同一口径）────────────────────
 *
 * 关闭报告的 rt_refs / rt_discards / rt_live（DeviceCloseReport）读的就是这三个数。
 * 之所以放在本文件而不是各 RT 的 static：契约 §4.4 的门是**设备级**的
 * （「关闭时 resource_refs==0」），而持有事务的载体有两类——离屏的
 * `RenderTargetData`（R3-C）与交换链的 `SwapchainRenderTarget`（R3-D）。分成两套
 * 计数就会出现「离屏归零、交换链没算」的假绿。
 *
 * 计数由**持有者**维护（取得租约 +1，退休/丢弃确认时按实际释放数 -N，事务销毁时
 * 扣掉残余并靠 Close() 的警告暴露事实）；`FrameSubmission` 自身不改动它们，
 * 以保持本类设备无关、可纯 CPU 单测。
 */
void     TxAuditAddRefs(int64_t delta);          ///<活跃资源引用数
void     TxAuditAddDiscards(int64_t delta);      ///<等待「命令已丢弃」确认的事务数
void     TxAuditAddLive(int64_t delta);          ///<存活事务对象数
int64_t  TxAuditRefs();
int64_t  TxAuditDiscards();
int64_t  TxAuditLive();
///命令所有者取号（从 1 起号，0 保留为「无」）
uint64_t TxAuditNextOwnerId();

};//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
