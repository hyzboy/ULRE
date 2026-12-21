/**
 * TestRetirementCredentialClock —— 行退休/回收的**凭据时钟**契约（R3-G）。
 *
 * ── 为什么是源码契约 ────────────────────────────────────────────────────────
 *
 * ActiveRowPool::Create 需要真实 VkDevice，`src/ecs/tests` 下没有图形设备
 * （同 `TestGlobalSSBORowRange` 的限制），所以「到期先于 GPU 完成」这种缺陷
 * 无法在无设备环境直接复现。本测试用源码契约钉死修复后的口径，防止日后被
 * 改回帧计数（F1/B-1 回归）：
 *
 * 1. 凭据时钟源：WorldRenderEnvironment::GetGraphicsSubmitSerial 必须走
 *    `Queue::GetSubmitCount`（只由成功提交推进），无队列时返回 0；
 * 2. WorldRenderData 镜像必须透传 environment，缺失时返回 0（fail-closed）；
 * 3. 危险 API `AdvanceRenderSubmissionSerial` 必须保持删除；
 * 4. 全部退休/回收调用点禁止出现 `GetRenderSubmissionSerial`（帧计数），
 *    一律以 `GetGraphicsSubmitSerial` 为基准；
 * 5. 纹理配置行的收割只允许发生在每帧退休泵
 *    `MaterialRuntimeTable::CollectRetiredTextureConfigurations`（rh7-material-runtime-retire）：
 *    物化/文本构建路径不得就地收割；泵只认「已证明完成」水位线，
 *    `UINT64_MAX` 仅在 GPU 静默证明下使用，无凭据（0）时一行都不收；
 * 6. ActiveRowPool.h 必须携带时钟契约注释（防文档漂移）；
 * 7. R4-pre-c 的 buffer 覆盖增量接线（调度器只读身份游标 → runner 并集去重 →
 *    交换链按注册表身份 AcquireResource → 两个提交点显式 AddConsumer），
 *    防止「活账本 consumers 恒 0」这个可观测性缺口被悄悄改回去。
 * 8. 纹理本体与 bindless 槽的退休时钟（rh7-texture-bindless-clock-migration）：
 *    阈值算法只有一份（TextureRetireClock.h），三个消费点禁止帧计数回流，
 *    Destory 只算一次凭据并同域交给两边，生产泵绑定 render target 的队列。
 */

#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>

namespace
{
    using namespace hgl;

    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRetirementCredentialClock 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    /// 在 [begin_needle, end_needle) 这段源码里找 needle（用于「某调用点内必须门控 X」）。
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

    struct LoadedSource
    {
        const char *path;
        AnsiString text;
        bool ok = false;
    };

    bool Load(LoadedSource &src)
    {
        src.ok = ReadSource(ToOSString(AnsiString(src.path)), src.text);
        if (!src.ok)
            GLogError(u8"TestRetirementCredentialClock: 无法读取源文件（需在仓库根目录运行）");
        return src.ok;
    }

    bool TestCredentialClockSources()
    {
        LoadedSource env{ "src/ecs/support/render/WorldRenderEnvironment.cpp" };
        LoadedSource data{ "src/ecs/support/render/WorldRenderData.cpp" };
        LoadedSource runner{ "inc/hgl/ecs/support/render/WorldRenderRunner.h" };
        LoadedSource pool{ "inc/hgl/render/vulkan/buffer/ActiveRowPool.h" };
        if (!Load(env) || !Load(data) || !Load(runner) || !Load(pool))
            return false;

        bool ok = true;

        // 1) 凭据时钟源 = 主队列成功提交数，fail-closed 0。
        if (!Check(SegmentContains(env.text,
                     "WorldRenderEnvironment::GetGraphicsSubmitSerial", "}",
                     "GetSubmitCount"),
                   "GetGraphicsSubmitSerial 必须走 Queue::GetSubmitCount"))
            ok = false;
        if (!Check(SegmentContains(env.text,
                     "WorldRenderEnvironment::GetGraphicsSubmitSerial", "}",
                     "nullptr"),
                   "无队列分支必须 fail-closed（返回 0）"))
            ok = false;

        // 2) WorldRenderData 镜像透传 environment。
        if (!Check(SegmentContains(data.text,
                     "WorldRenderData::GetGraphicsSubmitSerial", "}",
                     "environment->GetGraphicsSubmitSerial"),
                   "WorldRenderData::GetGraphicsSubmitSerial 必须透传 environment"))
            ok = false;

        // 3) 危险 API 保持删除；帧计数口径注释在场。
        if (!Check(!ContainsToken(runner.text, "AdvanceRenderSubmissionSerial"),
                   "AdvanceRenderSubmissionSerial 必须保持删除（零调用者的计数器推进口）"))
            ok = false;
        if (!Check(ContainsToken(runner.text, "非 GPU 完成凭据"),
                   "Get/SetRenderSubmissionSerial 必须携带帧计数口径警告注释"))
            ok = false;

        // 4) 池层时钟契约注释在场。
        if (!Check(ContainsToken(pool.text, "GetSubmitCount"),
                   "ActiveRowPool.h 必须携带 epoch 时钟契约（成功提交数口径）"))
            ok = false;
        if (!Check(ContainsToken(pool.text, "禁止使用帧计数"),
                   "ActiveRowPool.h 契约必须点名禁止帧计数"))
            ok = false;

        return ok;
    }

    bool TestRetireCallSites()
    {
        LoadedSource collect{ "src/ecs/systems/render/collect/RenderCollect_Materialize.cpp" };
        LoadedSource text{ "src/ecs/support/text/TextRenderPipeline.cpp" };
        LoadedSource runtime{ "src/ecs/support/material/MaterialRuntimeTable.cpp" };
        LoadedSource table{ "src/ecs/support/material/ModelTemplateMaterialTable.cpp" };
        LoadedSource builder{ "src/ecs/support/material/ModelTemplateBuilder.cpp" };
        LoadedSource sys{ "src/ecs/systems/render/collect/RenderCollectSystem.cpp" };
        if (!Load(collect) || !Load(text) || !Load(runtime) || !Load(table) || !Load(builder)
         || !Load(sys))
            return false;

        bool ok = true;

        // 5) 六个退休/回收站点全部禁止帧计数。
        if (!Check(!ContainsToken(collect.text, "GetRenderSubmissionSerial"),
                   "RenderCollect_Materialize 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(text.text, "GetRenderSubmissionSerial"),
                   "TextRenderPipeline 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(runtime.text, "GetRenderSubmissionSerial"),
                   "MaterialRuntimeTable 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(table.text, "GetRenderSubmissionSerial"),
                   "ModelTemplateMaterialTable 禁止使用帧计数"))
            ok = false;
        if (!Check(!ContainsToken(builder.text, "GetRenderSubmissionSerial"),
                   "ModelTemplateBuilder 禁止使用帧计数"))
            ok = false;

        // 6) rh7-material-runtime-retire：纹理配置行的收割集中在每帧退休泵。
        //    物化/文本构建路径不得再就地收割——此前只在「GPU 静默点」顺带清扫，
        //    连续渲染循环几乎永远等不到静默态 ⇒ 退休行被永久 pin（与模板池同缺陷）。
        if (!Check(!ContainsToken(collect.text, "CollectRetiredMaterialTextureConfigurations"),
                   "RenderCollect_Materialize 不得就地收割纹理配置行"))
            ok = false;
        if (!Check(!ContainsToken(text.text, "CollectRetiredMaterialTextureConfigurations"),
                   "TextRenderPipeline 不得就地收割纹理配置行"))
            ok = false;
        // 6b) 泵本身：全量清场只允许在静默证明下；非静默态改用「已证明完成」水位线；
        //     无凭据（0）时一行都不收。
        if (!Check(SegmentContains(runtime.text,
                     "MaterialRuntimeTable::CollectRetiredTextureConfigurations",
                     "CollectRetiredMaterialTextureConfigurations(completed)",
                     "render_data->IsGPUQuiescent()"),
                   "纹理配置退休泵的全量清场必须由静默证明限定"))
            ok = false;
        if (!Check(SegmentContains(runtime.text,
                     "MaterialRuntimeTable::CollectRetiredTextureConfigurations",
                     "CollectRetiredMaterialTextureConfigurations(completed)",
                     "UINT64_MAX"),
                   "UINT64_MAX 只允许出现在静默证明分支"))
            ok = false;
        if (!Check(SegmentContains(runtime.text,
                     "MaterialRuntimeTable::CollectRetiredTextureConfigurations",
                     "CollectRetiredMaterialTextureConfigurations(completed)",
                     "render_data->GetProvenCompletedSerial()"),
                   "纹理配置退休泵必须用已证明完成水位线做有界回收"))
            ok = false;
        if (!Check(SegmentContains(runtime.text,
                     "MaterialRuntimeTable::CollectRetiredTextureConfigurations",
                     "CollectRetiredMaterialTextureConfigurations(completed)",
                     "completed == 0ull"),
                   "无完成凭据时纹理配置退休泵不得回收任何延迟行"))
            ok = false;
        // 6c) 泵必须接在每帧的 collect 阶段，否则有界回收永远不会被驱动；
        //     Clear() 顺带收割到期行。
        if (!Check(ContainsToken(sys.text, "CollectRetiredTextureConfigurations();"),
                   "RenderCollectSystem 每帧必须驱动纹理配置退休泵"))
            ok = false;
        if (!Check(SegmentContains(runtime.text,
                     "void MaterialRuntimeTable::Clear()",
                     "VerifyWrittenRecipeHash(const MaterialRuntimeRow &row,",
                     "CollectRetiredTextureConfigurations();"),
                   "MaterialRuntimeTable::Clear 必须收割到期退休行"))
            ok = false;
        // 6d) 证据通道（Note…Referenced / Retire…ByEvidence）在本节点**刻意保持未接线**：
        //     生产路径没有「按提交记账」，行_touch_serial 恒为 UnknownTouchSerial，
        //     RetireByEvidence 会 fail-closed 永久拒收 ⇒ 退休行泄漏。退休必须继续走
        //     「基准 + 宽限」的延迟回收入口；接证据通道的前置是先补按提交记账。
        if (!Check(ContainsToken(collect.text, "RetireMaterialTextureConfiguration("),
                   "RenderCollect 必须沿用带宽限的延迟退休入口"))
            ok = false;
        if (!Check(!ContainsToken(collect.text, "RetireMaterialTextureConfigurationByEvidence"),
                   "RenderCollect 不得半接证据通道（会永久 pin 退休行）"))
            ok = false;
        if (!Check(!ContainsToken(text.text, "RetireMaterialTextureConfigurationByEvidence"),
                   "TextRenderPipeline 不得半接证据通道"))
            ok = false;
        if (!Check(!ContainsToken(runtime.text, "NoteMaterialTextureConfigurationReferenced"),
                   "MaterialRuntimeTable 不得半接证据记账"))
            ok = false;

        // 7) 退休基准必须是凭据时钟。
        if (!Check(ContainsToken(collect.text,
                     "world->Environment().GetGraphicsSubmitSerial()"),
                   "RenderCollect 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;
        if (!Check(ContainsToken(runtime.text,
                     "render_data->GetGraphicsSubmitSerial()"),
                   "MaterialRuntimeTable 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;
        if (!Check(ContainsToken(table.text,
                     "render_data->GetGraphicsSubmitSerial()"),
                   "ModelTemplateMaterialTable 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;
        if (!Check(ContainsToken(builder.text,
                     "context->RenderData().GetGraphicsSubmitSerial()"),
                   "ModelTemplateBuilder 退休基准必须是 GetGraphicsSubmitSerial"))
            ok = false;

        // 8) 有界退休泵：UINT64_MAX 只允许在静默证明下使用；非静默态必须改用
        //    「已证明完成」水位线，且无凭据（0）时一行都不收。
        //    绑定行归还没有回收入口，仍须受静默门保护。
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::CollectRetiredTemplates",
                     "FindSinglePrimitiveTemplate",
                     "quiescent ? UINT64_MAX"),
                   "CollectRetiredTemplates 的全量收集必须由静默证明限定"))
            ok = false;
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::CollectRetiredTemplates",
                     "FindSinglePrimitiveTemplate",
                     "render_data->GetProvenCompletedSerial()"),
                   "CollectRetiredTemplates 必须用已证明完成水位线做有界回收"))
            ok = false;
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::CollectRetiredTemplates",
                     "FindSinglePrimitiveTemplate",
                     "completed != 0ull"),
                   "无完成凭据时不得回收任何延迟行"))
            ok = false;
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::CollectRetiredTemplates",
                     "FindSinglePrimitiveTemplate",
                     "if (!quiescent)"),
                   "退休绑定行的归还仍须受静默门保护"))
            ok = false;
        // 8b) 泵必须接在每帧的 collect 阶段，否则有界回收永远不会被驱动。
        if (!Check(ContainsToken(sys.text, "CollectRetiredTemplates();"),
                   "RenderCollectSystem 每帧必须驱动模板退休泵"))
            ok = false;
        if (!Check(SegmentContains(table.text,
                     "ModelTemplateMaterialTable::Clear",
                     "CollectRetiredTemplates();",
                     "MLogErrorF"),
                   "Clear() 非静默时必须拒绝而不是带病退休"))
            ok = false;

        return ok;
    }

    /// R4-pre-c：调度器 buffer 覆盖增量 + 提交点消费者登记的接线契约。
    ///
    /// 无设备环境下跑不了「活账本 consumers 变非零」这件事本身（要真提交），
    /// 所以这里钉住让它成立的**四段接线**：取值（scheduler 只读游标）→ 汇总
    /// （runner 取并集去重）→ 并账（swapchain 用注册表身份 AcquireResource）→
    /// 记账（两个提交点显式 AddConsumer）。任何一段被删空，覆盖率就会退回恒 0。
    /// image 命令与 sync slot 事务独立推进；命令只能按自身凭据收敛，
    /// 不能从已退休、已清空依赖的事务推导命令的完成事实。
    bool TestSwapchainUseSetConvergence()
    {
        LoadedSource swap{ "src/Render/Vulkan/VKSwapchainRenderTarget.cpp" };
        LoadedSource swaph{ "inc/hgl/render/vulkan/VKRenderTargetSwapchain.h" };
        if (!Load(swap) || !Load(swaph))
            return false;

        bool ok = true;

        if (!Check(strstr(swaph.text.c_str(), "bool             TxConvergeUseSet(") != nullptr,
                   "交换链必须暴露用途集合收敛入口"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "bool SwapchainRenderTarget::TxConvergeUseSet(",
                     "\n}",
                     "cmd->PollUseCompletions()"),
                   "用途收敛必须查询 image 命令自身的提交凭据"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "bool SwapchainRenderTarget::TxConvergeUseSet(",
                     "\n}",
                     "if(!diag.Ok())"),
                   "未证明用途完成时必须拒绝复用"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "bool SwapchainRenderTarget::TxConvergeUseSet(",
                     "\n}",
                     "return(false);"),
                   "用途查询失败不得当作收敛"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "RenderCmdBuffer* SwapchainRenderTarget::BeginRender()",
                     "\n}",
                     "TxConvergeUseSet(cb,\"image-reuse\")"),
                   "重录前必须收敛 acquire 到的 image 命令"))
            ok = false;
        // 收敛失败必须硬阻塞，不得当作可用。
        if (!Check(SegmentContains(swap.text,
                     "RenderCmdBuffer* SwapchainRenderTarget::BeginRender()",
                     "\n}",
                     "return fail_acquired_frame(\"command-uses-not-converged\")"),
                   "用途收敛失败必须废帧并安排同步对象重建"))
            ok = false;

        return ok;
    }

    bool TestCoverageIncrementWiring()
    {
        LoadedSource sched{ "src/ecs/support/render/FramePassScheduler.cpp" };
        LoadedSource schedh{ "inc/hgl/ecs/support/render/FramePassScheduler.h" };
        LoadedSource swap{ "src/Render/Vulkan/VKSwapchainRenderTarget.cpp" };
        LoadedSource swaph{ "inc/hgl/render/vulkan/VKRenderTargetSwapchain.h" };
        LoadedSource data{ "src/Render/Vulkan/VKRenderTargetData.cpp" };
        LoadedSource runner{ "src/ecs/support/render/WorldRenderRunner.cpp" };
        LoadedSource txh{ "inc/hgl/render/vulkan/VKFrameSubmission.h" };
        if (!Load(sched) || !Load(schedh) || !Load(swap) || !Load(swaph)
         || !Load(data) || !Load(runner) || !Load(txh))
            return false;

        bool ok = true;

        // 1) 提交点必须显式登记消费者（否则活账本 consumers 恒 0，覆盖率无从判断）。
        if (!Check(SegmentContains(data.text,
                     "CommitSubmitted(reservation,res.token);",
                     "FrameSubmitStatusName",
                     "AddConsumer(res.token.queue_instance)"),
                   "离屏 RT 提交点必须登记 tx 级消费者"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "CommitSubmitted(reservation,submission_token);",
                     "ULRE_ENABLE_DEBUG_BRIDGE",
                     "AddConsumer(submission_token.queue_instance)"),
                   "交换链提交点必须登记 tx 级消费者"))
            ok = false;
        // 登记只是记账，绝不能回头改写「已提交」这个事实。
        if (!Check(!SegmentContains(swap.text,
                      "CommitSubmitted(reservation,submission_token);",
                      "ULRE_ENABLE_DEBUG_BRIDGE",
                      "CancelReservation")
                 && !SegmentContains(swap.text,
                      "CommitSubmitted(reservation,submission_token);",
                      "ULRE_ENABLE_DEBUG_BRIDGE",
                      "ReleaseResource"),
                    "消费者登记路径不得撤销预留或释放引用（提交是既成事实）"))
            ok = false;

        // 2) 身份游标必须「只查不注册」：读取路径改状态会让同一输入序列产不同身份。
        if (!Check(SegmentContains(sched.text,
                     "bool FramePassScheduler::BufferUseIdentity",
                     "FramePassTextureHandle FramePassScheduler::TrackTexture(::hgl::render::vulkan::Texture2D *texture)",
                     "sync_registry.IsValid"),
                   "BufferUseIdentity 必须经 SyncResourceRegistry 校验身份"))
            ok = false;
        if (!Check(!SegmentContains(sched.text,
                     "bool FramePassScheduler::BufferUseIdentity",
                     "FramePassTextureHandle FramePassScheduler::TrackTexture(::hgl::render::vulkan::Texture2D *texture)",
                     "RegisterBuffer"),
                   "BufferUseIdentity 是只读游标，不得注册身份"))
            ok = false;
        if (!Check(!SegmentContains(sched.text,
                     "bool FramePassScheduler::BufferUseIdentity",
                     "FramePassTextureHandle FramePassScheduler::TrackTexture(::hgl::render::vulkan::Texture2D *texture)",
                     "sync_registry.Destroy"),
                   "BufferUseIdentity 不得销毁/重建注册项"))
            ok = false;
        if (!Check(ContainsToken(schedh.text, "uint32_t GetBufferUseCount()")
                && ContainsToken(schedh.text, "bool GetBufferUseIdentity(")
                && ContainsToken(schedh.text, "bool GetShadowBufferUseIdentity("),
                   "调度器必须公开 legacy 与影子两张表的只读身份游标"))
            ok = false;

        // 3) runner 必须取两表并集、按身份去重后交给交换链（只取一半 = 覆盖率取决于用哪套 API）。
        if (!Check(SegmentContains(runner.text,
                     "void WorldRenderRunner::MergeSchedulerAdvisoryLeases()",
                     "bool WorldRenderRunner::ExecuteScheduledGraphicsPass",
                     "GetBufferUseIdentity"),
                   "runner 必须枚举 legacy buffer use"))
            ok = false;
        if (!Check(SegmentContains(runner.text,
                     "void WorldRenderRunner::MergeSchedulerAdvisoryLeases()",
                     "bool WorldRenderRunner::ExecuteScheduledGraphicsPass",
                     "GetShadowBufferUseIdentity"),
                   "runner 必须枚举影子 buffer use"))
            ok = false;
        if (!Check(SegmentContains(runner.text,
                     "void WorldRenderRunner::MergeSchedulerAdvisoryLeases()",
                     "bool WorldRenderRunner::ExecuteScheduledGraphicsPass",
                     "MergeAdvisoryBufferLeases"),
                   "runner 必须把 buffer 覆盖交给交换链主事务"))
            ok = false;
        if (!Check(SegmentContains(runner.text,
                     "void WorldRenderRunner::MergeSchedulerAdvisoryLeases()",
                     "bool WorldRenderRunner::ExecuteScheduledGraphicsPass",
                     "duplicate"),
                   "同键 buffer 必须在本地去重，避免吃掉主车道引用槽"))
            ok = false;

        // 4) 并账实现：键空间判别、主车道预留、失败只出声不改事实。
        if (!Check(SegmentContains(swap.text,
                     "int SwapchainRenderTarget::MergeAdvisoryBufferLeases",
                     "void SwapchainRenderTarget::TxYieldImageHolders()",
                     "IsUsableResourceIdentity(key)"),
                   "结构无效身份必须被排除，防其它来源冒充 buffer 引用"))
            ok = false;
        if (!Check(!SegmentContains(swap.text,
                     "int SwapchainRenderTarget::MergeAdvisoryBufferLeases",
                     "void SwapchainRenderTarget::TxYieldImageHolders()",
                     "kAdvisoryBufferRefHeadroom"),
                   "建议性覆盖不得再按旧 128 头寸硬截断（默认事务应动态增长）"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "int SwapchainRenderTarget::MergeAdvisoryBufferLeases",
                     "void SwapchainRenderTarget::TxYieldImageHolders()",
                     "AcquireResource(key,owner,leases[i].usage,lease)"),
                   "覆盖必须以事务权威引用（AcquireResource）落账，不能只写计数器"))
            ok = false;
        if (!Check(SegmentContains(swap.text,
                     "int SwapchainRenderTarget::MergeAdvisoryBufferLeases",
                     "void SwapchainRenderTarget::TxYieldImageHolders()",
                     "if(refused>0)"),
                   "日志只在被拒时出声（正常帧不得刷屏、不得污染探针基线）"))
            ok = false;
        if (!Check(ContainsToken(swaph.text, "MergeAdvisoryBufferLeases")
                && ContainsToken(swaph.text, "GetMergedAdvisoryBuffers")
                && ContainsToken(swaph.text, "GetRefusedAdvisoryBuffers"),
                   "交换链必须公开 buffer 覆盖入口与 merged/refused 计数"))
            ok = false;

        // 5) 文档口径：ProveCoverage 的 coverage_merges 语义不被这次增量悄悄改写。
        if (!Check(ContainsToken(txh.text, "不存在合法的调用者")
                && ContainsToken(txh.text, "R4-pre-c"),
                   "VKFrameSubmission 必须保留 coverage 口径说明（单 CB 帧 + 本次增量走 AcquireResource）"))
            ok = false;

        return ok;
    }

    /**
     * rh7-texture-bindless-clock-migration：纹理本体与 bindless 槽的退休时钟。
     *
     * 负向钉是重点 —— 这三个文件历史上用 `texture_frame_serial_` / `HGL_FRAME_SLOT_TOTAL`
     * 造阈值（F1 同型缺陷）。纯函数边界已由 TestBindlessSlotAllocator SB-4/SB-5 覆盖，
     * 这里只钉「生产路径确实接的是提交凭据、且帧计数没有偷偷回来」。
     */
    bool TestTextureRetireClock()
    {
        LoadedSource clock{ "inc/hgl/render/vulkan/TextureRetireClock.h" };
        LoadedSource tm{ "src/Scene/module/TextureManager.cpp" };
        LoadedSource tmh{ "inc/hgl/scene/module/TextureManager.h" };
        LoadedSource btm{ "src/Render/Vulkan/VKBindlessTextureManager.cpp" };
        LoadedSource alloc{ "inc/hgl/render/vulkan/VKBindlessSlotAllocator.h" };
        LoadedSource runner{ "src/ecs/support/render/WorldRenderRunner.cpp" };
        if (!Load(clock) || !Load(tm) || !Load(tmh) || !Load(btm) || !Load(alloc) || !Load(runner))
            return false;

        bool ok = true;

        // 1) 阈值算法只有一份，且携带 R3-G 契约与 fail-closed 哨兵。
        if (!Check(ContainsToken(clock.text, "kTextureRetireEpochDelay")
                && ContainsToken(clock.text, "TextureRetireEpochFromSubmit")
                && ContainsToken(clock.text, "TextureRetireEpochProven"),
                   "TextureRetireClock.h 必须提供唯一的阈值/判定纯函数三件套"))
            ok = false;
        if (!Check(ContainsToken(clock.text, "禁止使用帧计数")
                && ContainsToken(clock.text, "GetSubmitCount")
                && ContainsToken(clock.text, "GetProvenCompletedSerial"),
                   "TextureRetireClock.h 必须点名提交计数口径并禁止帧计数"))
            ok = false;
        if (!Check(ContainsToken(clock.text, "0ull!=proven_completed_epoch"),
                   "判定必须把「水位 0」当 fail-closed 哨兵，而不是第 0 次提交已完成"))
            ok = false;

        // 2) 帧计数不得回流到任何一处消费点。
        if (!Check(!ContainsToken(tm.text, "HGL_FRAME_SLOT_TOTAL")
                && !ContainsToken(tm.text, "texture_frame_serial_")
                && !ContainsToken(tm.text, "retire_frame"),
                   "TextureManager.cpp 不得再用帧计数造退休阈值"))
            ok = false;
        if (!Check(!ContainsToken(btm.text, "HGL_FRAME_SLOT_TOTAL")
                && !ContainsToken(btm.text, "frame_serial_"),
                   "VKBindlessTextureManager.cpp 不得再自增/消费帧计数"))
            ok = false;
        if (!Check(!ContainsToken(alloc.text, "HGL_FRAME_SLOT_TOTAL")
                && !ContainsToken(alloc.text, "frame_serial_")
                && !ContainsToken(alloc.text, "retire_frame"),
                   "BindlessSlotAllocator 不得再自行加帧宽限"))
            ok = false;

        // 3) 时钟读数：两个函数都走 Queue，且未绑定时 fail-closed 0。
        if (!Check(SegmentContains(tm.text,
                     "uint64_t TextureManager::GetRetireSubmitSerial()const", "}",
                     "GetSubmitCount")
                && SegmentContains(tm.text,
                     "uint64_t TextureManager::GetRetireSubmitSerial()const", "}",
                     "0ull"),
                   "GetRetireSubmitSerial 必须走 GetSubmitCount，未绑定返回 0"))
            ok = false;
        if (!Check(SegmentContains(tm.text,
                     "uint64_t TextureManager::GetProvenCompletedEpoch()const", "}",
                     "GetProvenCompletedSerial")
                && SegmentContains(tm.text,
                     "uint64_t TextureManager::GetProvenCompletedEpoch()const", "}",
                     "0ull"),
                   "GetProvenCompletedEpoch 必须走 GetProvenCompletedSerial，未绑定返回 0"))
            ok = false;
        if (!Check(ContainsToken(tmh.text, "void SetRetireClockQueue(::hgl::render::vulkan::Queue *queue)")
                && ContainsToken(tmh.text, "uint64_t ready_epoch=UINT64_MAX;"),
                   "TextureManager 必须公开时钟绑定口，待删记录默认永久 pin"))
            ok = false;

        // 4) 同一所有权切片共用同一个凭据：Destory 只算一次阈值，两边都拿它。
        if (!Check(SegmentContains(tm.text,
                     "void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)",
                     "PendingTextureDelete pending;",
                     "TextureRetireEpochFromSubmit(GetRetireSubmitSerial())")
                && SegmentContains(tm.text,
                     "void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)",
                     "PendingTextureDelete pending;",
                     "bindless->UnregisterTexture(tex->GetUniqueID(),ready_epoch)"),
                   "Destory 必须只算一次阈值，并把它同时交给 bindless 与待删表"))
            ok = false;
        if (!Check(SegmentContains(tm.text,
                     "void TextureManager::UpdateUploadQueue(::hgl::render::vulkan::BindlessTextureManager *bindless_mgr)",
                     "if (!upload_queue)",
                     "ReclaimRetiredSlots(proven_epoch)")
                && SegmentContains(tm.text,
                     "void TextureManager::UpdateUploadQueue(::hgl::render::vulkan::BindlessTextureManager *bindless_mgr)",
                     "if (!upload_queue)",
                     "TextureRetireEpochProven(pending.ready_epoch,proven_epoch)"),
                   "退休泵必须用同一个已证明完成水位回收槽位与纹理本体"))
            ok = false;

        // 5) 槽位层原样记录调用方凭据，回收只认判定纯函数。
        if (!Check(SegmentContains(btm.text,
                     "void BindlessTextureManager::UnregisterTexture(uint64_t unique_id,uint64_t ready_epoch)",
                     "void BindlessTextureManager::ReclaimRetiredSlots",
                     "slot_allocator_.Retire(tex_handle,ready_epoch)"),
                   "UnregisterTexture 必须把凭据透传给槽位退休，不得自造阈值"))
            ok = false;
        if (!Check(ContainsToken(alloc.text, "item.ready_epoch=ready_epoch;")
                && ContainsToken(alloc.text,
                     "TextureRetireEpochProven(item.ready_epoch,proven_completed_epoch)"),
                   "Retire 原样记录凭据、Reclaim 只认唯一判定纯函数"))
            ok = false;

        // 6) 生产接线：与 geometry 取同一个 Queue，且不依赖注册表存在。
        if (!Check(SegmentContains(runner.text,
                     "void WorldRenderRunner::PumpRetirementAfterSubmit()",
                     "bool WorldRenderRunner::SubmitFrameToRenderTarget",
                     "texture_manager->SetRetireClockQueue(queue);"),
                   "退休泵必须把 render target 的队列绑定为纹理退休时钟"))
            ok = false;
        if (!Check(SegmentContains(runner.text,
                     "void WorldRenderRunner::OnSwapchainTargetChanged",
                     "void WorldRenderRunner::OnRenderTargetResized",
                     "BindRetirementClockQueue(target);")
                && SegmentContains(runner.text,
                     "bool WorldRenderRunner::BeginManagedRenderFrame",
                     "tm->UpdateUploadQueue",
                     "BindRetirementClockQueue(context->Environment().GetRenderTarget());"),
                   "目标切换与帧前上传泵必须在解引用前校正退休时钟绑定，禁止缓存已释放队列"))
            ok = false;

        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRetirementCredentialClock"));

    Check(TestCredentialClockSources(), "凭据时钟源与禁止项契约");
    Check(TestRetireCallSites(), "退休/回收调用点口径契约");
    Check(TestCoverageIncrementWiring(), "R4-pre-c buffer 覆盖增量接线契约");
    Check(TestSwapchainUseSetConvergence(), "R7 交换链用途集合收敛契约");
    Check(TestTextureRetireClock(), "纹理/bindless 退休凭据时钟契约");

    if (g_failed > 0)
    {
        GLogError(u8"=== TestRetirementCredentialClock: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRetirementCredentialClock: 全部测试通过 ===");
    return 0;
}
