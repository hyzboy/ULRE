#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/type/String.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 设备关闭仲裁（方案 A §4.4 状态机 / §4.6 接口；批次 R2-B）。
 *
 * 设计要点：
 *
 * 1. 关闭结果必须是可上报的结构，禁止用 bool/nullptr/空集表达失败语义（§4.6）。
 * 2. 真正的 Vk 拆除动作全部放在 IDeviceCloseHooks 的实现里；本头文件的
 *    RunDeviceCloseStateMachine() 只做「按权威次序推进 + 判定能否继续」，
 *    不触碰任何 Vk 句柄，因此可在纯 CPU 台架中注入假副作用完整覆盖
 *    超时 / 错误 / 设备丢失 / 重试成功 四类路径。
 * 3. Blocked / DeviceLostFinalized / DeviceLostLeaked 都是出口，不是静默行为：
 *    都会在 DeviceCloseReport 里带上阶段、身份与 tracker 采样依据。
 */

/// 关闭仲裁的终态。
enum class DeviceCloseStatus:uint8_t
{
    Closed,                 ///< 走完全部阶段，Vk 设备已销毁。
    GatePrepared,           ///< CPU 访问预检门已完成（索引准入关闭 + 访问者排空），不是终态。
                            ///< 宿主 PrepareClose 还建立 GPU 静默；以 quiesce_proven 单独取证。
    ResourcesRetired,        ///< 贡献者资源已退休，依赖对象仍存活，等待退休访问封门。
    RetirementSealed,       ///< 退休期管理访问已关闭并排空：**不是**终态，设备可能仍存活。
    Blocked,                ///< 存在无法判定的证据：关闭被推迟，未销毁任何东西。
    DeviceLostFinalized,    ///< 设备已丢失：跳过静默点，走终态出口释放。
    Error,                  ///< 阶段失败且非设备丢失：保持依赖树，交由调用方决策。
    DeviceLostLeaked,       ///< 设备已丢失且 CPU 索引已排空，但依赖树拆除未完成：
                            ///< 整组上下文保留；**不是**终态成功，不得据此宣称已释放。
};

/// 关闭序列中的阶段（§3.1 权威次序）。
enum class DeviceCloseStage:uint8_t
{
    None = 0,           ///< 尚未开始。
    StopAdmissions,     ///< 新准入一律拒绝。
    StopProducers,      ///< 每个生产者有「已停止」证明。
    ResolveRecorded,    ///< 已录制未提交：普查命令单元派发窗 + 把已完成未观察的提交记录落到 Complete。
                        ///< 设备层不持有首录制者身份，不代为 ConfirmDiscard；残余由
                        ///< `recorded_units` 在静默点之前如实阻塞（见 ResourceCloseBlockage）。
    DrainSubmitted,     ///< 已提交：有限等待 / 推进退休。
    Quiesce,            ///< 唯一的设备级静默点（含 WSI）。此后进入不可逆区。
    RetireResources,    ///< 退休所有 GPU 依赖。
    CloseDomains,       ///< 清域：资源句柄域走准入关闭（TryClose），不是违约兜底。
    SealUseIndex,       ///< 退休期结束：关闭管理侧证据访问并排空在飞访问。
    DrainUseIndex,      ///< 关闭用途索引入口并排空访问租约/在飞查询（唯一可重试的索引阻塞点）。
    DestroyDependents,  ///< 被拥有对象显式销毁。
    DestroyDevice,      ///< tracker 终态 + vkDestroyDevice。
};

const char * DeviceCloseStatusName(DeviceCloseStatus status);
const char * DeviceCloseStageName(DeviceCloseStage stage);

/// 关闭策略：所有等待都必须是有界预算，禁止无界自旋。
struct DeviceClosePolicy
{
    /// 单次退休推进的等待预算。`DrainSubmitted` 最多重试 `drain_attempts` 次，
    /// 因此最坏阻塞时长 ≈ drain_attempts × drain_timeout_ns
    /// 默认取 250ms × 4 ≈ 1s（外加 3 次 retry_sleep），够让退休线程推进一轮，
    /// 又不至于在宿主关闭时把主线程按住数秒。
    uint64_t    drain_timeout_ns       = 250000000ull;   ///< 单次退休推进的等待预算。
    uint32_t    drain_attempts         = 4u;             ///< DrainSubmitted 最大重试次数。
    uint64_t    retry_sleep_us         = 1000ull;        ///< 重试间隔（微秒）；0 = 不让出 CPU。
    bool        finalize_on_device_lost= true;           ///< 设备丢失时是否走终态出口。

    /// `DrainUseIndex` 的单次总预算：关闭索引入口后等待访问租约与在飞查询归零。
    /// 该阶段是**唯一**允许返回可重试 Blocked 的 post-quiesce 阶段，因为它不销毁
    /// 任何对象、只等待外部持有者（命令单元）释放租约。
    uint64_t    use_index_timeout_ns   = 1000000000ull;

    /// 保守默认值：宁可 Blocked 也不销毁未证明的资源。
    static const DeviceClosePolicy & Default();

    /**
     * 只推进到 `DrainUseIndex` 完成为止（预检门）。
     *
     * 宿主用它把「排空 CPU 访问者」提到资源退休/清域/拆依赖之前：一旦预检失败，
     * 后续阶段一个都没有发生，关闭可以真正保证「零销毁」。设备丢失时预检
     * **不**走终态拆除（那会先拆依赖树，宿主随后还要退休它们）。
     */
    bool        prepare_gate_only      = false;
};

/**
 * 资源域占用普查（R3-E）。
 *
 * 为什么需要：`ShutdownBlockage` 只覆盖提交追踪器一侧的证据。资源句柄域
 * （`GenerationalSlotMap`）的未归还借用、仍在录制的命令单元、在世依赖租约
 * 完全不在其中，于是设备可以在资源域仍被占用时判 `Closed`，那些域随后只能由
 * `~GenerationalSlotMap` 的**违约兜底**收场。本结构把这一侧的占用变成可上报事实。
 *
 * **两类占用必须分开**（无租约循环阻塞的关键）：
 * - 外部持有者占用（`borrow_slots` / `recording_units` / `recorded_units` / `dependency_leases`）：
 *   只有协议之外的持有者能解除。生产者此时已停，协议内部不会再产生新的外部占用，
 *   因此在静默点之前阻塞它们**不构成循环**。
 * - 协议自身收敛的占用（`pending_release_tasks`）：在途退休任务要靠 GPU 完成证明
 *   才能收敛，而完成证明要靠关闭协议推进。若把它也算进静默点前的闸门就是真正的
 *   互等。它由贡献者在退休阶段驱动到终态，清域阶段再校验。
 *
 * 诊断字段不参与任何判定：**域仅仅存活不算阻塞**，否则任何尚未回收的空表都会
 * 把关闭永久堵死（与 `ShutdownBlockage::blocking_rings` 同口径）。
 */
struct ResourceCloseBlockage
{
    uint32_t borrow_slots          = 0;   ///< 仍有借用未归还的槽位数
    uint32_t recording_units       = 0;   ///< 仍处于 Recording 的命令单元数
    uint32_t recorded_units        = 0;   ///< 已录制未提交（Recorded）的命令单元数
    uint32_t dependency_leases     = 0;   ///< 指向本域资源的在世依赖租约数
    uint32_t pending_release_tasks = 0;   ///< 绑定释放上下文的在途任务数（协议自身收敛）

    /// **R1-c**：外部消费者份额（在世 `ResourceHolderShare`）。
    ///
    /// 与 `pending_release_tasks` 严格分开：份额只能由业务/消费者归还，协议推进
    /// 不了它；若把它算进"协议自身收敛"那一类，关闭就会在外部持有者仍以为资源
    /// 可用时报告成功。反过来，把它留在静默前闸门里也**不构成循环**——归还份额
    /// 是纯 CPU 行为，不依赖 GPU 完成证明。
    uint32_t external_holders      = 0;

    uint32_t domains_alive         = 0;   ///< 纯诊断：仍 Alive 的域数
    uint32_t domains_closing       = 0;   ///< 纯诊断：已 Closing 未 Closed 的域数
    uint64_t first_blocking_domain = 0;   ///< 纯诊断：首个有占用的域 id（0 = 无）

    /// 静默点之前的闸门：只看外部持有者占用（含在世份额）。
    bool BlocksBeforeQuiesce() const
    {
        return borrow_slots!=0 || recording_units!=0 || recorded_units!=0
            || dependency_leases!=0 || external_holders!=0;
    }

    /// 清域阶段的闸门：在途释放任务此时也必须已收敛。
    bool BlocksClose() const
    {
        return BlocksBeforeQuiesce() || pending_release_tasks!=0;
    }

    /// 多贡献者求和；首个非零域只认第一个，避免后来者覆盖归因。
    void Accumulate(const ResourceCloseBlockage &o)
    {
        borrow_slots          += o.borrow_slots;
        recording_units       += o.recording_units;
        recorded_units        += o.recorded_units;
        dependency_leases     += o.dependency_leases;
        pending_release_tasks += o.pending_release_tasks;
        external_holders      += o.external_holders;
        domains_alive         += o.domains_alive;
        domains_closing       += o.domains_closing;
        if(first_blocking_domain==0)
            first_blocking_domain = o.first_blocking_domain;
    }
};

/**
 * 一次关闭仲裁的完整结果（可审计）。
 *
 * reason 在 Blocked/Error 时必定非空：任何阶段实现返回失败却不填原因，
 * 状态机都会补一个默认原因，避免出现「失败但无从追溯」的结果。
 */
struct DeviceCloseReport
{
    DeviceCloseStatus status = DeviceCloseStatus::Error;
    DeviceCloseStage  stage  = DeviceCloseStage::None;

    uint64_t    device_identity = 0;        ///< device_generation（跨设备可区分）
    VkResult    vk_result       = VK_SUCCESS;
    bool        device_lost     = false;
    uint32_t    attempts        = 0;        ///< DrainSubmitted 实际尝试次数

    // tracker 侧证据快照（关闭被推迟时用于说明「还差什么」）
    uint32_t    rings_left      = 0;
    uint32_t    domains_left    = 0;
    uint32_t    records_left    = 0;
    uint32_t    leases_left     = 0;
    uint64_t    untracked_ops   = 0;

    // R3-C：帧提交事务（RenderTargetData）侧的残余审计。关闭成功的判据是两者归零：
    //  - resource_refs    : 仍被事务持有、未证明可复用的 GPU 资源引用数；
    //  - resource_discards: 已请求丢弃、尚未拿到「命令已丢弃」证据的事务数。
    // 非 0 表示还有资源处于「GPU 可能仍在触碰」状态（契约 §4.4）。
    int64_t     resource_refs     = 0;
    int64_t     resource_discards = 0;
    int64_t     resource_live_tx  = 0;    ///<仍存活的事务数（槽位已分配未销毁）
    ShutdownBlockage blockage;

    /// R3-E：资源句柄域一侧的占用普查（与 blockage 互补，不重叠）。
    ResourceCloseBlockage resource_blockage;

    // `DrainUseIndex` 侧的残余证据：仍持有用途索引访问租约的命令单元数，
    // 以及索引内部仍在飞的查询数。非 0 = 索引不得销毁、依赖树不得拆除。
    uint32_t    use_index_leases       = 0;
    uint32_t    use_index_in_flight    = 0;

    /* 已完成的阶段事实（由状态机与调用方跨重试保留）。
     *
     * `RetireResources` / `CloseDomains` 位于 `DrainUseIndex` 之前：一旦它们
     * 成功，资源和域**已经**被处理。此时索引排空失败返回的 `Blocked` 表示
     * 「不会再有进一步销毁」，而不是「本次调用零副作用」。这两个位让报告
     * 如实说明重试不会重复退休，也避免把 Blocked 误读成「一切尚未开始」。 */
    bool        resources_retired      = false;
    bool        domains_closed         = false;
    bool        dependents_destroyed   = false;

    /// 用途索引的准入已关闭且访问者已排空（预检门完成）。
    bool        use_index_gate_drained = false;

    /// 退休期管理侧访问也已关闭并排空（此后不得再销毁依赖树以外的东西）。
    bool        use_index_retirement_closed = false;

    /// 真实设备级静默点已越过（与 `use_index_gate_drained` 是彼此独立的事实）。
    bool        quiesce_proven          = false;

    AnsiString  reason;

    bool IsTerminalSuccess() const { return status==DeviceCloseStatus::Closed || status==DeviceCloseStatus::DeviceLostFinalized; }

    /// 单行可日志化摘要（审计与 probe 对齐用）。
    AnsiString ToString() const;
};

/**
 * 关闭阶段的副作用实现面。
 *
 * 约定：
 * - 返回 false 表示该阶段未达成；实现必须填写 io.reason（未填则由状态机补默认值），
 *   如与 Vk 调用相关还应填 io.vk_result。
 * - 所有实现都必须是有界操作（§3.3-5）。Quiesce() 是唯一允许调用 vkDeviceWaitIdle
 *   的阶段，且只会在 tracker 证据已可判定之后被调用。
 * - SampleResidual() 只做只读采样，不得改变任何状态。
 */
class IDeviceCloseHooks
{
public:

    virtual ~IDeviceCloseHooks()=default;

    virtual bool StopAdmissions     (DeviceCloseReport &io)=0;
    virtual bool StopProducers      (DeviceCloseReport &io)=0;
    virtual bool ResolveRecorded    (DeviceCloseReport &io)=0;

    /// 推进退休：在 policy.drain_timeout_ns 预算内努力让已提交工作可判定。
    virtual bool DrainSubmitted     (const DeviceClosePolicy &policy,DeviceCloseReport &io)=0;

    /// 仅等待已取得的 CPU 提交窗口退出；设备丢失时也必须完成，且不得等待 GPU。
    virtual bool DrainSubmitAdmissions(const DeviceClosePolicy &,DeviceCloseReport &) { return true; }

    /// 唯一设备级静默点（进入即不可中断）。
    virtual bool Quiesce            (DeviceCloseReport &io)=0;

    virtual bool RetireResources    (DeviceCloseReport &io)=0;

    /// 清域阶段：资源句柄域必须已走准入关闭。只读普查 + 纯函数判定，不做 Vk 调用。
    virtual bool CloseDomains       (DeviceCloseReport &io)=0;

    /**
     * 退休期结束：关闭管理侧证据访问并排空在飞访问。
     *
     * 必须成功之后才能销毁依赖树；失败返回可重试 Blocked（尚未销毁任何东西）。
     */
    virtual bool SealUseIndex        (const DeviceClosePolicy &policy,DeviceCloseReport &io)=0;

    /**
     * 关闭用途索引访问准入并等待既有租约/在飞查询归零。
     *
     * 位于 `CloseDomains` 之后、`DestroyDependents` 之前：此时资源已退休，命令单元
     * 不应再产生新用途；但所有依赖/ tracker / VkDevice 仍完整存活。
     *
     * - 成功 ⇒ 索引可被 DestroyDevice 安全销毁，调用方继续拆除依赖。
     * - 失败 ⇒ 返回 false，状态机报告**可重试 Blocked**，且不得销毁任何依赖。
     *   实现必须填写 `io.use_index_leases` / `io.use_index_in_flight` 与原因。
     *
     * 与其它阶段不同，本阶段失败**不是** Error：外部持有者（命令单元）释放租约后
     * 同一 `Close()` 可幂等重试。注意前序 `RetireResources` / `CloseDomains`
     * 可能已经成功（见 `DeviceCloseReport::resources_retired`）：重试不会重复
     * 退休，但 Blocked **不**等于本次调用零副作用。
     *
     * 设备丢失终态出口同样必须先调用本阶段：丢失只免除 GPU 静默，不免除 CPU
     * 侧访问者的排空；未排空时终态出口返回 `Blocked` 并保留全部上下文。
     */
    virtual bool DrainUseIndex      (const DeviceClosePolicy &policy,DeviceCloseReport &io)=0;

    virtual bool DestroyDependents  (DeviceCloseReport &io)=0;

    /// 内部必须先通过 tracker 的可重试关闭闸，否则返回 false（§3.3-3）。
    virtual bool DestroyDevice      (DeviceCloseReport &io)=0;

    /**
     * 设备丢失终态出口的拆除：丢失设备不再可能完成任何在飞工作，因此允许
     * 强制关闭 tracker（`vkDestroyDevice` 对丢失设备仍是合法调用）。
     *
     * 默认转调 `DestroyDevice()`，保持既有纯 CPU 替身无需改动；真实设备实现
     * 覆盖为强制拆除。任何实现都**必须**先确认用途索引已排空 —— 这由状态机
     * 在调用本方法之前完成，未排空时不会走到这里。
     */
    virtual bool DestroyDeviceOnLost(DeviceCloseReport &io) { return DestroyDevice(io); }

    virtual bool IsDeviceLost       () const=0;

    /**
     * 用途索引的预检门是否已经完成。
     *
     * 宿主可以在退休资源之前先跑一次 `prepare_gate_only` 的关闭（见
     * `DeviceClosePolicy::prepare_gate_only`）。完成后再走完整关闭时，状态机
     * 不得重复静默/排空：设备可能已被上层拆到只剩关闭需要的那部分上下文。
     */
    virtual bool GateAlreadyDrained () const { return false; }

    /// 静默证明是否**仍然**有效（期间没有新提交）。默认 true 供纯状态机测试。
    virtual bool QuiesceStillProven  () const { return true; }

    /// 只读采样 tracker 残留证据（含 ShutdownBlockage）。
    virtual void SampleResidual     (DeviceCloseReport &io) const=0;
};

/**
 * 依赖树对关闭状态机的「挂靠」接口（R2-C）。
 *
 * 为什么需要：§3.1 规定全设备只有**一处**静默点，而真正拥有 GPU 依赖对象的是
 * 上层资源树（`GraphicsContext` 及其注册表 / 模块），不是设备本身。设备阶段若只
 * 「采样 + 告警」，退休就仍然由析构驱动 —— 那正是 D2/D3 的形态。因此设备在
 * `StopProducers` 与 `RetireResources` 两个阶段反向调用登记在册的贡献者，
 * 把「谁来停生产者、谁来退休资源」变成**可枚举、可上报**的事实。
 *
 * 约定：
 * - 全部方法都必须是**幂等**的（同一贡献者可能在 Blocked 后被再次推进）。
 * - 返回 false 时必须填写 `reason`（空串由仲裁器补默认值）；语义是「本阶段未达成」，
 *   因而整次关闭判为失败，**不得**继续销毁后续依赖。
 * - 贡献者不得自行调用 `vkDeviceWaitIdle` / `vkDestroyDevice`（静默点归设备阶段）。
 * - 注册/注销只发生在主线程（与 `Close()` 同线程约束）。
 */
class IDeviceCloseContributor
{
public:

    virtual ~IDeviceCloseContributor()=default;

    /// 审计用名字（出现在 [CLOSE] 日志里，必须是短 ASCII 字面量）。
    virtual const char *CloseContributorName() const=0;

    /// StopProducers 阶段：停掉本树的所有异步生产源。false = 仍有生产者无法证明已停。
    virtual bool ContributorStopProducers(AnsiString &reason)=0;

    /// RetireResources 阶段：在设备已静默后释放本树持有的 GPU 依赖对象。
    /// false = 未能退休，宿主必须保活整棵树（不得继续销毁依赖）。
    virtual bool ContributorRetireResources(AnsiString &reason)=0;

    /// 只读普查本树资源句柄域的占用（R3-E）。设备在静默点之前用它决定是否阻塞。
    /// 不得改变任何状态；未实现的贡献者按「无资源域」处理。
    virtual void ContributorSampleResources(ResourceCloseBlockage &out) const
    {
        out = ResourceCloseBlockage();
    }

    /// 清域（R3-E）：把本树的资源句柄域走**准入关闭**（`TryClose`），而不是留给
    /// `~GenerationalSlotMap` 的违约兜底。调用时机紧随本贡献者退休成功之后、
    /// 注销之前，因此依赖方向仍是逆注册序：依赖者先清域，基底后清域。
    ///
    /// 实现必须：
    /// - 先把在途释放任务驱动到终态，再 `TryClose`（否则 `BlockedByUses` 永远不收敛）；
    /// - 把残留占用如实写回 `out`（设备据此判定清域是否达成）；
    /// - 幂等；不得调用 `vkDeviceWaitIdle` / `vkDestroyDevice`。
    ///
    /// false = 清域未达成。此时已过静默点，整次关闭判 Error（不得退回 Blocked）。
    virtual bool ContributorCloseDomains(ResourceCloseBlockage &out,AnsiString &reason)
    {
        out = ResourceCloseBlockage();
        (void)reason;
        return true;
    }

    /// True when module destruction must wait for device-wide retirement sealing.
    virtual bool RequiresPostSealDestruction() const { return false; }

    /// 在设备级退休访问封门并排空后销毁本贡献者的模块/依赖对象。
    virtual bool ContributorDestroyDependents(AnsiString &reason)
    {
        reason.Clear();
        return true;
    }
};

/**
 * 清域裁决（R3-E）：把「现在能不能对资源句柄域做准入关闭」做成一处纯函数。
 *
 * 判定口径（顺序即优先级）：
 *  1. 设备已丢失 —— 不清域，走终态出口，整棵树保活（与 `EvaluateDeviceRetire` 同口径）。
 *  2. 唯一静默点尚未越过 —— 不许清域：清域必须晚于回收，否则会把仍可能在飞的
 *     使用从域里抹掉。
 *  3. 仍有占用（含在途释放任务）—— 阻塞，带归因。
 *  4. 其余 —— 可清域。
 */
struct DomainCloseVerdict
{
    ResourceCloseBlockage blockage;
    bool              can_close   = false;
    bool              device_lost = false;
    DeviceCloseStatus status      = DeviceCloseStatus::Blocked;
    AnsiString        reason;               ///< 空串 = 无异议通过
};

/// 纯函数：不触碰任何设备状态，可被台架直接调用。
DomainCloseVerdict EvaluateDomainClose(const ResourceCloseBlockage &blockage,bool quiesce_proven,bool device_lost);

/**
 * 依赖树退休裁决（R2-C）：把「现在能不能安全释放 GPU 依赖对象」这件事从散落的
 * `if(!quiesced)` 里抽出来，做成一处**纯函数**，因此能在纯 CPU 台架被逐条覆盖。
 *
 * 判定口径（顺序即优先级）：
 *  1. 没有设备 —— 无对象可退休，判为可退休（`vacuous`）。
 *  2. 有设备但无 tracker —— 不存在可证明的在飞工作，判为可退休（`vacuous`）。
 *  3. 设备已丢失 —— 判为**不可**退休，状态 `DeviceLostFinalized`：在丢失设备上再销毁
 *     GPU 依赖对象没有意义，整棵树必须保活并由宿主上报（O1=`leak_and_report`）。
 *  4. 唯一静默点已越过 —— 判为可退休。没有这条，上层在设备的 `RetireResources`
 *     阶段里重新采样必然失败（静默不清空 tracker 记录），退休会被永久堵死。
 *  5. tracker 证据可判定（`ShutdownBlockage::BlocksClose()` 为假）—— 判为可退休。
 *  6. 其余 —— `Blocked`，`blockage` 原样带出，调用方一个对象都不许销毁。
 */
struct DeviceRetireVerdict
{
    ShutdownBlockage  blockage;
    bool              can_retire = false;
    bool              vacuous    = false;   ///< 1/2 类：无证据可等待，而非「等待后通过」
    bool              device_lost= false;
    DeviceCloseStatus status     = DeviceCloseStatus::Blocked;
    AnsiString        reason;               ///< 空串 = 无异议通过
};

/// 纯函数：不触碰任何设备状态，可被台架直接调用。
DeviceRetireVerdict EvaluateDeviceRetire(const ShutdownBlockage &blockage,bool has_device,
                                         bool tracker_present,bool device_lost,bool quiesce_proven);

/**
 * 提交环拆除裁决（R2）：区分「wrapper 未注销」与「环被 tracker 有意保活」。
 *
 * 这两个量在 tracker 里是**不同**的口径，混用会制造假阳性告警：
 * - `GetRegisteredRingCount()`：仍有 wrapper 在册（未注销）的环数 —— 这才是生命周期违规。
 * - `GetRingCount()`：在册环总数，**含已注销但记录/fence 仍被保活者**。注销只交出身份，
 *   不销毁 fence；仍在飞或仍被证据引用的记录由 tracker 保活到环回收或设备销毁。
 *
 * 因此「总数 != 0」不构成告警理由，只有「未注销数 != 0」才是。本函数把该口径固化成
 * 一处纯函数，可在纯 CPU 台架逐条覆盖，避免调用点再次取错计数器。
 */
struct RingTeardownVerdict
{
    uint32_t registered = 0;    ///< 未注销的 wrapper 数：>0 即生命周期违规，也是 rings_left 的口径
    uint32_t kept_alive = 0;    ///< 已注销但仍保活的环数：中性事实，不是泄漏
    bool     wrapper_leak=false;///< registered>0
};

/// 纯函数：registered 超过 total 时按 total 夹紧（防御性，避免负数回绕）。
RingTeardownVerdict EvaluateRingTeardown(uint32_t registered_rings,uint32_t total_rings);

/**
 * 按 §3.1 权威次序推进一次关闭仲裁。
 *
 * 语义：
 * - 依次执行各阶段；任一阶段失败：
 *   * 若已确认设备丢失且 policy.finalize_on_device_lost 为真，走终态出口
 *     （先排空 CPU 索引，再显式销毁依赖 + DestroyDeviceOnLost()）：
 *     - 全部成功 ⇒ DeviceLostFinalized；
 *     - 索引未排空 ⇒ Blocked（保留上下文，可重试）；
 *     - 依赖拆除失败 ⇒ DeviceLostLeaked（保留上下文，设备/依赖都不再拆）；
 *   * 若失败发生在 DrainSubmitted 或 DrainUseIndex，返回 Blocked（可重试）；
 *   * 其余返回 Error。
 * - `DrainUseIndex` 位于 DestroyDependents 之前：索引仍有访问者时**任何**
 *   依赖/tracker/VkDevice 都不会被拆除，因此 Blocked 之后重试仍是安全且完整的。
 *   但它在 `RetireResources` / `CloseDomains` 之后，这两阶段可能已经成功：
 *   Blocked 的含义是「不再有进一步销毁且重试不会重复退休」，不是「本次调用
 *   零副作用」。报告用 `resources_retired` / `domains_closed` 如实标出。
 * - 设备丢失终态出口同样先排空用途索引；CPU 侧访问者未退出时返回 Blocked
 *   并保留全部上下文，绝不先拆依赖再发现索引不可销毁。
 * - DrainSubmitted 按 policy.drain_attempts 有限重试，每次重试前重新采样证据；
 *   耗尽仍不达标返回 Blocked（Quiesce 及之后的阶段一次都不会被调用）。
 * - 只有 blockage 与 resource_blockage 都不阻塞关闭时才会进入 Quiesce
 *   （§3.3-3：闸门未过禁止任何 vkDestroy 调用）。资源侧只计外部持有者占用，
 *   在途释放任务由贡献者在退休阶段收敛，避免租约循环（见 ResourceCloseBlockage）。
 * - 本函数无状态：可重入性由调用方缓存终态报告实现。
 */
DeviceCloseStatus RunDeviceCloseStateMachine(IDeviceCloseHooks &hooks,const DeviceClosePolicy &policy,DeviceCloseReport &report);

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
