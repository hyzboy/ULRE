// TestSharedRangeLeaseGPU.cpp —— 共享范围租约管理器（sc-lease）真机验收。
//
// §6.1A 必验场景：
//  1. 未暴露构建期 Abort ⇒ 整段原子回滚，空间立即可复用；
//  2. 已录制未提交 ⇒ Retire 受理后空间不归还；所有者确认丢弃后才归还；
//  3. 已提交 ⇒ token 完成前不归还；完成后仍须命令 reset 才归还；
//  4. Unknown（查询快照故障注入）⇒ 隔离、永不复用，仅 Finalize 终局归还；
//  5. 双队列真实 token ⇒ 全部完成且两条命令 reset/discard 前不归还；
//  6. 发布失败（台账容量耗尽）⇒ 自动整段回滚，不泄漏行区间；
//  7. BeginClose 拒新受理；Finalize 强制归还全部台账区间。

#include <hgl/app/AppFramework.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>

#include <cstdint>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render::vulkan;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;
        for (int i = 0; i < 1000; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.005);
        }
        return false;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSharedRangeLeaseGPU"));

    AppFramework app(OS_TEXT("TestSharedRangeLeaseGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 SharedRangeLease 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    if (!Check(device != nullptr, "设备初始化成功"))
        return 1;

    Queue *queue_a = device->CreateQueue(ObjectNameBuilder("LeaseQueueA"), 4);
    Queue *queue_b = device->CreateQueue(ObjectNameBuilder("LeaseQueueB"), 4);
    RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("LeaseCmd"));
    RenderCmdBuffer *cmd_b = device->CreateRenderCommandBuffer(ObjectNameBuilder("LeaseCmdB"));
    if (!Check(queue_a && queue_b && cmd && cmd_b, "两队列两命令缓冲创建成功"))
        return 1;

    SharedRangeProofConfig cfg;
    cfg.max_ranges = 8;
    SharedRangeProofRegistry proof;
    if (!Check(proof.Init(device, cfg, "LeaseProof"), "证明台账 Init 成功"))
        return 1;
    const VkDeviceSize align = proof.GetAlignment();

    ArenaRangePool pool;
    if (!Check(pool.Create(device, "LeaseArena", 16, 64, 9001, 1),
               "连续区间池创建成功（64 行，保留 1 行）"))
        return 1;

    SharedRangeLeaseManager manager;
    if (!Check(manager.Init(device, &proof), "租约管理器 Init 成功"))
        return 1;
    if (!Check(manager.RegisterPool(&pool, "LeasePool"), "池注册成功（物理覆盖声明）"))
        return 1;
    Check(manager.RegisterPool(&pool, "LeasePool"), "重复注册幂等");

    ResourceUseIndexAccess index_access = device->GetDevAttr()->AcquireUseIndexForRetirement();
    ResourceUseIndex *index = index_access.Get();
    if (!Check(index != nullptr, "用途索引可用"))
        return 1;

    // ── 场景 1：未暴露构建期 Abort ⇒ 整段原子回滚 ──────────────────────────
    SharedRangeLease build = manager.Acquire(&pool, 8, "BuildOnly");
    Check(build.IsValid() && build.first == 1 && build.count == 8, "构建期租约分配成功");
    Check(proof.QueryState(build.generation) == SharedRangeState::Building,
          "台账状态为 Building");
    uint8_t *row = static_cast<uint8_t *>(pool.RowCPU(build.first));
    std::memset(row, 0xCD, 16 * 8);
    Check(manager.Abort(build), "未暴露 Abort 受理成功");
    Check(!build.IsValid(), "Abort 后租约置空");
    Check(proof.QueryState(build.generation) == SharedRangeState::NotFound,
          "Abort 后台账条目消失");
    Check(pool.GetActiveCount() == 0, "Abort 整段归还（无泄漏）");
    SharedRangeLease reuse = manager.Acquire(&pool, 8, "ReuseAfterAbort");
    Check(reuse.IsValid() && reuse.first == 1, "回滚空间立即可复用");
    const uint8_t *row2 = static_cast<const uint8_t *>(pool.RowCPU(reuse.first));
    bool zeroed = true;
    for (int i = 0; i < 16 * 8; ++i)
        if (row2[i] != 0) { zeroed = false; break; }
    Check(zeroed, "回滚已清零（防陈旧内容复用）");
    Check(manager.Abort(reuse), "复用段再次回滚成功");

    // ── 场景 2：已录制未提交 ⇒ 确认丢弃后才归还 ────────────────────────────
    SharedRangeLease rec = manager.Acquire(&pool, 8, "Recorded");
    Check(rec.IsValid() && manager.Publish(rec), "录制用例租约发布成功");
    Check(proof.QueryState(rec.generation) == SharedRangeState::Published, "台账状态 Published");
    Check(cmd->Begin(), "命令 Begin 成功");
    uint64_t addr = 0;
    Check(rec.handle.BindBda(cmd, ResourceUsage::Read, 0, 16 * 8, addr)
          && addr == pool.RowGPU(rec.first),
          "租约 BDA 绑定地址与池行地址一致");
    Check(cmd->End(), "命令 End 成功（不提交）");
    const uint64_t rec_gen = rec.generation;
    Check(manager.Retire(rec), "Retire 受理成功");
    Check(!rec.IsValid(), "Retire 后事务方租约置空（只留代际）");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0 && pool.GetActiveCount() == 8,
          "场景2：已录制未提交 ⇒ 空间不归还");
    Check(proof.QueryState(rec_gen) == SharedRangeState::Retiring, "台账处于 Retiring");
    Check(cmd->RequestUseDiscard("lease-discard").Ok()
          && cmd->ConfirmUseDiscard("lease-discard").Ok(),
          "所有者确认丢弃已录制用途");
    proof.Collect();
    Check(manager.ReclaimConverged() == 8 && pool.GetActiveCount() == 0,
          "场景2：确认丢弃后空间确证归还");
    Check(proof.QueryState(rec_gen) == SharedRangeState::NotFound, "代际确证收敛");

    // ── 场景 3：已提交 ⇒ token 完成 + 命令 reset 后才归还 ──────────────────
    SharedRangeLease sub = manager.Acquire(&pool, 8, "Submitted");
    Check(sub.IsValid() && manager.Publish(sub), "提交用例租约发布成功");
    Check(cmd->Begin(), "第二轮 Begin 成功");
    Check(sub.handle.BindBda(cmd, ResourceUsage::Read, 0, 16 * 8, addr), "提交用例绑定成功");
    Check(cmd->End(), "第二轮 End 成功");
    const SubmitResult submit = queue_a->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
    Check(submit.IsSubmitted(), "含租约用途的命令提交成功");
    const uint64_t sub_gen = sub.generation;
    Check(manager.Retire(sub), "提交用例 Retire 受理");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0, "场景3：提交在途 ⇒ 空间不归还");
    if (Check(WaitProven(*queue_a, submit.token), "提交 token 证明完成"))
    {
        proof.Collect();
        Check(manager.ReclaimConverged() == 0, "场景3：完成后命令未 reset 前仍保守保留");
        Check(cmd->Begin(), "重新 Begin 重置上一代用途");
        Check(cmd->End(), "重置后 End 成功");
        Check(cmd->RequestUseDiscard("lease-reset").Ok()
              && cmd->ConfirmUseDiscard("lease-reset").Ok(), "重置代用途确认丢弃");
        proof.Collect();
        Check(manager.ReclaimConverged() == 8 && pool.GetActiveCount() == 0,
              "场景3：token 完成且命令收敛后空间归还");
        Check(proof.QueryState(sub_gen) == SharedRangeState::NotFound, "提交代际确证收敛");
    }

    // ── 场景 4：Unknown ⇒ 隔离，永不复用，仅 Finalize 归还 ─────────────────
    SharedRangeLease bad = manager.Acquire(&pool, 8, "Quarantine");
    Check(bad.IsValid() && manager.Publish(bad), "隔离用例租约发布成功");
    Check(cmd->Begin(), "第三轮 Begin 成功");
    Check(bad.handle.BindBda(cmd, ResourceUsage::Read, 0, 16 * 8, addr), "隔离用例绑定成功");
    Check(cmd->End(), "第三轮 End 成功（不提交）");
    const uint64_t bad_gen = bad.generation;
    const uint32_t bad_first = bad.first;
    Check(manager.Retire(bad), "隔离用例 Retire 受理");
    index->SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultReserve);
    proof.Collect();
    index->SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultNone);
    Check(manager.ReclaimConverged() == 0, "场景4：Unknown ⇒ 不归还");
    SharedRangeLeaseStats stats = manager.GetStats();
    Check(stats.quarantined_leases == 1 && stats.quarantined_rows == 8,
          "场景4：隔离租约与行数计数");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0, "场景4：隔离区正常泵永不回收");
    Check(cmd->RequestUseDiscard("lease-quarantine").Ok()
          && cmd->ConfirmUseDiscard("lease-quarantine").Ok(), "隔离命令用途确认丢弃");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0, "场景4：丢弃用途后隔离区仍不复用");
    SharedRangeLease other = manager.Acquire(&pool, 8, "OtherWhileQuarantined");
    Check(other.IsValid() && other.first != bad_first, "隔离行不被新租约复用");
    Check(manager.Abort(other), "旁路租约回滚");
    Check(proof.QueryState(bad_gen) == SharedRangeState::Quarantined, "隔离代际状态保持");

    // ── 场景 5：双队列真实 token ───────────────────────────────────────────
    SharedRangeLease dual = manager.Acquire(&pool, 8, "DualQueue");
    Check(dual.IsValid() && manager.Publish(dual), "双队列租约发布成功");
    SharedRangeHandle share_a = dual.handle;
    SharedRangeHandle share_b = dual.handle;
    Check(cmd->Begin(), "队列A命令 Begin 成功");
    Check(share_a.BindBda(cmd, ResourceUsage::Read, 0, 16 * 8, addr), "经命令A绑定成功");
    Check(cmd->End(), "队列A命令 End 成功");
    const SubmitResult submit_1 = queue_a->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
    Check(submit_1.IsSubmitted(), "用途A经队列A提交成功");
    share_a = SharedRangeHandle();
    Check(cmd_b->Begin(), "队列B命令 Begin 成功");
    Check(share_b.BindBda(cmd_b, ResourceUsage::Read, 0, 16 * 8, addr), "经命令B绑定成功");
    Check(cmd_b->End(), "队列B命令 End 成功");
    const SubmitResult submit_2 = queue_b->SubmitDetailed(cmd_b, nullptr, 0, nullptr, 0);
    Check(submit_2.IsSubmitted(), "用途B经队列B提交成功");
    share_b = SharedRangeHandle();
    const uint64_t dual_gen = dual.generation;
    Check(manager.Retire(dual), "双队列租约 Retire 受理");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0, "场景5：两条在途提交未证明前不归还");
    if (Check(WaitProven(*queue_a, submit_1.token), "队列A token 证明完成"))
    {
        proof.Collect();
        Check(manager.ReclaimConverged() == 0, "场景5：仅队列A完成不得归还");
        if (Check(WaitProven(*queue_b, submit_2.token), "队列B token 证明完成"))
        {
            proof.Collect();
            Check(manager.ReclaimConverged() == 0, "场景5：两 token 完成但命令未收敛前仍保留");
            Check(cmd->Begin() && cmd->End(), "命令A重置");
            Check(cmd->RequestUseDiscard("lease-dual-a").Ok()
                  && cmd->ConfirmUseDiscard("lease-dual-a").Ok(), "命令A用途确认丢弃");
            Check(cmd_b->Begin() && cmd_b->End(), "命令B重置");
            Check(cmd_b->RequestUseDiscard("lease-dual-b").Ok()
                  && cmd_b->ConfirmUseDiscard("lease-dual-b").Ok(), "命令B用途确认丢弃");
            proof.Collect();
            Check(manager.ReclaimConverged() == 8, "场景5：双队列全部收敛后空间归还");
            Check(proof.QueryState(dual_gen) == SharedRangeState::NotFound, "双队列代际收敛");
        }
    }

    // ── 场景 6：发布失败（台账容量耗尽）⇒ 自动整段回滚 ─────────────────────
    // 占满台账（max_ranges=8；隔离条目占 1 槽）：构建期条目占满其余槽位。
    SharedRangeHandle fillers[8];
    int filled = 0;
    for (int i = 0; i < 8; ++i)
    {
        fillers[i] = proof.Register(pool.GetGPUBuffer()->GetVkDeviceBuffer(),
                                    pool.GetBuffer()->GetResourceIdentity(),
                                    pool.GetGPUBase(), VkDeviceSize(i) * align, 16, "Filler");
        if (!fillers[i].IsValid())
            break;
        ++filled;
    }
    Check(filled >= 1, "台账占位条目登记成功");
    const uint32_t active_before = pool.GetActiveCount();
    SharedRangeLease overflow = manager.Acquire(&pool, 4, "Overflow");
    Check(!overflow.IsValid(), "台账耗尽 ⇒ Acquire 失败");
    Check(pool.GetActiveCount() == active_before, "发布登记失败自动整段回滚（无泄漏）");
    stats = manager.GetStats();
    Check(stats.acquisition_failures >= 1, "失败计数上报");
    for (int i = 0; i < filled; ++i)
        fillers[i] = SharedRangeHandle();
    proof.Collect();

    // ── 场景 6b：构建期句柄被直接丢弃（未调 Abort）⇒ 对账回收 ───────────────
    SharedRangeLeaseStats before = manager.GetStats();
    Check(before.building_leases == 0 && before.published_leases == 0 && before.retiring_leases == 0,
          "丢弃用例前阶段计数平衡");
    const uint32_t active_before_drop = pool.GetActiveCount();
    uint64_t dropped_build_gen = 0;
    {
        SharedRangeLease dropped_build = manager.Acquire(&pool, 4, "DropBuilding");
        Check(dropped_build.IsValid()
              && proof.QueryState(dropped_build.generation) == SharedRangeState::Building,
              "丢弃用例构建期租约分配成功");
        dropped_build_gen = dropped_build.generation;
    }
    Check(proof.QueryState(dropped_build_gen) == SharedRangeState::NotFound,
          "丢弃构建期句柄 ⇒ 台账条目即时移除");
    Check(manager.GetStats().building_leases == 1, "丢弃后管理器待对账构建租约计数");
    Check(manager.ReclaimConverged() == 4 && pool.GetActiveCount() == active_before_drop,
          "丢弃构建期句柄 ⇒ ReclaimConverged 对账并归还行区间");
    stats = manager.GetStats();
    Check(stats.building_leases == 0 && stats.published_leases == 0 && stats.retiring_leases == 0,
          "丢弃构建租约对账后阶段计数平衡");
    Check(stats.recycled_rows == before.recycled_rows + 4
          && stats.recycled_leases == before.recycled_leases + 1
          && stats.pump_reclaimed_rows == 4,
          "丢弃构建租约回收行数/租约数计数正确");

    // ── 场景 6c：已发布句柄直接丢弃（未调 Retire）⇒ 隐式退休并对账回收 ──────
    before = manager.GetStats();
    const uint32_t active_base = pool.GetActiveCount();   // 含隔离区占用的 8 行
    uint64_t dropped_pub_gen = 0;
    {
        SharedRangeLease dropped_pub = manager.Acquire(&pool, 8, "DropPublished");
        Check(dropped_pub.IsValid() && manager.Publish(dropped_pub),
              "丢弃发布用例租约发布成功");
        Check(cmd->Begin(), "丢弃发布用例 Begin 成功");
        Check(dropped_pub.handle.BindBda(cmd, ResourceUsage::Read, 0, 16 * 8, addr),
              "丢弃发布用例绑定成功");
        Check(cmd->End(), "丢弃发布用例 End 成功（不提交）");
        dropped_pub_gen = dropped_pub.generation;
    }
    Check(proof.QueryState(dropped_pub_gen) == SharedRangeState::Retiring,
          "丢弃已发布句柄 ⇒ 台账关闭发布身份进入 Retiring");
    proof.Collect();
    Check(manager.ReclaimConverged() == 0 && pool.GetActiveCount() == active_base + 8,
          "丢弃已发布句柄：证据未收敛前不归还");
    stats = manager.GetStats();
    Check(stats.published_leases == 0 && stats.retiring_leases == 1,
          "丢弃已发布句柄 ⇒ 计数器转入退休阶段");
    Check(cmd->RequestUseDiscard("lease-drop-pub").Ok()
          && cmd->ConfirmUseDiscard("lease-drop-pub").Ok(),
          "丢弃已发布用例命令用途确认丢弃");
    proof.Collect();
    Check(manager.ReclaimConverged() == 8 && pool.GetActiveCount() == active_base,
          "用途确认丢弃后对账归还");
    stats = manager.GetStats();
    Check(stats.retiring_leases == 0 && stats.published_leases == 0 && stats.building_leases == 0
          && stats.recycled_rows == before.recycled_rows + 8
          && stats.pump_reclaimed_rows == 8,
          "丢弃已发布租约回收后计数与行数平衡");

    // ── 场景 6d：发布后未录制任何用途即丢弃句柄 ⇒ Collect 直接收敛 ──────────
    before = manager.GetStats();
    uint64_t dropped_clean_gen = 0;
    {
        SharedRangeLease dropped_clean = manager.Acquire(&pool, 4, "DropPublishedClean");
        Check(dropped_clean.IsValid() && manager.Publish(dropped_clean),
              "无用途丢弃用例租约发布成功");
        dropped_clean_gen = dropped_clean.generation;
    }
    proof.Collect();
    Check(proof.QueryState(dropped_clean_gen) == SharedRangeState::NotFound,
          "无用途丢弃发布租约在 Collect 后收敛");
    Check(manager.ReclaimConverged() == 4 && pool.GetActiveCount() == active_base,
          "已收敛丢弃发布租约对账归还");
    stats = manager.GetStats();
    Check(stats.published_leases == 0 && stats.building_leases == 0 && stats.retiring_leases == 0
          && stats.recycled_rows == before.recycled_rows + 4
          && stats.pump_reclaimed_rows == 4,
          "无用途丢弃租约回收后计数与行数平衡");

    // ── 场景 7：BeginClose 拒新受理；Finalize 强制归还（含隔离区）──────────
    manager.BeginClose();
    SharedRangeLease late = manager.Acquire(&pool, 4, "Late");
    Check(!late.IsValid(), "关闭期拒绝新租约");
    Check(manager.GetOutstandingCount() == 1, "隔离租约仍在台账（阻塞诊断）");
    Check(proof.Shutdown(true), "终局 Shutdown(true) 释放隔离条目");
    manager.Finalize(false);
    Check(manager.GetOutstandingCount() == 0, "Finalize 后台账清空");
    Check(pool.GetActiveCount() == 0, "隔离区终局强制归还");
    stats = manager.GetStats();
    Check(stats.forced_finalize_rows == 8, "终局归还行数计数");

    index_access = ResourceUseIndexAccess();
    delete cmd;
    delete cmd_b;
    delete queue_a;
    delete queue_b;
    pool.Reset();   // 物理 Buffer 归池拥有者销毁；管理器从未触碰它

    const DeviceCloseReport report = app.Close();
    Check(report.IsTerminalSuccess(), "设备关闭终态成功");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSharedRangeLeaseGPU: %d 项全部通过 ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSharedRangeLeaseGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}