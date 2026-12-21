// TestRangeAllocator.cpp —— 纯 CPU 对齐连续区间分配器测试。

#include <hgl/type/RangeAllocator.h>
#include <hgl/render/vulkan/buffer/BufferRangeRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::render::vulkan;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRangeAllocator 失败: %s", what);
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
    hgl::logger::InitLogger(OS_TEXT("TestRangeAllocator"));
    RangeAllocator alloc;
    Check(!alloc.Init(0, 16), "容量 0 拒绝");
    Check(!alloc.Init(1024, 0), "对齐 0 拒绝");
    Check(alloc.Init(1024, 64), "初始化 1024/64");

    VkDeviceSize offset = 0, size = 0;
    Check(!alloc.Acquire(0, offset, size), "零字节申请拒绝");
    Check(!alloc.Acquire(2048, offset, size), "超过容量拒绝");

    Check(alloc.Acquire(100, offset, size) && offset == 0 && size == 100, "首块 [0,100)");
    Check(alloc.Acquire(100, offset, size) && offset == 128 && size == 100, "对齐到 128");
    Check(alloc.GetStats().active_ranges == 2 && alloc.GetStats().allocated == 200, "活跃统计正确");
    Check(alloc.IsAllocated(0, 100) && alloc.IsAllocated(128, 100), "活跃区间可查");
    Check(!alloc.IsAllocated(64, 100), "未分配区间不可查");

    Check(!alloc.Release(0, 99), "错误大小释放拒绝");
    Check(alloc.Release(0, 100), "释放首块");
    Check(!alloc.Release(0, 100), "重复释放拒绝");
    Check(alloc.Acquire(64, offset, size) && offset == 0 && size == 64, "复用低地址对齐区间");

    alloc.Reset();
    Check(!alloc.IsInitialized(), "Reset 成功");
    Check(!alloc.Acquire(1, offset, size), "Reset 后拒绝申请");

    alloc.Init(512, 32);
    Check(alloc.Acquire(64, offset, size) && offset == 0, "重新初始化首块 0");
    Check(alloc.Acquire(64, offset, size) && offset == 64, "第二块 64");
    Check(alloc.Acquire(64, offset, size) && offset == 128, "第三块 128");
    Check(alloc.Release(64, 64), "释放中间块");
    Check(alloc.Release(128, 64), "释放尾块");
    VkDeviceSize merged_off = 0, merged_size = 0;
    Check(alloc.Acquire(128, merged_off, merged_size) && merged_off == 64 && merged_size == 128,
          "相邻空闲段合并后可分配 128B");

    // 溢出/失败不改变已有分配
    Check(!alloc.Acquire(512, offset, size), "剩余容量不足拒绝");
    Check(alloc.GetStats().active_ranges == 2, "失败申请不增加活跃区间");

    // 带代际身份的句柄：释放、复用和 stale 引用不得误操作。
    {
        RangeAllocator ranges;
        Check(ranges.Init(64, 4), "句柄用例初始化");
        RangeAllocation first, second, reused, foreign;
        Check(ranges.Acquire(16, first) && first.IsValid() && first.GetOffset() == 0 && first.GetSize() == 16,
              "句柄记录分配起点与长度");
        const RangeAllocation stale = first;
        Check(ranges.Acquire(16, second) && second.GetOffset() == 16, "第二个句柄独立");
        Check(ranges.Release(first) && !ranges.IsAllocated(first) && ranges.IsAllocated(second),
              "释放仅移除目标句柄");
        Check(ranges.GetStats().allocated == 16 && ranges.GetStats().active_ranges == 1,
              "释放后占用统计正确");
        Check(!ranges.Release(stale) && ranges.GetStats().allocated == 16,
              "重复归还旧句柄不得再次扣减占用");

        Check(ranges.Acquire(16, reused) && reused.GetOffset() == first.GetOffset() &&
              reused.GetSize() == first.GetSize(), "释放后同尺寸复用到原区间");
        Check(!ranges.IsAllocated(stale) && ranges.IsAllocated(reused),
              "同址复用必须换代，旧句柄不得命中新占用");
        Check(!ranges.Release(stale) && ranges.IsAllocated(reused) &&
              ranges.GetStats().active_ranges == 2 && ranges.GetStats().allocated == 32,
              "旧句柄不得释放同址的新占用");

        RangeAllocator other;
        Check(other.Init(64, 4) && other.Acquire(16, foreign), "第二个分配器独立初始化");
        Check(!ranges.IsAllocated(foreign) && !ranges.Release(foreign) &&
              ranges.GetStats().active_ranges == 2,
              "分配器实例之间不得互认句柄");
        Check(other.Release(foreign) && other.GetStats().active_ranges == 0,
              "句柄只由所属分配器归还");

        ranges.Reset();
        Check(!ranges.IsAllocated(reused) && !ranges.Release(reused),
              "Reset 后旧句柄失效");
        Check(ranges.Init(64, 4), "Reset 后可重新初始化");
        Check(ranges.Acquire(16, foreign) && foreign.GetOffset() == reused.GetOffset(),
              "重新初始化后可重新分配原区间");
        Check(!ranges.IsAllocated(reused) && !ranges.Release(reused) && ranges.IsAllocated(foreign),
              "重新初始化不得让上一代句柄复活");
        RangeAllocation invalid;
        Check(!invalid.IsValid() && !ranges.Release(invalid), "默认句柄不可释放");
    }

    // Range 身份注册域：独立身份、释放后复用槽位也必须换代。
    const BufferRangeHandleId h1 = RegisterBufferRangeIdentity();
    const BufferRangeHandleId h2 = RegisterBufferRangeIdentity();
    const ResourceIdentity id1 = MakeResourceIdentity(h1);
    const ResourceIdentity id2 = MakeResourceIdentity(h2);
    Check(h1.IsValid() && h2.IsValid() && IsUsableResourceIdentity(id1) && IsUsableResourceIdentity(id2),
          "Range 身份注册返回可用身份");
    Check(!SameResourceIdentity(id1, id2), "两个 Range 身份必须不同");
    ReleaseBufferRangeIdentity(h1);
    ReleaseBufferRangeIdentity(h2);
    const BufferRangeHandleId h3 = RegisterBufferRangeIdentity();
    const ResourceIdentity id3 = MakeResourceIdentity(h3);
    Check(h3.IsValid() && !SameResourceIdentity(id1, id3) && !SameResourceIdentity(id2, id3),
          "Range 身份槽位复用必须换代，旧身份不得命中");
    ReleaseBufferRangeIdentity(h3);

    if (g_failed)
    {
        GLogError(u8"TestRangeAllocator: %d failed, %d passed", g_failed, g_passed);
        return 1;
    }
    GLogInfo(u8"TestRangeAllocator: %d checks passed", g_passed);
    return 0;
}
