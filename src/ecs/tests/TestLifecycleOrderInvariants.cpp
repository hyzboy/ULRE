// TestLifecycleOrderInvariants.cpp —— 生命周期顺序不变量（源码级门禁）
//
// 为什么用源码断言而不是运行示例：
//   2026-12-09 的三处关闭期崩溃全部来自**语句顺序**——ECS 先销毁系统后拆实体、
//   纹理管理器先清上传队列后解绑退休时钟。这类回归只需要改一行顺序就能重新引入，
//   而用示例去发现它需要跑几百帧且信号被十几层栈淹没。
//
// 断言口径：
//   · 只在**函数体切片**内比较首次出现位置（全文搜索会把非活跃分支与注释示例算进去）；
//   · 两个锚点任一缺失都判失败（fail-closed），绝不把「找不到」当成通过；
//   · 每条断言打印期望顺序与文件名，便于直接定位。
//
// 运行：`TestLifecycleOrderInvariants`，退出码 0 = 全部通过。

#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>

using namespace hgl;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestLifecycleOrderInvariants 失败: %s", what);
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

    /// 取 [begin, end) 片段；任一锚点缺失返回 false（fail-closed）
    bool Slice(const AnsiString &src, const char *begin_needle, const char *end_needle, AnsiString &out)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end || end <= begin)
            return false;

        out = AnsiString(begin, static_cast<int>(end - begin));
        return true;
    }

    /// 断言 first 出现在 second 之前，且两者都存在
    bool CheckOrderInSlice(const AnsiString &src, const char *slice_begin, const char *slice_end,
                           const char *first, const char *second, const char *what)
    {
        AnsiString segment;

        if (!Check(Slice(src, slice_begin, slice_end, segment), what))
            return false;

        const char *p_first  = strstr(segment.c_str(), first);
        const char *p_second = strstr(segment.c_str(), second);

        if (!Check(p_first != nullptr, "锚点缺失（first）—— 期望语句必须先存在"))
            return false;

        if (!Check(p_second != nullptr, "锚点缺失（second）—— 期望语句必须先存在"))
            return false;

        return Check(p_first < p_second, "顺序不变量被破坏：期望 first 出现在 second 之前");
    }

    // ── 1. ECS 关闭：实体必须先于系统 ──────────────────────────────────────
    void TestEcsClearEntitiesBeforeShutdownSystems()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/ecs/core/Context.cpp"), src), "读取 Context.cpp"))
            return;

        // 活跃分支：从「先标记 inactive」到 ClearComponentPools（非活跃分支在它之前，不会被切进来）
        CheckOrderInSlice(src,
                          "// 先标记 inactive",
                          "ClearComponentPools();",
                          "ClearEntities();",
                          "system_registry.ShutdownSystems();",
                          "ECSContext::Close 活跃分支：ClearEntities 必须先于 ShutdownSystems"
                          "（组件 OnDetach 会回调所属系统，系统先死即 UAF）");
    }

    // ── 2. 纹理管理器：退休时钟必须先解绑 ──────────────────────────────────
    void TestTextureClockUnboundBeforeQueueClear()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/SceneGraph/module/TextureManager.cpp"), src), "读取 TextureManager.cpp"))
            return;

        CheckOrderInSlice(src,
                          "void TextureManager::Release()",
                          "texture_asset_table.ReleaseAll();",
                          "retire_clock_queue = nullptr;",
                          "SAFE_CLEAR(upload_queue);",
                          "TextureManager::Release：必须先解绑退休时钟再清上传队列"
                          "（取消回调会经 Destory 读时钟）");

        CheckOrderInSlice(src,
                          "TextureManager::~TextureManager()",
                          "SAFE_CLEAR(texture_queue);",
                          "retire_clock_queue = nullptr;",
                          "SAFE_CLEAR(upload_queue);",
                          "TextureManager 析构：同样必须先解绑时钟");
    }

    // ── 3. 几何所有权：注册表持有的几何不得再交给 GeometryManager ──────────
    void TestGeometryRegistryOwnershipContract()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("inc/hgl/graph/asset/GeometryAssetRegistry.h"), src),
                   "读取 GeometryAssetRegistry.h"))
            return;

        // 契约句：「**不要**再把这些 `Geometry*` 交给 `GeometryManager::Add`」
        Check(strstr(src.c_str(), "再把这些") != nullptr
                  && strstr(src.c_str(), "GeometryManager::Add") != nullptr,
              "注册表头文件必须保留「不得再交给 GeometryManager::Add」的契约说明"
              "（这是双重所有权的权威出处）");
    }
    // ── 4. 管线槽位唯一性：同一包装对象绝不允许登记两次 ────────────────────
    void TestPipelineSlotRegistrationGuardedByOwnership()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/Vulkan/VKRenderPass.cpp"), src), "读取 VKRenderPass.cpp"))
            return;

        // 登记前必须先用既有身份判据挡一次：`CreatePipeline` 的「同 VkPipeline 复用」
        // 分支会把已登记的包装对象交回来，重复登记 ⇒ 析构时同一指针 delete 两次。
        CheckOrderInSlice(src,
                          "Pipeline *p = CreatePipeline(",
                          "const auto pipeline_handle = tx.Commit();",
                          "if(HandleOfPipeline(p).IsValid())",
                          "tx.PrepareUnnamed(pipeline_slots,p)",
                          "RenderPass::CreatePipelineForProgram：登记槽位前必须先确认包装对象尚无身份"
                          "（重复登记 = 析构二次删除，MaterialErrorFallback 关闭期 AV）");

        // 析构侧兜底：去重判据必须出现在 delete 之前。
        CheckOrderInSlice(src,
                          "RenderPass::~RenderPass()",
                          "Pipelines cleared",
                          "duplicate",
                          "delete alive[i];",
                          "~RenderPass：移交载荷必须先做重复判据再销毁（否则堆毒指针进 delete）");
    }
    // ── 5. 关闭顺序：共享顶点池必须先释放内部 IBO 借用/VAB 句柄 ─────────────
    void TestGeometryPoolsReleasedBeforeBufferConvergence()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/SceneGraph/render/GraphicsContext.cpp"), src),
                   "读取 GraphicsContext.cpp"))
            return;

        // VDM 长期持有 IBO 借用（BufferBorrow）与 VAB 句柄；它们只在池销毁时归还。
        // 若等到 module_manager 销毁，Buffer 收敛会永远等不到借用归零 ⇒ 永久 Blocked
        // 且重试无效。因此池释放必须发生在 BeginClose 之前。
        CheckOrderInSlice(src,
                          "// ── Buffer 生命周期收敛",
                          "constexpr int kBufferRetireClosePumpLimit",
                          "geometry_manager->Release();",
                          "buffer_lifecycle_.BeginClose();",
                          "GraphicsContext::Close：共享顶点池必须先于 Buffer 收敛释放"
                          "（否则内部借用永不归零，关闭永久 Blocked）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLifecycleOrderInvariants"));

    TestEcsClearEntitiesBeforeShutdownSystems();
    TestTextureClockUnboundBeforeQueueClear();
    TestGeometryRegistryOwnershipContract();
    TestPipelineSlotRegistrationGuardedByOwnership();
    TestGeometryPoolsReleasedBeforeBufferConvergence();

    GLogInfo(u8"=== TestLifecycleOrderInvariants: %d 通过, %d 失败 ===", g_passed, g_failed);

    return (g_failed == 0) ? 0 : 1;
}
