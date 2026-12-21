// TestResourceLifecycle.cpp —— rh1-result-contract：生命周期状态、失败分类与线程契约
//
// 本测试钉住三件事：
//   L1 状态机迁移矩阵与实现完全一致，Destroyed 是终态，RetirePrepared→Alive 是唯一撤销；
//   L2 失败原因分为 blocked / transient / terminal 三类，ResourceResult 不再被压平成 bool；
//   L3 只有拥有者线程可写状态，Diagnostic 角色任何迁移都被拒绝。
//
// 纯 CPU，不依赖设备。
// 运行：`TestResourceLifecycle`，退出码 0 = 全部通过。

#include <hgl/core/ResourceLifecycle.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    constexpr ResourceState kStates[] = {
        ResourceState::Invalid,
        ResourceState::Alive,
        ResourceState::RetirePrepared,
        ResourceState::Closing,
        ResourceState::WaitingUses,
        ResourceState::ReadyToDestroy,
        ResourceState::Destroyed,
        ResourceState::Quarantined,
    };

    constexpr ResourceFailure kFailures[] = {
        ResourceFailure::None,
        ResourceFailure::InvalidHandle,
        ResourceFailure::WrongKind,
        ResourceFailure::WrongDomain,
        ResourceFailure::WrongDevice,
        ResourceFailure::WrongContext,
        ResourceFailure::Stale,
        ResourceFailure::Closing,
        ResourceFailure::AlreadyRetired,
        ResourceFailure::BlockedByDependents,
        ResourceFailure::BlockedByUses,
        ResourceFailure::PrepareFailed,
        ResourceFailure::Quarantined,
        ResourceFailure::IllegalTransition,
    };

    /// 独立于实现写出的期望矩阵：任何一个格子对不上都是契约漂移。
    bool ExpectedTransition(const ResourceState from, const ResourceState to)
    {
        if (from == to)
            return false;

        if (from == ResourceState::Invalid)
            return to == ResourceState::Alive;

        if (from == ResourceState::Alive)
            return to == ResourceState::RetirePrepared
                || to == ResourceState::Closing
                || to == ResourceState::Quarantined;

        if (from == ResourceState::RetirePrepared)
            return to == ResourceState::Alive
                || to == ResourceState::Closing
                || to == ResourceState::Quarantined;

        if (from == ResourceState::Closing)
            return to == ResourceState::WaitingUses
                || to == ResourceState::ReadyToDestroy
                || to == ResourceState::Quarantined;

        if (from == ResourceState::WaitingUses)
            return to == ResourceState::ReadyToDestroy
                || to == ResourceState::Quarantined;

        if (from == ResourceState::ReadyToDestroy)
            return to == ResourceState::Destroyed;

        if (from == ResourceState::Quarantined)
            return to == ResourceState::Destroyed;

        return false;   // Destroyed
    }

    // ── L1：迁移矩阵 ─────────────────────────────────────────────────────
    void TestTransitionMatrix()
    {
        int mismatches = 0;

        for (const ResourceState from : kStates)
        {
            for (const ResourceState to : kStates)
            {
                const bool expected = ExpectedTransition(from, to);
                const bool actual   = IsResourceTransitionAllowed(from, to);

                if (expected != actual)
                {
                    ++mismatches;
                    GLogError(u8"迁移矩阵不符: %s → %s，期望 %d 实际 %d",
                              GetResourceStateName(from), GetResourceStateName(to),
                              expected ? 1 : 0, actual ? 1 : 0);
                }
            }
        }

        Check(mismatches == 0, "L1 迁移矩阵必须与契约逐格一致");
        Check(!IsResourceTransitionAllowed(ResourceState::Destroyed, ResourceState::Alive),
              "L1 Destroyed 不得回到 Alive");
        Check(!IsResourceTransitionAllowed(ResourceState::Destroyed, ResourceState::Quarantined),
              "L1 Destroyed 是终态，无任何出边");
        Check(IsResourceTransitionAllowed(ResourceState::RetirePrepared, ResourceState::Alive),
              "L1 准备阶段必须允许取消回滚");
        Check(!IsResourceTransitionAllowed(ResourceState::Closing, ResourceState::Alive),
              "L1 提交关闭后不得回到 Alive");
        Check(!IsResourceTransitionAllowed(ResourceState::Alive, ResourceState::Alive),
              "L1 自我迁移按非法处理（防止重复提交被静默接受）");
    }

    // ── L1b：迁移表与函数一致 ────────────────────────────────────────────
    void TestTransitionTableMatches()
    {
        uint32 count = 0;
        const ResourceTransition *table = GetResourceTransitions(count);

        Check(table != nullptr && count > 0, "L1b 迁移表必须非空");

        int bad = 0;
        for (uint32 i = 0; i < count; ++i)
        {
            if (!IsResourceTransitionAllowed(table[i].from, table[i].to))
            {
                ++bad;
                GLogError(u8"迁移表含非法项: %s → %s",
                          GetResourceStateName(table[i].from),
                          GetResourceStateName(table[i].to));
            }
        }
        Check(bad == 0, "L1b 迁移表每一项都必须被状态机接受");

        // 反向：把所有合法格数出来，必须等于表里不重复条目数。
        uint32 legalPairs = 0;
        for (const ResourceState from : kStates)
            for (const ResourceState to : kStates)
                if (IsResourceTransitionAllowed(from, to))
                    ++legalPairs;

        Check(legalPairs == count, "L1b 迁移表必须无遗漏、无冗余");
    }

    // ── L2：失败分类 ─────────────────────────────────────────────────────
    void TestFailureClassification()
    {
        Check(IsBlockedFailure(ResourceFailure::BlockedByDependents), "L2 依赖阻塞属于 blocked");
        Check(IsBlockedFailure(ResourceFailure::BlockedByUses), "L2 使用阻塞属于 blocked");
        Check(!IsBlockedFailure(ResourceFailure::Closing), "L2 Closing 不是 blocked");

        Check(IsTransientFailure(ResourceFailure::Closing), "L2 Closing 可稍后重试");
        Check(IsTransientFailure(ResourceFailure::PrepareFailed), "L2 准备失败可重试");
        Check(IsTransientFailure(ResourceFailure::IllegalTransition), "L2 顺序错误属调用方可修正");

        Check(IsTerminalFailure(ResourceFailure::InvalidHandle), "L2 无效句柄是终态失败");
        Check(IsTerminalFailure(ResourceFailure::WrongDomain), "L2 错域是终态失败");
        Check(IsTerminalFailure(ResourceFailure::WrongDevice), "L2 旧设备句柄是终态失败");
        Check(IsTerminalFailure(ResourceFailure::Stale), "L2 失效句柄是终态失败");
        Check(IsTerminalFailure(ResourceFailure::AlreadyRetired), "L2 重复退休是终态失败");
        Check(IsTerminalFailure(ResourceFailure::Quarantined), "L2 隔离需要诊断而非重试");

        Check(!IsTerminalFailure(ResourceFailure::None), "L2 成功不是失败");
        Check(!IsTerminalFailure(ResourceFailure::BlockedByUses), "L2 阻塞不是终态");
        Check(!IsTerminalFailure(ResourceFailure::PrepareFailed), "L2 准备失败不是终态");

        // 三类互斥：每个失败原因恰好落在一个分类里（None 除外）。
        int bad = 0;
        for (const ResourceFailure f : kFailures)
        {
            const int hits = (IsBlockedFailure(f) ? 1 : 0)
                           + (IsTransientFailure(f) ? 1 : 0)
                           + (IsTerminalFailure(f) ? 1 : 0);

            const int expected = (f == ResourceFailure::None) ? 0 : 1;
            if (hits != expected)
            {
                ++bad;
                GLogError(u8"失败分类不互斥: %s 命中 %d 类",
                          GetResourceFailureName(f), hits);
            }
        }
        Check(bad == 0, "L2 blocked/transient/terminal 必须互斥且覆盖全部失败");
    }

    // ── L2b：ResourceResult 语义 ─────────────────────────────────────────
    void TestResultSemantics()
    {
        const ResourceResult ok = ResourceResult::Ok(ResourceState::Closing);
        Check(ok.IsOk(), "L2b Ok 必须 IsOk");
        Check(!ok.IsBlocked() && !ok.IsTransient() && !ok.IsTerminal(), "L2b Ok 不属于任何失败类");
        Check(ok.state == ResourceState::Closing, "L2b Ok 必须保留操作后状态");

        const ResourceResult blocked = ResourceResult::Fail(ResourceFailure::BlockedByUses,
                                                           ResourceState::Alive);
        Check(!blocked.IsOk(), "L2b blocked 不是成功");
        Check(blocked.IsBlocked() && blocked.IsRetryable(), "L2b blocked 可重试");
        Check(blocked.state == ResourceState::Alive, "L2b 失败必须保留当前状态（资源未变）");

        const ResourceResult stale = ResourceResult::Fail(ResourceFailure::Stale);
        Check(stale.IsTerminal() && !stale.IsRetryable(), "L2b 陈旧句柄不可重试");

        const ResourceResult prepared = ResourceResult::Fail(ResourceFailure::PrepareFailed);
        Check(prepared.IsTransient() && prepared.IsRetryable(), "L2b 准备失败可重试");

        // 默认构造是「未发生任何操作」的非法状态，不能被当成成功。
        const ResourceResult none;
        Check(!none.IsOk() && none.state == ResourceState::Invalid &&
              none.failure == ResourceFailure::IllegalTransition,
              "L2b 默认构造不得表现为成功");

        // Fail(None) 是自相矛盾的调用，必须规范化为失败而不是静默成功。
        const ResourceResult contradictory = ResourceResult::Fail(ResourceFailure::None);
        Check(!contradictory.IsOk() &&
              contradictory.failure == ResourceFailure::IllegalTransition,
              "L2b Fail(None) 必须规范化为 IllegalTransition");
    }

    // ── L3：线程角色 ─────────────────────────────────────────────────────
    void TestThreadContract()
    {
        Check(IsTransitionAllowedOnRole(ResourceState::Alive, ResourceState::Closing,
                                        ResourceThreadRole::RenderMain, true),
              "L3 拥有者渲染线程可关闭资源");

        Check(!IsTransitionAllowedOnRole(ResourceState::Alive, ResourceState::Closing,
                                         ResourceThreadRole::RenderMain, false),
              "L3 非拥有者线程不得直接写状态");

        Check(!IsTransitionAllowedOnRole(ResourceState::Alive, ResourceState::Closing,
                                         ResourceThreadRole::Diagnostic, true),
              "L3 诊断线程即使自称拥有者也不得写状态");

        Check(!IsTransitionAllowedOnRole(ResourceState::Alive, ResourceState::Closing,
                                         ResourceThreadRole::Invalid, true),
              "L3 未声明角色不得写状态");

        Check(!IsTransitionAllowedOnRole(ResourceState::Destroyed, ResourceState::Alive,
                                         ResourceThreadRole::Device, true),
              "L3 角色合法也不能绕过状态机");

        Check(!IsTransitionAllowedOnRole(ResourceState::Alive, ResourceState::Closing,
                                         ResourceThreadRole::World, false),
              "L3 世界线程非该资源拥有者时不得写状态");
    }

    // ── L4：观察与销毁判据 ───────────────────────────────────────────────
    void TestObservableAndDestructible()
    {
        Check(IsResourceObservable(ResourceState::Alive), "L4 只有 Alive 可被新观察者解析");
        Check(!IsResourceObservable(ResourceState::Closing), "L4 Closing 禁止新观察");
        Check(!IsResourceObservable(ResourceState::WaitingUses), "L4 WaitingUses 禁止新观察");

        Check(!IsResourceDestructible(ResourceState::Alive), "L4 Alive 不得销毁载荷");
        Check(!IsResourceDestructible(ResourceState::WaitingUses), "L4 仍有使用时不得销毁");
        Check(IsResourceDestructible(ResourceState::ReadyToDestroy), "L4 ReadyToDestroy 可销毁");
        Check(!IsResourceDestructible(ResourceState::Quarantined),
              "L4 隔离代表证据不可判定，默认不得销毁");
        Check(!IsResourceDestructibleAfterDiagnosis(ResourceState::Quarantined, false),
              "L4 未完成诊断的隔离资源不得销毁");
        Check(IsResourceDestructibleAfterDiagnosis(ResourceState::Quarantined, true),
              "L4 诊断完成后的隔离资源可销毁");
        Check(IsResourceDestructibleAfterDiagnosis(ResourceState::ReadyToDestroy, false),
              "L4 ReadyToDestroy 不需要诊断确认");
        Check(!IsResourceDestructibleAfterDiagnosis(ResourceState::Alive, true),
              "L4 诊断确认不能绕过 Alive 禁用");
    }

    // ── L5：名字完整 ─────────────────────────────────────────────────────
    void TestNames()
    {
        for (const ResourceState s : kStates)
        {
            const char *name = GetResourceStateName(s);
            Check(name != nullptr && name[0] != '\0', "L5 每个状态都必须有名字");

            bool unknown = (name[0] == 'U' && name[1] == 'n' && name[2] == 'k');
            Check(!unknown, "L5 已定义状态不得返回 Unknown");
        }

        Check(GetResourceStateName(static_cast<ResourceState>(200))[0] == 'U',
              "L5 未定义状态返回 Unknown");

        for (const ResourceFailure f : kFailures)
        {
            const char *name = GetResourceFailureName(f);
            Check(name != nullptr && name[0] != '\0', "L5 每个失败原因都必须有名字");
        }

        Check(GetResourceFailureName(static_cast<ResourceFailure>(200))[0] == 'U',
              "L5 未定义失败原因返回 Unknown");

        for (int r = 0; r <= 4; ++r)
        {
            const char *name = GetResourceThreadRoleName(static_cast<ResourceThreadRole>(r));
            Check(name != nullptr && name[0] != '\0', "L5 每个线程角色都必须有名字");
            Check(!(name[0] == 'U' && name[1] == 'n' && name[2] == 'k'),
                  "L5 已定义线程角色不得返回 Unknown");
        }
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceLifecycle"));

    TestTransitionMatrix();
    TestTransitionTableMatches();
    TestFailureClassification();
    TestResultSemantics();
    TestThreadContract();
    TestObservableAndDestructible();
    TestNames();

    GLogInfo(u8"=== TestResourceLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);

    return g_failed == 0 ? 0 : 1;
}
