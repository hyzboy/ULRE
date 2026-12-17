/**
 * rh11-text-teardown：文本渲染管线「拆除闸门」的行为与源码契约验收。
 *
 * 背景（来自 p6-audit-text）：Text 的资源拆除必须满足两条 ——
 *   · 没有完成证明（设备静默/丢失）时**整体保留**并置推迟标志，不得半拆；
 *   · 扩容替换必须先建候选再换，失败时不得留下半替换状态。
 *
 * 本用例覆盖可以无字体/无世界夹具判定的部分：
 *   T1 空资源表：Shutdown 不置推迟标志，且可重复调用（幂等）。
 *   T2 构造/析构空管线安全，析构不得遗留推迟标志（否则意味着有资源被静默丢弃）。
 *   T3 源码契约：Shutdown 的放行条件是「静默已证明或设备已丢失」。
 *   T4 源码契约：FlushRetiredSSBOs 按 ResourceUseIndex 身份证据退休，关闭期保留静默门控。
 *   T5 源码契约：文本代际必须先创建候选并校验，失败时在改动 slot 之前返回。
 *
 * 诚实边界：真实「在飞扩容 / 旧表保活 / 关闭收敛」需要字体夹具（TileFont +
 * TextComponent + 世界），本用例未构造；这部分仍缺专用真机用例，已在任务中
 * 如实记录，不能用本用例冒充。
 */

#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>
using namespace hgl::graph;
using namespace hgl::vk;

using namespace hgl;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool Contains(const AnsiString &text, const char *needle)
    {
        return text.c_str() && needle && std::strstr(text.c_str(), needle) != nullptr;
    }

    /// needle 首次出现位置之后是否还存在 other（用于表达「A 必须先于 B」）。
    bool ContainsInOrder(const AnsiString &text, const char *first, const char *second)
    {
        if (!text.c_str() || !first || !second)
            return false;

        const char *a = std::strstr(text.c_str(), first);
        if (!a)
            return false;

        const char *b = std::strstr(a, second);
        return b != nullptr;
    }

    void TestEmptyTeardown()
    {
        ecs::TextRenderPipeline pipeline;

        Check(!pipeline.IsTeardownDeferred(), "T1 空管线初始不得处于推迟拆除状态");

        pipeline.Shutdown();
        Check(!pipeline.IsTeardownDeferred(), "T1 空资源表 Shutdown 不得置推迟标志");

        // 幂等：重复关闭不得改变结论，也不得因为第二次进入而误报推迟。
        pipeline.Shutdown();
        Check(!pipeline.IsTeardownDeferred(), "T1 空资源表 Shutdown 必须幂等");
    }

    void TestDestructorLeavesNoDeferral()
    {
        bool deferred_after_dtor = true;

        {
            ecs::TextRenderPipeline pipeline;
            pipeline.Shutdown();
            // 析构前记录状态；析构后对象已亡，改用「析构不得崩溃 + 析构前未推迟」判定。
            deferred_after_dtor = pipeline.IsTeardownDeferred();
        }

        Check(!deferred_after_dtor,
              "T2 空管线析构前不得遗留推迟标志（推迟意味着有 GPU 资源被静默丢弃）");
    }

    void TestSourceGates()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), src),
                   "T3 必须能读到 TextRenderPipeline.cpp（从仓库根运行）"))
            return;

        Check(Contains(src, "device->IsQuiesceProven() || device->IsDeviceLost()"),
              "T3 Shutdown 的放行条件必须是「静默已证明或设备已丢失」");
        Check(Contains(src, "teardown_deferred_ = true;"),
              "T3 缺少完成证明时必须置推迟标志（否则就是静默拆除）");
        Check(ContainsInOrder(src, "if (!proven && !TeardownResources(false))",
                              "teardown_deferred_ = true;"),
              "T3 推迟标志必须在「未证明且未能拆除」之后设置");

        Check(ContainsInOrder(src, "void TextRenderPipeline::FlushRetiredSSBOs",
                              "device->IsQuiesceProven() || device->IsDeviceLost()"),
              "T4 FlushRetiredSSBOs 必须保留关闭期静默/设备丢失排空门控");
        Check(ContainsInOrder(src, "void TextRenderPipeline::FlushRetiredSSBOs",
                              "index->Query(entry.identity, report)")
              && ContainsInOrder(src, "void TextRenderPipeline::FlushRetiredSSBOs",
                              "index->CloseIdentity(entry.identity)")
              && ContainsInOrder(src, "void TextRenderPipeline::FlushRetiredSSBOs",
                              "report.fully_covered"),
              "T4 运行期放行必须按资源身份关入并查询用途索引（不得再跨 Queue 比较水位）");
        Check(ContainsInOrder(src, "bool PrepareTextSSBO",
                              "vk::Buffer *candidate = device->CreateSSBO(name, bytes);"),
              "T5 发布代际必须先创建候选 SSBO");
        Check(ContainsInOrder(src, "bool PrepareTextSSBO",
                              "void CommitTextSSBO(")
              && ContainsInOrder(src, "void CommitTextSSBO(",
                                 "slot_view.reset();"),
              "T5 旧视图只能在全部候选准备通过后的统一提交阶段释放（Unmap 需要旧 buffer 存活）");
        Check(ContainsInOrder(src, "retired.Add(old_entry);",
                              "slot_buffer = candidate.buffer;"),
              "T5 旧 buffer 必须连同资源身份先挂入 retired 再替换 slot");

        // T6（c50-font）：图集贴图的 bindless 槽必须在丢壳体之前注销。
        //
        // 漏掉这一步时槽号会永久留在 BindlessTextureManager 里直到设备销毁：
        // `tex_cache_` 的 unique_id → handle 映射再没人摘除，槽也不进退休表，
        // 于是「反复建/拆字体资源」会持续吃槽位。顺序也不可换 —— 注销需要纹理
        // 本体指针，必须在壳体被回收之前。
        Check(ContainsInOrder(src, "bindless->UnregisterTexture(",
                              "font_registry->ReleaseTileFont(res.font_handle);"),
              "T6 图集 bindless 槽必须在归还 TileFont 之前注销");
        Check(ContainsInOrder(src, "if (res.tile_font)",
                              "font_registry->ReleaseTileFont(res.font_handle);"),
              "T6 注销必须落在 tile_font 拆除分支里（否则会去碰空指针）");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextTeardown"));

    TestEmptyTeardown();
    TestDestructorLeavesNoDeferral();
    TestSourceGates();

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestTextTeardown: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTextTeardown: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
