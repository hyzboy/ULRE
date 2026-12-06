// TestRenderPassOwnership.cpp —— rh4-render-pass：渲染通道缓存的身份与准入语义
//
// 背景（inventory「程序/管线/通道」行）：`RenderPassManager` 以渲染缓冲格式派生的
// 名称键缓存 `RenderPass*`，`Release()` 统一销毁全部条目。历史缺口是「解析依赖存活
// pass」——通道被整体释放后，缓存里的裸指针既不自证有效、也无法区分同址重建。
//
// 源码复核发现的**准入缺陷**在 `AcquireRenderPass` 的登记段：
//   `rp=CreateRenderPass(...); bool add_success=RenderPassList.Add(key,rp);`
// 创建失败（`rp==nullptr`）时仍把空条目写进缓存 —— 同一个 key 之后恒命中
// `nullptr`，把一次瞬时失败固化成永久的「该格式不可用」，且无法重试；
// 登记冲突（同键已存在）时本次新建的实例既不返回也不释放，直接泄漏。
//
// 本测试钉住的语义（无需 GPU / Vulkan 设备）：
//   RP-1 失败不入缓存：失败分支在登记之前返回，创建失败不会留下空条目
//   RP-2 冲突不泄漏：登记失败时释放本次新建并回退到既有实例
//   RP-3 键来自格式而非地址：键生成只读渲染缓冲格式/布局，无指针转整数
//   RP-4 释放路径：逐条销毁后清表；TrackObject 只在成功准入之后调用
//
// 说明：`vkCreateRenderPass` 失败无法在进程内可靠注入（无效格式在
// `IsColorAttachmentOptimal` 预检即被拒，根本走不到登记段），因此该分支用
// **结构契约**钉死，而不是伪造运行时失败。
//
// 运行：`TestRenderPassOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;   ///< 当前用例序号：失败时作为退出码，便于无日志环境定位

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRenderPassOwnership 失败（阶段 %d）: %s", g_phase, what);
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

    int CountOccurrences(const AnsiString &src, const char *needle)
    {
        const int   len = static_cast<int>(strlen(needle));
        const char *p   = src.c_str();
        int         n   = 0;

        while (p && (p = strstr(p, needle)) != nullptr)
        {
            ++n;
            p += len;
        }

        return n;
    }

    // ── RP-1 失败不入缓存 ────────────────────────────────────────────────
    void TestFailureNotAdmitted(const AnsiString &cpp)
    {
        const char *create_at = strstr(cpp.c_str(), "rp=CreateRenderPass(");
        const char *guard_at  = strstr(cpp.c_str(), "if (!rp)");
        const char *add_at    = strstr(cpp.c_str(), "RenderPassList.Add(key, rp)");

        Check(create_at != nullptr, "RP-1 找到创建调用");
        Check(guard_at != nullptr, "RP-1 创建结果有显式失败守卫");
        Check(add_at != nullptr, "RP-1 找到缓存登记调用");

        Check(create_at && guard_at && create_at < guard_at,
              "RP-1 失败守卫位于创建之后");
        Check(guard_at && add_at && guard_at < add_at,
              "RP-1 失败守卫位于登记之前（失败不入缓存）");

        Check(SegmentContains(cpp, "if (!rp)", "RenderPassList.Add(key, rp)", "return nullptr;"),
              "RP-1 失败分支直接返回，不留空条目");

        Check(SegmentContains(cpp, "if (!rp)", "RenderPassList.Add(key, rp)",
                              "Failed to create RenderPass"),
              "RP-1 失败分支记录诊断");

        Check(CountOccurrences(cpp, "RenderPassList.Add(key, rp)") == 1,
              "RP-1 唯一登记点，且只在成功分支");
    }

    // ── RP-2 冲突不泄漏 ──────────────────────────────────────────────────
    void TestConflictDoesNotLeak(const AnsiString &cpp)
    {
        Check(SegmentContains(cpp, "if (!RenderPassList.Add(key, rp))", "\n    }",
                              "delete rp;"),
              "RP-2 登记冲突时释放本次新建实例");
        Check(SegmentContains(cpp, "if (!RenderPassList.Add(key, rp))", "\n    }",
                              "return existing;"),
              "RP-2 登记冲突时回退到既有实例");
        Check(SegmentContains(cpp, "if (!RenderPassList.Add(key, rp))", "\n    }",
                              "if (RenderPassList.Get(key, existing))"),
              "RP-2 冲突分支重新读取既有实例");
    }

    // ── RP-3 键来自格式而非地址 ──────────────────────────────────────────
    void TestKeyIsFormatDerived(const AnsiString &cpp)
    {
        const bool key_fn_ok = SegmentContains(
            cpp, "AnsiString GenerateRenderPassKey(", "return key;",
            "RenderPass_%d_%d_%u_%u_%u");
        Check(key_fn_ok, "RP-3 键名按格式模板生成");

        Check(SegmentContains(cpp, "AnsiString GenerateRenderPassKey(", "return key;",
                              "rbi->GetDepthFormat()"),
              "RP-3 键含深度格式");
        Check(SegmentContains(cpp, "AnsiString GenerateRenderPassKey(", "return key;",
                              "rbi->GetColorLayout()"),
              "RP-3 键含颜色布局");
        Check(SegmentContains(cpp, "AnsiString GenerateRenderPassKey(", "return key;",
                              "rbi->GetColorCount()"),
              "RP-3 键含颜色附件数");

        Check(!SegmentContains(cpp, "AnsiString GenerateRenderPassKey(", "return key;",
                               "reinterpret_cast"),
              "RP-3 键生成不做指针重解释");
        Check(!SegmentContains(cpp, "AnsiString GenerateRenderPassKey(", "return key;",
                               "(uintptr_t)"),
              "RP-3 键生成不把地址当身份");
    }

    // ── RP-4 释放路径与追踪顺序 ──────────────────────────────────────────
    void TestReleaseAndTracking(const AnsiString &cpp)
    {
        Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                              "delete kv.second;"),
              "RP-4 释放逐条销毁缓存实例");
        Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                              "RenderPassList.Clear();"),
              "RP-4 释放后清空缓存表");
        Check(CountOccurrences(cpp, "delete kv.second;") == 1,
              "RP-4 单点销毁，无重复 delete");

        const char *add_at   = strstr(cpp.c_str(), "RenderPassList.Add(key, rp)");
        const char *track_at = strstr(cpp.c_str(), "GetDevice()->TrackObject(");
        Check(add_at && track_at && add_at < track_at,
              "RP-4 TrackObject 只在成功准入后调用");
    }
}//namespace

int main(int, char **)
{
    AnsiString cpp;
    if (!ReadSource(OS_TEXT("src/SceneGraph/module/RenderPassManager.cpp"), cpp))
    {
        GLogError(u8"TestRenderPassOwnership: 读取 RenderPassManager.cpp 失败");
        return 9;
    }

    g_phase = 1; TestFailureNotAdmitted(cpp);
    g_phase = 2; TestConflictDoesNotLeak(cpp);
    g_phase = 3; TestKeyIsFormatDerived(cpp);
    g_phase = 4; TestReleaseAndTracking(cpp);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestRenderPassOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestRenderPassOwnership 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);
    return g_phase;
}
