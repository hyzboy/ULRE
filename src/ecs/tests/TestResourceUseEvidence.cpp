// TestResourceUseEvidence.cpp —— B04：跨队列使用证据汇合与无帧收敛
//
// 冻结以下结论：
//   E1 空集合为 Empty；全部完成才是 Complete；
//   E2 任一 Pending 即 Pending；任一 Unknown 即 Unknown（Unknown 优先）；
//   E3 不同队列的证据必须全部完成，不能用水位互相代替；
//   E4 跨设备代际的 token 不得合并为一次证明；
//   E5 无效 token / 容量耗尽显式拒绝且不改变已有证据；
//   E6 重复提交幂等去重；
//   E7 PruneProven 只在 Complete 时生效；
//   E8 无后续帧时反复 Query 可随证据推进收敛（Pending → Complete）；
//   E9 与可靠待退休组合：证据不足保留记录，证据到位后自动退休。

#include <hgl/render/vulkan/ResourceUseEvidence.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;



using namespace hgl;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceUseEvidence 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    GpuSubmissionToken MakeToken(const uint64 queue, const uint64 serial,
                                 const uint64 device_generation = 9)
    {
        GpuSubmissionToken token;
        token.queue_instance    = queue;
        token.device_generation = device_generation;
        token.submit_serial     = serial;
        token.fence_index       = static_cast<uint32>(serial & 3u);
        token.submitted         = 1;
        return token;
    }

    /// 按 (queue, serial) 返回预设结果的 oracle。
    struct MapOracle final : SubmissionCompletionOracle
    {
        struct Binding
        {
            uint64 queue  = 0;
            uint64 serial = 0;
            SubmissionCompletion result = SubmissionCompletion::Pending;
        };

        ValueArray<Binding> bindings;
        SubmissionCompletion fallback = SubmissionCompletion::Pending;

        void Set(const uint64 queue, const uint64 serial, const SubmissionCompletion result)
        {
            for (int i = 0; i < bindings.GetCount(); ++i)
            {
                if (bindings[i].queue == queue && bindings[i].serial == serial)
                {
                    bindings[i].result = result;
                    return;
                }
            }

            Binding binding;
            binding.queue  = queue;
            binding.serial = serial;
            binding.result = result;
            bindings.Add(binding);
        }

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            for (int i = 0; i < bindings.GetCount(); ++i)
            {
                if (bindings[i].queue == token.queue_instance &&
                    bindings[i].serial == token.submit_serial)
                    return bindings[i].result;
            }

            return fallback;
        }
    };

    // ── E1/E2：状态优先级 ───────────────────────────────────────────────
    void TestStatePriority()
    {
        MapOracle oracle;
        ResourceUseEvidence evidence;

        Check(evidence.Query(oracle) == UseEvidenceState::Empty, "E1 空集合必须为 Empty");

        const GpuSubmissionToken render = MakeToken(1, 10);
        const GpuSubmissionToken compute = MakeToken(2, 20);

        Check(evidence.Add(render), "E1 合法 token 必须可记录");
        Check(evidence.Add(compute), "E1 第二条证据必须可记录");
        Check(evidence.Count() == 2, "E1 证据数必须为 2");

        oracle.Set(1, 10, SubmissionCompletion::Complete);
        oracle.Set(2, 20, SubmissionCompletion::Pending);
        Check(evidence.Query(oracle) == UseEvidenceState::Pending, "E2 任一未完成必须为 Pending");

        oracle.Set(2, 20, SubmissionCompletion::Complete);
        Check(evidence.Query(oracle) == UseEvidenceState::Complete, "E1 全部完成必须为 Complete");

        oracle.Set(2, 20, SubmissionCompletion::Unknown);
        Check(evidence.Query(oracle) == UseEvidenceState::Unknown, "E2 Unknown 必须优先于完成");
        Check(evidence.GetStats().unknown_queries == 1, "E2 Unknown 必须可归因");
    }

    // ── E3：不同队列不得互相代替 ────────────────────────────────────────
    void TestQueuesAreIndependent()
    {
        MapOracle oracle;
        ResourceUseEvidence evidence;

        const GpuSubmissionToken render = MakeToken(11, 1);
        const GpuSubmissionToken upload = MakeToken(12, 1);   // 同序号、不同队列

        Check(evidence.Add(render) && evidence.Add(upload), "E3 前置：两条证据必须记录");
        Check(evidence.Count() == 2, "E3 同序号不同队列不得被去重");

        oracle.Set(11, 1, SubmissionCompletion::Complete);
        oracle.Set(12, 1, SubmissionCompletion::Pending);
        Check(evidence.Query(oracle) == UseEvidenceState::Pending,
              "E3 一个队列完成不得代表另一个队列完成");

        oracle.Set(12, 1, SubmissionCompletion::Complete);
        Check(evidence.Query(oracle) == UseEvidenceState::Complete, "E3 两个队列都完成才可放行");
    }

    // ── E4：跨设备代际不可合并 ──────────────────────────────────────────
    void TestDeviceGenerationMismatch()
    {
        MapOracle oracle;
        ResourceUseEvidence evidence;

        Check(evidence.Add(MakeToken(21, 1, 3)), "E4 前置：第一代证据必须记录");
        Check(evidence.Add(MakeToken(22, 1, 4)), "E4 前置：第二代证据必须记录");

        oracle.Set(21, 1, SubmissionCompletion::Complete);
        oracle.Set(22, 1, SubmissionCompletion::Complete);

        Check(evidence.Query(oracle) == UseEvidenceState::Unknown,
              "E4 跨设备代际必须判为 Unknown 而不是完成");
    }

    // ── E5/E6：拒绝与去重 ───────────────────────────────────────────────
    void TestRejectionsAndDedup()
    {
        MapOracle oracle;
        ResourceUseEvidence evidence(2);

        Check(!evidence.Add(GpuSubmissionToken()), "E5 无效 token 必须拒绝");
        Check(evidence.Count() == 0, "E5 拒绝不得留下证据");
        Check(evidence.GetStats().rejected_invalid == 1, "E5 无效 token 必须可归因");

        const GpuSubmissionToken token = MakeToken(31, 5);
        Check(evidence.Add(token), "E5 前置：第一条必须记录");
        Check(evidence.Add(token), "E6 重复证据必须幂等成功");
        Check(evidence.Count() == 1, "E6 重复证据不得重复计数");
        Check(evidence.GetStats().deduplicated == 1, "E6 去重必须可归因");

        Check(evidence.Add(MakeToken(31, 6)), "E5 容量内第二条必须记录");
        Check(!evidence.Add(MakeToken(31, 7)), "E5 容量耗尽必须显式拒绝");
        Check(evidence.Count() == 2, "E5 拒绝不得改变已有证据");
        Check(evidence.GetStats().rejected_capacity == 1, "E5 容量拒绝必须可归因");
    }

    // ── E7：只在完成时修剪 ──────────────────────────────────────────────
    void TestPruneOnlyWhenComplete()
    {
        MapOracle oracle;
        ResourceUseEvidence evidence;

        const GpuSubmissionToken token = MakeToken(41, 1);
        Check(evidence.Add(token), "E7 前置：证据必须记录");

        oracle.Set(41, 1, SubmissionCompletion::Pending);
        Check(evidence.PruneProven(oracle) == 0, "E7 未完成不得修剪");
        Check(evidence.Count() == 1, "E7 未完成必须保留证据");

        oracle.Set(41, 1, SubmissionCompletion::Unknown);
        Check(evidence.PruneProven(oracle) == 0, "E7 Unknown 不得修剪");

        oracle.Set(41, 1, SubmissionCompletion::Complete);
        Check(evidence.PruneProven(oracle) == 1, "E7 完成必须可修剪");
        Check(evidence.Count() == 0, "E7 修剪后不得残留证据");
        Check(evidence.Query(oracle) == UseEvidenceState::Empty, "E7 修剪后必须回到 Empty");
    }

    void TestUnprovenRemoval()
    {
        MapOracle oracle;
        ResourceUseEvidence evidence;
        const GpuSubmissionToken first = MakeToken(42, 1);
        const GpuSubmissionToken second = MakeToken(43, 1);
        Check(evidence.Add(first) && evidence.Add(second), "前置：记录两条证据");

        oracle.Set(42, 1, SubmissionCompletion::Complete);
        oracle.Set(43, 1, SubmissionCompletion::Pending);
        Check(!evidence.Remove(second, oracle), "未完成证据不得删除");
        Check(!evidence.Clear(oracle), "仍有未完成证据时不得清空");
        Check(evidence.Count() == 2, "拒绝删除和清空必须保留全部证据");

        oracle.Set(43, 1, SubmissionCompletion::Unknown);
        Check(!evidence.Remove(second, oracle), "未知证据不得删除");
        Check(!evidence.Clear(oracle), "存在未知证据时不得清空");
        Check(evidence.Count() == 2, "未知状态必须保留全部证据");

        Check(evidence.Remove(first, oracle), "已完成证据可以单独删除");
        Check(evidence.Count() == 1 && evidence.Has(second), "只删除已证明证据");
        oracle.Set(43, 1, SubmissionCompletion::Complete);
        Check(evidence.Clear(oracle), "全部完成时可以清空");
        Check(evidence.Count() == 0, "清空后不得残留证据");
        Check(evidence.Clear(oracle), "空集合清空必须幂等");

        Check(evidence.Add(MakeToken(44, 1, 3)) &&
              evidence.Add(MakeToken(45, 1, 4)), "前置：记录跨代际证据");
        oracle.Set(44, 1, SubmissionCompletion::Complete);
        oracle.Set(45, 1, SubmissionCompletion::Complete);
        Check(!evidence.Clear(oracle), "跨代际汇合未知时不得清空");
        Check(evidence.Count() == 2, "跨代际拒绝不得丢失证据");
    }

    // ── E8/E9：无帧收敛与可靠退休组合 ───────────────────────────────────
    struct PumpCtx
    {
        MapOracle *oracle = nullptr;
        ResourceUseEvidence *evidence = nullptr;
        GenerationalSlotMap<GeometryAssetTag, Payload> *map = nullptr;
        int retire_calls = 0;
    };

    RetireExecuteStatus ExecuteWithEvidence(void *owner, GeometryHandle handle, void *)
    {
        PumpCtx *ctx = static_cast<PumpCtx *>(owner);
        ++ctx->retire_calls;

        switch (ctx->evidence->Query(*ctx->oracle))
        {
            case UseEvidenceState::Complete:
                return ctx->map->Release(handle) ? RetireExecuteStatus::Retired
                                                 : RetireExecuteStatus::Waiting;
            case UseEvidenceState::Unknown:
            case UseEvidenceState::Pending:
            case UseEvidenceState::Empty:
                return RetireExecuteStatus::Waiting;
        }

        return RetireExecuteStatus::Waiting;
    }

    void TestNoFrameConvergence()
    {
        using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;

        GeoMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload payload;
        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "E8 前置：句柄必须有效");

        ResourceDependencyGraph graph;
        ResourceRetireBook<GeometryAssetTag> book(graph);
        MapOracle oracle;
        ResourceUseEvidence evidence;
        PumpCtx ctx;

        ctx.oracle   = &oracle;
        ctx.evidence = &evidence;
        ctx.map      = &map;

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "E8 前置：退休必须受理");
        Check(book.Pump(&ctx, ExecuteWithEvidence) == 0, "E8 空证据不得退休");
        Check(book.PendingCount() == 1, "E8 记录必须保留");

        const GpuSubmissionToken render = MakeToken(51, 1);
        const GpuSubmissionToken compute = MakeToken(52, 1);
        Check(evidence.Add(render) && evidence.Add(compute), "E8 前置：证据必须记录");

        oracle.Set(51, 1, SubmissionCompletion::Pending);
        oracle.Set(52, 1, SubmissionCompletion::Pending);

        // 没有后续帧：只重复查询/泵动，证据推进后必须自动收敛。
        Check(book.Pump(&ctx, ExecuteWithEvidence) == 0, "E8 无帧首次泵动不得退休");
        Check(evidence.Query(oracle) == UseEvidenceState::Pending, "E8 无帧查询必须如实报 Pending");

        oracle.Set(51, 1, SubmissionCompletion::Complete);
        Check(book.Pump(&ctx, ExecuteWithEvidence) == 0, "E8 仅一条队列完成不得退休");

        oracle.Set(52, 1, SubmissionCompletion::Complete);
        Check(evidence.Query(oracle) == UseEvidenceState::Complete, "E8 全部完成必须收敛到 Complete");
        Check(book.Pump(&ctx, ExecuteWithEvidence) == 1, "E8 证据到位后必须自动退休");
        Check(book.PendingCount() == 0, "E8 退休后记录必须移除");
        Check(ctx.retire_calls == 4, "E8 每次泵动只应尝试一次");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceUseEvidence"));

    TestStatePriority();
    TestQueuesAreIndependent();
    TestDeviceGenerationMismatch();
    TestRejectionsAndDedup();
    TestPruneOnlyWhenComplete();
    TestUnprovenRemoval();
    TestNoFrameConvergence();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceUseEvidence: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceUseEvidence: %d 项全部通过 ===", g_passed);
    return 0;
}
