// TestRangeCore.cpp —— CMCore 纯 CPU 连续区间分配器回归。
// 不链接 Vulkan，只验证逻辑区间契约、句柄身份、统计与随机不重叠。

#include <hgl/type/RangeAllocator.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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
            GLogError(u8"TestRangeCore 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRangeCore"));

    RangeAllocator alloc;
    Check(!alloc.Init(0, 16), "容量 0 拒绝");
    Check(!alloc.Init(1024, 0), "对齐 0 拒绝");
    Check(alloc.Init(1024, 64), "初始化成功");
    Check(alloc.GetCapacity() == 1024 && alloc.GetAlignment() == 64, "容量与对齐记录正确");

    uint64 offset = 0, size = 0;
    Check(!alloc.Acquire(0, offset, size), "零长度申请拒绝");
    Check(!alloc.Acquire(2049, offset, size), "超过容量拒绝");

    Check(alloc.Acquire(63, offset, size) && offset == 0 && size == 63, "首个区间从 0 开始");
    Check(alloc.Acquire(1, offset, size) && offset == 64 && size == 1, "后续起点满足对齐");
    const RangeAllocatorStats aligned_stats = alloc.GetStats();
    Check(aligned_stats.allocated == 64 && aligned_stats.free_units == 1024 - 64,
          "占用只统计实际请求，对齐空隙仍计入空闲单位");
    Check(aligned_stats.active_ranges == 2 && aligned_stats.free_spans == 2 &&
          aligned_stats.largest_free == 959,
          "对齐空隙与尾段独立统计");
    Check(alloc.GetHighWaterMark() == 65, "高水位等于最后一个活跃区间末端");

    Check(!alloc.Acquire(2000, offset, size), "碎片不足时申请失败");
    Check(alloc.GetStats().allocated == aligned_stats.allocated &&
          alloc.GetStats().active_ranges == aligned_stats.active_ranges,
          "失败申请不改变占用");
    Check(alloc.Release(0, 63) && !alloc.Release(0, 63), "按位置释放拒绝重复归还");

    // 最佳适配与相邻空闲段合并。
    RangeAllocator merge;
    Check(merge.Init(100, 1), "合并用例初始化");
    RangeAllocation m0, m1, m2, m3;
    Check(merge.Acquire(10, m0) && merge.Acquire(20, m1) &&
          merge.Acquire(30, m2) && merge.Acquire(40, m3), "分段申请成功");
    Check(merge.Release(m1) && merge.Release(m0) && merge.Release(m3), "释放外围段");
    RangeAllocation best_fit;
    Check(merge.Acquire(15, best_fit) && best_fit.GetOffset() == 0 && best_fit.GetSize() == 15,
          "最佳适配选择浪费最小的空闲段");
    RangeAllocation tail_fit;
    Check(merge.Acquire(30, tail_fit) && tail_fit.GetOffset() == 60 && tail_fit.GetSize() == 30,
          "次优可用段仍可满足请求");
    RangeAllocation rejected;
    Check(!merge.Acquire(31, rejected), "剩余空间不足时拒绝");
    Check(merge.Release(m2), "释放中间段");
    Check(merge.Release(best_fit), "释放最佳适配段");
    Check(merge.Release(tail_fit), "释放尾段");
    const RangeAllocatorStats merged = merge.GetStats();
    Check(merged.allocated == 0 && merged.active_ranges == 0 &&
          merged.free_units == 100 && merged.free_spans == 1 &&
          merged.largest_free == 100,
          "全部归还后相邻空闲段合并为完整容量");

    RangeAllocator bridge;
    Check(bridge.Init(100, 1), "双侧合并用例初始化");
    RangeAllocation b0, b1, b2, b3;
    Check(bridge.Acquire(10, b0) && bridge.Acquire(10, b1) &&
          bridge.Acquire(10, b2) && bridge.Acquire(10, b3), "双侧合并分段申请");
    Check(bridge.Release(b1) && bridge.Release(b3), "先制造左右空闲段");
    Check(bridge.Release(b2), "释放位于左右空闲段之间的区间");
    const RangeAllocatorStats bridged = bridge.GetStats();
    Check(bridged.active_ranges == 1 && bridged.free_spans == 1 &&
          bridged.largest_free == 90 && bridge.IsAllocated(b0),
          "新释放区间同时与左右相邻空闲段合并");

    // Init/Reset 不复活旧句柄，同址复用必须换代。
    RangeAllocator identity;
    Check(identity.Init(64, 4), "身份用例初始化");
    RangeAllocation first, reused, foreign, other_one;
    Check(identity.Acquire(16, first), "取得首个句柄");
    const RangeAllocation stale = first;
    Check(identity.Release(first) && !identity.Release(stale), "重复归还旧句柄被拒");
    Check(identity.Acquire(16, reused) && reused.GetOffset() == stale.GetOffset(),
          "释放后同址重新分配");
    Check(!identity.IsAllocated(stale) && identity.IsAllocated(reused) &&
          !identity.Release(stale) && identity.IsAllocated(reused),
          "旧句柄不得命中同址新占用");
    RangeAllocation foreign_candidate;
    RangeAllocator another;
    Check(another.Init(64, 4) && another.Acquire(16, foreign_candidate), "独立分配器取得句柄");
    Check(!identity.IsAllocated(foreign_candidate) && !identity.Release(foreign_candidate) &&
          !another.Release(reused),
          "句柄只在所属分配器有效");
    Check(!identity.Init(0, 4) && identity.IsInitialized() && identity.IsAllocated(reused),
          "非法重新初始化不破坏当前状态");
    Check(identity.Init(64, 4) && !identity.IsAllocated(reused) && !identity.Release(reused),
          "合法重新初始化后旧句柄失效");
    Check(identity.Acquire(16, foreign) && foreign.GetOffset() == reused.GetOffset() &&
          !identity.IsAllocated(reused) && identity.IsAllocated(foreign),
          "重新初始化后的同址分配也不复活旧句柄");
    identity.Reset();
    Check(!identity.IsInitialized() && !identity.IsAllocated(foreign) && !identity.Release(foreign) &&
          identity.GetStats().capacity == 0 && identity.GetStats().active_ranges == 0,
          "Reset 清空逻辑状态且拒绝旧句柄");
    Check(identity.Init(64, 4) && identity.Acquire(16, other_one) &&
          other_one.GetOffset() == 0 && !identity.IsAllocated(foreign) &&
          !identity.Release(foreign) && identity.IsAllocated(other_one),
          "Reset 后重新初始化仍拒绝上一代句柄");

    // 64 位边界：大容量可用，超界/溢出安全拒绝。
    RangeAllocator wide;
    const uint64 max_u64 = ~uint64(0);
    Check(wide.Init(max_u64, 4096), "最大容量初始化");
    RangeAllocation whole;
    Check(wide.Acquire(max_u64, whole) && whole.GetOffset() == 0 && whole.GetSize() == max_u64,
          "最大值区间可申请");
    RangeAllocation extra;
    const RangeAllocatorStats wide_full = wide.GetStats();
    Check(!wide.Acquire(1, extra) && wide.GetStats().allocated == wide_full.allocated,
          "满容量后申请失败不改变占用");
    Check(wide.Release(whole) && wide.GetStats().free_spans == 1 &&
          wide.GetStats().largest_free == max_u64,
          "最大值区间可归还并恢复完整空闲段");
    Check(wide.Acquire(1, extra) && extra.GetOffset() == 0 && extra.GetSize() == 1,
          "大容量下可重新对齐分配");
    Check(wide.Release(extra), "清理大容量申请");

    // 随机差分不变量：不重叠、占用/统计守恒、失败与旧句柄释放不改状态。
    constexpr int kCapacity = 128;
    RangeAllocator random;
    Check(random.Init(kCapacity, 1), "随机用例初始化");
    ValueArray<RangeAllocation> active;
    ValueArray<RangeAllocation> stale_handles;
    unsigned char used[kCapacity] = {};
    uint32 rng = 0x12345678u;
    bool random_ok = true;
    uint64 peak = 0;
    auto next_rand = [&rng]() { rng = rng * 1664525u + 1013904223u; return rng; };
    auto stats_equal = [](const RangeAllocatorStats &a, const RangeAllocatorStats &b) {
        return a.capacity == b.capacity && a.allocated == b.allocated &&
               a.free_units == b.free_units && a.largest_free == b.largest_free &&
               a.active_ranges == b.active_ranges && a.free_spans == b.free_spans;
    };

    for (int step = 0; step < 12000 && random_ok; ++step)
    {
        const uint32 op = next_rand() % 100;
        if (op < 55 || active.IsEmpty())
        {
            const uint64 request = 1u + next_rand() % 23u;
            const RangeAllocatorStats before = random.GetStats();
            const uint64 before_high = random.GetHighWaterMark();
            RangeAllocation allocation;
            if (random.Acquire(request, allocation))
            {
                if (!allocation.IsValid() || allocation.GetOffset() + allocation.GetSize() > kCapacity ||
                    allocation.GetSize() != request || !random.IsAllocated(allocation))
                {
                    random_ok = false;
                    break;
                }
                for (uint64 i = 0; i < request; ++i)
                {
                    const uint64 at = allocation.GetOffset() + i;
                    if (used[at] != 0)
                        random_ok = false;
                    used[at] = 1;
                }
                active.Add(allocation);
                const RangeAllocatorStats after = random.GetStats();
                const uint64 end = allocation.GetOffset() + allocation.GetSize();
                if (end > peak)
                    peak = end;
                if (after.allocated != before.allocated + request ||
                    after.active_ranges != before.active_ranges + 1 ||
                    after.free_units != kCapacity - after.allocated ||
                    random.GetHighWaterMark() != (before_high > end ? before_high : end))
                    random_ok = false;
            }
            else if (!stats_equal(before, random.GetStats()) ||
                     random.GetHighWaterMark() != before_high)
            {
                random_ok = false;
            }
        }
        else if (op < 75 && !stale_handles.IsEmpty())
        {
            const RangeAllocation stale = stale_handles[next_rand() % stale_handles.GetCount()];
            const RangeAllocatorStats before = random.GetStats();
            if (random.IsAllocated(stale) || random.Release(stale) ||
                !stats_equal(before, random.GetStats()))
            {
                random_ok = false;
            }
        }
        else
        {
            const int index = static_cast<int>(next_rand() % static_cast<uint32>(active.GetCount()));
            RangeAllocation allocation;
            active.Get(index, allocation);
            const RangeAllocatorStats before = random.GetStats();
            const bool released = random.Release(allocation);
            if (!released || random.IsAllocated(allocation) || random.Release(allocation))
            {
                random_ok = false;
                break;
            }
            for (uint64 i = 0; i < allocation.GetSize(); ++i)
                used[allocation.GetOffset() + i] = 0;
            active.DeleteSwap(index);
            if (stale_handles.GetCount() < 64)
                stale_handles.Add(allocation);
            const RangeAllocatorStats after = random.GetStats();
            if (after.allocated != before.allocated - allocation.GetSize() ||
                after.active_ranges != before.active_ranges - 1 ||
                after.free_units != kCapacity - after.allocated)
            {
                random_ok = false;
            }
        }
    }
    Check(random_ok, "12000 次随机操作保持不重叠且账目一致");
    Check(random.GetHighWaterMark() == peak && peak <= kCapacity, "随机高水位只记录已占用末端");
    while (!active.IsEmpty())
    {
        RangeAllocation allocation;
        active.Get(active.GetCount() - 1, allocation);
        Check(random.Release(allocation), "随机用例收尾释放成功");
        active.Delete(active.GetCount() - 1, 1);
    }
    const RangeAllocatorStats random_empty = random.GetStats();
    Check(random_empty.allocated == 0 && random_empty.active_ranges == 0 &&
          random_empty.free_units == kCapacity && random_empty.largest_free == kCapacity &&
          random_empty.free_spans == 1,
          "随机用例全部归还后恢复完整空闲容量");

    if (g_failed)
    {
        GLogError(u8"TestRangeCore: %d failed, %d passed", g_failed, g_passed);
        return 1;
    }
    GLogInfo(u8"TestRangeCore: %d checks passed", g_passed);
    return 0;
}
