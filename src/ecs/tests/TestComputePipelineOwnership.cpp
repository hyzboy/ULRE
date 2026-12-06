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
//
// 运行：`TestComputePipelineOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>

namespace
{
    using namespace hgl;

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
                             const AnsiString &cull_cpp,
                             const AnsiString &probe_cpp,
                             const AnsiString &gen_cpp)
    {
        Check(strstr(hdr.c_str(), "using ComputePipelineSlotMap = GenerationalSlotMap<PipelineTag,ComputePipeline>") != nullptr,
              "CP-2 管理器持有 compute 管线身份表");
        Check(strstr(hdr.c_str(), "using ComputePipelineBorrow  = ResourceBorrow<PipelineTag,ComputePipeline>") != nullptr,
              "CP-2 暴露 compute 管线借用类型");
        Check(strstr(hdr.c_str(), "ComputePipelineBorrow BorrowComputePipeline(") != nullptr,
              "CP-2 暴露借用入口");
        Check(strstr(hdr.c_str(), "bool ReleaseComputePipeline(") != nullptr,
              "CP-2 暴露按身份销毁入口");
        Check(strstr(hdr.c_str(), "bool DestroyComputePipeline(ComputePipeline *cp);") != nullptr,
              "CP-2 暴露按指针销毁入口（消费者关闭路径）");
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

        Check(SegmentContains(cpp, "bool ShaderProgramManager::DestroyComputePipeline(", "\n}",
                              "BorrowCountOf(handle) != 0"),
              "CP-2 借用中整体拒绝销毁（不改状态）");

        // 消费者不得 delete：管理器是唯一所有者。
        Check(!SegmentContains(cull_cpp, "void GPUCullSystem::Shutdown()", "\n    }",
                               "SAFE_CLEAR(compute_pipeline_)"),
              "CP-2 GPUCullSystem 关闭时不得 delete compute 管线");
        Check(SegmentContains(cull_cpp, "bool GPUCullSystem::CreateComputePipeline()", "\n    }",
                              "DestroyComputePipeline("),
              "CP-2 GPUCullSystem 重入时先把旧管线交回管理器");
        Check(!SegmentContains(probe_cpp, "ClusterCutProbe::Shutdown()", "\n}",
                               "delete pipeline_"),
              "CP-2 ClusterCutProbe 不得 delete 管线（只断引用）");
        Check(!SegmentContains(gen_cpp, "ClusterWorkItemGen::Shutdown()", "\n}",
                               "delete pipeline_"),
              "CP-2 ClusterWorkItemGen 不得 delete 管线（只断引用）");
    }
}//namespace

int main(int, char **)
{
    AnsiString hdr;
    AnsiString cpp;
    AnsiString cull_cpp;
    AnsiString probe_cpp;
    AnsiString gen_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/graph/module/ShaderProgramManager.h"), hdr)
        || !ReadSource(OS_TEXT("src/SceneGraph/module/ShaderProgramManager.cpp"), cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterCutProbe.cpp"), probe_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterWorkItemGen.cpp"), gen_cpp))
    {
        GLogError(u8"TestComputePipelineOwnership: 读取源文件失败");
        return 9;
    }

    g_phase = 1; TestIdentityBorrowDeferral();
    g_phase = 2; TestManagerContract(hdr, cpp, cull_cpp, probe_cpp, gen_cpp);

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
