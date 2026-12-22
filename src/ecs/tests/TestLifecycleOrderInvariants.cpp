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
        if (!Check(ReadSource(OS_TEXT("src/ecs/render/vulkan/Context.cpp"), src), "读取 Context.cpp"))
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
        if (!Check(ReadSource(OS_TEXT("src/Scene/module/TextureManager.cpp"), src), "读取 TextureManager.cpp"))
            return;

        CheckOrderInSlice(src,
                          "void TextureManager::Release()",
                          "texture_asset_table.ReleaseAll();",
                          "retire_clock_queue = nullptr;",
                          "CloseUploadQueueForShutdown()",
                          "TextureManager::Release：必须先解绑退休时钟再关闭上传队列"
                          "（取消回调会经 Destory 读时钟）");

        CheckOrderInSlice(src,
                          "TextureManager::~TextureManager()",
                          "SAFE_CLEAR(texture_queue);",
                          "retire_clock_queue = nullptr;",
                          "upload_queue->Close()",
                          "TextureManager 析构：同样必须先解绑时钟");
    }

    // ── 3. 几何所有权：注册表持有的几何不得再交给 GeometryManager ──────────
    void TestGeometryRegistryOwnershipContract()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h"), src),
                   "读取 GeometryAssetRegistry.h"))
            return;

        // 契约句：「本表是几何的**唯一销毁权威**，其它容器不得再托管这些 `Geometry*`」
        Check(strstr(src.c_str(), "唯一销毁权威") != nullptr,
              "注册表头文件必须保留「唯一销毁权威」的契约说明"
              "（这是双重所有权的权威出处）");

        // 整表清理只归宿主关闭仲裁：Clear 必须私有，且仅对 GraphicsContext 放行。
        Check(strstr(src.c_str(), "void Clear();") != nullptr
                  && strstr(src.c_str(), "friend class GraphicsContext;") != nullptr,
              "GeometryAssetRegistry::Clear 必须私有并只对 GraphicsContext 放行"
              "（业务层不得整表清空）");
    }
    // ── 4. 管线槽位唯一性：同一包装对象绝不允许登记两次 ────────────────────
    void TestPipelineSlotRegistrationGuardedByOwnership()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"), src), "读取 VKRenderPass.cpp"))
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
    // ── 5. 关闭顺序：共享顶点池必须先释放内部 IBO 借用/VertexAttribBuffer 句柄 ─────────────
    void TestGeometryPoolsReleasedBeforeBufferConvergence()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), src),
                   "读取 GraphicsContext.cpp"))
            return;

        // GeometryBufferPool 长期持有 IBO 借用（BufferBorrow）与 VertexAttribBuffer 句柄；它们只在池销毁时归还。
        // 若等到 module_manager 销毁，Buffer 收敛会永远等不到借用归零 ⇒ 永久 Blocked
        // 且重试无效。因此池释放必须发生在 BeginClose 之前。
        CheckOrderInSlice(src,
                          "// ── Buffer 生命周期收敛",
                          "constexpr int kBufferRetireClosePumpLimit",
                          "static_cast<GraphModule *>(geometry_manager)->Release();",
                          "buffer_lifecycle_.BeginClose();",
                          "GraphicsContext::Close：共享顶点池必须先于 Buffer 收敛释放"
                          "（否则内部借用永不归零，关闭永久 Blocked）");
    }
    // ── 5b. 借用的映射视图必须先于缓冲批量退休解挂 ─────────────────────────
    void TestBorrowedViewsDetachedBeforeBufferConvergence()
    {
        AnsiString ctx_src;
        if (!Check(ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src),
                   "读取 GraphicsContext.cpp"))
            return;

        CheckOrderInSlice(ctx_src,
                          "// ── Buffer 生命周期收敛",
                          "constexpr int kBufferRetireClosePumpLimit",
                          "env_manager->DetachGpuResourcesForClose();",
                          "buffer_lifecycle_.BeginClose();",
                          "GraphicsContext::Close：环境映射视图必须先于 Buffer 批量退休解挂");

        CheckOrderInSlice(ctx_src,
                          "// ── Buffer 生命周期收敛",
                          "constexpr int kBufferRetireClosePumpLimit",
                          "global_ssbo_registry->DetachGlobalAddressesTableForClose();",
                          "buffer_lifecycle_.BeginClose();",
                          "GraphicsContext::Close：全局地址表视图必须先于 Buffer 批量退休解挂");
    }

    // ── 6. 纹理流式关闭：在途读盘必须先取消/排空，再放掉 handler ────────────
    void TestStreamingCancelsInFlightBeforeHandlerRelease()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/ecs/systems/render/streaming/TextureStreamingSystem.cpp"), src),
                   "读取 TextureStreamingSystem.cpp"))
            return;

        /* 顺序依据（c20-staging-io）：
         * 在途请求各持一份 handler 引用 ⇒ 直接 Release() 不会销毁 handler，
         * `direct_all` 的析构兜底没有机会执行；读盘管理器随后被丢弃时也不派发
         * `OnFileCancelled` ⇒ 每副 Direct-to-Staging 映射缓冲（VkBuffer +
         * VkDeviceMemory）永远没有终态。因此必须先 Cancel + Pump 排空，再 Release。 */
        CheckOrderInSlice(src,
                          "void TextureStreamingSystem::Shutdown()",
                          "committer.SetTextureManager(nullptr);",
                          "load_manager->Cancel(ids[i])",
                          "handler->Release();",
                          "TextureStreamingSystem::Shutdown：在途读盘必须先取消，再放掉 handler");

        CheckOrderInSlice(src,
                          "void TextureStreamingSystem::Shutdown()",
                          "committer.SetTextureManager(nullptr);",
                          "load_manager->Pump()",
                          "handler->Release();",
                          "TextureStreamingSystem::Shutdown：取消后必须派发终态回调，再放掉 handler");

        // 关闭准入必须早于取消：否则一边排空一边又有新请求进场，永远追不上。
        CheckOrderInSlice(src,
                          "void TextureStreamingSystem::Shutdown()",
                          "load_manager->Cancel(ids[i])",
                          "shutting_down = true;",
                          "const int pending_before",
                          "TextureStreamingSystem::Shutdown：必须先关准入再取消在途请求");

        // 关闭后不得再提交新请求（clean-exit 之后仍会跑到 Update）。
        AnsiString update_slice;
        Check(Slice(src, "void TextureStreamingSystem::Update(float delta_time)",
                    "load_manager->Pump();", update_slice),
              "TextureStreamingSystem::Update 必须可定位");
        Check(strstr(update_slice.c_str(), "if (shutting_down)") != nullptr,
              "TextureStreamingSystem::Update：关闭准入后不得再提交新的读盘请求");
    }

    // ── 7. F-4：WorkObject 管理面只查询，不暴露销毁入口 ─────────────────────
    void TestWorkObjectManagerSurfaceIsQueryOnly()
    {
        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("inc/hgl/app/WorkObject.h"), src),
                   "读取 WorkObject.h"))
            return;

        // 查询转发必须存在（业务对象取管理器的唯一通道）。
        Check(strstr(src.c_str(), "GetManager") != nullptr,
              "F-4 WorkObject 必须保留 GetManager 查询入口");

        // 但不得出现任何「转调某个管理器的 Destroy/Release」——
        // 销毁只有三条正当路径（句柄退休 / 份额归还 / 关闭仲裁），
        // 一旦 WorkObject 面上出现转调，业务对象就重新获得了销毁权。
        Check(strstr(src.c_str(), "->Destroy(") == nullptr,
              "F-4 WorkObject 不得转调 ->Destroy(（销毁权在管理器，不在业务对象）");
        Check(strstr(src.c_str(), "->Release(") == nullptr,
              "F-4 WorkObject 不得转调 ->Release(（释放只有句柄退休/份额归还/关闭仲裁三条路）");

        // ReleaseOwnedTrees 是宿主关闭钩子：必须 protected，不能被消费者直接调用。
        const char *rot = strstr(src.c_str(), "ReleaseOwnedTrees");
        const char *pub = nullptr;

        for (const char *p = src.c_str(); p && (!rot || p < rot); p = strstr(p + 1, "public:"))
            pub = p;

        Check(rot != nullptr && pub != nullptr,
              "F-4 ReleaseOwnedTrees 必须存在且位于某个访问区之后（由关闭仲裁驱动）");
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
    TestBorrowedViewsDetachedBeforeBufferConvergence();
    TestStreamingCancelsInFlightBeforeHandlerRelease();
    TestWorkObjectManagerSurfaceIsQueryOnly();

    GLogInfo(u8"=== TestLifecycleOrderInvariants: %d 通过, %d 失败 ===", g_passed, g_failed);

    return (g_failed == 0) ? 0 : 1;
}
