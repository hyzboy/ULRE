// TestComputePipelineOwnership.cpp —— rh4-compute-pipeline：compute 管线的身份与所有权
//
// 背景（inventory「程序/管线/通道」行）：compute 管线由 `ShaderProgramManager::BuildComputePipeline`
// 直接 `new`，注释写「由调用方 delete」，而 `ClusterCutProbe` / `ClusterWorkItemGen`
// 又写「归 ShaderProgramManager 所有，只断引用」——两条约定并存：一边泄漏（不删），
// 一边是潜在 double free（删了而管理器也删）。本步让管理器成为唯一所有者并发放身份。
//
// 本测试钉住：
//   CP-1 行为：身份失效后旧句柄解析失败、借用期销毁推迟、归还后恰好交出一次
//   CP-2 契约：管理器持有独立域的身份表；创建失败回滚；Release 走原子关闭+移交；
//        Destroy 借用中整体拒绝；Release() 在销毁 ShaderModule/layout 之前回收管线；
//        消费者不再 delete（GPUCullSystem / ClusterCutProbe / ClusterWorkItemGen）
//   CP-3 契约+行为（rh7-compute-retire）：GPU 在飞保活退役环；借用即拒；无票据拒绝；
//        PumpEnqueued 只释放已入队载荷，绝不吞 ReleaseComputePipeline 的借用推迟载荷。
//
// 运行：`TestComputePipelineOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ManagedResource.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/module/ComputePipelineRetirementClose.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestComputePipelineOwnership 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    // ── CP-1 身份/借用（行为，与真实载荷同类型标签） ──────────────────────
    struct FakeComputePipeline
    {
        int tag = 0;
    };

    using FakeSlotMap = GenerationalSlotMap<PipelineTag, FakeComputePipeline>;
    using FakeBorrow  = ResourceBorrow<PipelineTag, FakeComputePipeline>;

    void TestIdentityBorrowDeferral()
    {
        FakeSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakeComputePipeline a;
        const PipelineHandle h = map.Acquire(&a);
        Check(h.IsValid(), "CP-1 前置：身份发放必须成功");
        Check(map.PeekForDiagnostics(h) == &a, "CP-1 身份解析到登记对象");

        {
            FakeBorrow borrow(map, h);
            Check(borrow.IsValid(), "CP-1 前置：借用必须成功");

            FakeComputePipeline *handed = nullptr;
            Check(FakeSlotMap::ReleaseResult::DeferredUses == map.ReleaseSlot(h, handed),
                  "CP-1 借用中销毁必须推迟");
            Check(handed == nullptr, "CP-1 推迟时不得交出载荷");
            Check(!map.IsAlive(h), "CP-1 销毁受理后身份立即失效");
            Check(borrow.Get() == &a, "CP-1 借用期载荷仍可读");
        }

        ValueArray<FakeComputePipeline *> pending;
        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount() && pending[0] == &a, "CP-1 借用归还后载荷恰好交出一份");

        ValueArray<FakeComputePipeline *> again;
        map.TakePendingReleased(again);
        Check(0 == again.GetCount(), "CP-1 重复收割不得重复交出");
    }

    // ── CP-2 管理器与消费者契约 ─────────────────────────────────────────
    void TestManagerContract(const AnsiString &hdr, const AnsiString &cpp,
                             const AnsiString &drain_helper,
                             const AnsiString &cull_cpp,
                             const AnsiString &probe_cpp,
                             const AnsiString &gen_cpp)
    {
        Check(strstr(hdr.c_str(), "using ComputePipelineSlotMap = GenerationalSlotMap<PipelineTag,::hgl::render::vulkan::ComputePipeline>") != nullptr,
              "CP-2 管理器持有 compute 管线身份表");
        Check(strstr(hdr.c_str(), "using ComputePipelineBorrow  = ResourceBorrow<PipelineTag,::hgl::render::vulkan::ComputePipeline>") != nullptr,
              "CP-2 暴露 compute 管线借用类型");
        Check(strstr(hdr.c_str(), "ComputePipelineBorrow BorrowComputePipeline(") != nullptr,
              "CP-2 暴露借用入口");
        Check(strstr(hdr.c_str(), "bool ReleaseComputePipeline(") != nullptr,
              "CP-2 暴露按身份销毁入口");
        Check(strstr(hdr.c_str(), "bool ReleaseComputePipeline(::hgl::render::vulkan::ComputePipeline *cp);") != nullptr,
              "CP-2 暴露按指针交回入口（消费者关闭路径，内部先解析身份）");
        // SP-2：裸指针入口收为 private —— 对外只剩两个 ReleaseComputePipeline 重载。
        {
            const char *ptr_entry  = strstr(hdr.c_str(), "bool ReleaseComputePipeline(::hgl::render::vulkan::ComputePipeline *cp);");
            const char *destroy_at = strstr(hdr.c_str(), "bool DestroyComputePipeline(::hgl::render::vulkan::ComputePipeline *cp);");
            const char *priv_at    = ptr_entry ? strstr(ptr_entry, "private:") : nullptr;

            Check(ptr_entry != nullptr && destroy_at != nullptr
                  && priv_at != nullptr && priv_at < destroy_at,
                  "SP-2 裸指针 DestroyComputePipeline 已收为 private（对外只有 ReleaseComputePipeline）");
        }
        Check(strstr(hdr.c_str(), "void DrainDeferredComputePipelines();") != nullptr,
              "CP-2 暴露推迟收割入口");

        Check(SegmentContains(cpp, "GRAPH_MODULE_CONSTRUCT(ShaderProgramManager)", "\n}",
                              "compute_pipeline_slots.BindDomain("),
              "CP-2 构造时绑定独立注册域");
        Check(SegmentContains(cpp, "ComputePipeline *ShaderProgramManager::BuildComputePipeline(",
                              "\n}",
                              "compute_pipeline_slots.Acquire(cp).IsValid()"),
              "CP-2 创建时发放身份");
        Check(SegmentContains(cpp, "ComputePipeline *ShaderProgramManager::BuildComputePipeline(",
                              "\n}",
                              "delete cp;"),
              "CP-2 身份分配失败必须回滚本次创建的管线");

        // Release() 必须先回收管线，再销毁 ShaderModule / 专用 layout（管线依赖它们）。
        const char *release_at = strstr(cpp.c_str(), "void ShaderProgramManager::Release()");
        const char *close_at   = release_at ? strstr(release_at, "compute_pipeline_slots.TryCloseAndTakeAlive") : nullptr;
        const char *module_at  = release_at ? strstr(release_at, "shader_module_cache.GetValues") : nullptr;
        Check(close_at != nullptr, "CP-2 Release 用原子关闭+移交回收 compute 管线");
        Check(close_at && module_at && close_at < module_at,
              "CP-2 管线必须先于 ShaderModule 回收");
        Check(strstr(cpp.c_str(), "#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>") != nullptr,
              "CP-2 删除 ComputePipeline 前必须包含完整定义，确保执行其 Vulkan 析构");
        Check(release_at && strstr(release_at, "device->IsQuiesceProven()")
              && strstr(release_at, "DrainComputeRetirementQueueAtClose("),
              "CP-2 close drain 必须绑定设备静默证明");
        Check(strstr(drain_helper.c_str(), "record.token.device_generation != device_generation")
              && strstr(drain_helper.c_str(), "queue.Drain(out)"),
              "CP-2 drain helper 必须拒绝异代设备记录并在成功时才清队列");

        Check(SegmentContains(cpp, "bool ShaderProgramManager::DestroyComputePipeline(", "\n}",
                              "BorrowCountOf(handle) != 0"),
              "CP-2 借用中整体拒绝销毁（不改状态）");

        // 消费者不得 delete：管理器是唯一所有者。
        Check(!SegmentContains(cull_cpp, "void GPUCullSystem::Shutdown()", "\n    }",
                               "SAFE_CLEAR(compute_pipeline_)"),
              "CP-2 GPUCullSystem 关闭时不得 delete compute 管线");
        Check(SegmentContains(cull_cpp, "bool GPUCullSystem::CreateComputePipeline()", "\n    }",
                              "ReleaseComputePipeline("),
              "CP-2 GPUCullSystem 重入时先把旧管线交回管理器（指针入口 ReleaseComputePipeline）");
        Check(!SegmentContains(probe_cpp, "ClusterCutProbe::Shutdown()", "\n}",
                               "delete pipeline_"),
              "CP-2 ClusterCutProbe 不得 delete 管线（只断引用）");
        Check(!SegmentContains(gen_cpp, "ClusterWorkItemGen::Shutdown()", "\n}",
                               "delete pipeline_"),
              "CP-2 ClusterWorkItemGen 不得 delete 管线（只断引用）");
    }

    // ── CP-3 GPU 在飞保活退役契约（rh7-compute-retire） ──────────────────
    void TestComputeRetirementContract(const AnsiString &hdr, const AnsiString &cpp)
    {
        Check(strstr(hdr.c_str(), "DeferredRetirementQueue compute_pipeline_retirement_;") != nullptr,
              "CP-3 管理器持有 compute 退役队列");
        Check(strstr(hdr.c_str(), "::hgl::render::vulkan::ResourceRetirementRing<PipelineTag, ::hgl::render::vulkan::ComputePipeline> compute_pipeline_retire_ring_;") != nullptr,
              "CP-3 管理器持有 compute 退役环");
        Check(strstr(hdr.c_str(), "bool RetireComputePipeline(const ComputePipelineHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,") != nullptr,
              "CP-3 暴露 GPU 在飞退役入口");
        Check(strstr(hdr.c_str(), "int PumpComputePipelineRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);") != nullptr,
              "CP-3 暴露退役泵入口");
        Check(strstr(hdr.c_str(), "bool ReleaseComputePipeline(const ComputePipelineHandle handle);") != nullptr,
              "CP-3 保留 CPU 延迟销毁入口");
        Check(strstr(hdr.c_str(), "void DrainDeferredComputePipelines();") != nullptr,
              "CP-3 保留 CPU 推迟收割入口");

        Check(SegmentContains(cpp, "bool ShaderProgramManager::RetireComputePipeline(", "\n}",
                              "compute_pipeline_slots.BorrowCountOf(handle)"),
              "CP-3 退役借用即拒");
        Check(SegmentContains(cpp, "bool ShaderProgramManager::RetireComputePipeline(", "\n}",
                              "compute_pipeline_retire_ring_.RetireDetailed("),
              "CP-3 退役经环受理");
        Check(SegmentContains(cpp, "int ShaderProgramManager::PumpComputePipelineRetirement(", "\n}",
                              "compute_pipeline_retire_ring_.PumpEnqueued("),
              "CP-3 泵用 PumpEnqueued 隔离");
        Check(!SegmentContains(cpp, "int ShaderProgramManager::PumpComputePipelineRetirement(", "\n}",
                               ".Pump("),
              "CP-3 泵不得走会吞借用载荷的 Pump");
    }

    // ── CP-3 行为：真实退役环 + 预言机（无设备台架） ─────────────────────
    struct FakeRetireComputePipeline
    {
        int *destroy_counter;
        explicit FakeRetireComputePipeline(int *c) : destroy_counter(c) {}
        ~FakeRetireComputePipeline() { if (destroy_counter) ++(*destroy_counter); }
    };
    using FakeRetireMap    = GenerationalSlotMap<PipelineTag, FakeRetireComputePipeline>;
    using FakeRetireRing   = ResourceRetirementRing<PipelineTag, FakeRetireComputePipeline>;
    using FakeRetireBorrow = ResourceBorrow<PipelineTag, FakeRetireComputePipeline>;

    struct ComputeRetireStubOracle : public SubmissionCompletionOracle
    {
        SubmissionCompletion verdict = SubmissionCompletion::Unknown;
        SubmissionCompletion Query(const GpuSubmissionToken &) const override { return verdict; }
    };

    GpuSubmissionToken MakeComputeRetireToken(const uint64 serial)
    {
        GpuSubmissionToken t;
        t.queue_instance    = 0x5151u;
        t.device_generation = 7u;
        t.submit_serial     = serial;
        t.fence_index       = 1u;
        t.submitted         = 1u;
        return t;
    }

    void TestComputeRetirementBehavior()
    {
        // 3a. 无凭据拒绝 → 有凭据受理入队 → Pending/Unknown 保留 → Complete 恰好一次。
        {
            FakeRetireMap map;
            map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));
            DeferredRetirementQueue queue;
            FakeRetireRing ring(map, queue, false);

            int destroyed = 0;
            FakeRetireComputePipeline *payload = new FakeRetireComputePipeline(&destroyed);
            const PipelineHandle h = map.Acquire(payload);
            Check(h.IsValid(), "CP-3 载荷登记成功");

            GpuSubmissionToken invalid;   // 全零 ⇒ IsValid()==false
            Check(ring.RetireDetailed(h, invalid, "no-token") == FakeRetireRing::RetireResult::RejectedNoToken,
                  "CP-3 无有效凭据必须拒绝退役");
            Check(map.IsAlive(h) && destroyed == 0, "CP-3 拒绝后一字未改");
            Check(ring.PendingRetirementCount() == 0u, "CP-3 拒绝不得留下记录");

            Check(ring.RetireDetailed(h, MakeComputeRetireToken(1), "gpu") == FakeRetireRing::RetireResult::Retired,
                  "CP-3 有凭据且无借用必须受理");
            Check(!map.IsAlive(h), "CP-3 受理后身份立即失效");
            Check(ring.PendingRetirementCount() == 1u && destroyed == 0, "CP-3 受理入队但不销毁");

            ComputeRetireStubOracle oracle;
            oracle.verdict = SubmissionCompletion::Unknown;
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 0, "CP-3 Unknown 保留（fail-closed）");
            oracle.verdict = SubmissionCompletion::Pending;
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 0, "CP-3 Pending 保留");
            Check(ring.PumpEnqueued(nullptr) == 0 && destroyed == 0, "CP-3 无预言机保留");
            Check(ring.PendingRetirementCount() == 1u, "CP-3 保留期间记录不丢");

            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.PumpEnqueued(&oracle) == 1 && destroyed == 1, "CP-3 证明完成恰好销毁一次");
            Check(ring.PendingRetirementCount() == 0u, "CP-3 释放后记录清空");
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 1, "CP-3 再泵不得二次销毁");
        }

        // 3b. 收割隔离：PumpEnqueued 只销毁已入队 GPU 载荷，绝不吞 CPU 推迟载荷。
        {
            FakeRetireMap map;
            map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));
            DeferredRetirementQueue queue;
            FakeRetireRing ring(map, queue, false);

            int destroyed = 0;

            // A：GPU 在飞，经环入队。
            FakeRetireComputePipeline *a = new FakeRetireComputePipeline(&destroyed);
            const PipelineHandle ha = map.Acquire(a);
            Check(ring.RetireDetailed(ha, MakeComputeRetireToken(2), "gpu") == FakeRetireRing::RetireResult::Retired,
                  "CP-3 A 入队成功");

            // B：借用中释放 ⇒ DeferredUses ⇒ 进槽表 pending_released（归 DrainDeferredComputePipelines）。
            FakeRetireComputePipeline *b = new FakeRetireComputePipeline(&destroyed);
            const PipelineHandle hb = map.Acquire(b);
            {
                FakeRetireBorrow borrow(map, hb);
                Check(bool(borrow), "CP-3 B 借用成立");
                FakeRetireComputePipeline *handed = nullptr;
                Check(map.ReleaseSlot(hb, handed) == FakeRetireMap::ReleaseResult::DeferredUses,
                      "CP-3 借用中释放必须推迟");
            }
            Check(map.PendingReleaseCount() == 1u, "CP-3 B 在槽表推迟存储里");

            ComputeRetireStubOracle oracle;
            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.PumpEnqueued(&oracle) == 1 && destroyed == 1, "CP-3 只释放已入队的 A");
            Check(map.PendingReleaseCount() == 1u, "CP-3 B 未被环吞掉（仍在槽表）");
            Check(ring.WaitingBorrowCount() == 0u, "CP-3 环等待表恒空");
            Check(ring.GetStats().orphan_kept == 0u, "CP-3 不得产生孤儿计数");

            // 对照：独立收割（DrainDeferredComputePipelines 式）仍能取到 B 并销毁。
            ValueArray<FakeRetireComputePipeline *> pending;
            map.TakePendingReleased(pending);
            Check(pending.GetCount() == 1 && pending[0] == b, "CP-3 B 仍可被独立收割");
            delete b;
            Check(destroyed == 2, "CP-3 B 由独立收割销毁");
        }
    }

    void TestComputeRetirementCloseDrainBehavior()
    {
        FakeRetireMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));
        DeferredRetirementQueue queue;
        FakeRetireRing ring(map, queue, false);

        int destroyed = 0;
        auto owner = ManagedResource<FakeRetireComputePipeline>::Create(&destroyed);
        FakeRetireComputePipeline *payload = owner.Get();
        const PipelineHandle handle = ring.Acquire(payload);
        Check(handle.IsValid(), "CP-4 close drain 前置：退役环接管载荷");
        if (!handle.IsValid())
            return;

        owner.Release();
        const FakeRetireRing::RetireResult retire_result =
            ring.RetireDetailed(handle, MakeComputeRetireToken(3), "close");
        Check(retire_result == FakeRetireRing::RetireResult::Retired,
              "CP-4 close drain 前置：真实载荷进入 deferred queue");
        if (retire_result != FakeRetireRing::RetireResult::Retired)
        {
            ring.DiscardAll();
            return;
        }
        Check(queue.PendingCount() == 1u && destroyed == 0,
              "CP-4 queued payload 在 close drain 前仍存活");

        ValueArray<DeferredRetirementQueue::Record> drained;
        Check(detail::DrainComputeRetirementQueueAtClose(queue, false, 7u, drained)
                  == detail::ComputeRetirementCloseDrainResult::DeviceNotQuiesced,
              "CP-4 未证明设备静默必须拒绝 drain");
        Check(queue.PendingCount() == 1u && drained.GetCount() == 0 && destroyed == 0,
              "CP-4 静默未证明时记录和载荷均保留");

        Check(detail::DrainComputeRetirementQueueAtClose(queue, true, 8u, drained)
                  == detail::ComputeRetirementCloseDrainResult::ForeignDeviceGeneration,
              "CP-4 异代设备凭据必须拒绝 drain");
        Check(queue.PendingCount() == 1u && drained.GetCount() == 0 && destroyed == 0,
              "CP-4 异代凭据拒绝不得清队列或销毁载荷");

        Check(detail::DrainComputeRetirementQueueAtClose(queue, true, 7u, drained)
                  == detail::ComputeRetirementCloseDrainResult::Drained,
              "CP-4 同代且静默证明后允许 drain");
        Check(queue.PendingCount() == 0u && drained.GetCount() == 1,
              "CP-4 drain 应一次性取出唯一记录");
        if (drained.GetCount() == 1 && drained[0].release)
            drained[0].release(drained[0].owner, drained[0].payload);
        Check(destroyed == 1, "CP-4 队列回调应恰好销毁一次");

        ValueArray<DeferredRetirementQueue::Record> drained_again;
        Check(detail::DrainComputeRetirementQueueAtClose(queue, true, 7u, drained_again)
                  == detail::ComputeRetirementCloseDrainResult::Drained
              && drained_again.GetCount() == 0 && destroyed == 1,
              "CP-4 重复 drain 不得重复销毁");
    }
}//namespace

int main(int, char **)
{
    AnsiString hdr;
    AnsiString cpp;
    AnsiString drain_helper;
    AnsiString cull_cpp;
    AnsiString probe_cpp;
    AnsiString gen_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/module/ShaderProgramManager.h"), hdr)
        || !ReadSource(OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"), cpp)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/ComputePipelineRetirementClose.h"), drain_helper)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterCutProbe.cpp"), probe_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterWorkItemGen.cpp"), gen_cpp))
    {
        GLogError(u8"TestComputePipelineOwnership: 读取源文件失败");
        return 9;
    }

    g_phase = 1; TestIdentityBorrowDeferral();
    g_phase = 2; TestManagerContract(hdr, cpp, drain_helper, cull_cpp, probe_cpp, gen_cpp);
    g_phase = 3; TestComputeRetirementContract(hdr, cpp);
    g_phase = 4; TestComputeRetirementBehavior();
    g_phase = 5; TestComputeRetirementCloseDrainBehavior();

    if (g_failed == 0)
    {
        GLogInfo(u8"TestComputePipelineOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestComputePipelineOwnership 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestComputePipelineOwnership.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}
