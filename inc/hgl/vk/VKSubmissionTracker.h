#pragma once

#include<hgl/vk/VK.h>
#include<hgl/vk/VKSubmissionToken.h>
#include<hgl/sync/Mutex.h>
#include<hgl/sync/Atomic.h>
#include<hgl/type/ValueArray.h>
#include<hgl/time/TimeConst.h>
#include<hgl/log/Log.h>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk{

struct SubmissionRing;
struct QueueDomain;
class SubmissionTracker;
class Fence;

/**
 * 提交完成查询的结构化结果（方案 A §4.1）。
 *
 * 取代 `bool`：调用方必须能区分「还没完成」与「无法证明/已失效」。
 * 只有 `Complete` 才允许回收 GPU 资源；`Pending` 不是错误，但同样不得回收。
 */
enum class SubmissionQueryResult:uint8_t
{
    Pending,        ///< 已提交，尚不能证明完成。可稍后重试。
    Complete,       ///< 已证明完成（fence 信号，或 fence 环槽已被后续提交复用）。
    Invalid,        ///< token 身份/代际/序号不匹配，或记录已被回收：不能猜测完成。
    DeviceLost,     ///< 该队列或设备已确认丢失。
    Error,          ///< 其它错误：探针缺失、记录被放弃、tracker 已关闭。
};

inline const char * SubmissionQueryResultName(const SubmissionQueryResult result)
{
    switch(result)
    {
        case SubmissionQueryResult::Pending:    return "Pending";
        case SubmissionQueryResult::Complete:   return "Complete";
        case SubmissionQueryResult::Invalid:    return "Invalid";
        case SubmissionQueryResult::DeviceLost: return "DeviceLost";
        case SubmissionQueryResult::Error:      return "Error";
    }
    return "Unknown";
}

/// 记录状态机：Reserved →(vkQueueSubmit 成功) Submitted → Complete；失败路径 Abandoned。
enum class SubmissionRecordState:uint8_t
{
    Reserved,
    Submitted,
    Complete,
    Abandoned,
};

/**
 * 一次提交的设备级记录。
 *
 * 生命周期不再依附于 `DeviceQueue` wrapper：wrapper 注销后记录仍然可查询，
 * 这是「凭据在持有者存活期内始终可判定」的基础（方案 A §4.1）。
 */
struct SubmissionRecord
{
    GpuSubmissionToken    token;                              ///< 与交给调用方的 token 同值
    uint64_t              epoch        = 0;                   ///< 记录槽复用代数（防 ABA）
    uint32_t              lease_count  = 0;                   ///< 在租证据数；>0 时禁止回收
    SubmissionRecordState state        = SubmissionRecordState::Reserved;
};

/**
 * 关闭判定的可审计拒绝原因（R2-A，方案 A §4.4 / §4.6）。
 *
 * `SubmissionTracker::TryBeginShutdown()` / `CanClose()` 在**同一次** `state_lock`
 * 采样内填写本结构，避免「先查记录数再查租约数」之间被并发推进、导致上报与实际不一致。
 * 全零即表示 tracker 内不存在无法判定的证据，允许关闭。
 */
struct ShutdownBlockage
{
    uint32_t unproven_submitted  = 0;   ///< 已提交但未证明完成（非 device_lost 环）→ 阻止关闭
    uint32_t unresolved_reserved = 0;   ///< 预留未绑定（`Reserved`）→ 阻止关闭（可 `AbandonSubmission` 处置）
    uint32_t outstanding_leases  = 0;   ///< 仍被外部持有的证据租约 → 阻止关闭（§4.1）
    uint32_t device_lost_records = 0;   ///< device_lost 环上未证明的记录 → **不**阻止关闭（走终态出口）

    /*
     * R2-E 可发现性（N7）：光有计数无法回答「是谁还没退」。以下字段把**首个**持有
     * 未证明记录的提交环身份带出，使其能与 `[QUEUE]`/`[SUBMIT]` 日志对上；
     * 环按物理队列划分，故 `first_blocking_queue` 直接指出是哪条队列的工作证明不了。
     * 仅诊断用，不参与 `BlocksClose()` 判定。
     */
    uint32_t blocking_rings          = 0;   ///< 持有未证明记录的环数量
    uint64_t first_blocking_ring_id  = 0;   ///< 首个这样的环身份（= DeviceQueue::instance_id）
    uint64_t first_blocking_queue    = 0;   ///< 该环的 `VkQueue` 句柄值（转整数便于打日志）

    bool BlocksClose() const
    {
        return unproven_submitted!=0u || unresolved_reserved!=0u || outstanding_leases!=0u;
    }
};

/**
 * 「这条记录对应的 GPU 工作完成了吗」的后端探针。
 *
 * 抽出来的目的：记录状态机、租约、同步域这些逻辑必须能在纯 CPU 台架里测；
 * 真实实现（查 `Fence` 状态）由 `DeviceQueue` 侧注册。
 *
 * 实现约束：**不得**实现为无界等待；`timeout_ns==0` 必须等价于非阻塞轮询。
 */
class ISubmissionProbe
{
public:
    virtual ~ISubmissionProbe()=default;

    /// 非阻塞查询某记录的当前状态。
    virtual SubmissionQueryResult Probe(const SubmissionRecord &record)=0;

    /// 有限等待。`timeout_ns` 为纳秒；0 表示只轮询一次。
    virtual SubmissionQueryResult Wait(const SubmissionRecord &record,const uint64_t timeout_ns)=0;
};

/**
 * 完成判定所需的**队列身份来源**（R3 `rh3-completion-query`）。
 *
 * 把「我是谁 / 我的环还在不在 / 我的记录权威在哪」从 `DeviceQueue` 抽出来，
 * 使生产判定器 `DeviceQueueCompletionOracle` 只依赖结构化查询，
 * 且能在无 `VkDevice` 的纯 CPU 台架上被逐条驱动（伪造 token / 注销 / 回收 / 设备丢失）。
 *
 * 实现约束：四个方法都必须返回**实时**状态，不得快照——
 * wrapper 注销、tracker 关闭都可能在两次查询之间发生。
 */
class ISubmissionQuerySource
{
public:
    virtual ~ISubmissionQuerySource()=default;

    /// 本 wrapper 的进程内唯一身份（token.queue_instance 必须与之相等）。
    virtual uint64_t GetInstanceId() const=0;

    /// 设备实例代际（token.device_generation 必须与之相等）。
    virtual uint64_t GetDeviceGeneration() const=0;

    /// 本 wrapper 的提交环是否仍注册在 tracker 中。
    virtual bool IsRingRegistered() const=0;

    /// 提交记录权威；未注册成功时可能为 nullptr。
    virtual SubmissionTracker * GetSubmissionTracker() const=0;
};

/**
 * 证据租约（RAII，可复制）。
 *
 * 复制 = 追加一次租约；析构或 `Release()` = 释放一次租约。
 * 只要仍有租约，tracker 不得回收该记录，也不得因记录回收而改变判定结果。
 * 租约的生命周期必须短于其 tracker（tracker 关闭后一律返回 `Error`/`Invalid`）。
 */
class SubmissionEvidence
{
    friend class SubmissionTracker;

    SubmissionTracker *tracker    = nullptr;
    uint64_t          ring_id     = 0;
    uint64_t          serial      = 0;
    uint64_t          epoch       = 0;
    GpuSubmissionToken token;      ///< 租约绑定的凭据（获取时快照，终生不变）

public:

    SubmissionEvidence()=default;
    ~SubmissionEvidence();

    SubmissionEvidence(const SubmissionEvidence &other);
    SubmissionEvidence &operator=(const SubmissionEvidence &other);

    SubmissionEvidence(SubmissionEvidence &&other) noexcept;
    SubmissionEvidence &operator=(SubmissionEvidence &&other) noexcept;

    /// 是否仍持有租约（false = 空句柄或已被 Release）
    bool IsValid() const { return tracker!=nullptr; }

    /// 关联的提交凭据（无租约时返回全零 token）
    const GpuSubmissionToken & GetToken() const;

    /// 非阻塞查询。恒等于 `Wait(0)` 的判定，但不会调用后端等待。
    SubmissionQueryResult Query() const;

    /// 有限等待。`timeout_ns==0` 表示非阻塞轮询。**没有无界等待接口**。
    SubmissionQueryResult Wait(const uint64_t timeout_ns=HGL_NANO_SEC_PER_SEC);

    /// 提前释放租约（析构会自动调用，重复调用安全）。
    void Release();

    /// 诊断：本证据是否仍持租约。
    bool HoldsLease() const { return tracker!=nullptr; }
};

/**
 * 队列同步域守卫（RAII）。
 *
 * 一个物理 `VkQueue` 一把锁：`Submit` / `Present` / `vkQueueWaitIdle` 共享同一域，
 * 因为它们是同一个 `VkQueue` 上的 external synchronization 对象。
 * 多个 `DeviceQueue` wrapper 指向同一物理队列时自动归并到同一域。
 *
 * 加锁顺序（方案 A §4.1，全局约定，禁止违反）：
 *   1. `QueueSyncGuard`（队列域锁）→ tracker 状态锁：**允许**且必须是这个顺序。
 *   2. tracker 状态锁 → 队列域锁：**禁止**。
 *   3. 环内 `fence_lock`（保护 fence 的观察/Reset/`queue_submitted`）与状态锁、域锁
 *      **一律不嵌套**：先释放一把再取另一把。
 *   4. 状态锁内永不触碰 Vk 对象。fence 查询与有限等待只在 `fence_lock` 内进行；
 *      `vkQueueWaitIdle` 这类按队列序列化的无界操作只允许持有域锁。
 *
 * ⚠ `hgl::Mutex` **不可重入**：已持有某域锁的调用栈内绝不能再调用同队列的
 *   `DeviceQueue::Submit` / `Present` / `WaitQueue`，否则自死锁。需要嵌套时先 `Unlock()`。
 *   目前仓库内不存在这种调用点；新增调用点时必须复查。
 */
class QueueSyncGuard
{
    SubmissionTracker *tracker;
    Mutex             *mutex;
    bool              held;

public:

    QueueSyncGuard(const QueueSyncGuard &)=delete;
    QueueSyncGuard &operator=(const QueueSyncGuard &)=delete;

    /// 阻塞获取该物理队列的同步域。`queue==VK_NULL_HANDLE` 时不持锁（`IsHeld()==false`）。
    QueueSyncGuard(SubmissionTracker *tracker_, VkQueue queue);

    ~QueueSyncGuard();

    /// 未持锁时补一次限时获取；返回是否成功。用于「取不到锁就本轮跳过」的调用点。
    bool TryLock(const double timeout_seconds);

    bool IsHeld() const { return held; }

    /// 主动释放（析构前调用；析构对未持锁状态安全）。
    void Unlock();
};

/**
 * 设备级提交追踪器（方案 A §4.1 / R1）。
 *
 * 职责：
 * - 持有每次提交的身份（queue_instance + device_generation + submit_serial + fence_index）
 *   与状态，提供 `AcquireEvidence / Query / Wait / ReleaseEvidence`；
 * - 持有每个提交环（wrapper 身份 + fence 环槽位数 + 提交计数），
 *   使 wrapper 注销后 token 仍可判定；
 * - 维护 `VkQueue` → 同步域锁 的映射；
 * - 一切分配发生在 `vkQueueSubmit*` **之前**：`ReserveSubmission()` 成功后，
 *   `CommitSubmission()` 不再分配内存，因此不存在「提交成功但证据丢失」的窗口。
 *
 * fail-closed 原则：任何无法证明的路径一律返回 `Pending`/`Invalid`/`Error`，
 * 绝不返回 `Complete`。`submit_serial` 逼近回绕时环被冻结并拒绝新预留。
 *
 * 线程模型：内部单锁保护环与记录；查询路径先取快照、放锁，再调探针。
 */
class SubmissionTracker
{
    OBJECT_LOGGER

    hgl::ValueArray<SubmissionRing*> rings;
    hgl::ValueArray<QueueDomain*> domains;

    mutable Mutex state_lock;
    uint64_t device_generation;
    uint64_t serial_freeze_limit;
    uint32_t max_records_per_ring;
    ISubmissionProbe *probe;
    /// 设备级提交纪元（可空）：每次成功提交自增，用于判定静默证明是否过期。
    hgl::atom_uint64 *submit_epoch_counter = nullptr;
    bool    closed;
    uint64_t total_reservations;      ///< 诊断：累计预留数
    uint64_t rejected_reservations;   ///< 诊断：累计拒绝预留数（含冻结/满/未注册）
    uint64_t untracked_queue_ops;     ///< 诊断：同域但无记录的 raw 队列操作数（R1-4 隔离标注）
    bool    wrap_reported;

    SubmissionRing * FindRing(uint64_t ring_id) const;
    QueueDomain *    FindDomain(VkQueue queue) const;
    bool             RecycleRingHead(SubmissionRing &ring);
    bool             IsProvableCompleteLocked(const SubmissionRing &ring,
                                              const SubmissionRecord &record) const;
    SubmissionQueryResult EvaluateLocked(const SubmissionRing &ring,
                                        const SubmissionRecord &record) const;
    uint32_t GetOutstandingLeaseCountLocked() const;
    void     SampleShutdownBlockageLocked(ShutdownBlockage &out) const;

public:

    /// 每环保留的记录上限。超限时先回收队首；回收不了则拒绝新提交（fail-closed）。
    static constexpr uint32_t kDefaultMaxRecordsPerRing = 128;

    /// `submit_serial` 达到该上限即冻结环（预留留出的安全余量，避免回绕后序号重复）。
    static constexpr uint64_t kDefaultSerialFreezeLimit = 0xFFFFFFFFFFFFFFFEull;

    /// 必须带设备代际构造：token 的身份字段之一，终生不变。
    SubmissionTracker() = delete;

    /**
     * @param device_generation_    本 `VkDevice` 实例的代际（`VulkanDevAttr::device_generation`）
     * @param max_records_per_ring_ 每环记录上限，至少为 1
     * @param serial_freeze_limit_  回绕冻结阈值；可下调以便纯 CPU 台架验证 fail-closed 行为
     */
    explicit SubmissionTracker(const uint64_t device_generation_,
                               const uint32_t max_records_per_ring_ = kDefaultMaxRecordsPerRing,
                               const uint64_t serial_freeze_limit_ = kDefaultSerialFreezeLimit);

    ~SubmissionTracker();

    SubmissionTracker(const SubmissionTracker &)=delete;
    SubmissionTracker &operator=(const SubmissionTracker &)=delete;

    /**
     * 绑定设备级「提交纪元」计数器（可空）。
     *
     * 每次成功提交自增。设备静默证明记录自己的纪元，只有纪元未变时才仍
     * 有效——静默之后的新提交会把旧证明作废，避免用过期证据退休。
     */
    void SetSubmitEpochCounter(hgl::atom_uint64 *counter) { submit_epoch_counter = counter; }

    /* ── 探针 ───────────────────────────────────────────────────────────── */

    /**
     * 设置外部完成探针。传 `nullptr` 回到默认后端。
     *
     * 默认后端 = 注册环时移交的 fence 环（`Fence::GetStatus` / `Fence::Wait`），
     * 只在**不持有任何锁**时调用 Vk 等待/查询，且结果只向「Complete」固化，
     * 因此竞态最坏只得到保守的 `Pending`，绝不会误判完成。
     */
    void SetProbe(ISubmissionProbe *probe_);
    ISubmissionProbe * GetProbe() const { return probe; }

    /* ── 环生命周期（由 DeviceQueue wrapper 调用） ──────────────────────── */

    /**
     * 注册一个提交环。`ring_id` 必须是 wrapper 的进程唯一身份（`DeviceQueue::instance_id`），
     * 且在该 tracker 内未被占用。`vk_queue` 为真实物理队列句柄，用于同步域归并。
     *
     * `fences` 为 wrapper 的 fence 环（长度 `fence_count`，`new Fence*[n]` 分配）。
     * **传入即移交所有权**：tracker 负责在自身销毁时释放全部槽位并 `delete[]` 数组，
     * wrapper 不得再自行销毁 —— 这样「wrapper 注销后 token 仍可判定」才成立，
     * 也消除了 `~DeviceQueue` 删除在飞 fence 的缺陷（方案 A §5 R1-1）。
     * 传 `nullptr` = 无真实 fence（CPU 场景），此时只能依赖外部 `ISubmissionProbe` 证明完成。
     *
     * @return false = 参数非法、重复注册，或 tracker 已关闭
     */
    bool RegisterRing(const uint64_t ring_id,const VkQueue vk_queue,const uint32_t fence_count,
                      Fence ** fences=nullptr);

    /**
     * 注销 wrapper。**记录与 fence 环不随之失效**：环对象连同其 fence 一直存活到
     * tracker 自身销毁（`~VulkanDevAttr` 早于 `vkDestroyDevice`），这样
     * 「wrapper 注销后已签发 token 仍可判定」与 fence 引用不被悬空同时成立。
     * 注销后该环不再接受新的预留。
     *
     * @return false = ring_id 未注册（或已注销）
     */
    bool UnregisterRing(const uint64_t ring_id);

    bool IsRingRegistered(const uint64_t ring_id) const;
    bool HasRing(const uint64_t ring_id) const;

    /// 在册环总数（含已注销但记录/fence 仍保活者）。
    uint32_t GetRingCount() const;

    /// 仍有 wrapper 在册（未注销）的环数：用于「已追踪 vs 未覆盖」覆盖计数。
    uint32_t GetRegisteredRingCount() const;

    /* ── 提交预留 / 绑定（全部在 vkQueueSubmit 之前） ───────────────────── */

    /**
     * 预留一次提交：分配 `submit_serial` 与 fence 环槽位，并完成记录内存准备。
     *
     * 同一环同时只允许一个未绑定的预留（外层必须由 `QueueSyncGuard` 串行化）。
     *
     * @return false = 未注册/已冻结/记录无法回收/回绕 ⇒ **调用方不得提交**
     */
    bool ReserveSubmission(const uint64_t ring_id,uint64_t *out_serial,uint32_t *out_slot);

    /**
     * `vkQueueSubmit*` 成功后绑定记录并生成 token。不分配内存。
     *
     * @return false = 预留不匹配（内部一致性错误），token 不会被写出
     */
    bool CommitSubmission(const uint64_t ring_id,const uint64_t serial,const uint32_t slot,
                          GpuSubmissionToken *out_token);

    /// `vkQueueSubmit*` 失败或提交前的其它中止路径：释放预留，不推进提交计数。
    ///
    /// 只把**仍为 `Reserved` 且槽位一致**的记录改判为 `Abandoned`；在飞（`Submitted`）记录
    /// 不改判——否则 `CanClose` 会把未完成的提交当作已处置而放行、fence 可能在 pending 时销毁。
    void AbandonSubmission(const uint64_t ring_id,const uint64_t serial,const uint32_t slot);

    /* ── 证据租约 ───────────────────────────────────────────────────────── */

    /**
     * 由 token 获取证据租约。身份（queue_instance/device_generation）、序号、槽位
     * 任一不匹配，或记录已回收 ⇒ 返回 false 且 `out` 保持为空句柄。
     */
    bool AcquireEvidence(const GpuSubmissionToken &token,SubmissionEvidence *out);

    /// 释放租约（内部由 `SubmissionEvidence` 调用）。重复/未知句柄安全无副作用。
    void ReleaseEvidence(const uint64_t ring_id,const uint64_t serial,const uint64_t epoch);

    /// 复制证据时追加一次租约（内部由 `SubmissionEvidence` 调用）。
    void AcquireExtraLease(const uint64_t ring_id,const uint64_t serial,const uint64_t epoch);

    /// 无租约的一次性查询：不产生记录引用，供既有 `bool` 适配层使用。
    SubmissionQueryResult QueryToken(const GpuSubmissionToken &token) const;

    /**
     * 纯结构校验（R3 `rh3-completion-query`）：**不声称任何完成事实**。
     *
     * 校验项与 `QueryToken` 的前缀逐字一致：tracker 未关闭、token 有效、
     * 设备代际相符、环存在、槽位在范围内、序号不超过成功提交总数、
     * 且 `(serial-1) % fence_count == fence_index`。
     *
     * 用途：`QueryToken` 返回 `Invalid` 时区分「伪造 token」与
     * 「真实 token 但记录已被证明后回收」——前者结构必然不成立，
     * 后者结构仍然成立。调用方据此决定能否采信已证明水位，
     * 从而杜绝「裸水位绕过校验」。
     */
    bool ValidateTokenStructure(const GpuSubmissionToken &token) const;

    /// 无租约的有限等待：先查，未完成再走探针。`timeout_ns==0` 即非阻塞。
    SubmissionQueryResult WaitToken(const GpuSubmissionToken &token,const uint64_t timeout_ns) const;

    /**
     * 等待「当前占用 `slot` 槽位的最近一次提交」结束。
     *
     * 语义与既有 `DeviceQueue::WaitFenceAt` 对齐：该槽位没有仍在飞记录 ⇒ `Complete`
     * （视为可安全复用），有则有限等待。`timeout_ns==0` = 非阻塞轮询。
     */
    SubmissionQueryResult WaitSlot(const uint64_t ring_id,const uint32_t slot,const uint64_t timeout_ns) const;

    /**
     * 原始 fence 等待：返回 `VkResult`，用于需要保留驱动返回码语义的既有调用点
     * （如 `DeviceQueue::WaitLastSubmitFence` 的日志）。与 `RecycleFenceSlot` 共用
     * 环 `fence_lock`，因此不会与槽位复用（`vkResetFences`）竞态。
     *
     * @return fence 的 `vkWaitForFences` 结果；环/槽位/fence 无效 ⇒ `VK_ERROR_INITIALIZATION_FAILED`。
     */
    VkResult WaitFenceSlot(const uint64_t ring_id,const uint32_t slot,const uint64_t timeout_ns) const;

    /// 取环内某槽位的 fence 对象（所有权仍在 tracker）。未注册/无 fence 环/越界 ⇒ nullptr。
    /// 仅用于只读用途（取 `VkFence` 句柄、日志）；fence 状态变更必须走
    /// `RecycleFenceSlot` / `MarkFenceSubmitted`，不得直接改字段。
    Fence * GetRingFence(const uint64_t ring_id,const uint32_t slot) const;

    /**
     * 复位槽位 fence 以便下一次提交复用（§4.1「禁止查询与 reset 竞态」）。
     *
     * 整个「取状态 → 有限等待 → `vkResetFences` → 清 `queue_submitted`」序列在该环的
     * `fence_lock` 内**原子**完成，因此并发的 Query/Wait 不会观察到一个半复位的 fence，
     * 也不会与 Reset 同时命中同一个 `VkFence`。GPU 等待只受 `timeout_ns` 约束，
     * 不持有域锁与状态锁。
     *
     * @return `VK_SUCCESS` 可复用；`VK_NOT_READY`/`VK_TIMEOUT` 仍在飞；
     *         `VK_ERROR_DEVICE_LOST` 设备终态（环已固化 device_lost）；
     *         `VK_ERROR_INITIALIZATION_FAILED` 环/槽位/fence 无效。
     */
    VkResult RecycleFenceSlot(const uint64_t ring_id,const uint32_t slot,const uint64_t timeout_ns);

    /**
     * 标记槽位 fence「已随一次成功提交在飞」（提交侧专用，环 `fence_lock` 内写入）。
     * fence 对象归 tracker 所有，wrapper 不再直接改其字段。环/fence 无效时静默忽略。
     */
    void MarkFenceSubmitted(const uint64_t ring_id,const uint32_t slot);

    /* ── wrapper 状态代理（wrapper 注销后仍可用） ───────────────────────── */

    uint64_t GetSubmitCount(const uint64_t ring_id) const;

    /**
     * @brief 该环「已证明完成」的最高 `submit_serial`（GPU 静默水位线，R5-a）。
     *
     * 语义：返回值 `W` 表示**该环上所有 `submit_serial <= W` 的提交都已证明完成**，
     * 因此以同一序号域记账的资源使用（`ready_epoch` / `last_touch_serial`）凡 `<= W`
     * 即可安全回收。与 `GetSubmitCount()` 同一序号域（见 `DeviceQueue::GetSubmitCount`），
     * 可直接喂给 `ActiveRowPool::ReleaseDeferred` 的 `completed_epoch`。
     *
     * 「已证明」的判定复用 `IsProvableCompleteLocked`，不新造口径：
     * - `Complete`（探针/fence 观察已落定）⇒ 已证明；
     * - `Submitted` 且后续提交已绕过其 fence 槽位 ⇒ 已证明（环复用证明）；
     * - `Submitted` 但未取得上述证明、或仍处 `Reserved`（预留未绑定）⇒ **中断水位线**；
     * - `Abandoned` 从未到达 GPU，不阻塞水位线，但**不作为水位线取值**——
     *   `submit_count` 只在 `CommitSubmission` 推进，被放弃的 serial 会被后续真实提交复用。
     *
     * 水位线按环内 FIFO 连续前缀推进（记录按 serial 递增追加，仅队首可被证明后移除），
     * 因此不存在「跳过中间未证明记录而推进」的可能。
     *
     * 与 `CanClose()` 的**有意差异**：本函数**不**把 `lease_count>0` 计入阻塞。租约只表示
     * 「证据仍被持有、账本暂不可回收」，不表示 GPU 未完成；若按租约停滞水位线，一个长期
     * 持有证据的提交会让其后所有已完成提交永远无法回收，重新退化成无限 pin。
     * 关闭仲裁仍需租约清零（`BlocksClose()` 包含 `outstanding_leases`）。
     *
     * fail-closed：tracker 已关闭（`BeginShutdown()` 可无证明地终态化）、环未注册、
     * 或环已 `device_lost` 时一律返回 `0`——本函数**不**声称任何完成事实，
     * 关闭期的整体回收由调用方显式使用 `UINT64_MAX` 口径完成。
     *
     * 纯 CPU 查询：只在状态锁内读账本，**不触碰任何 Vk 对象**、不做 fence 等待；
     * 未证明的记录需由调用方先经 `ResolveSubmittedRecords()` / `QueryToken()` 观察推进。
     */
    uint64_t GetProvenCompletedSerial(const uint64_t ring_id) const;

    uint32_t GetFenceCount(const uint64_t ring_id) const;
    uint32_t GetCurrentFenceIndex(const uint64_t ring_id) const;
    uint32_t GetLastSubmittedFenceIndex(const uint64_t ring_id) const;
    bool     IsFrozen(const uint64_t ring_id) const;
    bool     IsRingDeviceLost(const uint64_t ring_id) const;
    uint64_t GetDeviceGeneration() const { return device_generation; }
    uint64_t GetSerialFreezeLimit() const { return serial_freeze_limit; }

    /// 标记某个环（或全部环）设备丢失。此后一律返回 `DeviceLost`。
    void MarkDeviceLost(const uint64_t ring_id);
    void MarkAllDeviceLost();

    /* ── 物理队列同步域 ─────────────────────────────────────────────────── */

    /// 取得（必要时创建）该物理队列的同步域锁。`VK_NULL_HANDLE` 返回 nullptr。
    Mutex * GetQueueSyncMutex(const VkQueue queue);

    uint32_t GetDomainCount() const;

    /**
     * 记账一次「未迁入 tracker 的 raw 队列操作」（§5.2-4 / R1 实施顺序 4）。
     *
     * readback 一类路径自带临时 fence，其完成由自己的 fence 等待证明，不产生
     * 可退休证据；本函数只用于「已追踪 vs 未覆盖」的覆盖度证据，**不参与任何
     * 完成判定**。调用方必须已持有该队列的 `QueueSyncGuard`（否则与受追踪提交
     * 竞争同一 VkQueue），`VK_NULL_HANDLE` 不计。
     */
    void NotifyUntrackedQueueOp(const VkQueue queue);

    uint64_t GetUntrackedQueueOpCount() const;

    /* ── 关闭 ───────────────────────────────────────────────────────────── */

    /**
     * 关闭 tracker：拒绝新的注册/预留/租约，已有租约查询返回 `Error`。
     * 必须在所有 `DeviceQueue` wrapper 注销**之后**、`vkDestroyDevice` **之前**调用。
     */
    void BeginShutdown();

    /**
     * **可判定、可重试**的关闭闸门（R2-A）。与 `BeginShutdown()` 的分工：
     * `BeginShutdown()` 是无条件终态（析构期兜底，语义不变，已被既有测试固化）；
     * 本函数只在 tracker 内不存在「无法判定」的证据时才置 `closed`：
     *
     * - `Submitted` 且未证明完成 → 拒绝（`unproven_submitted`）；
     * - `Reserved`（预留未绑定）→ 拒绝（`unresolved_reserved`，调用方须先
     *   `AbandonSubmission()` 或 `CommitSubmission()` 处置）；
     * - 记录仍有租约未释放 → 拒绝（`outstanding_leases`，§4.1「租约生命周期短于 tracker」；
     *   释放租约是纯 CPU 操作，故不构成死锁）；
     * - 环已 `device_lost` → 其未证明记录**不**阻止关闭（`device_lost_records` 仅作上报），
     *   由关闭仲裁走 `DeviceLostFinalized` 终态出口。
     *
     * 拒绝时**不改变任何状态**：`closed` 仍为 false，`QueryToken`/`WaitToken`/
     * `RecycleFenceSlot`/记账继续可用 ⇒ 调用方可推进退休后重试（`Blocked → … → Closed`）。
     * 已关闭时重复调用返回 true（幂等）。
     *
     * @param out_blockage 可选输出，写入本次采样的判定依据（无论成功与否都会被覆写）。
     * @return true = 已关闭；false = 关闭被推迟，tracker 仍可查询。
     */
    bool TryBeginShutdown(ShutdownBlockage *out_blockage=nullptr);

    /// 只判定不关闭：条件与 `TryBeginShutdown(nullptr)` 一致（已关闭时返回 true）。
    bool CanClose(ShutdownBlockage *out_blockage=nullptr) const;

    /**
     * 主动观察一遍所有「已提交但未证明完成」的记录，并把判定结果写回（R2-E / N7）。
     *
     * `CanClose()` 与 `TryBeginShutdown()` 只**读**状态，从不去问 fence 或探针；关闭流程若
     * 只是睡到超时再采样，完成证明就永远不会到达（关闭期已无新提交 ⇒ 「环槽被后续提交复用」
     * 这条无需探针的证明也不可能成立）。轮询退休的调用方因此在每次尝试前调用本函数，
     * 把「等待」变成「观察」。
     *
     * 判定后端与 `QueryToken()` 逐字一致（外部探针优先，否则查该槽位 fence），
     * 故不新增锁顺序：`state_lock` 在探针/fence 观察之前释放。非 `Complete` 的判定
     * 不改动记录状态；`DeviceLost` 按既有语义整环标记（转由终态出口处理）。
     *
     * @return 本次新判定为 `Complete` 的记录数。0 表示无进展：已注销的环（`UnregisterRing`
     *         后 `vk_queue` 归零但记录按设计继续存活）只能靠此处观察到信号，否则永远阻塞。
     */
    uint32_t ResolveSubmittedRecords();

    bool IsClosed() const { return closed; }

    /**
     * 诊断：仍在环中（未被回收）的记录数与在租约总数。
     *
     * ⚠ 记录数**不要求**关闭时为 0：`UnregisterRing` 只注销身份，记录与 fence 按设计
     *   保活到环回收或设备销毁，静默点也不清空它们。因此「records!=0」本身不是泄漏，
     *   必须用 `AuditRecords()` 逐条归因；真正的泄漏判据是租约数与不可归因数。
     */
    uint32_t GetRecordCount() const;
    uint32_t GetOutstandingLeaseCount() const;

    /**
     * 逐条记录审计（R2）：把「关闭时仍留存 N 条记录」从聚合计数变成可逐条归因的事实。
     *
     * 每条留存记录必须落入下列之一，否则计入 `unaccounted`：
     * - `Complete` / `Abandoned`：终态，仅待回收；
     * - `Submitted` 且按环复用可证明完成（`IsProvableCompleteLocked`）：仅待回收。
     * `Reserved` 与不可证明的 `Submitted` 都是**未收口**项，计入 `unaccounted`。
     *
     * 与 `CanClose()` 的 blockage 口径一致，但额外给出终态分布，使「26 条记录是否
     * 仍需处理」可以被逐条判定，而不是靠 WaitIdle 成功或其他测试日志相同来推断。
     */
    struct RecordAudit
    {
        uint32_t total      = 0;   ///< 留存记录总数（== GetRecordCount()）
        uint32_t complete   = 0;   ///< 终态 Complete
        uint32_t abandoned  = 0;   ///< 终态 Abandoned（从未到达 GPU）
        uint32_t provable   = 0;   ///< Submitted 但可证明完成
        uint32_t reserved   = 0;   ///< 预留未绑定：未收口
        uint32_t unproven   = 0;   ///< Submitted 且不可证明：未收口
        uint32_t leases     = 0;   ///< 在租证据总数
        uint32_t unaccounted= 0;   ///< reserved + unproven

        /// 全部留存记录均已归因且无在租证据 —— 留存是设计行为，不是泄漏。
        bool AllAccounted() const { return unaccounted==0u && leases==0u; }
    };

    /// 只读：在同一次 state_lock 采样内统计，不推进任何记录状态。
    RecordAudit AuditRecords() const;
    uint64_t GetTotalReservations() const { return total_reservations; }
    uint64_t GetRejectedReservations() const { return rejected_reservations; }
};//class SubmissionTracker

/**
 * 在物理队列同步域内执行一次 raw 队列操作（R1-4「未迁移路径」的统一入口）。
 *
 * 用于 readback 一类自带临时 fence、不产生可退休证据的提交/排空：它们必须与
 * `DeviceQueue::Submit/Present/WaitQueue` 互斥于同一个 `VkQueue` 域，但不进 tracker
 * 记录。`tracker` 为空时直接执行——此时设备上不存在任何受追踪提交（`CreateQueue`
 * fail closed），无竞争对象。
 *
 * ⚠ 锁只在 `op()` 期间持有：绝不可把 `vkWaitForFences` / `vkQueueWaitIdle` 之外的
 *   长耗时工作（分配、录制、map）放进 `op()`。
 */
template<typename Op>
inline VkResult RunRawQueueOp(SubmissionTracker *tracker,const VkQueue queue,Op &&op)
{
    if(tracker==nullptr || queue==(VkQueue)0)
        return op();

    QueueSyncGuard guard(tracker,queue);
    tracker->NotifyUntrackedQueueOp(queue);

    return op();
}

}//namespace hgl::vk

#include<hgl/vk/VkCompat.h>
