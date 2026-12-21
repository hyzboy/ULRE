#pragma once

#include<hgl/type/String.h>
#include<hgl/sync/Atomic.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 提交链路故障注入开关（方案 A §R3-E / 关闭 B-7）。
 *
 * 目的：让「预留失败 / 驱动提交失败 / present 失败 / 命令缓冲重置失败」这四类
 * **真实生产路径**上的失败分支可以被确定性地触发，从而验证事务层的保守性
 * （A1/A2/A3/A4/A5/A6），而不是只在私有探针队列里模拟。
 *
 * 硬约束：
 *  - **默认全关**（mask=0）。未 Arm 时 `Consume()` 只做一次 relaxed 原子读，
 *    不分配、不加锁、不打日志 ⇒ 生产行为零变化。
 *  - 注入点必须位于生产函数内部，并且**命中计数**（`Hits()`）可被验收读取：
 *    计数为 0 就说明这一轮根本没走到该分支，不得据此宣称通过。
 *  - 本设施**始终编译**（不受 ULRE_ENABLE_DEBUG_BRIDGE 约束），因为 CPU 台架
 *    与真实 GPU 用例都要用同一套开关。
 *
 * 各注入位的语义模型（务必与实现保持一致，验收按此判定）：
 *  - `ReserveOOM` / `RingFull`：在 `SubmissionTracker::ReserveSubmission` 内、
 *    取到状态锁之后立即拒绝。等价于真实的「记录分配失败 / 环满且队首仍被持有」，
 *    因此**不推进序号、不占用 fence 槽、不产生 token**，输出参数归零。
 *  - `SubmitDriverFail` / `SubmitUnknown`：在 `Queue::SubmitDetailed` 内、
 *    **真实驱动调用之前**短路（预留与 fence 槽回收已完成），随后 `AbandonSubmission`。
 *    之所以不「先真提交再改写返回值」：那样会留下一个已在飞却未 MarkFenceSubmitted
 *    的 fence，以及一条 Abandoned 记录对应真实 GPU 工作 —— 不安全。
 *    从事务视角看，本模型与「驱动返回错误、可能已部分入队」完全一致：
 *    调用方**永远不得**把它当作 NotSubmitted 处理。
 *  - `PresentOutOfDate` / `PresentFail`：在 `SwapchainRenderTarget::Submit` 内、
 *    **真实 present 调用之后**改写 VkResult。画面实际已上交，但 WSI/事务记账必须
 *    走失败路径（A3：present 失败不得回滚已提交事务）。OUT_OF_DATE 走重建分支，
 *    其它失败走 fatal_sync_error 分支。
 *  - `ResetFail`：在 `ClusterWorkItemGen` 的命令缓冲重置点**跳过真实
 *    vkResetCommandBuffer 并报告失败**。已录制未提交的缓冲不得被释放或退回
 *    Prepared（A4/A5），状态保持不变即保守正确。
 *  - `QuiesceDeviceLost`：在设备关闭静默调用处模拟 `VK_ERROR_DEVICE_LOST`，
 *    验证宿主将失败路由回设备丢失终态仲裁。
 */
enum SubmissionFaultBit:uint32_t
{
    kSubmissionFaultReserveOOM       =1u<<0,   ///< 预留：记录分配失败
    kSubmissionFaultRingFull         =1u<<1,   ///< 预留：环满且队首仍被持有
    kSubmissionFaultSubmitDriverFail =1u<<2,   ///< 驱动提交返回错误（Failed）
    kSubmissionFaultSubmitUnknown    =1u<<3,   ///< 驱动提交结果不可判定（Unknown）
    kSubmissionFaultPresentOutOfDate =1u<<4,   ///< present 报 OUT_OF_DATE（重建）
    kSubmissionFaultPresentFail      =1u<<5,   ///< present 报其它错误（fatal）
    kSubmissionFaultResetFail        =1u<<6,   ///< 命令缓冲重置失败
    kSubmissionFaultQuiesceDeviceLost=1u<<7,   ///< 设备静默返回 DEVICE_LOST
};

constexpr uint32_t kSubmissionFaultKnownMask =
      kSubmissionFaultReserveOOM
    | kSubmissionFaultRingFull
    | kSubmissionFaultSubmitDriverFail
    | kSubmissionFaultSubmitUnknown
    | kSubmissionFaultPresentOutOfDate
    | kSubmissionFaultPresentFail
    | kSubmissionFaultResetFail
    | kSubmissionFaultQuiesceDeviceLost;

constexpr int kSubmissionFaultBitCount=8;

/// `shots==0` 表示不限次数；内部用该哨兵值区分「无限」与「已耗尽」。
constexpr uint32_t kSubmissionFaultUnlimitedShots=0xFFFFFFFFu;

class SubmissionFaults
{
public:
    /// 武装一组故障位。shots=0 ⇒ 不限次数。会清零这些位的命中计数。
    static void Arm(uint32_t mask,uint32_t shots=0);

    /// 全部关闭并清零 shots/hits（验收用例之间必须调用，避免串味）。
    static void Clear();

    static uint32_t Mask();

    /**
     * 尝试消费一次注入。bit 必须是**单个**已知位。
     * 返回 true 表示本次应当走失败分支；false 表示未武装或次数已耗尽。
     * 热路径：未武装时只有一次 relaxed 原子读，无分配、无锁、无日志。
     */
    static bool Consume(uint32_t bit);

    /// 该位在生产函数内实际命中的次数（验收证据）。bit 非单位 ⇒ 返回 0。
    static uint32_t Hits(uint32_t bit);

    static uint32_t TotalHits();

    /// 单个故障名 ⇒ 位。`none` 合法且贡献 0。未知名字 ⇒ false 且 out_bit=0。
    static bool ParseFaultName(const AnsiString &name,uint32_t &out_bit);

    /// 名字列表（`,` `|` 空格 制表符 分隔）⇒ 掩码。任一非法名 ⇒ false 且掩码归零，
    /// 绝不把拼写错误静默降级成「无故障」。与 CullDiagnosticComparator 同一约定。
    static bool ParseFaultList(const AnsiString &list,uint32_t &out_mask);

    static const char *FaultName(uint32_t bit);

    /**
     * 读取 `ULRE_SUBMIT_FAULTS`（形如 `present-out-of-date:2,submit-fail`）。
     * 环境变量缺失/为空 ⇒ 不动掩码（因此不会覆盖台架里手工 Arm 的状态）。
     * 非法配置 ⇒ 掩码保持 0 且 ConfigValid()=false，并打错误日志。
     * 幂等：同一进程只应用一次。由 SubmissionTracker 构造时调用。
     */
    static void InitFromEnvironment();

    static bool ConfigValid();

private:
    static int BitIndex(uint32_t bit);
};

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
