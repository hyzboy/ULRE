// TestResourceUseIndexBenchmark.cpp —— R3 动态用途索引 CPU/规模基准
//
// 可重复运行：
//   TestResourceUseIndexBenchmark          依次测 128 / 1024 / 10000 身份
//   TestResourceUseIndexBenchmark 4096     只测指定身份数
//
// 每个进程只测一个规模，避免前一轮堆页残留污染私有内存差值。

#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <stdlib.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

using namespace hgl;
using namespace hgl::render;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    int g_failed = 0;
    uint64 g_domain = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceUseIndexBenchmark 失败: %s", what);
        }

        return ok;
    }

    ResourceIdentity MakeKey(const uint32 slot)
    {
        const BufferObjectHandle handle = BufferObjectHandle::Make(
            g_domain, BufferObjectHandle::SlotRef{slot, 1u});
        return MakeResourceIdentity(handle);
    }

    size_t ReadPrivateBytes()
    {
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX counters{};
        if (GetProcessMemoryInfo(GetCurrentProcess(),
                                 reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                                 sizeof(counters)))
            return static_cast<size_t>(counters.PrivateUsage);
#endif
        return 0;
    }

    void LogPhase(const uint32 n, const char *name, const uint64 elapsed_us)
    {
        const double per_op = n > 0u
            ? static_cast<double>(elapsed_us) / static_cast<double>(n)
            : 0.0;

        GLogInfo(u8"[R3-BENCH] N=%u phase=%s total_us=%llu per_op_us=%.3f",
                 n, name,
                 static_cast<unsigned long long>(elapsed_us),
                 per_op);
    }

    bool RunSize(const uint32 n)
    {
        if (n == 0u)
            return false;

        ResourceUseIndex index;
        ResourceUseSet use;

        CommandOwner owner{};
        owner.id         = 400000u + n;
        owner.generation = 1u;

        if (!Check(use.Open(owner, 8u, true, "resource-use-index-benchmark"),
                   "基准集合必须打开"))
            return false;

        const size_t private_before = ReadPrivateBytes();

        uint64 t0 = GetMonotonicUs();
        for (uint32 i = 0; i < n; ++i)
            Check(index.Register(&use, MakeKey(100000u + i), i + 1u, nullptr, false),
                  "基准登记必须成功");
        const uint64 register_us = GetMonotonicUs() - t0;

        const size_t private_after_register = ReadPrivateBytes();

        t0 = GetMonotonicUs();
        for (uint32 i = 0; i < n; ++i)
        {
            UseIndexReport report;
            if (index.Query(MakeKey(100000u + i), report) == UseIndexVerdict::Unknown)
            {
                ++g_failed;
                GLogError(u8"TestResourceUseIndexBenchmark 失败: 正常身份查询返回 Unknown");
                break;
            }
        }
        const uint64 query_us = GetMonotonicUs() - t0;

        t0 = GetMonotonicUs();
        for (uint32 i = 0; i < n; ++i)
            Check(index.CloseIdentity(MakeKey(100000u + i)), "基准闭入必须成功");
        const uint64 close_us = GetMonotonicUs() - t0;

        t0 = GetMonotonicUs();
        for (uint32 i = 0; i < n; ++i)
            index.Unregister(&use, MakeKey(100000u + i));
        const uint64 unregister_us = GetMonotonicUs() - t0;

        t0 = GetMonotonicUs();
        for (uint32 i = 0; i < n; ++i)
            index.Forget(MakeKey(100000u + i));
        const uint64 forget_us = GetMonotonicUs() - t0;

        const size_t private_after_cleanup = ReadPrivateBytes();

        Check(index.EntryCount() == 0u, "基准单注销/Forget 后登记数必须归零");
        Check(index.ClosedCount() == 0u, "基准单注销/Forget 后闭入数必须归零");

        // 重新登记后测量集合级注销。
        for (uint32 i = 0; i < n; ++i)
            Check(index.Register(&use, MakeKey(100000u + i), i + 1u, nullptr, false),
                  "基准第二次登记必须成功");

        t0 = GetMonotonicUs();
        index.UnregisterSet(&use);
        const uint64 unregister_set_us = GetMonotonicUs() - t0;

        Check(index.EntryCount() == 0u, "基准集合注销后登记数必须归零");
        Check(index.SetRefCount() == 0u, "基准结束后引用表必须为空");

        LogPhase(n, "register", register_us);
        LogPhase(n, "query", query_us);
        LogPhase(n, "close", close_us);
        LogPhase(n, "unregister", unregister_us);
        LogPhase(n, "forget", forget_us);
        LogPhase(n, "unregister_set", unregister_set_us);

        const size_t mem_delta = private_after_register >= private_before
            ? private_after_register - private_before
            : 0u;
        const size_t cleanup_delta = private_after_cleanup >= private_before
            ? private_after_cleanup - private_before
            : 0u;

        GLogInfo(u8"[R3-BENCH] N=%u memory private_before=%zu private_after_register=%zu register_delta=%zu private_after_cleanup=%zu cleanup_retained=%zu",
                 n, private_before, private_after_register, mem_delta,
                 private_after_cleanup, cleanup_delta);

        use.RequestDiscard("benchmark complete");
        use.ConfirmDiscard(owner, "benchmark complete");
        return g_failed == 0;
    }
}//namespace

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceUseIndexBenchmark"));

    g_domain = GetResourceDomainRegistry().Allocate(
        ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

    if (!Check(g_domain != 0, "必须能分配 CPU 资源域"))
        return 1;

    if (argc > 1)
    {
        const int requested = atoi(argv[1]);
        if (requested <= 0)
        {
            GLogError(u8"TestResourceUseIndexBenchmark: 身份数必须为正整数");
            return 1;
        }

        RunSize(static_cast<uint32>(requested));
    }
    else
    {
        RunSize(128u);
        RunSize(1024u);
        RunSize(10000u);
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceUseIndexBenchmark: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceUseIndexBenchmark: 全部通过 ===");
    return 0;
}
