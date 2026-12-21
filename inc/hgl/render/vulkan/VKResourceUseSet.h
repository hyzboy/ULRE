#pragma once

#include<hgl/render/vulkan/VKFrameSubmission.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/sync/Mutex.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/util/hash/FNV1a.h>

namespace hgl::render::vulkan{

class SubmissionCompletionOracle;
class ResourceUseIndex;

/**
 * 单个用途槽的证据快照（供 `ResourceUseIndex` 汇合，不复制 token）。
 */
struct UseSetUseEvidence
{
    bool         present      = false;   ///< 本集合是否仍有该身份的用途槽
    bool         frozen       = false;   ///< 集合已隔离：任何结论都不可判定
    bool         recording    = false;   ///< 仍在录制或已录制未提交
    bool         unproven     = false;   ///< 该用途存在永久不可证明的提交
    bool         resubmittable= false;   ///< 本集合允许多次提交（用途跨提交保留）
    bool         accepting_submits = false; ///< 仍可能产生**新的**提交（未关闭重提交且状态可提交）
    uint32_t     live_submits = 0;       ///< 仍未证明完成的提交数（集合级）
    ResourceUsage usage       = ResourceUsage::Read;
};

/*
 * R3 / rh3-recording-uses：命令单元级资源使用集合。
 *
 * 一条命令缓冲（`CommandBuffer`）就是一个命令单元。本类记录「这条命令单元用到了
 * 哪些资源代际」，并把这些用途的保活/释放与命令单元自己的录制—提交—重置生命周期绑定。
 *
 * 与 `FrameSubmission` 的分工（不建立第二套竞争事实）：
 *   - `FrameSubmission` 是**帧事务**：持有租约、退休门、完成证明收敛，是租约的权威；
 *   - `ResourceUseSet` 是**命令单元**：持有去重后的用途集合、依赖闭包、逐次提交账与
 *     secondary/primary 关联，是「这条 CB 还在用哪些资源」的权威。
 *   - 本类**不产生自己的提交序号**，一律使用提交点原样交付的 `GpuSubmissionToken`；
 *     绑定事务后（`BindTransaction`）租约取得/丢弃/提交全部转发给 `FrameSubmission`，
 *     事务拒绝则本类同样拒绝（fail closed），绝不出现两层各自宣称成功。
 *
 * 刻意保持**设备无关**：不调用任何 `vk*` 函数、不触碰 `VkDevice`/`VkQueue`，
 * 因此全部语义可在纯 CPU 台架判定（`TestFrameSubmission` 的 R3 场景组）。
 *
 * R2 容量纪律：用途存储使用 HGL `ValueArray`（稳定逻辑槽 + free list + 跨 Open
 * 保留的槽代际）与身份哈希索引，默认（`ResourceUseSetOptions{hard_budget=0}`）
 * 按需增长，不再以 128 为内部硬上限。`initial_reserve` 只是初始预留提示；
 * `hard_budget` 是可选显式并发活跃用途预算。旧 `Open(owner,max_resources,...)`
 * 与 `SetUseSetCapacity` 继续保留“硬上限”兼容语义。**任何超限、溢出或分配失败
 * 都在改动状态之前整体拒绝**（`Blocked`），分配失败在预留阶段返回
 * `use-alloc-failed`；不存在先塞入再截断的路径。绑定 `FrameSubmission` 后默认事务
 * 按需增长（显式小预算仍可在事务侧拒绝）；设备级索引容量仍属 R3。
 * 查询/诊断使用 `GetUseSnapshot()` 复制槽快照，不得保存底层扩容可失效的指针。
 *
 * 锁顺序：本类 `state_lock` → `FrameSubmission::state_lock`。
 * `FrameSubmission` 从不持锁回调外部代码，故两把锁之间不存在反向嵌套。
 */

constexpr uint32_t kResourceUseSetMaxUses      = 128u;  ///< 旧固定存储时代的兼容上限常量；与 FrameSubmission 容量解耦
constexpr uint32_t kResourceUseSetDefaultUses  = 128u;  ///< 旧默认参考值；默认 options 仍按需增长
constexpr uint32_t kResourceUseSetMaxAddressableUses = 0x7fffffffu;  ///< HGL ValueArray int 计数 / 1-based 租约槽可寻址的最大用途数
constexpr uint32_t kResourceUseSetInvalidSlot = 0xffffffffu;

/// 用途身份哈希：覆盖完整 128 位，使用 HGL FNV1a。
struct ResourceUseSetIdentityHash
{
    size_t operator()(const ResourceIdentity &identity) const noexcept
    {
        hgl::hash::FNV1aHasher64 hasher;
        hasher << identity.HighWord() << identity.LowWord();
        return static_cast<size_t>(hasher.Result());
    }
};
constexpr uint32_t kResourceUseSetMaxDeps      = 4u;   ///< 单用途直接依赖键上限
constexpr uint32_t kResourceUseSetMaxSubmits   = 4u;   ///< 单命令单元同时在飞提交上限
constexpr uint32_t kResourceUseSetSettledReceipts = 32u; ///< 已结算凭据环形表容量（扩充支持有界并发迟到回报）
constexpr uint32_t kResourceUseSetMaxSecondary = 4u;   ///< 单 primary 关联的 secondary 上限
constexpr uint32_t kResourceUseSetMaxGroup     = 8u;   ///< 一次驱动提交并入的命令单元上限（共享证据组定长）
constexpr uint32_t kResourceUseSetTraceCapacity = 256u; ///< R0 可选追踪的有界环形缓冲容量

/**
 * 用途集合容量契约。
 *
 * `initial_reserve` 只是初始存储预留提示（0 表示不预分配）；
 * `hard_budget` 是可选的并发活跃用途硬预算，0 表示不设预算、按需增长。
 * 初始预留会被夹到硬预算以内。两种数值都不得超过
 * `kResourceUseSetMaxAddressableUses`；越界配置在 `Open` 时拒绝，不截断。
 */
struct ResourceUseSetOptions
{
    uint32_t initial_reserve = kResourceUseSetDefaultUses;
    uint32_t hard_budget     = 0u;
};

/// R0：一次用途请求/事件的可选追踪记录（仅在 ULRE_USE_TRACE 启用时写入）。
enum UseSetTraceFlag : uint8_t
{
    kUseTraceAdded      = 1u << 0,
    kUseTraceReused     = 1u << 1,
    kUseTraceRejected   = 1u << 2,
    kUseTraceBlocked    = 1u << 3,
    kUseTraceRollback   = 1u << 4,
    kUseTraceExternal   = 1u << 5,
    kUseTraceDisabled   = 1u << 6,
    kUseTraceResolved   = 1u << 7,
};

struct UseSetTraceEvent
{
    const char*        label            = "";
    uint64_t           owner_id         = 0;
    uint32_t           owner_generation = 0;
    const char*        site             = "";
    ResourceIdentity   identity;
    uint64_t           handle_bits      = 0;
    uint32_t           lease_slot       = 0;
    uint32_t           lease_epoch      = 0;
    ResourceUsage      usage            = ResourceUsage::Read;
    FrameSubmitStatus  status           = FrameSubmitStatus::Ok;
    const char*        reason           = "";
    uint8_t            flags            = 0;
};

/// 命令单元使用集合的状态链。
enum class ResourceUseSetState:uint8_t
{
    Invalid = 0,
    Open,             ///< 已建立，尚未开始录制
    Recording,        ///< 命令缓冲 Begin 成功，录制中
    Recorded,         ///< 命令缓冲 End 成功，尚未提交
    Submitted,        ///< 至少一次提交已绑定真实 token
    Closing,          ///< 已请求关闭：拒绝新录制与新重提交，只允许收敛
    DiscardPending,   ///< 请求丢弃，等待命令所有者确认
    DiscardConfirmed, ///< 所有者已确认丢弃，用途已释放
    Reset,            ///< 所有者已确认 reset，用途已释放，可重新录制
    Retired,          ///< 一次性命令单元：全部提交已证明完成，用途自动释放
    Quarantined,      ///< 冻结：结果不可判定或设备丢失，只能走终态协议
};

inline const char * ResourceUseSetStateName(const ResourceUseSetState state)
{
    switch(state)
    {
        case ResourceUseSetState::Invalid:          return "Invalid";
        case ResourceUseSetState::Open:             return "Open";
        case ResourceUseSetState::Recording:        return "Recording";
        case ResourceUseSetState::Recorded:         return "Recorded";
        case ResourceUseSetState::Submitted:        return "Submitted";
        case ResourceUseSetState::Closing:          return "Closing";
        case ResourceUseSetState::DiscardPending:   return "DiscardPending";
        case ResourceUseSetState::DiscardConfirmed: return "DiscardConfirmed";
        case ResourceUseSetState::Reset:            return "Reset";
        case ResourceUseSetState::Retired:          return "Retired";
        case ResourceUseSetState::Quarantined:      return "Quarantined";
    }
    return "Unknown";
}

/// 用途索引同步结论。闭入与登记失败是**不同原因**，但都必须阻断命令。
enum class UseSetIndexSyncResult:uint8_t
{
    Ok = 0,
    IdentityClosed,       ///< 有身份已闭入：本次用途与退休受理冲突
    RegistrationFailed,   ///< 索引容量/分配失败：本次用途无法被登记
};

inline const char * UseSetIndexSyncResultName(const UseSetIndexSyncResult result)
{
    switch(result)
    {
        case UseSetIndexSyncResult::Ok:                 return "Ok";
        case UseSetIndexSyncResult::IdentityClosed:     return "IdentityClosed";
        case UseSetIndexSyncResult::RegistrationFailed: return "RegistrationFailed";
    }
    return "Unknown";
}

/// 提交预留凭据：`PrepareSubmit` 成功后交给 `CommitSubmit`/`CancelSubmit`。
struct UseSetReservation
{
    uint32_t index     = 0;
    uint32_t epoch     = 0;
    uint32_t use_count = 0;

    bool IsValid() const { return index!=0u; }
    void Clear() { index=0u; epoch=0u; use_count=0u; }
};

/// 使用集合的可审计汇总。
struct ResourceUseSetReport
{
    const char * label        = "";
    ResourceUseSetState state = ResourceUseSetState::Invalid;
    uint64_t owner_id         = 0;
    uint32_t owner_generation = 0;
    bool     resubmittable    = false;

    uint32_t uses_active      = 0;   ///< 仍保活的用途槽数
    uint32_t uses_acquired    = 0;    ///< 成功新增的用途槽数（Read 复用计入 reuse_count，不重复计）
    uint32_t uses_rejected    = 0;   ///< 被拒的用途请求数
    uint32_t uses_blocked     = 0;   ///< 容量超限在驱动前被拒的次数
    uint32_t uses_released    = 0;   ///< 已释放的用途槽数
    uint32_t uses_unproven    = 0;   ///< 依赖不可证明 ⇒ 永不放行
    uint32_t deps_recorded    = 0;   ///< 依赖闭包引入的用途槽数
    uint32_t closure_max      = 0;   ///< 单用途最大闭包规模
    uint32_t submits_bound    = 0;   ///< 已绑定真实 token 的提交次数（重复提交逐次计数）
    uint32_t submits_live     = 0;   ///< 仍未证明完成的提交数
    uint32_t submits_proven   = 0;   ///< 已证明完成的提交数
    uint32_t submits_blocked  = 0;   ///< 提交预留被拒次数
    uint32_t secondary_links  = 0;   ///< 已关联的 secondary 数
    uint32_t secondary_execs  = 0;   ///< secondary 被执行的累计次数
    uint32_t secondary_uses   = 0;   ///< 由 secondary 关联并入的用途槽数

    // R0：请求 / 实际结果分类（按本次 Open 代际清零；不等于最终持有）。
    uint32_t requests             = 0;  ///< 顶层用途请求总数（含被拒/阻塞）
    uint32_t uses_added           = 0;  ///< 顶层请求新增的用途槽数（依赖单独计入 deps）
    uint32_t hold_reused          = 0;  ///< 顶层请求复用既有持有的次数
    uint32_t rejected_cycle       = 0;  ///< 依赖环/预检冲突拒绝
    uint32_t rejected_closed      = 0;  ///< 身份已闭入导致拒绝
    uint32_t rejected_state       = 0;  ///< 冻结/关闭/非录制态拒绝
    uint32_t rejected_invalid     = 0;  ///< 身份结构无效拒绝
    uint32_t rejected_conflict    = 0;  ///< 读写独占/事务/索引注册拒绝
    uint32_t blocked_capacity     = 0;  ///< 容量不足阻塞
    uint32_t blocked_alloc        = 0;  ///< 分配失败阻塞
    uint32_t index_register_calls = 0;  ///< 实际调用过 Register 的次数
    uint32_t index_register_failed= 0;  ///< Register 返回失败的次数
    uint32_t rollbacks            = 0;  ///< 事务/索引/依赖失败触发的整体回滚次数
    uint32_t peak_active          = 0;  ///< 活跃用途峰值
    uint32_t external_failures    = 0;  ///< 集合外登记失败（借用/类型/必需缺失）
    uint32_t external_required    = 0;  ///< 其中必需资源的失败
    uint32_t external_disabled    = 0;  ///< 功能明确未启用而跳过（单列，不算失败）

    bool Clean() const { return uses_active==0u && submits_live==0u; }

    AnsiString ToString() const;
};

/**
 * 命令单元资源使用集合。
 *
 * 用法（命令缓冲侧）：
 * ```text
 * Open(owner,max_uses,resubmittable) → BeginRecording → AddUse / ExecuteSecondary
 *      → EndRecording → PrepareSubmit → [vkQueueSubmit] → CommitSubmit(res,token)
 *      → ReportCompletion(queue,serial,result)
 * 重置：BeginClosing → (全部提交证明完成) → ConfirmReset(owner)
 * 丢弃：RequestDiscard → ConfirmDiscard(owner)
 * 不可判定：MarkSubmitUnknown / MarkDeviceLost ⇒ Quarantined
 * ```
 */
class ResourceVersionAuthority;

class ResourceUseSet
{
    OBJECT_LOGGER

public:
    /// 单个资源代际的用途记录（POD）。
    struct Use
    {
        ResourceIdentity key;
        ResourceUsage usage          = ResourceUsage::Read;
        uint8_t       access_mask    = 0;      ///< R1：本次录制合并后的访问掩码（Read/Write 位）
        uint32_t      epoch          = 0;      ///< 槽代际（防 ABA）
        uint32_t      reuse_count    = 0;      ///< Read 复用次数
        uint32_t      consumer_reads = 0;      ///< 同命令单元向既有 Write 追加的后续消费者读
        uint32_t      dep_count      = 0;      ///< deps[] 已用项
        uint32_t      closure_count  = 0;      ///< 依赖闭包规模（含自身）
        uint32_t      submit_count   = 0;      ///< 已绑定提交次数
        bool          active         = false;
        bool          from_dependency= false;  ///< 由依赖闭包引入
        bool          from_secondary = false;  ///< 由 secondary 关联并入
        bool          authorized_version = false; ///< 仅管理侧认证的版本身份用途
        bool          unproven       = false;  ///< 存在不可证明的提交 ⇒ 永不放行
        uint32_t      active_pos     = 0u;     ///< 在稠密 active_slots 中的位置（active 时有效）
        uint32_t      free_next      = kResourceUseSetInvalidSlot; ///< 空闲链下一槽（inactive 时有效）
        ResourceIdentity deps[kResourceUseSetMaxDeps];
        ResourceLease tx_lease;                ///< 绑定事务时对应的帧事务租约（未绑定则无效）
    };

    /// 一次已绑定真实 token 的提交。
    struct SubmitRecord
    {
        GpuSubmissionToken token;
        bool live    = false;   ///< 1 = 仍需完成证明
        bool proven  = false;
        bool invalid = false;   ///< 回报被判 Invalid ⇒ 永久不可证明
    };

    /// 一条 secondary 关联（按值记录身份，不持有对方指针 ⇒ 无寿命耦合）。
    struct SecondaryLink
    {
        CommandOwner owner;
        uint32_t     epoch       = 0;
        uint32_t     merged_uses = 0;   ///< 本次关联并入的用途槽数
        uint32_t     exec_count  = 0;   ///< 被本 primary 提交执行的次数
        bool         active      = false;
    };

    /**
     * 已结算提交的收据。
     *
     * `Begin` 会先 Poll 证明完成、再由 `ConfirmReset` 清空提交记账并换代。上传
     * 支路是在**下一次派发**之后才回报的，于是对一条已经被 reset 清掉的提交
     * 回报会落在「本集合不认识」上，任务永远无法终结（共享 staging 的典型）。
     *
     * 这里保留**有界**的已结算凭据（数量 = 并发提交上限的整倍数，按环形覆盖），
     * 让这种迟到回报得到幂等的 `Already`，而不是把证据缺口误判成未完成。
     * 它不新增第二份 GPU 完成权威：入环的前提仍是该提交已由真实 oracle 证明，
     * 或者已由所有者确认的驱动代际切换重置；环满即覆盖最旧条目。
     */
    struct SettledReceipt
    {
        GpuSubmissionToken token;
        uint32_t           owner_generation = 0;
        bool               valid = false;
    };

    /// 已结算队列历史水位（收据环溢出后的有界保活契约）
    struct QueueSettledWatermark
    {
        uint64_t queue_instance = 0;
        uint64_t min_serial     = 0;
        uint64_t max_serial     = 0;
        bool     valid          = false;
    };
    static constexpr uint32_t kMaxSettledQueues = 4u;

private:
    /**
     * 版本组成员保护记录（R6）。
     *
     * 组持有只占一个用途槽与一条索引登记，成员身份记录在这里而不生成独立
     * 用途槽。活动组持有期间，成员的独立 `ReleaseUse` 被 `group-held` 阻止，
     * 从而与一次性载荷绑定（`BindHandle`/`BindObjectHandle` 拒绝换绑）一起
     * 构成「成员不可独立释放/换绑」的证据。槽位释放/reset/discard 时随槽清除。
     */
    struct GroupHold
    {
        uint32_t slot          = kResourceUseSetInvalidSlot;
        uint32_t epoch         = 0;
        uint32_t member_offset = 0;
        uint32_t member_count  = 0;
    };

    hgl::ValueArray<Use>                               uses;         ///< 稳定逻辑槽号；按需增长，不随 Open 收缩
    hgl::ValueArray<uint32_t>                          slot_epoch;   ///< 跨 Open 保留，旧租约永远判 stale
    hgl::ValueArray<uint32_t>                          active_slots; ///< 稠密活跃槽列表，O(1) swap-remove
    hgl::ValueArray<GroupHold>                         group_holds;  ///< 活动版本组保护记录
    hgl::ValueArray<ResourceIdentity>                  group_member_keys; ///< 组保护成员身份的扁平存储
    uint32_t                                           free_head = kResourceUseSetInvalidSlot; ///< 空闲槽链头（链节点在 Use::free_next）
    hgl::UnorderedMap<ResourceIdentity,uint32_t,ResourceUseSetIdentityHash> key_index; ///< 身份 → 槽号
    SubmitRecord  submits[kResourceUseSetMaxSubmits];
    SecondaryLink secondary[kResourceUseSetMaxSecondary];

    /// 已结算凭据环形表（见 `SettledReceipt`）。
    SettledReceipt        settled_receipts[kResourceUseSetSettledReceipts];
    uint32_t              settled_head = 0;
    QueueSettledWatermark queue_watermarks[kMaxSettledQueues];

    mutable hgl::Mutex state_lock;

    /// 重绑定串行化：`BindUseIndex` 的「切换 + 登记 + 旧索引摘除排空」必须是
    /// 一个整体，否则 A→B 的排空与 B→A 的登记交错时，旧操作会删掉新登记。
    /// 只在重绑定（生产恒为同一指针，提前返回）上争用，查询/登记不受影响。
    mutable hgl::Mutex rebind_lock;

    struct UseModificationUndo
    {
        uint32_t slot = 0u;
        Use      before;
    };
    struct UseAdditionUndo
    {
        uint32_t         slot = 0u;
        ResourceIdentity key;
    };
    struct UseClosureUndo
    {
        uint32_t slot = 0u;
        uint32_t before = 0u;
    };
    struct UseUndoJournal
    {
        hgl::ValueArray<UseModificationUndo> modified;
        hgl::ValueArray<UseAdditionUndo>     added;
        hgl::ValueArray<UseClosureUndo>      closure;
        hgl::ValueArray<uint32_t>            roots;
        uint32_t acquired_before    = 0u;
        uint32_t deps_before        = 0u;
        uint32_t closure_max_before = 0u;
        void Clear()
        {
            modified.Clear();
            added.Clear();
            closure.Clear();
            roots.Clear();
            acquired_before=deps_before=closure_max_before=0u;
        }
    };
    UseUndoJournal scratch_journal; ///< 仅 state_lock 内复用；保留容量，避免每次登记重建撤销日志缓冲
    enum class UseReserveResult : uint8_t
    {
        Ok = 0,
        Capacity,
        AllocationFailed,
    };

    mutable hgl::ValueArray<uint32_t> closure_marks;
    mutable hgl::ValueArray<uint32_t> closure_queue;
    mutable hgl::ValueArray<uint32_t> closure_affected;
    mutable uint32_t                  closure_token = 0u;
    bool fail_array_reserve_for_testing = false;
    bool fail_map_reserve_for_testing   = false;

    ResourceUseSetState state = ResourceUseSetState::Invalid;
    CommandOwner  owner;
    bool          has_owner       = false;
    bool          resubmittable   = false;
    uint32_t      initial_reserve = kResourceUseSetDefaultUses;
    uint32_t      hard_budget     = 0u;
    const char *  label           = "";

    UseSetReservation pending_reservation;
    uint32_t          reservation_epoch = 0;
    SubmitReservation tx_reservation;   ///< 绑定事务时镜像的帧事务预留

    bool frozen            = false;
    bool discard_requested = false;
    bool closing           = false;

    /// 本次用途登记被闭入/索引失败拒绝：命令单元的证据已不完整，后续 dispatch/draw
    /// 必须放弃发出。由 Open 清零。
    bool registration_refused        = false;
    bool registration_refusal_logged  = false;

    /// R1-D：本次录制首次必需失败（粘性，仅合法新录制 Open 清除）。
    bool          use_poisoned      = false;
    const char   *poison_site       = "";
    const char   *poison_reason     = "";

    FrameSubmission * tx = nullptr;   ///< 绑定的帧事务（可为空：纯命令单元台架）

    uint64_t holder_token = 0;   ///< R1-C：绑定事务内唯一持有来源标识（进程内单调，不复用）

    /// 按本体身份聚合的用途索引（**非拥有**，可为空：台架/未接线路径）。
    /// 集合只在登记成功后写入索引；索引不持有 token，也不推进本集合状态。
    ResourceUseIndex * use_index = nullptr;

    /// 测试同步点：在「用途已合并、索引尚未登记」的窗口调用一次。
    ///
    /// 该窗口正是「主身份早期检查通过 → 退休被受理 → 登记前容量耗尽」的交错点。
    /// 回调在持有 `state_lock` 时执行，**不得**再调用本集合的任何接口；
    /// 只允许操作索引（索引锁与集合锁无嵌套关系）。生产恒为 nullptr。
    void (*pre_register_barrier)(void *) = nullptr;
    void *pre_register_barrier_user      = nullptr;

    /// 测试同步点：在「已切到新索引、尚未对旧索引摘除排空」的窗口调用一次。
    /// 回调不持任何集合锁，**不得**调用本集合接口；只用于制造重绑定交错。
    void (*pre_detach_barrier)(void *) = nullptr;
    void *pre_detach_barrier_user      = nullptr;

    uint32_t stat_acquired=0, stat_rejected=0, stat_blocked=0, stat_released=0;
    uint32_t stat_unproven=0, stat_deps=0, stat_closure_max=0;
    uint32_t stat_bound=0, stat_submit_blocked=0;
    uint32_t stat_secondary_uses=0;

    // R0 诊断计数（均按本次 Open 代际清零）。
    uint32_t stat_requests=0, stat_added=0, stat_hold_reused=0;
    uint32_t stat_rejected_cycle=0, stat_rejected_closed=0, stat_rejected_state=0;
    uint32_t stat_rejected_invalid=0, stat_rejected_conflict=0;
    uint32_t stat_blocked_capacity=0, stat_blocked_alloc=0;
    uint32_t stat_index_calls=0, stat_index_failed=0;
    uint32_t stat_rollbacks=0, stat_peak_active=0;
    uint32_t stat_external_failures=0, stat_external_required=0, stat_external_disabled=0;

    bool     trace_enabled=false;
    UseSetTraceEvent trace_events[kResourceUseSetTraceCapacity];
    uint32_t trace_head=0;
    uint32_t trace_count=0;
    uint32_t trace_dropped=0;
    uint32_t trace_pending_events=0;

    FrameDiag last_diag;

    /// 派发窗普查位：bit0=已计入 Recording，bit1=已计入 Recorded。
    /// 进程级计数只按「翻转位」增减，因此幂等分支与未迁移的拒绝路径不会重复计数。
    uint8_t census_flags = 0;

    ResourceUseSet(const ResourceUseSet &)=delete;
    ResourceUseSet & operator=(const ResourceUseSet &)=delete;

    // ── 内部：调用方必须已持锁 ──
    int       FindUseLocked(const ResourceIdentity &key) const;
    uint32_t  EffectiveHardBudgetLocked() const;
    bool      AllocateUseSlotLocked(uint32_t &out_slot);
    void      DeactivateUseLocked(uint32_t slot);
    void      ResetUseStorageLocked();
    UseReserveResult ReserveOperationLocked(uint32_t new_count,uint32_t modified_bound,
                                             bool may_update_closure,UseUndoJournal &journal);
    void      RecordModificationLocked(UseUndoJournal &journal,uint32_t slot);
    void      RecordAdditionLocked(UseUndoJournal &journal,uint32_t slot,const ResourceIdentity &key);
    void      RollbackJournalLocked(UseUndoJournal &journal,bool drop_index);
    uint32_t  NextClosureToken();
    void      UpdateClosuresLocked(UseUndoJournal &journal);
    UseSetIndexSyncResult SyncIndexForClosureLocked(uint32_t main_slot,bool rollback_on_failure);
    int       FindSubmitLocked(uint64_t queue_instance,uint64_t submit_serial) const;
    int       FindFreeSubmitLocked() const;
    int       FindSecondaryLocked(uint64_t owner_id) const;
    int       FindFreeSecondaryLocked() const;
    uint32_t  ActiveUseCountLocked() const;
    uint32_t  LiveSubmitCountLocked() const;
    void      ReleaseAllUsesLocked();
    void      FreezeLocked(const char *reason);
    /// 把当前全部活动用途同步到索引。
    /// `rollback_on_failure=true`：调用方会整体回滚本次操作，登记失败不得留下
    /// 永久 `unproven`（命令不会发出，未登记的用途不存在）；false：无法回滚的
    /// 路径（重绑定）必须把身份标成不可证明。
    UseSetIndexSyncResult SyncIndexLocked(bool rollback_on_failure);
    void      SettleCompletionLocked();
    void      SyncDispatchCensusLocked();
    void      DropDispatchCensusLocked();
    FrameDiag RejectLocked(FrameSubmitStatus status,const char *reason,uint64_t identity);
    FrameDiag CheckResetLocked(const CommandOwner &command_owner) const;
    struct SecondaryUseSnapshot
    {
        ResourceIdentity key;
        ResourceUsage     usage       = ResourceUsage::Read;
        uint8_t           access_mask = 0u;
        bool              authorized_version = false;
        ResourceIdentity  deps[kResourceUseSetMaxDeps];
        uint32_t          dep_count   = 0u;
    };
    FrameDiag MergeUseLocked(const ResourceIdentity &key,ResourceUsage usage,bool from_dep,bool from_sec,
                             const ResourceIdentity *deps,uint32_t dep_count,int &out_index,
                             UseUndoJournal *journal);
    FrameDiag AddUseInternal(const ResourceIdentity &key,ResourceUsage usage,
                             const ResourceIdentity *deps,uint32_t dep_count,
                             const ResourceIdentity *group_members,uint32_t group_member_count,
                             ResourceLease &out_lease,bool authorized_version=false);
    FrameDiag AddUseInternalImpl(const ResourceIdentity &key,ResourceUsage usage,
                                 const ResourceIdentity *deps,uint32_t dep_count,
                                 const ResourceIdentity *group_members,uint32_t group_member_count,
                                 ResourceLease &out_lease,bool authorized_version);
    /// 仅管理侧 ResourceVersionAuthority 可签发版本键用途；公开 AddUse 无法冒充。
    FrameDiag AddAuthorizedVersionUse(const ResourceIdentity &version_key,ResourceUsage usage,
                                      ResourceLease &out_lease);
    friend class ResourceVersionAuthority;
    int  FindGroupHoldLocked(uint32_t slot,uint32_t epoch) const;
    void RemoveGroupHoldLocked(uint32_t slot,uint32_t epoch);
    bool GroupProtectsMemberLocked(const ResourceIdentity &key,uint32_t exclude_slot) const;
    bool      HasSecondaryMergeCycleLocked(const hgl::ValueArray<SecondaryUseSnapshot> &snapshot) const;
    bool      IsActiveKeyLocked(const ResourceIdentity &key) const;
    bool      HasAnySubmitRecordLocked() const;
    FrameSubmitStatus PrecheckUseLocked(const ResourceIdentity &key,ResourceUsage usage,
                                        const ResourceIdentity *deps,uint32_t dep_count,
                                        uint32_t &out_new_count,const char *&out_reason) const;
    void      BuildReportLocked(ResourceUseSetReport &out) const;
    void      UpdatePeakActiveLocked();
    void      TraceLocked(const char *site,const ResourceIdentity &key,ResourceUsage usage,
                          FrameSubmitStatus status,const char *reason,uint8_t flags,
                          uint32_t lease_slot=0u,uint32_t lease_epoch=0u,
                          uint64_t handle_bits=0u);

    /// 把一条即将被 reset 清掉的提交记入已结算环（供迟到回报做幂等判断）。
    void      RecordSettledLocked(const GpuSubmissionToken &token);
    /// 该凭据是否已在本集合结算过（有界回溯）。
    bool      FindSettledLocked(uint64_t queue_instance,uint64_t submit_serial) const;

public:
    ResourceUseSet();
    ~ResourceUseSet();

    /// 复制第 `index` 个逻辑用途槽的快照（越界返回 false）。不得保存底层指针：扩容会使其失效。
    bool GetUseSnapshot(int index, Use &out) const;
    const SubmitRecord * PeekSubmit(int index) const;
    const SecondaryLink * PeekSecondary(int index) const;

    /* ── 命令单元生命周期 ─────────────────────────────────────────── */

    /**
     * 旧入口：保留“硬上限”兼容语义。`max_resources`（0 表示默认 128）作为
     * `hard_budget`，不再把它当成单纯的初始预留提示。超过可表示范围时返回 false。
     * `resubmit`=true 表示该命令缓冲可重复提交（未设 ONE_TIME_SUBMIT）。
     * 仅 `Invalid`/`Reset`/`DiscardConfirmed`/`Retired` 可重开；冻结后必须整体丢弃。
     */
    bool Open(const CommandOwner &command_owner,uint32_t max_resources,bool resubmit,const char *label);

    /**
     * 建立使用集合，分别指定初始预留与可选硬预算。
     * `hard_budget=0` 按需增长；显式预算用于控制内存或故障注入。
     * 非法/不可表示的配置返回 false，且不改变现有集合状态。
     */
    bool Open(const CommandOwner &command_owner,const ResourceUseSetOptions &options,
              bool resubmit,const char *label);

    /// 绑定帧事务（可为 nullptr 解绑）。绑定后用途取得/丢弃/提交转发给事务。
    void BindTransaction(FrameSubmission *transaction);
    FrameSubmission * GetTransaction() const;

    /**
     * 绑定用途索引（可为 nullptr 解绑）。
     *
     * 绑定后，每个成功新增的用途槽都会以 (本集合, 身份, 槽代际) 登记，使退休
     * 侧能按本体身份汇合全部在飞用途。索引只是查询入口，不改变本集合语义。
     */
    void BindUseIndex(ResourceUseIndex *index);

    /// 测试注入：让预检/预留阶段的数组或身份表预留走与真实分配失败相同的失败路径。
    void SetAllocationFailureForTesting(bool array_reserve,bool map_reserve);

    /// 测试注入：设置指定逻辑槽当前的代际值（1..UINT32_MAX），用于验证代际耗尽。
    bool SetUseSlotEpochForTesting(uint32_t zero_based_slot,uint32_t epoch);

    /// 测试同步点（见成员注释）：在用途合并后、索引登记前调用；生产不设置。
    void SetPreRegisterBarrierForTesting(void (*fn)(void *),void *user);

    /// 测试同步点（见成员注释）：在切换新索引后、旧索引排空前调用；生产不设置。
    void SetPreDetachBarrierForTesting(void (*fn)(void *),void *user);
    ResourceUseIndex * GetUseIndex() const;

    /// 该身份的用途证据快照（只读，不释放任何用途）。
    bool QueryUseEvidence(const ResourceIdentity &key, UseSetUseEvidence &out) const;

    /**
     * 本次命令单元是否发生过「闭入/索引登记失败」的用途拒绝。
     *
     * 一旦为 true，命令单元的证据已不完整：所有者必须放弃后续 dispatch/draw。
     * 由 `Open` 清零。
     */
    bool HasRegistrationRefusal() const;

    /// R1-D：标记本次录制首次必需失败。仅首条原因保留；由 Open 清除。
    void PoisonUse(const char *site,const char *reason);
    bool IsUsePoisoned() const;
    const char * GetUsePoisonSite() const;
    const char * GetUsePoisonReason() const;

    /// 第一次观察到拒绝时返回 true（用于只记录一次诊断）。
    bool ShouldLogRegistrationRefusal();

    /// `Open → Recording`：命令缓冲 Begin 成功（幂等）。
    FrameDiag BeginRecording();

    /// `Recording → Recorded`：命令缓冲 End 成功。
    FrameDiag EndRecording();

    /* ── 用途记录（去重 + 依赖闭包）───────────────────────────────── */

    /**
     * 记录一个资源用途。冲突规则与 `FrameSubmission::AcquireResource` 同口径：
     *   - 同键已有 `Write`/`Snapshot`/`Present` ⇒ 后到者 `Rejected`；
     *   - 同键 `Read` 复用既有槽位并累加 `reuse_count`，返回 `Already`；
     *   - 已 `Closing`/冻结 ⇒ `Rejected`；不在 `Recording` ⇒ `Rejected`；
     *   - 槽位用满 ⇒ `Blocked`（**不改动任何状态**）。
     */
    FrameDiag AddUse(const ResourceIdentity &key,ResourceUsage usage,ResourceLease &out_lease);

    /**
     * 记录用途并登记直接依赖键，依赖闭包内的键一并保活。
     *
     * 闭包按已记录用途的 `deps` 传递展开；尚未记录的依赖键以 `Read` 用途引入。
     * **先整体核算闭包规模与环，再决定接受或拒绝**：超容量 ⇒ `Blocked`，
     * 有环 ⇒ `Rejected`，两者都不留下半个闭包。
     */
    FrameDiag AddUseWithDeps(const ResourceIdentity &key,ResourceUsage usage,
                             const ResourceIdentity *deps,uint32_t dep_count,
                             ResourceLease &out_lease);

    /**
     * R6 版本组合组持有：仅组键生成用途槽与索引登记；成员身份进入组保护表。
     *
     * 适用前提（必须由契约证明，否则仍逐项 `AddUse`）：成员同生共退，不会在
     * 组持有期间被独立释放/换绑/覆写。效果：
     *   - 与逐项持有 N 个成员相比，用途槽和索引登记从 N 降到 1；
     *   - 活动组持有期间成员 `ReleaseUse` 返回 `group-held`；
     *   - 组键重复请求必须携带相同成员清单，否则 `group-members-mismatch`
     *     （未以组方式持有的既有用途 ⇒ `group-key-conflict`）。
     */
    FrameDiag AddGroupUse(const ResourceIdentity &group_key,ResourceUsage usage,
                          const ResourceIdentity *members,uint32_t member_count,
                          ResourceLease &out_lease);

    /**
     * 在同命令单元已登记的 Write 用途之后追加一个显式同步的消费者 Read。
     * 用于 compute 写入后由后续 draw-indirect / shader 消费的同一命令缓冲：
     * 写租约已保活该资源，调用方必须已在命令流中建立内存依赖。未找到既有
     * Write 时拒绝（不创建新槽、不隐式修改事务租约）。
     */
    FrameDiag AddConsumerReadUse(const ResourceIdentity &key,ResourceLease &out_lease);

    /**
     * primary 执行 secondary（`vkCmdExecuteCommands`）：把 secondary 已录制的用途
     * 并入本集合，并按值记录关联身份。
     *
     *   - secondary 必须已 `Recorded`/`Submitted` 且身份有效，否则 `Rejected`；
     *   - 同身份重复关联 ⇒ `Already`（不重复计数）；同 id 不同代际 ⇒ `Invalid`；
     *   - 并入后超容量 ⇒ `Blocked`，**不改动任何状态**；
     *   - 关联不持有对方指针，secondary 的重置/销毁不会悬空本集合。
     */
    FrameDiag ExecuteSecondary(const ResourceUseSet &secondary);

    /// 提交前主动释放一个尚未绑定任何提交的用途（已绑定提交的只能由完成证明释放）。
    FrameDiag ReleaseUse(const ResourceLease &lease);

    /* ── 提交边界（唯一可失败点在驱动之前）───────────────────────── */

    /// 预留一次提交。容量不足/状态不符 ⇒ `Blocked`/`Rejected`，调用方不得触碰驱动。
    FrameDiag PrepareSubmit(UseSetReservation &out_reservation);

    /// 提交成功瞬间绑定真实 token。不可失败、无分配；违反契约 ⇒ 冻结（不假装成功/未提交）。
    void CommitSubmit(const UseSetReservation &reservation,const GpuSubmissionToken &token);

    /// 确定未提交：释放预留，保持原状态。
    FrameDiag CancelSubmit(const UseSetReservation &reservation,const char *reason);

    /* ── 共享证据变体（供 UseSetSubmitGroup 使用）───────────────────
     *
     * 一次驱动提交可以并入多个命令单元，它们共用同一个 token；若这些命令单元
     * 还共用同一个帧事务，该事务只能被预留/绑定**一次**。`mirror_tx=false`
     * 把事务侧的预留与绑定交给组协调者统一处置，避免第二个命令单元撞上
     * `FrameSubmission` 的 "reservation-outstanding" 拒绝。
     * 公开的三个接口等价于 `mirror_tx=true`，单命令单元语义不变。
     */
    FrameDiag PrepareSubmitShared(UseSetReservation &out_reservation,bool mirror_tx);
    void      CommitSubmitShared(const UseSetReservation &reservation,const GpuSubmissionToken &token,bool mirror_tx);
    FrameDiag CancelSubmitShared(const UseSetReservation &reservation,const char *reason,bool mirror_tx);

    /* ── 完成证明 ─────────────────────────────────────────────────── */

    /**
     * 回报某次提交的结论。身份按 (queue_instance,submit_serial) 精确匹配，
     * **不跨队列比较 serial**；本集合不认识的回报一律 `Invalid` 拒绝，不释放任何用途。
     * 只有合法 `Complete` 才解除该条提交；一次性命令单元在全部提交证明后自动释放用途，
     * 可重提交命令单元则继续保活，直到所有者确认 reset/discard。
     */
    FrameDiag ReportCompletion(uint64_t queue_instance,uint64_t submit_serial,
                               DependencyCompletion result);

    /// 非阻塞查询本命令单元的每条在飞凭据；只回报已证明完成的提交。
    /// Pending/Unknown 保留原用途并返回非成功，不借用其它帧事务的依赖表。
    FrameDiag PollCompletions(const SubmissionCompletionOracle &oracle);

    /// 驱动重录前预检；不会释放上一段命令仍持有的用途。
    FrameDiag CheckReset(const CommandOwner &command_owner) const;

    /* ── 关闭、重置与丢弃 ─────────────────────────────────────────── */

    /// 请求关闭：此后拒绝新用途、新 secondary 关联与**新重提交**，只允许完成收敛。
    FrameDiag BeginClosing();

    /// 请求丢弃（仅限从未绑定提交的确定未提交路径）。
    FrameDiag RequestDiscard(const char *reason);

    /// 命令所有者确认丢弃（身份必须与 `Open` 时一致）。
    FrameDiag ConfirmDiscard(const CommandOwner &command_owner,const char *reason);

    /**
     * 命令所有者确认 reset：清空用途与关联，允许重新录制。
     * 仍有未证明完成的提交 ⇒ `Rejected`（在飞使用不得被 reset 抹掉）。
     */
    FrameDiag ConfirmReset(const CommandOwner &command_owner,const char *reason);

    void MarkSubmitUnknown(const char *reason);
    void MarkDeviceLost(const char *reason);

    /* ── 查询与审计 ───────────────────────────────────────────────── */

    ResourceUseSetState GetState() const;
    bool IsFrozen() const;
    bool IsResubmittable() const;
    bool IsClosing() const;
    const CommandOwner & GetOwner() const;
    const char * GetLabel() const;

    uint32_t GetActiveUseCount() const;
    uint32_t GetInitialReserve() const;
    uint32_t GetHardBudget() const;
    uint32_t GetUseStorageCapacity() const;
    uint32_t GetUseSlotCount() const;
    uint32_t GetLiveSubmitCount() const;
    uint32_t GetBoundSubmitCount() const;
    uint32_t GetSecondaryCount() const;
    uint32_t GetUnprovenUseCount() const;
    uint32_t GetActiveGroupHoldCount() const;
    bool IsGroupHeldMember(const ResourceIdentity &member) const;
    FrameDiag GetLastDiag() const;

    /// 是否仍保活任何资源用途（未提交录制、在飞提交、可重提交命令单元都为 true）。
    bool HasLiveUses() const;

    /// 该用途当前是否已绑定至少一次提交。
    bool HasBoundSubmission(const ResourceLease &lease) const;

    /// 按资源键查用途（未持有返回 false）。
    bool QueryUse(const ResourceIdentity &key,ResourceUsage &out_usage,uint32_t &out_closure) const;

    void GetReport(ResourceUseSetReport &out) const;
    void AppendReportLine(AnsiString &out) const;

    /* ── R0 诊断与可选追踪 ─────────────────────────────────────────── */

    /// 集合外登记失败回灌（借用失败、类型不符、必需缺失等）；不改变任何控制流。
    void NoteExternalUseFailure(const char *site,const char *reason,bool required,
                                const ResourceIdentity &key=ResourceIdentity(),bool identity_resolved=false,
                                uint64_t handle_bits=0u,ResourceUsage usage=ResourceUsage::Read,
                                FrameSubmitStatus status=FrameSubmitStatus::Invalid);
    /// 功能明确未启用而跳过（单列，不算失败）。
    void NoteExternalUseDisabled(const char *site,const char *reason,
                                 const ResourceIdentity &key=ResourceIdentity(),bool identity_resolved=false,
                                 uint64_t handle_bits=0u,ResourceUsage usage=ResourceUsage::Read);
    bool IsUseTraceEnabled() const;
    uint32_t GetUseTraceCount() const;
    uint32_t GetUseTraceDropped() const;
    bool GetUseTraceEvent(uint32_t index,UseSetTraceEvent &out) const;
    /// 输出摘要（计数口径）；`dump_events` 时逐条输出环形缓冲记录。
    void LogUseTraceSummary(const char *site,bool dump_events=false) const;
};//class ResourceUseSet

/**
 * 一次驱动提交的共享证据组（R3 `rh3-evidence-reserve`）。
 *
 * 一次 `vkQueueSubmit2` 可以并入多个命令单元，它们共用**同一个** token；
 * 若这些命令单元还共用同一个帧事务，该事务只被预留/绑定一次。
 *
 * 生命周期严格三段：
 * - `Prepare()`：驱动调用**之前**完成全部可失败判定，全有或全无（任一步失败即回滚）；
 * - `Commit()`：驱动成功之后绑定，零分配、无失败窗口；
 * - `Cancel()` / `MarkUnknown()`：确定性未提交 / 可能已发出的处置。
 *
 * 定长栈对象，不持有任何堆内存，也不延长任何对象寿命。
 */
class UseSetSubmitGroup
{
    OBJECT_LOGGER

protected:
    ResourceUseSet   *sets[kResourceUseSetMaxGroup];
    UseSetReservation reservations[kResourceUseSetMaxGroup];
    uint32_t          set_count;

    FrameSubmission  *transactions[kResourceUseSetMaxGroup];
    SubmitReservation tx_reservations[kResourceUseSetMaxGroup];
    uint32_t          tx_count;

    bool prepared;
    bool settled;

    void RollbackLocked(const char *reason);
    void Clear();

public:
    UseSetSubmitGroup();

    /**
     * 驱动前预留。`in_count==0` 视为无参与方（成功但不预留）。
     * 超过定长、空指针、重复命令单元、任一集合或事务拒绝 ⇒ 返回该拒绝原因，
     * 且已预留项全部回滚，调用方不得触碰驱动。
     */
    FrameDiag Prepare(ResourceUseSet *const *in_sets,uint32_t in_count);

    /// 驱动成功后把同一个 token 绑给全部集合与全部事务。零分配。
    void Commit(const GpuSubmissionToken &token);

    /// 确定性未提交：释放全部预留，保持原状态。
    void Cancel(const char *reason);

    /// 驱动可能已发出：不得回滚，全部转不可判定并保守保活。
    void MarkUnknown(const char *reason);

    uint32_t GetCount() const;
    uint32_t GetTransactionCount() const;
    bool IsPrepared() const;
};//class UseSetSubmitGroup

/* ── rh9-dispatch-lifecycle：进程级派发窗普查（命令单元粒度）──────────────────
 *
 * 关闭报告 `res_blockage` 的 `recording_units` / `recorded_units` 读的就是这两个数：
 *   - `Recording`：**正在录制**、尚未 End 的命令单元；
 *   - `Recorded` ：**已录制未提交**的命令单元（既没提交也没确认丢弃）。
 *
 * 两者都属于「外部持有者占用」——生产者已停之后只有持有者本人能解除，因此它们在
 * 单一静默点之前阻塞关闭不构成循环（见 `ResourceCloseBlockage` 的设计说明）。
 *
 * 之所以放在本文件而不是各上下文的 static：静默点前门是**设备级**的，而命令单元的
 * 持有者分布在多个上下文与命令缓冲；分成多套计数会出现「一处归零、另一处没算」的假绿。
 *
 * 计数由 `ResourceUseSet` 自身在状态迁移处按翻转位维护（幂等分支不重复计数，析构退还
 * 残余），不创建任何 Vulkan 对象，因此可纯 CPU 单测。口径是**命令单元**而非帧事务：
 * 一个 `FrameSubmission` 可被多个命令单元共享，用事务数冒充命令单元数会低估占用。
 */
void    UseSetAuditAddRecording(int64_t delta);   ///<正在录制的命令单元数
void    UseSetAuditAddRecorded(int64_t delta);    ///<已录制未提交的命令单元数
int64_t UseSetAuditRecording();
int64_t UseSetAuditRecorded();

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
