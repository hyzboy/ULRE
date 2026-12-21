// TestRenderPassOwnership.cpp —— rh4-render-pass / preflight S4：通道身份、借用与关闭
//
// 背景（inventory「程序/管线/通道」行）：`RenderPassManager` 以渲染缓冲格式派生的
// 名称键缓存 `RenderPass*`。`rh4-render-pass` 修掉了「创建失败入缓存」与
// 「登记冲突泄漏」；本步（preflight S4）补的是**身份**：缓存里存的不再是裸指针，
// 而是代际句柄；通道被释放/重建后旧句柄必然失效，借用期间物理销毁被推迟。
//
// 本测试钉住的语义：
//   RP-1 失败不入缓存：创建失败在身份准入之前返回，不留下空条目
//   RP-2 准入失败回滚：身份分配失败/索引冲突时释放本次新建，不留半登记
//   RP-3 键来自格式而非地址：键生成只读渲染缓冲格式/布局，无指针转整数
//   RP-4 关闭语义：Release 走准入关闭 + 取走存活载荷销毁，TrackObject 在准入之后
//   RP-5 身份/借用（行为）：借用期关闭推迟、身份立即失效、归还后载荷交出
//   RP-6 头文件契约：索引存身份不存指针、暴露借用与关闭入口、绑定注册域
//
// 说明：`vkCreateRenderPass` 失败无法在进程内可靠注入（无效格式在
// `IsColorAttachmentOptimal` 预检即被拒），因此准入段用结构契约钉死；
// 身份/借用语义则用真实 `GenerationalSlotMap` 行为验证。
//
// 运行：`TestRenderPassOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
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
    int g_phase  = 0;   ///< 当前用例序号：失败时作为退出码，便于无日志环境定位

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRenderPassOwnership 失败（阶段 %d）: %s", g_phase, what);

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

    // ── RP-0 目标句柄不再被拥有型租约遮蔽（rh4-target-owner）─────────────
    // 历史：`hgl::scene::RenderTargetHandle` 是 unique_ptr 租约，遮蔽了
    // `hgl::RenderTargetHandle`（ResourceHandle<RenderTargetTag>）⇒ 在 graph 作用域
    // 里写 `RenderTargetHandle` 静默拿到所有权类型，代际身份根本无法表达。
    namespace target_probe
    {
        using namespace hgl::scene;
        using ResolvedRenderTargetHandle = RenderTargetHandle;
    }

    static_assert(std::is_same_v<target_probe::ResolvedRenderTargetHandle, hgl::RenderTargetHandle>,
                  "RP-0 graph 作用域的 RenderTargetHandle 必须解析为代际句柄");
    static_assert(!std::is_same_v<hgl::scene::RenderTargetOwnership, hgl::RenderTargetHandle>,
                  "RP-0 拥有型租约必须是独立类型，不得与代际句柄同名");

    // ── RP-1 失败不入缓存 ────────────────────────────────────────────────
    void TestFailureNotAdmitted(const AnsiString &cpp)
    {
        // 从 AcquireRenderPass 函数体起找，避免命中其它函数里的同名守卫。
        const char *fn_at = strstr(cpp.c_str(), "RenderPass *RenderPassManager::AcquireRenderPass(");
        if (!fn_at)
        {
            Check(false, "RP-1 找到 AcquireRenderPass 实现");
            return;
        }

        const char *create_at = strstr(fn_at, "rp=CreateRenderPass(");
        const char *guard_at  = strstr(fn_at, "if (!rp)");
        const char *identity_at = strstr(fn_at, "render_pass_slots.Acquire(rp)");

        Check(create_at != nullptr, "RP-1 找到创建调用");
        Check(guard_at != nullptr, "RP-1 创建结果有显式失败守卫");
        Check(identity_at != nullptr, "RP-1 找到身份准入调用");

        Check(create_at && guard_at && create_at < guard_at,
              "RP-1 失败守卫位于创建之后");
        Check(guard_at && identity_at && guard_at < identity_at,
              "RP-1 失败守卫位于身份准入之前（失败不留身份）");

        Check(SegmentContains(cpp, "if (!rp)", "render_pass_slots.Acquire(rp)", "return nullptr;"),
              "RP-1 失败分支直接返回，不留空条目");
        Check(SegmentContains(cpp, "if (!rp)", "render_pass_slots.Acquire(rp)",
                              "Failed to create RenderPass"),
              "RP-1 失败分支记录诊断");
    }

    // ── RP-2 准入失败回滚 ────────────────────────────────────────────────
    void TestAdmissionRollback(const AnsiString &cpp)
    {
        Check(SegmentContains(cpp, "if (!handle.IsValid())", "RenderPassIndex.Add(key, handle)",
                              "delete rp;"),
              "RP-2 身份分配失败时释放本次新建");
        Check(SegmentContains(cpp, "if (!RenderPassIndex.Add(key, handle))", "return existing;",
                              "ReleaseSlot(handle, handed)"),
              "RP-2 索引冲突时交回本次占用的槽位");
        Check(SegmentContains(cpp, "if (!RenderPassIndex.Add(key, handle))", "return existing;",
                              "delete handed;"),
              "RP-2 交回的载荷必须销毁（不泄漏）");
        Check(CountOccurrences(cpp, "render_pass_slots.Acquire(rp)") == 1,
              "RP-2 唯一身份发放点");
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

    // ── RP-4 关闭路径与追踪顺序 ──────────────────────────────────────────
    void TestReleaseAndTracking(const AnsiString &cpp)
    {
        const char *close_at = strstr(cpp.c_str(),
            "render_pass_slots.TryCloseAndTakeAlive(alive, nullptr, &blockers)");

        Check(close_at != nullptr, "RP-4 Release 走「关闭 + 载荷移交」原子入口");
        Check(CountOccurrences(cpp, "render_pass_slots.TryClose(nullptr, &blockers)") == 0,
              "RP-4 不得再用「先关闭再取载荷」的丢失式组合");
        Check(CountOccurrences(cpp, "render_pass_slots.TakeAllAlive") == 0,
              "RP-4 关闭后 TakeAllAlive 恒为空，不得再作为回收来源");

        Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                              "delete alive[i];"),
              "RP-4 移交的载荷逐条销毁");
        Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                              "RenderPassIndex.Clear();"),
              "RP-4 释放后清空名称索引");
        Check(CountOccurrences(cpp, "delete alive[i];") == 1,
              "RP-4 单点销毁，无重复 delete");

        // 被阻塞（BlockedByUses / BlockedByLeases）不等于「什么都不回收」：
        // 无借用载荷在三种结论下都已被移交，必须照常销毁。
        for (const char *outcome : {"BlockedByUses", "BlockedByLeases"})
            Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}", outcome),
                  "RP-4 Release 必须显式处理阻塞结论");

        const char *add_at   = strstr(cpp.c_str(), "RenderPassIndex.Add(key, handle)");
        const char *track_at = strstr(cpp.c_str(), "GetDevice()->TrackObject(");
        Check(add_at && track_at && add_at < track_at,
              "RP-4 TrackObject 只在成功准入后调用");
    }

    // ── RP-5 身份/借用（行为） ───────────────────────────────────────────
    struct FakePass
    {
        int tag = 0;
    };

    using FakeSlotMap = GenerationalSlotMap<RenderPassTag, FakePass>;
    using FakeBorrow  = ResourceBorrow<RenderPassTag, FakePass>;

    void TestIdentityBorrowDeferral()
    {
        FakeSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::RenderPass)));

        FakePass a;
        FakePass b;

        const RenderPassHandle ha = map.Acquire(&a);
        const RenderPassHandle hb = map.Acquire(&b);

        Check(ha.IsValid() && hb.IsValid(), "RP-5 两条通道各自拿到有效身份");
        Check(ha != hb, "RP-5 两个身份互不相同");
        Check(map.PeekForDiagnostics(ha) == &a, "RP-5 身份解析到登记对象");
        Check(map.FindHandle(&a) == ha, "RP-5 反查给出同一身份");
        Check(map.GetStats().live_count == 2, "RP-5 存活数为 2");

        {
            FakeBorrow borrow = FakeBorrow::Borrow(map, ha);
            Check(borrow.Get() == &a, "RP-5 借用拿到载荷");

            FakePass *handed = nullptr;
            Check(map.ReleaseSlot(ha, handed) == FakeSlotMap::ReleaseResult::DeferredUses,
                  "RP-5 有借用在手时物理销毁必须推迟");
            Check(handed == nullptr, "RP-5 推迟时不得交出载荷");
            Check(!map.IsAlive(ha), "RP-5 推迟不等于仍可解析：身份立即失效");
            Check(map.PeekForDiagnostics(ha) == nullptr, "RP-5 失效后新解析必须失败");
            Check(borrow.Get() == &a, "RP-5 已借出载荷在归还前仍然安全");
            Check(borrow->tag == 0, "RP-5 借用期载荷内容可读");
        }

        Check(map.IsAlive(hb), "RP-5 关闭一条不得波及另一条");

        ValueArray<FakePass *> pending;
        map.TakePendingReleased(pending);
        Check(pending.GetCount() == 1 && pending[0] == &a,
              "RP-5 借用归还后推迟载荷被交出（可安全销毁）");

        FakePass *handed_b = nullptr;
        Check(map.ReleaseSlot(hb, handed_b) == FakeSlotMap::ReleaseResult::Released,
              "RP-5 无借用时必须立即交出载荷");
        Check(handed_b == &b, "RP-5 交出的必须是登记对象");

        // 同址重建：槽位复用但必须换代，旧句柄不得命中新对象。
        const RenderPassHandle rebuilt = map.Acquire(&a);
        Check(rebuilt.IsValid(), "RP-5 重建后必须给出有效身份");
        Check(rebuilt != ha && rebuilt != hb, "RP-5 重建身份不得等于任一旧身份");
        Check(map.PeekForDiagnostics(ha) == nullptr, "RP-5 旧句柄 ha 不得命中重建对象");
        Check(map.PeekForDiagnostics(hb) == nullptr, "RP-5 旧句柄 hb 不得命中重建对象");
        Check(map.PeekForDiagnostics(rebuilt) == &a, "RP-5 新身份解析到重建对象");

        // 若复用了某个旧槽位，代际必须换新（否则旧句柄会静默命中新对象）。
        if (rebuilt.Index() == ha.Index())
            Check(rebuilt.Generation() != ha.Generation(), "RP-5 复用 ha 槽位必须换代");
        if (rebuilt.Index() == hb.Index())
            Check(rebuilt.Generation() != hb.Generation(), "RP-5 复用 hb 槽位必须换代");
    }

    // ── RP-7 管线独立销毁与借用（行为 + 契约） ───────────────────────────
    struct FakePipeline
    {
        int tag = 0;
    };

    using FakePipelineMap    = GenerationalSlotMap<PipelineTag, FakePipeline>;
    using FakePipelineBorrow = ResourceBorrow<PipelineTag, FakePipeline>;

    void TestPipelineIndependentRelease(const AnsiString &hdr, const AnsiString &cpp)
    {
        // 行为：身份先失效、借用期推迟、归还后交出载荷。
        FakePipelineMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakePipeline a;
        const PipelineHandle h = map.Acquire(&a);

        Check(h.IsValid(), "RP-7 管线身份有效");

        {
            FakePipelineBorrow borrow = FakePipelineBorrow::Borrow(map, h);

            FakePipeline *handed = nullptr;
            Check(map.ReleaseSlot(h, handed) == FakePipelineMap::ReleaseResult::DeferredUses,
                  "RP-7 借用期独立释放必须推迟销毁");
            Check(handed == nullptr, "RP-7 推迟时不得交出载荷");
            Check(!map.IsAlive(h), "RP-7 独立释放后身份立即失效");
            Check(borrow.Get() == &a, "RP-7 借用期载荷仍安全");
        }

        ValueArray<FakePipeline *> pending;
        map.TakePendingReleased(pending);
        Check(pending.GetCount() == 1 && pending[0] == &a,
              "RP-7 借用归还后载荷被交出（可安全销毁）");

        // 契约：独立入口存在、旁表先断开再销毁、归还后收割。
        Check(strstr(hdr.c_str(), "bool ReleasePipeline(const PipelineHandle handle);") != nullptr,
              "RP-7 头文件暴露管线独立销毁入口");
        Check(strstr(hdr.c_str(), "void DrainDeferredPipelines();") != nullptr,
              "RP-7 头文件暴露推迟收割入口");
        Check(strstr(hdr.c_str(), "using PipelineBorrow = ResourceBorrow<PipelineTag, Pipeline>;") != nullptr,
              "RP-7 头文件暴露管线借用类型");

        Check(SegmentContains(cpp, "bool RenderPass::ReleasePipeline", "\n}",
                              "pipeline_list.Remove(payload)"),
              "RP-7 销毁前先从非拥有索引断开");
        Check(SegmentContains(cpp, "bool RenderPass::ReleasePipeline", "\n}",
                              "pipeline_memo.Delete(i)"),
              "RP-7 销毁前先摘掉 memo 条目（不留悬垂）");
        Check(SegmentContains(cpp, "bool RenderPass::ReleasePipeline", "\n}",
                              "delete payload;"),
              "RP-7 断开后销毁包装对象");
        Check(SegmentContains(cpp, "bool RenderPass::ReleasePipeline", "\n}",
                              "DeferredUses"),
              "RP-7 借用期返回已受理而不是失败");

        // 推迟分支必须同时摘 memo：否则下一次同程序请求会从 memo 拿到「句柄已失效」
        // 的包装对象（静默交付死身份）。
        Check(SegmentContains(cpp, "ReleaseResult::DeferredUses", "return true;",
                              "pipeline_memo[i].pipeline_handle == handle"),
              "RP-7 推迟分支按句柄摘掉 memo 条目");

        Check(SegmentContains(cpp, "void RenderPass::DrainDeferredPipelines()", "\n}",
                              "TakePendingReleased(pending)"),
              "RP-7 推迟载荷按借用归还收割");

        // 唯一所有权：同一 VkPipeline 不得出现第二个包装对象（会双重 vkDestroyPipeline）。
        Check(SegmentContains(cpp, "Pipeline *RenderPass::CreatePipeline(", "\n}",
                              "!HandleOfPipeline(existing_pipeline).IsValid()"),
              "RP-7 复用扫描拒绝交付正在退休的包装对象");
    }

    // ── RP-6 头文件契约 ──────────────────────────────────────────────────
    void TestHeaderContract(const AnsiString &hdr, const AnsiString &cpp)
    {
        Check(strstr(hdr.c_str(), "UnorderedMap<AnsiString,RenderPassHandle>") != nullptr,
              "RP-6 名称索引存身份而不是裸指针");
        Check(strstr(hdr.c_str(), "RenderPassSlotMap render_pass_slots") != nullptr,
              "RP-6 管理器持有代际身份表");
        Check(strstr(hdr.c_str(), "RenderPassBorrow BorrowRenderPass(") != nullptr,
              "RP-6 暴露借用入口");
        Check(strstr(hdr.c_str(), "bool ReleaseRenderPass(") != nullptr,
              "RP-6 暴露单条关闭入口");
        Check(strstr(hdr.c_str(), "void DrainDeferredDestroy();") != nullptr,
              "RP-6 暴露推迟销毁回收入口");
        Check(strstr(hdr.c_str(), "UnorderedMap<AnsiString,RenderPass *>") == nullptr,
              "RP-6 不得再以裸指针作缓存值");

        Check(SegmentContains(cpp, "GRAPH_MODULE_CONSTRUCT(RenderPassManager)", "\n}",
                              "render_pass_slots.BindDomain("),
              "RP-6 构造时绑定独立注册域（跨域失效可判定）");
        Check(SegmentContains(cpp, "void RenderPassManager::DrainDeferredDestroy()", "\n}",
                              "TakePendingReleased(pending)"),
              "RP-6 推迟销毁按借用归还收割");
    }

    // ── RP-8 通道析构的管线回收（行为回归） ─────────────────────────────
    // 回归：旧析构先 `InvalidateAll()`（清空无借用载荷指针）再让 owning
    // `ManagedArray::Clear()` 物理删除 —— 既漏掉「移交」关系，又会删除仍被
    // `PipelineBorrow` 借用的管线（UAF）。现在必须走原子关闭+移交。
    void TestPassDestructorHandout(const AnsiString &pass_cpp, const AnsiString &pass_hdr)
    {
        Check(strstr(pass_hdr.c_str(), "ValueArray<Pipeline *> pipeline_list;") != nullptr,
              "RP-8 管线列表降级为非拥有索引");
        Check(strstr(pass_hdr.c_str(), "ManagedArray<Pipeline> pipeline_list;") == nullptr,
              "RP-8 不得再由容器独立拥有管线");

        Check(SegmentContains(pass_cpp, "RenderPass::~RenderPass()", "\n}",
                              "pipeline_slots.TryCloseAndTakeAlive(alive, nullptr, &close_blockers)"),
              "RP-8 析构走原子关闭+载荷移交");
        Check(SegmentContains(pass_cpp, "RenderPass::~RenderPass()", "\n}",
                              "delete alive[i];"),
              "RP-8 移交载荷逐条销毁");
        Check(!SegmentContains(pass_cpp, "RenderPass::~RenderPass()", "\n}",
                               "pipeline_slots.InvalidateAll();"),
              "RP-8 析构不得再用会丢弃载荷的 InvalidateAll");

        // 行为：借用中的载荷绝不能随关闭被交出。
        FakePipelineMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakePipeline kept;
        FakePipeline borrowed;
        const auto h_kept     = map.Acquire(&kept);
        const auto h_borrowed = map.Acquire(&borrowed);

        FakePipelineBorrow borrow(map, h_borrowed);

        ValueArray<FakePipeline *> handed;
        FakePipelineMap::CloseBlockers blockers;
        Check(FakePipelineMap::CloseResult::BlockedByUses ==
                  map.TryCloseAndTakeAlive(handed, nullptr, &blockers),
              "RP-8 有借用时通道关闭必须被阻塞而不是强删");
        Check(1 == handed.GetCount() && handed[0] == &kept,
              "RP-8 无借用管线随关闭移交，借用中的不得移交");
        Check(borrow.Get() == &borrowed, "RP-8 借用中的管线在归还前必须仍可读");
        Check(!map.IsAlive(h_kept) && !map.IsAlive(h_borrowed),
              "RP-8 关闭尝试后两个身份都必须失效");
    }

    // ── RP-9 通道整体释放的证据门（c31-render-pass）───────────────────────
    // 逐管线证据门（`RenderPass::ReleasePipeline`）只管单条管线退休；通道整体释放
    // （管理器 `ReleaseRenderPass` / `Release()`）会把内部管线一起销毁，必须另外问
    // 一次「通道内还有没有管线带着已证实的在飞用途」，否则那条路径直接绕过门。
    // 身份恢复同理：`~RenderPass` 必须在槽表关闭**之前**取身份，关闭后逐个
    // `ForgetPipelineUses` —— 关闭后 `FindHandle` 已返回无效句柄，遗忘会静默失效。
    void TestPassReleaseEvidenceGate(const AnsiString &hdr, const AnsiString &cpp,
                                    const AnsiString &pass_hdr, const AnsiString &pass_cpp)
    {
        Check(strstr(pass_hdr.c_str(), "bool HasAnyUnprovenPipelineUses() const;") != nullptr,
              "RP-9 通道必须提供「本通道内是否还有未证实在飞用途」的入口");
        Check(CountOccurrences(pass_cpp, "bool RenderPass::HasAnyUnprovenPipelineUses() const") == 1,
              "RP-9 整体用途判据必须只实现一处");
        Check(SegmentContains(pass_cpp,
                              "bool RenderPass::HasAnyUnprovenPipelineUses() const",
                              "bool RenderPass::DeclarePipelineFullUseCoverage",
                              "HasUnprovenPipelineUses(handle)"),
              "RP-9 整体判据必须复用逐管线证据门，不得另造口径");

        Check(SegmentContains(cpp, "bool RenderPassManager::ReleaseRenderPass",
                              "RenderPassSlotMap::ReleaseResult result",
                              "HasAnyUnprovenPipelineUses()"),
              "RP-9 整体释放必须先过通道级证据门");
        Check(SegmentContains(cpp, "if (peek->HasAnyUnprovenPipelineUses())",
                              "RenderPassSlotMap::ReleaseResult result",
                              "return false;"),
              "RP-9 证据不足必须如实拒绝，不得整体释放");

        // 身份必须在关闭前取、关闭后遗忘。
        Check(SegmentContains(pass_cpp, "RenderPass::~RenderPass()", "\n}",
                              "ValueArray<PipelineHandle> use_handles;"),
              "RP-9 析构必须收集管线身份");
        Check(CountOccurrences(pass_cpp, "ForgetPipelineUses(use_handles[i]);") == 1,
              "RP-9 析构必须逐个遗忘身份且只遗忘一次");

        const char *close_at  = strstr(pass_cpp.c_str(), "pipeline_slots.TryCloseAndTakeAlive(alive");
        const char *forget_at = strstr(pass_cpp.c_str(), "ForgetPipelineUses(use_handles[i]);");

        Check(close_at != nullptr && forget_at != nullptr && forget_at > close_at,
              "RP-9 遗忘必须排在槽表关闭之后（关闭前身份仍有效，关闭后必须先取好）");

        const char *collect_at = strstr(pass_cpp.c_str(), "ValueArray<PipelineHandle> use_handles;");
        Check(collect_at != nullptr && close_at != nullptr && collect_at < close_at,
              "RP-9 身份收集必须排在槽表关闭之前（关闭后 FindHandle 返回无效句柄）");

        // GPU 在飞退役（`RetirePipeline`）同样让身份失效：不在这里遗忘，退役环上的
        // 载荷会永远占着索引键（析构路径也收集不到它，因为句柄已经无效）。
        Check(SegmentContains(pass_cpp, "bool RenderPass::RetirePipeline", "int RenderPass::PumpPipelineRetirement",
                              "ForgetPipelineUses(handle);"),
              "RP-9 GPU 在飞退役必须同步遗忘该身份");
    }

    // ── RP-9 目标身份与借用契约（rh4-target-owner） ─────────────────────
    void TestRenderTargetIdentityContract(const AnsiString &rt_hdr, const AnsiString &rt_cpp)
    {
        Check(strstr(rt_hdr.c_str(), "using RenderTargetSlotMap = GenerationalSlotMap<RenderTargetTag,::hgl::render::vulkan::IRenderTarget>") != nullptr,
              "RP-9 目标管理持有代际身份表（载荷即目标对象）");
        Check(strstr(rt_hdr.c_str(), "using RenderTargetBorrow = ResourceBorrow<RenderTargetTag,::hgl::render::vulkan::IRenderTarget>") != nullptr,
              "RP-9 暴露目标借用类型");
        Check(strstr(rt_hdr.c_str(), "RenderTargetHandle handle;") != nullptr,
              "RP-9 登记条目携带身份");
        Check(strstr(rt_hdr.c_str(), "RenderTargetBorrow BorrowRenderTarget(") != nullptr,
              "RP-9 暴露借用入口");
        Check(strstr(rt_hdr.c_str(), "void DrainDeferredTargets();") != nullptr,
              "RP-9 暴露推迟回收入口");

        Check(SegmentContains(rt_cpp, "RenderTargetManager::RenderTargetManager(", "\n}",
                              "target_slots.BindDomain("),
              "RP-9 构造时绑定独立 RenderTarget 注册域");
        Check(CountOccurrences(rt_cpp, "target_slots.Acquire(rt)") == 1,
              "RP-9 唯一身份发放点");
        Check(SegmentContains(rt_cpp, "if(!entry.handle.IsValid())", "return(nullptr);",
                              "delete rt;"),
              "RP-9 身份分配失败必须回滚本次创建");
        Check(SegmentContains(rt_cpp, "bool RenderTargetManager::Destroy(", "\n}",
                              "target_slots.BorrowCountOf(it->handle) != 0"),
              "RP-9 借用中的目标必须整体拒绝销毁（不改状态）");
        Check(SegmentContains(rt_cpp, "bool RenderTargetManager::Destroy(", "\n}",
                              "target_slots.ReleaseSlot(it->handle, released)"),
              "RP-9 销毁前先让身份失效");
        Check(SegmentContains(rt_cpp, "bool RenderTargetManager::Resize(", "\n}",
                              "target_slots.BorrowCountOf(entry.handle) != 0"),
              "RP-9 借用中的目标必须拒绝重建（附件会被换掉）");
        Check(!SegmentContains(rt_cpp, "void RenderTargetManager::Release()", "\n}",
                               "delete entry.rt;"),
              "RP-9 统一回收不得绕过 Destroy 直接 delete（会漏附件纹理与槽带）");
        Check(SegmentContains(rt_cpp, "void RenderTargetManager::Release()", "\n}",
                              "Destroy(snapshot[i]);"),
              "RP-9 统一回收必须逐条走 Destroy");
        Check(SegmentContains(rt_cpp, "void RenderTargetManager::Release()", "\n}",
                              "target_slots.TryCloseAndTakeAlive(leftover, nullptr, &blockers)"),
              "RP-9 关闭身份域必须用原子「关闭 + 移交」");
        Check(SegmentContains(rt_cpp, "void RenderTargetOwnership::reset()",
                              "\n}", "MLogErrorF("),
              "RP-9 托管权归还失败必须可见（不得静默泄漏）");

        // ── RP-12 推迟回收的兜底（rh7-target-retire） ────────────────────
        // registry 条目缺失时若不处理，载荷既无人能解析、也无人登记 ⇒ 不可见泄漏。
        Check(SegmentContains(rt_cpp, "void RenderTargetManager::DrainDeferredTargets()", "\n    }",
                              "ReleaseTargetEntry(rt)"),
              "RP-12 推迟回收复用统一回收顺序（槽带/附件/登记只在 ReleaseTargetEntry 一处）");
        Check(SegmentContains(rt_cpp, "void RenderTargetManager::DrainDeferredTargets()", "\n    }",
                              "if (!found)"),
              "RP-12 未命中登记的分支必须显式处理");
        Check(SegmentContains(rt_cpp, "void RenderTargetManager::DrainDeferredTargets()", "\n    }",
                              "MLogErrorF("),
              "RP-12 未命中登记必须告警（不得静默泄漏）");
        Check(SegmentContains(rt_cpp, "void RenderTargetManager::DrainDeferredTargets()", "\n    }",
                              "delete rt;"),
              "RP-12 未命中登记的载荷必须被销毁");

        // ── RP-13 延迟退休（RT-1 / RT-2） ────────────────────────────────
        // 借用拒绝不再只把责任推回调用方：管理器登记 retire_requested 并负责重试。
        Check(SegmentContains(rt_cpp, "bool RenderTargetManager::Destroy(", "\n}",
                              "it->retire_requested = true;"),
              "RP-13 借用拒绝必须登记受理（管理器持有重试责任）");
        Check(SegmentContains(rt_cpp, "bool RenderTargetManager::Destroy(", "\n}",
                              "retired_targets_.Enqueue(rt, this, ReleaseTargetNow, token"),
              "RP-13 无借用时必须按目标凭据入延迟队列");
        Check(!SegmentContains(rt_cpp, "bool RenderTargetManager::Destroy(", "\n}",
                               "WaitIdleResult"),
              "RP-13 销毁目标不得同步 WaitIdle 打断整个设备");
        Check(strstr(rt_hdr.c_str(), "int PumpRenderTargetRetirement(") != nullptr,
              "RP-13 暴露帧边界退休泵");
    }

    // ── RP-10 GPU 在飞保活退役（rh7-graphics-retire，契约 + 行为） ────────
    // 机制：句柄当场失效，物理销毁必须等真实提交凭据证明完成（无 token 拒绝、
    // Pending/Unknown 保留、Complete 恰好一次）。CPU 借用的延迟收割仍归
    // `ReleasePipeline`/`DrainDeferredPipelines` 独占；GPU 在飞环只泵已入队记录
    // （`PumpEnqueued`），绝不收割槽表 `pending_released`，否则会把 CPU 推迟载荷
    // 当孤儿泄漏。`RetirePipeline` 前置拒绝 CPU 借用，故环等待表恒空。
    void TestGpuPipelineRetirementContract(const AnsiString &pass_hdr, const AnsiString &pass_cpp,
                                           const AnsiString &ring_hdr)
    {
        Check(strstr(pass_hdr.c_str(), "DeferredRetirementQueue pipeline_retirement_;") != nullptr,
              "RP-10 通道持有 GPU 退役队列");
        Check(strstr(pass_hdr.c_str(),
                     "ResourceRetirementRing<PipelineTag, Pipeline> pipeline_retire_ring_;") != nullptr,
              "RP-10 通道持有管线退役环");
        Check(strstr(pass_hdr.c_str(),
                     "bool RetirePipeline(const PipelineHandle handle, const GpuSubmissionToken &token,") != nullptr,
              "RP-10 暴露带凭据的管线退役入口");
        Check(strstr(pass_hdr.c_str(),
                     "int PumpPipelineRetirement(const SubmissionCompletionOracle *oracle);") != nullptr,
              "RP-10 暴露管线退役泵入口");

        Check(SegmentContains(pass_cpp, "bool RenderPass::RetirePipeline", "\n}",
                              "pipeline_slots.BorrowCountOf(handle)"),
              "RP-10 有 CPU 借用必须拒绝退役（不产生环推迟载荷）");
        Check(SegmentContains(pass_cpp, "bool RenderPass::RetirePipeline", "\n}",
                              "pipeline_retire_ring_.RetireDetailed("),
              "RP-10 退役经环的预留→提交事务");
        Check(SegmentContains(pass_cpp, "int RenderPass::PumpPipelineRetirement", "\n}",
                              "pipeline_retire_ring_.PumpEnqueued("),
              "RP-10 泵只销毁已入队记录");

        Check(SegmentContains(ring_hdr, "int PumpEnqueued(", "\n        }",
                              "retirement->Pump(oracle, source_identity)"),
              "RP-10 PumpEnqueued 只泵本环已入队记录");
        Check(!SegmentContains(ring_hdr, "int PumpEnqueued(", "\n        }",
                               "AssociateDeferredReleases"),
              "RP-10 PumpEnqueued 不得吞掉 CPU 推迟载荷（避免孤儿泄漏）");

        Check(strstr(pass_hdr.c_str(), "bool ReleasePipeline(const PipelineHandle handle);") != nullptr,
              "RP-10 保留 CPU 借用释放入口（语义不变）");
        Check(strstr(pass_hdr.c_str(), "void DrainDeferredPipelines();") != nullptr,
              "RP-10 保留 CPU 推迟收割入口（语义不变）");
    }

    // ── RP-10 行为：真实退役环 + 预言机（无设备台架） ─────────────────────
    struct FakeRetirePipeline
    {
        int *destroy_counter;
        explicit FakeRetirePipeline(int *c) : destroy_counter(c) {}
        ~FakeRetirePipeline() { if (destroy_counter) ++(*destroy_counter); }
    };
    using FakeRetireMap    = GenerationalSlotMap<PipelineTag, FakeRetirePipeline>;
    using FakeRetireRing   = ResourceRetirementRing<PipelineTag, FakeRetirePipeline>;
    using FakeRetireBorrow = ResourceBorrow<PipelineTag, FakeRetirePipeline>;

    struct RetireStubOracle : public SubmissionCompletionOracle
    {
        SubmissionCompletion verdict = SubmissionCompletion::Unknown;
        SubmissionCompletion Query(const GpuSubmissionToken &) const override { return verdict; }
    };

    GpuSubmissionToken MakeRetireToken(const uint64 serial)
    {
        GpuSubmissionToken t;
        t.queue_instance    = 0x5151u;
        t.device_generation = 7u;
        t.submit_serial     = serial;
        t.fence_index       = 1u;
        t.submitted         = 1u;
        return t;
    }

    void TestGpuPipelineRetirementBehavior()
    {
        // 10a. 无凭据拒绝 → 有凭据受理入队 → Pending/Unknown 保留 → Complete 恰好一次。
        {
            FakeRetireMap map;
            map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));
            DeferredRetirementQueue queue;
            FakeRetireRing ring(map, queue, false);

            int destroyed = 0;
            FakeRetirePipeline *payload = new FakeRetirePipeline(&destroyed);
            const PipelineHandle h = map.Acquire(payload);
            Check(h.IsValid(), "RP-10 载荷登记成功");

            GpuSubmissionToken invalid;   // 全零 ⇒ IsValid()==false
            Check(ring.RetireDetailed(h, invalid, "no-token") == FakeRetireRing::RetireResult::RejectedNoToken,
                  "RP-10 无有效凭据必须拒绝退役");
            Check(map.IsAlive(h) && destroyed == 0, "RP-10 拒绝后一字未改");
            Check(ring.PendingRetirementCount() == 0u, "RP-10 拒绝不得留下记录");

            Check(ring.RetireDetailed(h, MakeRetireToken(1), "gpu") == FakeRetireRing::RetireResult::Retired,
                  "RP-10 有凭据且无借用必须受理");
            Check(!map.IsAlive(h), "RP-10 受理后身份立即失效");
            Check(ring.PendingRetirementCount() == 1u && destroyed == 0, "RP-10 受理入队但不销毁");

            RetireStubOracle oracle;
            oracle.verdict = SubmissionCompletion::Unknown;
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 0, "RP-10 Unknown 保留（fail-closed）");
            oracle.verdict = SubmissionCompletion::Pending;
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 0, "RP-10 Pending 保留");
            Check(ring.PumpEnqueued(nullptr) == 0 && destroyed == 0, "RP-10 无预言机保留");
            Check(ring.PendingRetirementCount() == 1u, "RP-10 保留期间记录不丢");

            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.PumpEnqueued(&oracle) == 1 && destroyed == 1, "RP-10 证明完成恰好销毁一次");
            Check(ring.PendingRetirementCount() == 0u, "RP-10 释放后记录清空");
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 1, "RP-10 再泵不得二次销毁");
        }

        // 10b. 收割隔离：PumpEnqueued 只销毁已入队 GPU 载荷，绝不吞 CPU 推迟载荷。
        {
            FakeRetireMap map;
            map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));
            DeferredRetirementQueue queue;
            FakeRetireRing ring(map, queue, false);

            int destroyed = 0;

            // A：GPU 在飞，经环入队。
            FakeRetirePipeline *a = new FakeRetirePipeline(&destroyed);
            const PipelineHandle ha = map.Acquire(a);
            Check(ring.RetireDetailed(ha, MakeRetireToken(2), "gpu") == FakeRetireRing::RetireResult::Retired,
                  "RP-10 A 入队成功");

            // B：借用中释放 ⇒ DeferredUses ⇒ 进槽表 pending_released（归 DrainDeferredPipelines）。
            FakeRetirePipeline *b = new FakeRetirePipeline(&destroyed);
            const PipelineHandle hb = map.Acquire(b);
            {
                FakeRetireBorrow borrow(map, hb);
                Check(bool(borrow), "RP-10 B 借用成立");
                FakeRetirePipeline *handed = nullptr;
                Check(map.ReleaseSlot(hb, handed) == FakeRetireMap::ReleaseResult::DeferredUses,
                      "RP-10 借用中释放必须推迟");
            }
            Check(map.PendingReleaseCount() == 1u, "RP-10 B 在槽表推迟存储里");

            RetireStubOracle oracle;
            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.PumpEnqueued(&oracle) == 1 && destroyed == 1, "RP-10 只释放已入队的 A");
            Check(map.PendingReleaseCount() == 1u, "RP-10 B 未被环吞掉（仍在槽表）");
            Check(ring.WaitingBorrowCount() == 0u, "RP-10 环等待表恒空");
            Check(ring.GetStats().orphan_kept == 0u, "RP-10 不得产生孤儿计数");

            // 对照：独立收割（DrainDeferredPipelines 式）仍能取到 B 并销毁。
            ValueArray<FakeRetirePipeline *> pending;
            map.TakePendingReleased(pending);
            Check(pending.GetCount() == 1 && pending[0] == b, "RP-10 B 仍可被独立收割");
            delete b;
            Check(destroyed == 2, "RP-10 B 由独立收割销毁");
        }
    }
}//namespace

// ── RP-11 管理器级通道管线收割（rh7-pass-retire，契约） ──────────────
// 缺口：管理器拥有通道、不拥有通道内管线，帧边界的管理器级收割触及不到
// `RenderPass::pending_released`；不接这条线，`ReleasePipeline` 的
// DeferredUses 载荷只能活到通道整体析构（届时若仍有借用则 fail-closed 泄漏）。
void TestManagerPipelineDrainContract(const AnsiString &hdr, const AnsiString &cpp)
{
    Check(strstr(hdr.c_str(), "void DrainDeferredPipelines();") != nullptr,
          "RP-11 管理器暴露通道级管线收割入口");
    Check(strstr(hdr.c_str(), "int PumpPipelineRetirements(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);") != nullptr,
          "RP-11 管理器暴露逐通道 GPU 退役泵");
    Check(strstr(hdr.c_str(), "uint32 PendingPipelineRetirementCount();") != nullptr,
          "RP-11 管理器暴露待证明退役计数");

    // 帧边界：管理器级收割必须与通道级收割成对，否则两套推迟表会各自残留。
    Check(SegmentContains(cpp, "void RenderPassManager::DrainDeferredDestroy()", "\n}",
                          "DrainDeferredPipelines();"),
          "RP-11 管理器收割必须带通道级管线收割");

    // 收割与泵都必须逐通道遍历身份索引（不是只处理「最后一条」）。
    Check(SegmentContains(cpp, "void RenderPassManager::DrainDeferredPipelines()", "\n}",
                          "for (auto &kv : RenderPassIndex)"),
          "RP-11 通道级收割遍历全部活通道");
    Check(SegmentContains(cpp, "void RenderPassManager::DrainDeferredPipelines()", "\n}",
                          "rp->DrainDeferredPipelines();"),
          "RP-11 通道级收割转发到通道自身");
    Check(SegmentContains(cpp, "int RenderPassManager::PumpPipelineRetirements(", "\n}",
                          "rp->PumpPipelineRetirement(oracle);"),
          "RP-11 退役泵逐通道转发且带预言机");

    // 关闭序列：先收割，再如实报告未能证明完成的退役（不静默）。
    Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                          "DrainDeferredPipelines();"),
          "RP-11 关闭前必须收割通道级推迟管线");
    Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                          "PendingPipelineRetirementCount()"),
          "RP-11 关闭前必须统计待证明退役");
    Check(SegmentContains(cpp, "void RenderPassManager::Release()", "\n}",
                          "MLogWarningF("),
          "RP-11 未证明完成的退役必须可见（不得静默泄漏）");
}

int main(int, char **)
{
    AnsiString cpp;
    AnsiString hdr;

    if (!ReadSource(OS_TEXT("src/Scene/module/RenderPassManager.cpp"), cpp)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/RenderPassManager.h"), hdr))
    {
        GLogError(u8"TestRenderPassOwnership: 读取 RenderPassManager 源文件失败");
        return 9;
    }

    g_phase = 1; TestFailureNotAdmitted(cpp);
    g_phase = 2; TestAdmissionRollback(cpp);
    g_phase = 3; TestKeyIsFormatDerived(cpp);
    g_phase = 4; TestReleaseAndTracking(cpp);
    g_phase = 5; TestIdentityBorrowDeferral();
    g_phase = 6; TestHeaderContract(hdr, cpp);

    AnsiString pass_cpp;
    if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"), pass_cpp))
    {
        GLogError(u8"TestRenderPassOwnership: 读取 VKRenderPass.cpp 失败");
        return 9;
    }

    AnsiString pass_hdr;
    if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKRenderPass.h"), pass_hdr))
    {
        GLogError(u8"TestRenderPassOwnership: 读取 VKRenderPass.h 失败");
        return 9;
    }

    g_phase = 7; TestPipelineIndependentRelease(pass_hdr, pass_cpp);
    g_phase = 8; TestPassDestructorHandout(pass_cpp, pass_hdr);
    g_phase = 17; TestPassReleaseEvidenceGate(hdr, cpp, pass_hdr, pass_cpp);

    AnsiString rt_hdr;
    AnsiString rt_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/module/RenderTargetManager.h"), rt_hdr)
        || !ReadSource(OS_TEXT("src/Scene/module/RenderTargetManager.cpp"), rt_cpp))
    {
        GLogError(u8"TestRenderPassOwnership: 读取 RenderTargetManager 源文件失败");
        return 9;
    }

    g_phase = 9; TestRenderTargetIdentityContract(rt_hdr, rt_cpp);

    AnsiString ring_hdr;
    if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/ResourceRetirementRing.h"), ring_hdr))
    {
        GLogError(u8"TestRenderPassOwnership: 读取 ResourceRetirementRing.h 失败");
        return 9;
    }

    g_phase = 10; TestGpuPipelineRetirementContract(pass_hdr, pass_cpp, ring_hdr);
    TestGpuPipelineRetirementBehavior();

    g_phase = 11; TestManagerPipelineDrainContract(hdr, cpp);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestRenderPassOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestRenderPassOwnership 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestRenderPassOwnership.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}
