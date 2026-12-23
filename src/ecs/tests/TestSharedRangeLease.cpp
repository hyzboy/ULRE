// TestSharedRangeLease.cpp —— 共享范围租约管理器（sc-lease）CPU 侧验收。
//
// 覆盖（不依赖 GPU）：
//  - ReleaseRangeProven 原子失败矩阵（零数/非法行/越界/保留行/重叠空闲/未分配），
//    失败不产生部分副作用；成功清零并整段归还。
//  - 未暴露构建期 Abort 整段回滚（含台账条目消失、空间立即可复用）。
//  - 代际 ABA 安全：回收后旧代际 QueryState 恒 NotFound，新租约代际严格单调。
//  - 碎片度量：总空闲足够但连续不足 ⇒ Acquire 失败并给出诊断；归还合并后恢复。
//  - 耗尽恢复：两条 100k section 曲线在 262144 可用行内共存；第三条等待，
//    退休确证回收后重试成功（不原地覆盖、不忙等）。
//  - BeginClose 拒新受理；Finalize 终局强制归还。

#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstdint>
#include <cstring>

using namespace hgl;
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

    VkBuffer FakeBuffer(const uintptr_t v)
    {
        return reinterpret_cast<VkBuffer>(v);
    }

    ResourceIdentity MakePhysical(const uint32_t slot)
    {
        return MakeResourceIdentity(ResourceHandle<BufferTag>::Make(
            0x5C0001ull, ResourceHandle<BufferTag>::SlotRef{slot, 1}));
    }

    // CPU 台账：Init(nullptr) 可用；RegisterWithGeneration/QueryState/Retire 受理
    // 不需要设备（Publish 需要，真机路径在 GPU 测试覆盖）。
    bool RegisterCpuEntry(SharedRangeProofRegistry &proof, const uint32_t slot,
                          const VkDeviceSize offset, const VkDeviceSize size,
                          uint64_t &out_generation)
    {
        SharedRangeHandle handle = proof.RegisterWithGeneration(FakeBuffer(0x9000 + slot),
                                                                MakePhysical(slot),
                                                                0x100000000ull,
                                                                offset, size, "CpuLease",
                                                                out_generation);
        return handle.IsValid() && out_generation != 0;
        // handle 在此析构：未发布条目立即移除（构建期语义）。
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSharedRangeLease"));

    // ── ReleaseRangeProven 原子失败矩阵（host-backed 池，无 GPU）───────────
    {
        ArenaRangePool pool;
        Check(pool.CreateHostBacked("LeaseCpuPool", 16, 64, 7, 1),
              "host-backed 池创建成功（64 行，保留 1 行）");

        const uint32_t a = pool.AcquireRange(8);     // [1,9)
        const uint32_t b = pool.AcquireRange(8);     // [9,17)
        const uint32_t c = pool.AcquireRange(8);     // [17,25)
        Check(a == 1 && b == 9 && c == 17, "三段连续分配成功");

        uint8_t *row = static_cast<uint8_t *>(pool.RowCPU(a));
        std::memset(row, 0xAB, 16 * 8);
        Check(pool.CommitRange(a, 8), "写入提交成功");

        const uint64_t layout_before = pool.GetLayoutVersion();
        const uint32_t active_before = pool.GetActiveCount();

        Check(!pool.ReleaseRangeProven(a, 0), "零行数归还被拒");
        Check(!pool.ReleaseRangeProven(ArenaRangePool::InvalidRowID, 4), "非法行号归还被拒");
        Check(!pool.ReleaseRangeProven(60, 8), "越界归还被拒");
        Check(!pool.ReleaseRangeProven(0, 1), "保留行归还被拒");
        Check(!pool.ReleaseRangeProven(40, 4), "未分配（watermark 之外）归还被拒");
        Check(pool.GetLayoutVersion() == layout_before && pool.GetActiveCount() == active_before,
              "失败矩阵不产生部分副作用");

        Check(pool.ReleaseRangeProven(b, 8), "中段确证归还成功");
        Check(!pool.ReleaseRangeProven(b, 8), "重叠空闲的重复归还被拒（原子）");
        Check(!pool.ReleaseRangeProven(a, 12), "跨越空闲洞的归还被拒（原子）");
        Check(pool.GetActiveCount() == active_before - 8, "确证归还扣减活跃行数");

        // 归还清零：重新拿回同段后内容必须是零。
        const uint32_t b2 = pool.AcquireRange(8);
        Check(b2 == b, "归还段立即可复用（first-fit）");
        const uint8_t *row2 = static_cast<const uint8_t *>(pool.RowCPU(b2));
        bool zeroed = true;
        for (int i = 0; i < 16 * 8; ++i)
            if (row2[i] != 0) { zeroed = false; break; }
        Check(zeroed, "确证归还已清零（防陈旧内容复用）");

        Check(pool.ReleaseRangeProven(a, 8) && pool.ReleaseRangeProven(b2, 8)
              && pool.ReleaseRangeProven(c, 8),
              "其余各段确证归还成功");
        Check(pool.GetFreeRowCount() == 63 && pool.GetMaxContiguousFree() == 63,
              "全部归还后空闲合并为整段（64-1 保留行）");
    }

    // ── 碎片度量：总空闲够、连续不够 ───────────────────────────────────────
    {
        ArenaRangePool pool;
        Check(pool.CreateHostBacked("FragPool", 16, 24, 7, 0), "碎片池创建成功");
        const uint32_t x = pool.AcquireRange(8);
        const uint32_t y = pool.AcquireRange(8);
        const uint32_t z = pool.AcquireRange(8);
        Check(x == 0 && y == 8 && z == 16, "三段铺满整池");
        Check(pool.ReleaseRangeProven(x, 8) && pool.ReleaseRangeProven(z, 8),
              "首尾两段归还（中段钉住）");
        Check(pool.GetFreeRowCount() == 16, "总空闲 16 行");
        Check(pool.GetMaxContiguousFree() == 8, "最大连续段仅 8 行（碎片）");
        Check(pool.AcquireRange(12) == ArenaRangePool::InvalidRowID,
              "总空闲足够但连续不足 ⇒ 分配失败（碎片）");
        Check(pool.ReleaseRangeProven(y, 8), "中段归还后合并");
        Check(pool.GetMaxContiguousFree() == 24, "合并后整池连续");
        Check(pool.AcquireRange(20) != ArenaRangePool::InvalidRowID, "合并后大段分配恢复");
    }

    // ── 代际 ABA 安全（CPU 台账）───────────────────────────────────────────
    {
        SharedRangeProofRegistry proof;
        Check(proof.Init(nullptr, SharedRangeProofConfig{}, "LeaseCpuProof"), "CPU 台账 Init 成功");

        uint64_t gen1 = 0, gen2 = 0;
        Check(RegisterCpuEntry(proof, 1, 0, 4096, gen1), "代际 1 登记成功");
        Check(proof.QueryState(gen1) == SharedRangeState::NotFound,
              "构建期句柄丢弃 ⇒ 条目立即移除（未暴露撤回）");
        Check(RegisterCpuEntry(proof, 1, 0, 4096, gen2), "同空间再登记成功");
        Check(gen2 > gen1, "代际严格单调（同空间复用不产生 ABA）");
        Check(proof.QueryState(gen1) == SharedRangeState::NotFound,
              "旧代际恒 NotFound（不会被新条目误认）");
        Check(proof.Shutdown(true), "CPU 台账终局关闭成功");
    }

    // ── 管理器：未暴露 Abort 回滚 + BeginClose + Finalize ──────────────────
    {
        SharedRangeProofRegistry proof;
        Check(proof.Init(nullptr, SharedRangeProofConfig{}, "LeaseMgrProof"), "管理器台账 Init 成功");

        ArenaRangePool pool;
        Check(pool.CreateHostBacked("MgrPool", 16, 64, 7, 1), "管理器池创建成功");

        SharedRangeLeaseManager manager;
        Check(manager.Init(nullptr, &proof), "管理器 Init 成功（CPU 模式）");
        // host-backed 池无物理身份：RegisterPool 必须拒绝（fail-closed）。
        Check(!manager.RegisterPool(&pool, "HostBacked"), "host-backed 池注册被拒（无物理身份）");

        SharedRangeLease lease = manager.Acquire(&pool, 8, "Unregistered");
        Check(!lease.IsValid(), "未注册池的 Acquire 被拒");
        Check(pool.GetActiveCount() == 0, "拒绝路径不泄漏行区间");

        manager.BeginClose();
        Check(manager.IsClosing(), "BeginClose 生效");
        SharedRangeLease late = manager.Acquire(&pool, 4, "Late");
        Check(!late.IsValid(), "关闭期拒绝新租约");
        manager.Finalize(false);
        Check(manager.GetOutstandingCount() == 0, "终局后台账清空");
        Check(proof.Shutdown(true), "台账终局关闭成功");
    }

    // ── 耗尽恢复：两条 100k section 曲线共存（262144 可用行预算）───────────
    // CPU 侧用 host-backed 池直接验证分配器预算语义（管理器路径需真机，见 GPU 测试）。
    {
        ArenaRangePool pool;
        Check(pool.CreateHostBacked("SectionBudget", 128, 262145, 7, 1),
              "section 预算池创建成功（262145 行，保留 1 行）");
        const uint32_t curve_a = pool.AcquireRange(100000);
        const uint32_t curve_b = pool.AcquireRange(100000);
        Check(curve_a == 1 && curve_b == 100001, "两条 100k 曲线共存（200k ≤ 262144）");
        Check(pool.AcquireRange(100000) == ArenaRangePool::InvalidRowID,
              "第三条 100k 曲线耗尽拒绝（不原地覆盖）");
        Check(pool.GetFreeRowCount() == 62144, "剩余预算 62144 行");
        Check(pool.ReleaseRangeProven(curve_a, 100000), "曲线 A 确证退休归还");
        const uint32_t curve_c = pool.AcquireRange(100000);
        Check(curve_c == curve_a, "回收后第三条曲线重试成功（等待-重试，不忙等）");
        Check(pool.ReleaseRangeProven(curve_b, 100000) && pool.ReleaseRangeProven(curve_c, 100000),
              "全部曲线确证归还");
        Check(pool.GetMaxContiguousFree() == 262144, "预算完整恢复");
    }

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSharedRangeLease: %d 项全部通过 ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSharedRangeLease: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}