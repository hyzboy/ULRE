// TestArenaRangePool.cpp —— 连续区间分配器：范围分配、合并、整段退休与有界回收。
// 纯 CPU（host-backed），不依赖 Vulkan 设备。

#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/contracts/AssetAdmissionGate.h>
#include <hgl/log/Log.h>

#include <cstring>

using namespace hgl;
using namespace hgl::render::vulkan;
using namespace hgl::scene;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestArenaRangePool 失败: %s", what);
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
    ArenaRangePool pool;
    Check(pool.CreateHostBacked("test-arena", 16, 64, 77, 1), "创建 host-backed 区间池");
    Check(pool.IsReady(), "池就绪");
    Check(pool.GetRowCapacity() == 64 && pool.GetRowBytes() == 16 && pool.GetReservedRowCount() == 1,
          "元数据与预留行正确");
    Check(pool.AcquireRange(0) == ArenaRangePool::InvalidRowID, "零长度申请被拒");

    const uint32_t a = pool.AcquireRange(4);
    const uint32_t b = pool.AcquireRange(3);
    const uint32_t c = pool.AcquireRange(2);
    Check(a == 1 && b == 5 && c == 8, "首次申请从 reserved_rows 连续推进");
    Check(pool.IsActive(1) && pool.IsActive(5) && pool.IsActive(9) && !pool.IsActive(0),
          "占用行 Active，预留行非 Active");
    Check(pool.GetActiveCount() == 9, "活跃计数为 9");

    uint32_t data[4] = {1,2,3,4};
    void *ptr = pool.RowCPU(1);
    Check(ptr != nullptr, "RowCPU 可写");
    memcpy(ptr, data, sizeof(data));
    const uint64_t content0 = pool.GetContentVersion();
    const uint64_t layout0 = pool.GetLayoutVersion();
    Check(pool.CommitRange(1, 1), "CommitRange 成功");
    Check(pool.GetContentVersion() == content0 + 1, "提交推进 content_version");
    Check(pool.GetLayoutVersion() == layout0, "提交不推进 layout_version");

    Check(pool.ReleaseRange(5, 3), "立即归还 [5,8)");
    Check(pool.GetActiveCount() == 6, "活跃计数降为 6");
    Check(pool.ReleaseRange(5, 3) == false, "重复归还被拒");

    const uint32_t d = pool.AcquireRange(2);
    Check(d == 5, "优先复用首个足够大的空闲区间");
    Check(pool.AcquireRange(3) == 10, "空闲段不足时从水位推进");
    Check(pool.GetActiveCount() == 11, "活跃计数正确累加");

    Check(pool.ReleaseRange(1, 4), "释放 [1,5)");
    Check(pool.ReleaseRange(5, 2), "释放 [5,7)");
    Check(pool.ReleaseRange(8, 2), "释放 [8,10)");
    Check(pool.ReleaseRange(10, 3), "释放 [10,13)");
    Check(pool.GetActiveCount() == 0, "全部释放后活跃为 0");
    Check(pool.AcquireRange(5) == 1, "相邻空闲段合并后可一次分配 [1,6)");
    const uint32_t pinned = pool.AcquireRange(2);
    Check(pinned == 6, "剩余空闲区间 [6,13) 首次适配");

    // 闸门关闭：整段转 pin，不逐行记账。
    ::hgl::render::AssetAdmissionGate gate;
    gate.CloseAdmissions(false);
    pool.SetRetireGate(&gate);
    Check(pool.ReleaseRange(pinned, 2, UINT64_MAX), "pin 模式受理归还");
    Check(pool.IsActive(pinned) && pool.IsPendingRelease(pinned), "pin 区间仍占用且待回收");
    Check(pool.GetPendingReleaseCount() == 2, "待回收行数为 2");
    Check(pool.CollectRecyclable(UINT64_MAX, &gate) == 2, "静默确认后整段回收 2 行");
    Check(!pool.IsActive(pinned) && pool.GetPendingReleaseCount() == 0, "回收后区间失效");

    // 有界退休：水位未到不收，水位达到后整段回收。
    const uint32_t e = pool.AcquireRange(4);
    Check(pool.ReleaseRange(e, 4, 50), "有限水位 50 受理整段延迟");
    Check(pool.GetPendingReleaseCount() == 4, "延迟队列记录 4 行");
    Check(pool.CollectRecyclable(49, &gate) == 0, "水位不足不回收");
    Check(pool.CollectRecyclable(50, &gate) == 4, "水位达到后回收整段");
    Check(pool.GetActiveCount() == 5, "回收后仅剩 [1,6) 占用");

    // 触碰记账为区间级保守最大值。
    Check(pool.StampRangeTouch(1, 5, 0) == 0, "未知序号拒绝记账");
    Check(pool.StampRangeTouch(1, 5, 20) == 5, "区间记账返回行数");
    Check(pool.GetRowTouchSerial(1) == 20, "区间内行读到保守序号");
    Check(pool.GetRowTouchSerial(6) == 0, "空闲行无记账");

    pool.Reset();
    Check(!pool.IsReady() && pool.GetActiveCount() == 0 && pool.GetPendingReleaseCount() == 0, "Reset 清空状态");

    if (g_failed)
    {
        GLogError(u8"TestArenaRangePool: %d failed, %d passed", g_failed, g_passed);
        return 1;
    }
    return 0;
}
