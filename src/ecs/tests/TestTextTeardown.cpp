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
 *   T4 源码契约：BufferRangePool 按 ResourceUseIndex 身份证据回收 Range，关闭期保留静默门控。
 *   T5 源码契约：文本代际打包为单一 Range，失败走 Abort 回滚，绘制经绑定接口登记用途。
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
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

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

        AnsiString pool_src;
        if (!Check(ReadSource(OS_TEXT("src/Render/Vulkan/buffer/BufferRangePool.cpp"), pool_src),
                   "T4 必须能读到 BufferRangePool.cpp（从仓库根运行）"))
            return;

        Check(ContainsInOrder(pool_src, "CollectInternal(const bool proof_all)",
                              "device->IsQuiesceProven() || device->IsDeviceLost()")
              || Contains(pool_src, "ProofAll(Device *device)")
              && Contains(pool_src, "device->IsQuiesceProven() || device->IsDeviceLost()"),
              "T4 关闭期静默/设备丢失放行必须保留显式门控");
        Check(ContainsInOrder(pool_src, "CollectInternal(const bool proof_all)",
                              "index->Query(entry.identity, report)")
              && ContainsInOrder(pool_src, "CollectInternal(const bool proof_all)",
                              "index->CloseIdentity(entry.identity)")
              && ContainsInOrder(pool_src, "CollectInternal(const bool proof_all)",
                              "report.fully_covered")
              && Contains(pool_src, "!report.coverage_lost"),
              "T4 运行期回收必须按资源身份关入并查询用途索引（不得跨 Queue 比较水位）");
        const bool acquire_commit = ContainsInOrder(
            src, "range_pool_.Acquire(total_bytes, \"Text.Generation\")", "lease.Commit(new_handle)");
        const bool acquire_abort = ContainsInOrder(
            src, "range_pool_.Acquire(total_bytes, \"Text.Generation\")", "lease.Abort()");
        const bool commit_impl = Contains(pool_src, "bool BufferRangeWriteLease::Commit(");
        const bool dtor_impl = Contains(pool_src, "BufferRangeWriteLease::~BufferRangeWriteLease");
        const bool abort_impl = Contains(pool_src, "BufferRangePoolCore::AbortBuilding");
        Check(acquire_commit && acquire_abort && commit_impl && dtor_impl && abort_impl,
              "T5 文本代际必须打包为单一 Range，候选失败/析构走 Abort 回滚");
        Check(ContainsInOrder(src, "if (!gen.range.BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read,",
                              "scene::PushRootAddresses("),
              "T5 文本绘制必须先经 Range 绑定接口登记用途再推送 BDA 地址");
        Check(!Contains(src, "device->CreateSSBO(name, bytes)"),
              "T5 文本高频更新不得再自行创建每代表 SSBO");
        Check(!Contains(src, "FlushRetiredSSBOs"),
              "T5 文本不得保留按字体手工退休/复用池");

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
