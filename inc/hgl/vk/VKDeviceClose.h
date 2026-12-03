#pragma once

#include<hgl/vk/VK.h>
#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/type/String.h>

namespace hgl::graph{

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
 * 3. Blocked 与 DeviceLostFinalized 是出口，不是静默行为：两者都会在
 *    DeviceCloseReport 里带上阶段、身份与 tracker 采样依据。
 */

/// 关闭仲裁的终态。
enum class DeviceCloseStatus:uint8_t
{
    Closed,                 ///< 走完全部阶段，Vk 设备已销毁。
    Blocked,                ///< 存在无法判定的证据：关闭被推迟，未销毁任何东西。
    DeviceLostFinalized,    ///< 设备已丢失：跳过静默点，走终态出口释放。
    Error,                  ///< 阶段失败且非设备丢失：保持依赖树，交由调用方决策。
};

/// 关闭序列中的阶段（§3.1 权威次序）。
enum class DeviceCloseStage:uint8_t
{
    None = 0,           ///< 尚未开始。
    StopAdmissions,     ///< 新准入一律拒绝。
    StopProducers,      ///< 每个生产者有「已停止」证明。
    ResolveRecorded,    ///< 已录制未提交：ConfirmDiscard 或 PrepareSubmit 到 Commit。
    DrainSubmitted,     ///< 已提交：有限等待 / 推进退休。
    Quiesce,            ///< 唯一的设备级静默点（含 WSI）。此后进入不可逆区。
    RetireResources,    ///< 退休所有 GPU 依赖。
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

    /// 保守默认值：宁可 Blocked 也不销毁未证明的资源。
    static const DeviceClosePolicy & Default();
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
    ShutdownBlockage blockage;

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

    /// 唯一设备级静默点（进入即不可中断）。
    virtual bool Quiesce            (DeviceCloseReport &io)=0;

    virtual bool RetireResources    (DeviceCloseReport &io)=0;
    virtual bool DestroyDependents  (DeviceCloseReport &io)=0;

    /// 内部必须先通过 tracker 的可重试关闭闸，否则返回 false（§3.3-3）。
    virtual bool DestroyDevice      (DeviceCloseReport &io)=0;

    virtual bool IsDeviceLost       () const=0;

    /// 只读采样 tracker 残留证据（含 ShutdownBlockage）。
    virtual void SampleResidual     (DeviceCloseReport &io) const=0;
};

/**
 * 按 §3.1 权威次序推进一次关闭仲裁。
 *
 * 语义：
 * - 依次执行各阶段；任一阶段失败：
 *   * 若已确认设备丢失且 policy.finalize_on_device_lost 为真，走终态出口
 *     （显式销毁依赖 + DestroyDevice()），返回 DeviceLostFinalized；
 *   * 若失败发生在 DrainSubmitted，返回 Blocked；
 *   * 其余返回 Error。
 * - DrainSubmitted 按 policy.drain_attempts 有限重试，每次重试前重新采样证据；
 *   耗尽仍不达标返回 Blocked（Quiesce 及之后的阶段一次都不会被调用）。
 * - 只有 blockage 不阻塞关闭时才会进入 Quiesce（§3.3-3：闸门未过禁止任何 vkDestroy 调用）。
 * - 本函数无状态：可重入性由调用方缓存终态报告实现。
 */
DeviceCloseStatus RunDeviceCloseStateMachine(IDeviceCloseHooks &hooks,const DeviceClosePolicy &policy,DeviceCloseReport &report);

}//namespace hgl::graph
