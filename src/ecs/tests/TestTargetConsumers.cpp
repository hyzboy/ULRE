// TestTargetConsumers.cpp —— rh4-target-consumers：谁需要目标身份、谁只是帧内临时解析
//
// 背景：`IRenderTarget*` 在全仓约 125 处出现，但绝大多数是**帧内临时解析**
// （`Environment().GetRenderTarget()` 在同一帧里取、用完即弃），不需要句柄。
// 真正跨帧的只有两类：
//   1. 环境持有的「当前目标」—— 需要身份，才能在目标被 Destroy 后判定失效；
//   2. 拥有者（OffscreenWorld / MainLightShadowSystem）—— 用 `RenderTargetOwnership`，已具备。
//
// 本测试钉住：
//   TC-1 行为：按身份借用期间目标不会被销毁（释放推迟），归还后才交出载荷
//   TC-2 契约：环境暴露身份与借用入口、SetRenderTarget 出线以便刷新身份；
//        拥有者用租约而非裸指针；调试捕获队列按 id 索引而不是存目标指针
//
// 运行：`TestTargetConsumers`，退出码 0 = 全部通过；非零 = 失败阶段号。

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
            GLogError(u8"TestTargetConsumers 失败（阶段 %d）: %s", g_phase, what);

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

    // ── TC-1 行为：借用期销毁推迟 ───────────────────────────────────────
    struct FakeTarget
    {
        int tag = 0;
    };

    using FakeMap    = GenerationalSlotMap<RenderTargetTag, FakeTarget>;
    using FakeBorrow = ResourceBorrow<RenderTargetTag, FakeTarget>;

    void TestBorrowDefersDestroy()
    {
        FakeMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::RenderTarget)));

        FakeTarget target;
        const RenderTargetHandle h = map.Acquire(&target);
        Check(h.IsValid(), "TC-1 前置：目标身份必须有效");

        {
            FakeBorrow borrow(map, h);
            Check(borrow.IsValid(), "TC-1 前置：借用必须成功");

            // 借用中被请求销毁：身份立即失效，但载荷不得交出
            FakeTarget *handed = nullptr;
            Check(FakeMap::ReleaseResult::DeferredUses == map.ReleaseSlot(h, handed),
                  "TC-1 借用中被销毁必须推迟");
            Check(handed == nullptr, "TC-1 推迟时不得交出载荷");
            Check(borrow.Get() == &target, "TC-1 借用方载荷必须仍然有效");
        }

        ValueArray<FakeTarget *> pending;
        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount() && pending[0] == &target,
              "TC-1 借用归还后载荷被交出（此时才可销毁）");
    }

    // ── TC-2 契约：环境/拥有者/捕获队列各自的形式 ───────────────────────
    void TestConsumerContracts(const AnsiString &env_hdr, const AnsiString &env_cpp,
                               const AnsiString &shadow_hdr, const AnsiString &world_hdr,
                               const AnsiString &world_cpp, const AnsiString &capture_hdr)
    {
        // 1. 环境：跨帧持有 → 必须带身份与借用入口
        Check(strstr(env_hdr.c_str(), "hgl::RenderTargetHandle    render_target_handle;") != nullptr,
              "TC-2 环境必须为当前目标保留身份");
        Check(strstr(env_hdr.c_str(), "RenderTargetBorrow BorrowRenderTarget();") != nullptr,
              "TC-2 环境必须暴露借用入口");
        Check(strstr(env_hdr.c_str(), "IRenderTarget *ResolveRenderTargetForDiagnostics();") != nullptr,
              "TC-2 环境必须暴露诊断解析入口");
        Check(!SegmentContains(env_hdr, "void SetRenderTarget(hgl::render::vulkan::IRenderTarget *target)",
                               "\n", "{ render_target = target; }"),
              "TC-2 SetRenderTarget 必须出线（内联无法刷新身份）");
        Check(SegmentContains(env_cpp, "void WorldRenderEnvironment::SetRenderTarget(", "\n    }",
                              "rtm->HandleOf(target)"),
              "TC-2 设置目标时必须刷新身份");
        Check(SegmentContains(env_cpp, "BorrowRenderTarget()", "\n    }",
                              "rtm->BorrowRenderTarget(render_target_handle)"),
              "TC-2 借用必须走管理器身份入口");

        // 2. 拥有者：用租约，不得回退成裸指针成员
        Check(strstr(shadow_hdr.c_str(), "scene::RenderTargetOwnership cascade_rts[scene::kMaxShadowCascades]") != nullptr,
              "TC-2 阴影级联用拥有型租约");
        Check(strstr(world_cpp.c_str(), "RenderTargetOwnership  rt_;") != nullptr,
              "TC-2 离屏世界用拥有型租约");
        Check(strstr(world_hdr.c_str(), "RenderTargetOwnership  rt_;") == nullptr
           && strstr(world_hdr.c_str(), "struct Impl;") != nullptr,
              "TC-2 离屏世界公开头不得暴露实现侧拥有对象");

        // 3. 捕获队列：按 id 索引，注册时只临时用指针
        Check(strstr(capture_hdr.c_str(), "class IRenderTarget;") != nullptr,
              "TC-2 捕获队列只前置声明目标类型");
        Check(strstr(capture_hdr.c_str(), "uint64_t owner_world=0;") != nullptr,
              "TC-2 捕获条目按 id/代次索引而不是存目标指针");
    }
}//namespace

int main(int, char **)
{
    AnsiString env_hdr;
    AnsiString env_cpp;
    AnsiString shadow_hdr;
    AnsiString world_hdr;
    AnsiString world_cpp;
    AnsiString capture_hdr;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/render/WorldRenderEnvironment.h"), env_hdr)
        || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderEnvironment.cpp"), env_cpp)
        || !ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h"), shadow_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/world/assembly/OffscreenWorld.h"), world_hdr)
        || !ReadSource(OS_TEXT("src/WorldAssembly/module/OffscreenWorld.cpp"), world_cpp)
        || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/DebugCaptureQueue.h"), capture_hdr))
    {
        GLogError(u8"TestTargetConsumers: 读取源文件失败");
        return 9;
    }

    g_phase = 1; TestBorrowDefersDestroy();
    g_phase = 2; TestConsumerContracts(env_hdr, env_cpp, shadow_hdr, world_hdr, world_cpp, capture_hdr);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestTargetConsumers 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestTargetConsumers 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestTargetConsumers.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}
