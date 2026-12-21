// TestDeferredDrainWiring.cpp —— rh-deferred-drain-wiring：推迟销毁载荷的帧边界收割
//
// 背景：`ReleaseRenderPass` / `RenderPass::ReleasePipeline` / `RenderTargetManager::Destroy`
// 在借用未归还时只让身份失效，把载荷扣在槽表里（`release_pending`），由最后一次借用
// 归还时移入推迟表。**没有任何入口去取走推迟表**的话，「借用退出后实际回收」永远不成立：
// 对象只在关停时以违约关闭的形式被计为泄漏。
//
// 本测试钉住两件事：
//   DW-1 行为：借用归还前推迟表为空、归还后恰好交出一次、再收割一次不会重复交出
//   DW-2 接线：帧边界（最外层帧收口）与关闭前都调用收割入口，且入口转发到
//        渲染通道与离屏目标两个管理器
//
// 说明：真实 `RenderPass` / `IRenderTarget` 都需要设备，本测试用同类型槽表
// （`GenerationalSlotMap` + `ResourceBorrow`）验证推迟语义，用源码结构钉住接线位置。
//
// 运行：`TestDeferredDrainWiring`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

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
            GLogError(u8"TestDeferredDrainWiring 失败（阶段 %d）: %s", g_phase, what);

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

    // ── DW-1 行为：推迟表只在借用归还后才交出载荷，且不重复交出 ──────────────
    struct FakePass
    {
        int tag = 0;
    };

    using FakeMap    = GenerationalSlotMap<RenderPassTag, FakePass>;
    using FakeBorrow = ResourceBorrow<RenderPassTag, FakePass>;

    void TestDrainHandsOutExactlyOnce()
    {
        FakeMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::RenderPass)));

        FakePass a;
        const RenderPassHandle h = map.Acquire(&a);
        Check(h.IsValid(), "DW-1 前置：登记必须成功");

        {
            FakeBorrow borrow(map, h);
            Check(borrow.IsValid(), "DW-1 前置：借用必须成功");

            FakePass *handed = nullptr;
            Check(FakeMap::ReleaseResult::DeferredUses == map.ReleaseSlot(h, handed),
                  "DW-1 借用中释放必须推迟");
            Check(handed == nullptr, "DW-1 推迟时不得交出载荷");

            // 归还前收割：推迟表必须为空（否则就是提前销毁借用中的对象）
            ValueArray<FakePass *> before;
            map.TakePendingReleased(before);
            Check(0 == before.GetCount(), "DW-1 借用未归还时收割必须为空");
            Check(borrow.Get() == &a, "DW-1 借用载荷在归还前必须仍可读");
        }

        // 借用已退出 ⇒ 收割必须恰好交出一份
        ValueArray<FakePass *> after;
        map.TakePendingReleased(after);
        Check(1 == after.GetCount(), "DW-1 借用归还后收割必须交出载荷");
        Check(after.GetCount() == 1 && after[0] == &a, "DW-1 交出的必须是原载荷");

        // 再收割一次：不得重复交出（否则就是 double free）
        ValueArray<FakePass *> again;
        map.TakePendingReleased(again);
        Check(0 == again.GetCount(), "DW-1 重复收割不得再次交出同一载荷");
    }

    // ── DW-2 接线：帧边界与关闭前都收割，入口转发到两个管理器 ─────────────────
    void TestWiringContract(const AnsiString &gc_hdr, const AnsiString &gc_cpp,
                            const AnsiString &runner_cpp)
    {
        Check(strstr(gc_hdr.c_str(), "void DrainDeferredResources();") != nullptr,
              "DW-2 图形上下文暴露收割入口");

        Check(SegmentContains(gc_cpp, "void GraphicsContext::DrainDeferredResources()", "\n}",
                              "rp_manager->DrainDeferredDestroy()"),
              "DW-2 收割入口转发到渲染通道管理器");
        Check(SegmentContains(gc_cpp, "void GraphicsContext::DrainDeferredResources()", "\n}",
                              "rt_manager->DrainDeferredTargets()"),
              "DW-2 收割入口转发到离屏目标管理器");

        // 关闭前必须收割：Close 的成功路径不会再回收推迟载荷。
        const char *shutdown_at = strstr(gc_cpp.c_str(), "void GraphicsContext::Shutdown()");
        Check(shutdown_at != nullptr, "DW-2 找到 Shutdown 实现");
        Check(SegmentContains(gc_cpp, "void GraphicsContext::Shutdown()", "\n    }",
                              "DrainDeferredResources();"),
              "DW-2 关闭前必须收割推迟载荷");
        Check(SegmentContains(gc_cpp, "void GraphicsContext::Shutdown()", "\n    }",
                              "Close();"),
              "DW-2 收割必须发生在 Close 之前（顺序契约）");
        Check(shutdown_at && strstr(shutdown_at, "DrainDeferredResources();") < strstr(shutdown_at, "Close();"),
              "DW-2 Shutdown 中收割位置早于 Close");

        // 帧边界必须收割：最外层帧收口是借用全部退出之后的第一个安全点。
        Check(SegmentContains(runner_cpp, "void WorldRenderRunner::FinishManagedFrame(", "\n    }",
                              "DrainDeferredResources()"),
              "DW-2 最外层帧收口必须调用收割");
        Check(SegmentContains(runner_cpp, "void WorldRenderRunner::FinishManagedFrame(", "\n    }",
                              "outermost"),
              "DW-2 收割必须限定最外层帧（嵌套帧由外层收口）");
    }
}//namespace

int main(int, char **)
{
    AnsiString gc_hdr;
    AnsiString gc_cpp;
    AnsiString runner_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), gc_hdr)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), gc_cpp)
        || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner_cpp))
    {
        GLogError(u8"TestDeferredDrainWiring: 读取源文件失败");
        return 9;
    }

    g_phase = 1; TestDrainHandsOutExactlyOnce();
    g_phase = 2; TestWiringContract(gc_hdr, gc_cpp, runner_cpp);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestDeferredDrainWiring 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestDeferredDrainWiring 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestDeferredDrainWiring.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}
