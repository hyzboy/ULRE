#pragma once

/**
 * 队列提交结果（R3-B：契约 §4.1「未提交」与「提交失败」必须是两种不同事实）。
 *
 * 背景：`Queue::Submit()` 历史上只返回 `bool`，调用方无法区分
 *  - 「驱动调用从未发生」（参数非法、fence 环预留失败、device lost 前置拦截……），
 *  - 「驱动调用发生了但返回错误」（可能已部分进入队列，不可当作未提交回滚），
 *  - 「结果不可判定」（提交成功后内部绑定失败等极端一致性缺陷）。
 * 把这三种情况压成一个 `false` 会让上层的取消/回滚路径做出**错误决定**（例如把
 * 已提交的帧事务 Cancel 掉，导致 fence/token 证据丢失）。
 *
 * 状态基复用 `SyncSubmitStatus`（定义见 `<hgl/render/vulkan/VKSyncTrace.h>`），使队列、
 * 提交跟踪器、`IRenderTarget` 与 sync trace 使用同一套语义，不再各自造枚举。
 *
 * 硬约束（R3 §6）：
 *  - `reason` 恒为**静态字符串字面量**，不分配内存，禁止为空；
 *  - `identity` 恒为发起提交的 `Queue::GetInstanceId()`，0 表示未归因（缺陷）；
 *  - `token` 只在 `Submitted` 时有效，且与本次成功的驱动调用**成对**产生；
 *  - 本结构是纯值对象（POD 语义），可安全拷贝、可放进无锁快照。
 */

#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
    * 一次队列提交的结构化结果。
    *
    * `Submitted` 之外的所有状态都保证 `token.IsValid()==false`。
    */
    struct SubmitResult
    {
        ///< 默认 Unknown：未赋值的绝不能被误判为「确定未提交」（那会放行错误的取消/回滚）
        SyncSubmitStatus status   = SyncSubmitStatus::Unknown;

        ///< 仅 Submitted 有效；与 status 成对发布，禁止事后重建
        GpuSubmissionToken token{};

        ///< 静态字面量，说明判定依据（可审计）；禁止为空
        const char *reason = "not-attempted";

        ///< 发起提交的队列身份（Queue::GetInstanceId()），0 = 未归因
        uint64_t identity = 0;

        bool IsSubmitted() const
        {
            return status == SyncSubmitStatus::Submitted && token.IsValid();
        }

        /// 驱动调用确定未发生（可安全取消上层事务）
        bool IsDeterministicNotSubmitted() const
        {
            return status == SyncSubmitStatus::NotSubmitted;
        }

        /// 驱动调用可能已发生（不可当作未提交处理）
        bool IsPossiblyIssued() const
        {
            return status == SyncSubmitStatus::Failed
                || status == SyncSubmitStatus::Unknown
                || status == SyncSubmitStatus::Submitted;
        }

        bool IsFailed() const { return status == SyncSubmitStatus::Failed; }

        bool IsUnknown() const { return status == SyncSubmitStatus::Unknown; }

        void Clear()
        {
            status = SyncSubmitStatus::Unknown;
            token.Reset();
            reason = "not-attempted";
            identity = 0;
        }

    public: // 工厂（保证「status / token / reason / identity」四元组自洽）

        static SubmitResult NotSubmitted(const uint64_t queue_identity,const char *why)
        {
            SubmitResult r;
            r.status  = SyncSubmitStatus::NotSubmitted;
            r.reason  = why ? why : "not-submitted";
            r.identity= queue_identity;
            return r;
        }

        static SubmitResult Failed(const uint64_t queue_identity,const char *why)
        {
            SubmitResult r;
            r.status  = SyncSubmitStatus::Failed;
            r.reason  = why ? why : "driver-failed";
            r.identity= queue_identity;
            return r;
        }

        static SubmitResult Unknown(const uint64_t queue_identity,const char *why)
        {
            SubmitResult r;
            r.status  = SyncSubmitStatus::Unknown;
            r.reason  = why ? why : "unknown";
            r.identity= queue_identity;
            return r;
        }

        /// 成功：token 必须来自本次成功的驱动调用
        static SubmitResult Success(const GpuSubmissionToken &submission,const uint64_t queue_identity)
        {
            if (!submission.IsValid())
                return Unknown(queue_identity,"success-without-token");

            SubmitResult r;
            r.status  = SyncSubmitStatus::Submitted;
            r.token   = submission;
            r.reason  = "ok";
            r.identity= queue_identity;
            return r;
        }

        /**
        * 适配层：把「只有 bool + 已发布状态」的旧提交路径转成结构化结果。
        *
        * 保守规则（§4.1）：
        *  - 以**已跟踪的队列状态**为准。`ok` 往往是「综合帧结果」（队列 + present），
        *    绝不允许用它去否定一次真实发生的队列提交（present 失败 ≠ 未提交）；
        *  - `Submitted` 但 token 无效 ⇒ 降级为 `Unknown`（证据不完整，不得判成功）；
        *  - `Unknown`（实现完全未跟踪）⇒ 结果一律 `Unknown`，既不猜成功也不猜「未提交」。
        */
        static SubmitResult FromLegacy(const bool ok,const SyncSubmitStatus tracked,
                                       const GpuSubmissionToken &submission,
                                       const uint64_t queue_identity,
                                       const char *why = nullptr)
        {
            (void)ok;

            switch (tracked)
            {
                case SyncSubmitStatus::Submitted:
                    if (submission.IsValid())
                        return Success(submission,queue_identity);
                    return Unknown(queue_identity,why ? why : "submitted-without-token");

                case SyncSubmitStatus::Failed:
                    return Failed(queue_identity,why ? why : "driver-failed");

                case SyncSubmitStatus::NotSubmitted:
                    return NotSubmitted(queue_identity,why ? why : "not-submitted");

                case SyncSubmitStatus::Unknown:
                default:
                    return Unknown(queue_identity,why ? why : "untracked");
            }
        }
    };

    /// 状态名（日志/报告用；静态字面量）
    inline const char *SubmitStatusName(const SyncSubmitStatus status)
    {
        switch (status)
        {
            case SyncSubmitStatus::NotSubmitted: return "not_submitted";
            case SyncSubmitStatus::Submitted:    return "submitted";
            case SyncSubmitStatus::Failed:       return "failed";
            case SyncSubmitStatus::Unknown:      return "unknown";
            default:                             return "invalid";
        }
    }

    static_assert(sizeof(SubmitResult) == 56);
    static_assert(alignof(SubmitResult) == 8);
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
