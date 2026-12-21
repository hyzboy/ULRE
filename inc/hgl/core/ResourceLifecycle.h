#pragma once

/**
 * ResourceLifecycle —— 资源生命周期状态、失败原因与线程契约（rh1-result-contract）。
 *
 * 存在理由：此前「释放/退休/关闭」的返回值是 `bool` 或 `Payload*`，同一个
 * `false`/`nullptr` 既可能表示「什么都没发生」，也可能表示「已经失效，正在等使用
 * 结束」。调用方无法据此决定重试、报告依赖者，还是放弃。本头文件把三种语义固定
 * 成可判定的类型：
 *
 *     成功          ResourceFailure::None
 *     可等待后重试    BlockedByDependents / BlockedByUses      → IsBlocked()
 *     条件满足后可重试 Closing / PrepareFailed / IllegalTransition → IsTransient()
 *     不可通过重试修复 InvalidHandle / WrongDomain / Stale / ...   → IsTerminal()
 *
 * **刻意不提供 `operator bool`**：任何隐式布尔化都会把上面的区分重新压平成一个
 * 「行/不行」。调用方必须写 `result.IsOk()` 或显式判断失败类别。
 *
 * 状态机（与计划 §3.3 一致）：
 *
 *     Invalid ──注册──▶ Alive
 *     Alive ──准备退休──▶ RetirePrepared ──提交──▶ Closing
 *     Alive ──显式关闭──▶ Closing
 *     RetirePrepared ──取消/回滚──▶ Alive
 *     Closing ──仍有借用/录制/提交使用──▶ WaitingUses
 *     Closing ──确认无任何使用──▶ ReadyToDestroy
 *     WaitingUses ──全部使用到期且证据完成──▶ ReadyToDestroy
 *     ReadyToDestroy ──物理销毁完成──▶ Destroyed
 *     Alive/Closing/WaitingUses ──证据不可判定──▶ Quarantined
 *     Quarantined ──诊断后销毁──▶ Destroyed
 *
 * `Destroyed` 是终态：任何离开它的迁移都必须被拒绝。`RetirePrepared → Alive`
 * 是唯一允许的「撤销」，用于准备阶段的取消/回滚；提交之后不允许回到 Alive。
 *
 * 线程契约：状态的写入只允许在资源所属线程执行；跨线程只能投递请求，并由所属
 * 线程在自身运行时读取请求、执行迁移。查询（名字、状态快照）可从任意线程读取，
 * 但不得据此直接修改状态。`IsTransitionAllowedOnRole` 把这条规则变成可测函数，
 * 而不是注释承诺。
 *
 * 本头文件只定义契约与纯函数，不持有资源、不做分配、不打印日志。
 */

#include <hgl/CoreType.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl
{
    /**
     * 资源生命周期状态。
     *
     * 与 `ResourceDomainState` 的区别：域状态描述「注册域是否接受新身份」，
     * 本枚举描述「某个已登记资源走到哪一步」。两者不可互相替代。
     */
    enum class ResourceState : uint8
    {
        Invalid = 0,        ///< 未登记 / 句柄结构无效
        Alive,              ///< 可解析、可借用、可新增使用
        RetirePrepared,     ///< 已预留退休记录，尚未提交；可取消回滚到 Alive
        Closing,            ///< 已受理关闭/退休：禁止新借用与新使用
        WaitingUses,        ///< 仅剩既有借用/录制/提交使用在收敛
        ReadyToDestroy,     ///< 使用已清空，等待物理销毁
        Destroyed,          ///< 终态：身份与载荷都不再有效
        Quarantined,        ///< 证据不可判定（设备丢失/记录冲刷），等待诊断
    };

    inline const char *GetResourceStateName(const ResourceState state) noexcept
    {
        switch (state)
        {
            case ResourceState::Invalid:        return "Invalid";
            case ResourceState::Alive:          return "Alive";
            case ResourceState::RetirePrepared: return "RetirePrepared";
            case ResourceState::Closing:        return "Closing";
            case ResourceState::WaitingUses:    return "WaitingUses";
            case ResourceState::ReadyToDestroy: return "ReadyToDestroy";
            case ResourceState::Destroyed:      return "Destroyed";
            case ResourceState::Quarantined:    return "Quarantined";
        }

        return "Unknown";
    }

    /**
     * 失败原因。每个值只对应一种可操作结论，不再用统一 `false` 表达。
     */
    enum class ResourceFailure : uint8
    {
        None = 0,           ///< 成功
        InvalidHandle,      ///< 句柄结构无效（域为 0 / 未知 kind / 代际为 0）
        WrongKind,          ///< 句柄 kind 与目标资源类型不符
        WrongDomain,        ///< 域不匹配该资源所属域
        WrongDevice,        ///< 设备代际不匹配（重建/丢卡后的旧句柄）
        WrongContext,       ///< world/context 不匹配（跨世界误用）
        Stale,              ///< 槽位/代际已失效（已释放或已换代）
        Closing,            ///< 资源正在关闭，禁止新借用/新使用
        AlreadyRetired,     ///< 已受理退休，重复请求
        BlockedByDependents,///< 仍有持久依赖者；解除后重试
        BlockedByUses,      ///< 仍有借用/录制/提交使用；到期后重试
        PrepareFailed,      ///< 准备阶段失败（容量/内存）；释放资源后重试
        Quarantined,        ///< 证据不可判定，需要诊断而非重试
        IllegalTransition,  ///< 当前状态不允许该迁移（调用方顺序错误）
    };

    inline const char *GetResourceFailureName(const ResourceFailure failure) noexcept
    {
        switch (failure)
        {
            case ResourceFailure::None:                return "None";
            case ResourceFailure::InvalidHandle:       return "InvalidHandle";
            case ResourceFailure::WrongKind:           return "WrongKind";
            case ResourceFailure::WrongDomain:         return "WrongDomain";
            case ResourceFailure::WrongDevice:         return "WrongDevice";
            case ResourceFailure::WrongContext:        return "WrongContext";
            case ResourceFailure::Stale:               return "Stale";
            case ResourceFailure::Closing:             return "Closing";
            case ResourceFailure::AlreadyRetired:      return "AlreadyRetired";
            case ResourceFailure::BlockedByDependents: return "BlockedByDependents";
            case ResourceFailure::BlockedByUses:       return "BlockedByUses";
            case ResourceFailure::PrepareFailed:       return "PrepareFailed";
            case ResourceFailure::Quarantined:         return "Quarantined";
            case ResourceFailure::IllegalTransition:   return "IllegalTransition";
        }

        return "Unknown";
    }

    /// 需要别人先释放条件（依赖者/使用中的借用与提交）才能重试。
    inline bool IsBlockedFailure(const ResourceFailure failure) noexcept
    {
        return failure == ResourceFailure::BlockedByDependents
            || failure == ResourceFailure::BlockedByUses;
    }

    /// 调用方可以自行创造条件后重试（关闭结束后、容量/内存恢复后）。
    inline bool IsTransientFailure(const ResourceFailure failure) noexcept
    {
        return failure == ResourceFailure::Closing
            || failure == ResourceFailure::PrepareFailed
            || failure == ResourceFailure::IllegalTransition;
    }

    /// 重试无法修复：身份已错、已退休或已隔离。
    inline bool IsTerminalFailure(const ResourceFailure failure) noexcept
    {
        if (failure == ResourceFailure::None)
            return false;

        return !IsBlockedFailure(failure) && !IsTransientFailure(failure);
    }

    /**
     * 一次生命周期操作的结论。
     *
     * `state` 记录操作后（失败时为操作前）的资源状态，便于诊断与遥测；
     * 它不替代资源真身的权威状态，只是本次调用的快照。
     */
    struct ResourceResult
    {
        ResourceFailure failure = ResourceFailure::IllegalTransition;
        ResourceState   state   = ResourceState::Invalid;

        /**
         * 默认构造 = **未发生任何操作**，不是成功。
         *
         * 旧实现默认 `failure=None`，再配合 `state=Invalid`，让 `ResourceResult r;`
         * 看起来像成功；调用方若忘记赋值，会把「没做任何事」当成「已做完」。
         * 现在必须显式写 `Ok()` 或 `Fail(...)`。
         */
        ResourceResult() = default;

        static ResourceResult Ok(const ResourceState after_state = ResourceState::Alive) noexcept
        {
            ResourceResult r;
            r.failure = ResourceFailure::None;
            r.state   = after_state;
            return r;
        }

        /**
         * 构造失败结果。
         *
         * 传 `None` 是自相矛盾的（成功不能用失败入口表达），规范化为
         * `IllegalTransition`，避免「Fail(None).IsOk()==true」这种静默成功。
         */
        static ResourceResult Fail(const ResourceFailure reason,
                                   const ResourceState current_state = ResourceState::Invalid) noexcept
        {
            ResourceResult r;
            r.failure = (reason == ResourceFailure::None) ? ResourceFailure::IllegalTransition : reason;
            r.state   = current_state;
            return r;
        }

        bool IsOk() const noexcept { return failure == ResourceFailure::None; }

        bool IsBlocked()   const noexcept { return IsBlockedFailure(failure); }
        bool IsTransient() const noexcept { return IsTransientFailure(failure); }
        bool IsTerminal()  const noexcept { return IsTerminalFailure(failure); }

        /// 是否可以在条件变化后重试（blocked 与 transient 都属于此类）。
        bool IsRetryable() const noexcept { return IsBlocked() || IsTransient(); }
    };

    /// 一次合法的状态迁移（用于文档、诊断与测试枚举）。
    struct ResourceTransition
    {
        ResourceState from;
        ResourceState to;
    };

    /**
     * 状态机是否允许 `from → to`。
     *
     * 除了下表列出的迁移，其余一律拒绝；`Destroyed` 没有任何出边。
     */
    inline bool IsResourceTransitionAllowed(const ResourceState from,
                                            const ResourceState to) noexcept
    {
        if (from == to)
            return false;   // 自我迁移不产生新语义，按非法处理，避免"重复提交"被静默接受

        switch (from)
        {
            case ResourceState::Invalid:
                return to == ResourceState::Alive;

            case ResourceState::Alive:
                return to == ResourceState::RetirePrepared
                    || to == ResourceState::Closing
                    || to == ResourceState::Quarantined;

            case ResourceState::RetirePrepared:
                // 唯一允许的撤销：准备阶段取消/回滚；提交后不得回 Alive。
                return to == ResourceState::Alive
                    || to == ResourceState::Closing
                    || to == ResourceState::Quarantined;

            case ResourceState::Closing:
                return to == ResourceState::WaitingUses
                    || to == ResourceState::ReadyToDestroy
                    || to == ResourceState::Quarantined;

            case ResourceState::WaitingUses:
                return to == ResourceState::ReadyToDestroy
                    || to == ResourceState::Quarantined;

            case ResourceState::ReadyToDestroy:
                return to == ResourceState::Destroyed;

            case ResourceState::Destroyed:
                return false;   // 终态

            case ResourceState::Quarantined:
                return to == ResourceState::Destroyed;
        }

        return false;
    }

    /// 全部合法迁移（供诊断表与测试遍历；不含自我迁移）。
    inline const ResourceTransition *GetResourceTransitions(uint32 &out_count) noexcept
    {
        static const ResourceTransition table[] =
        {
            { ResourceState::Invalid,        ResourceState::Alive },
            { ResourceState::Alive,          ResourceState::RetirePrepared },
            { ResourceState::Alive,          ResourceState::Closing },
            { ResourceState::Alive,          ResourceState::Quarantined },
            { ResourceState::RetirePrepared, ResourceState::Alive },
            { ResourceState::RetirePrepared, ResourceState::Closing },
            { ResourceState::RetirePrepared, ResourceState::Quarantined },
            { ResourceState::Closing,        ResourceState::WaitingUses },
            { ResourceState::Closing,        ResourceState::ReadyToDestroy },
            { ResourceState::Closing,        ResourceState::Quarantined },
            { ResourceState::WaitingUses,    ResourceState::ReadyToDestroy },
            { ResourceState::WaitingUses,    ResourceState::Quarantined },
            { ResourceState::ReadyToDestroy, ResourceState::Destroyed },
            { ResourceState::Quarantined,    ResourceState::Destroyed },
        };

        out_count = static_cast<uint32>(sizeof(table) / sizeof(table[0]));
        return table;
    }

    /**
     * 线程角色。
     *
     * 渲染侧的状态写入在拥有者线程；诊断线程只能读快照。
     */
    enum class ResourceThreadRole : uint8
    {
        Invalid = 0,
        RenderMain,     ///< 主渲染线程：登记、借用发起、退休受理
        Device,         ///< 设备线程：完成回调、物理销毁
        World,          ///< 世界装配线程：世界级资源登记/关闭
        Diagnostic,     ///< 诊断/桥接线程：只读快照
    };

    inline const char *GetResourceThreadRoleName(const ResourceThreadRole role) noexcept
    {
        switch (role)
        {
            case ResourceThreadRole::Invalid:    return "Invalid";
            case ResourceThreadRole::RenderMain: return "RenderMain";
            case ResourceThreadRole::Device:     return "::hgl::render::vulkan::Device";
            case ResourceThreadRole::World:      return "World";
            case ResourceThreadRole::Diagnostic: return "Diagnostic";
        }

        return "Unknown";
    }

    /**
     * 该线程角色能否执行一次状态迁移。
     *
     * 规则：只有 `is_owner_role == true` 的线程可以写状态；诊断角色任何迁移都不允许。
     * 跨线程请求必须走请求票据，由拥有者在自己的运行时执行迁移——本函数只回答
     * 「此刻能不能直接写」，不替调用方投递请求。
     */
    inline bool IsTransitionAllowedOnRole(const ResourceState from,
                                          const ResourceState to,
                                          const ResourceThreadRole role,
                                          const bool is_owner_role) noexcept
    {
        if (role == ResourceThreadRole::Diagnostic || role == ResourceThreadRole::Invalid)
            return false;

        if (!is_owner_role)
            return false;

        return IsResourceTransitionAllowed(from, to);
    }

    /// 资源状态是否仍可被新观察者解析（借用/新使用只能发生在 Alive）。
    inline bool IsResourceObservable(const ResourceState state) noexcept
    {
        return state == ResourceState::Alive;
    }

    /// 物理载荷是否可以销毁（默认仅 `ReadyToDestroy`）。
    ///
    /// `Quarantined` 表示「证据不可判定」，不能靠本函数直接放行销毁：那等于用
    /// 「反正不知道」掩盖未证明的 GPU 使用。隔离状态下销毁必须先完成诊断确认，
    /// 见 `IsResourceDestructibleAfterDiagnosis`。
    inline bool IsResourceDestructible(const ResourceState state) noexcept
    {
        return state == ResourceState::ReadyToDestroy;
    }

    /// 隔离资源的销毁判据：必须显式声明诊断已完成，才与 ReadyToDestroy 同等可销毁。
    inline bool IsResourceDestructibleAfterDiagnosis(const ResourceState state,
                                                     const bool diagnosis_complete) noexcept
    {
        if (state == ResourceState::ReadyToDestroy)
            return true;

        return state == ResourceState::Quarantined && diagnosis_complete;
    }
}//namespace hgl
