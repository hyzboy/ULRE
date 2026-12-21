/**
 * TestModelTemplateShares —— c44-model-template：模型模板的消费者份额。
 *
 * ── 接入前缺什么 ────────────────────────────────────────────────────────────
 *
 * 模板池是**全局**的（`GlobalSSBOBufferRegistry`），行号有代际身份、有依赖图边
 * （`template.geometry`）、有已证明完成水位线的有界退休。但「这个模板还挂在谁的
 * 材质绑定上」完全不可查：`ModelTemplateMaterialTable` 只存 `template_handle`。
 *
 * 后果不是 UAF（`FindBinding` 会 fail-closed），而是**可见的功能丢失**：另一个
 * 拥有者执行 `RetireModelTemplate()` 之后，本世界的绑定静默变成陈旧绑定 ⇒
 * 该模型的部件全部不画，只在 `GetStaleBindingRejects()` 上留一个计数。
 *
 * 本步只补一个判据：`RetireModelTemplateDeferred` 先问份额，还有消费者就拒绝受理。
 *
 * ── 刻意**没有**做的事 ─────────────────────────────────────────────────────
 *
 * 不装最后归还钩子。模板退休是**调用方驱动**的（`DestroyMultiMaterialModelTemplate`
 * / `Clear`），让持有者注册表在最后一份归还时代替调用方发起退休，会造出第二条
 * 退休轨道 —— 而这条轨道拿不到正确的 owner 域与凭据水位。
 *
 * 运行：`TestModelTemplateShares`（仓库根），退出码 0 = 全部通过。
 */

#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;

    namespace render = hgl::render;

    constexpr uint32_t kInvalid = scene::ssbo::kInvalidModelTemplateID;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[MTS] 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = std::strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = std::strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return std::strstr(segment.c_str(), needle) != nullptr;
    }

    bool OrderedBefore(const AnsiString &src, const char *first, const char *second)
    {
        const char *a = std::strstr(src.c_str(), first);
        if (!a)
            return false;

        const char *b = std::strstr(src.c_str(), second);
        return b && a < b;
    }

    /// 从 `begin_needle` 起到**文件结尾**内查找（用于最后一个函数）。
    bool TailContains(const AnsiString &src, const char *begin_needle, const char *needle)
    {
        const char *begin = std::strstr(src.c_str(), begin_needle);
        return begin && std::strstr(begin, needle) != nullptr;
    }

    /// 建一个 host-backed 注册表（无设备也能发号 / 退休 / 收割）
    scene::GlobalSSBOBufferRegistry *MakeRegistry(scene::GraphModuleManager &mgr)
    {
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!registry || !registry->InitializeHostBackedForTest())
            return nullptr;

        return registry;
    }

    /// 建一个有效模板（模板行 + 2 个部件行）
    uint32_t MakeTemplate(scene::GlobalSSBOBufferRegistry *registry)
    {
        const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t p0 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);

        if (tid == kInvalid || p0 == kInvalid)
            return kInvalid;

        registry->Acquire(scene::GlobalSSBOType::ModelPartPool);

        scene::ssbo::ModelTemplateRow row{};
        row.part_offset = p0;
        row.part_count  = 2;

        if (!registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row))
            return kInvalid;

        return tid;
    }

    // ── MT-1：有在世份额 ⇒ 退休必须被拒绝（身份保持有效）──────────────────
    void TestSharesBlockRetirement()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-1 前置：host-backed 注册表必须能初始化"))
            return;

        ResourceHolderRegistry<ModelTemplateTag> holders;
        registry->SetModelTemplateHolders(&holders);

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-1 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        ResourceHolderShare<ModelTemplateTag> share;

        if (!Check(registry->AcquireModelTemplateShare(handle, share),
                   "MT-1 必须能取得模板份额"))
            return;

        Check(registry->ModelTemplateHasShares(handle),
              "MT-1 有份额时 ModelTemplateHasShares 必须为真");

        const void *owner = reinterpret_cast<const void *>(0x1234);

        Check(!scene::ModelTemplateManager::RetireModelTemplate(registry, tid, 100, owner),
              "MT-1 有在世份额时退休必须被拒绝");
        Check(registry->ResolveModelTemplateID(handle) == tid,
              "MT-1 被拒的退休不得让身份失效（拒绝必须是无副作用的）");
        Check(registry->GetModelTemplateHandle(tid).IsValid(),
              "MT-1 被拒后模板行身份仍必须存活");

        // 归还最后一份 ⇒ 份额门放行 ⇒ 同一次退休受理成功。
        share.Release();

        Check(!registry->ModelTemplateHasShares(handle),
              "MT-1 归还后不得再报有份额");
        Check(holders.PendingReturnCount() == 1,
              "MT-1 last return retains responsibility until identity retirement");
        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, 100, owner),
              "MT-1 份额归零后退休必须受理");
        Check(registry->ResolveModelTemplateID(handle) == kInvalid,
              "MT-1 受理后身份必须立即失效");
        Check(holders.PendingReturnCount() == 0,
              "MT-1 identity retirement settles its pending share return without another frame");
        holders.SealAndTransferResponsibility();
        Check(ResourceHolderOrphanLedger<ModelTemplateTag>::Instance().PendingCountFor(holders.OwnerID()) == 0,
              "MT-1 retired template must not leave orphan responsibility at shutdown");
    }

    // ── MT-2：未注入份额注册表 ⇒ 发行 fail-closed，退休照常 ────────────────
    void TestRetirementWithoutRegistry()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-2 前置：host-backed 注册表必须能初始化"))
            return;

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-2 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        ResourceHolderShare<ModelTemplateTag> share;
        Check(!registry->AcquireModelTemplateShare(handle, share),
              "MT-2 未注入份额注册表时必须拒绝发行（fail-closed）");
        Check(!share.IsValid(), "MT-2 被拒的发行不得交付有效份额");
        Check(!registry->ModelTemplateHasShares(handle),
              "MT-2 未注入注册表时不得声称有份额");

        const void *owner = reinterpret_cast<const void *>(0x1234);
        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, 100, owner),
              "MT-2 未接线份额时退休行为必须与接入前一致");
    }

    // ── MT-3：失效身份不得发行份额 ────────────────────────────────────────
    void TestRejectsDeadIdentity()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-3 前置：host-backed 注册表必须能初始化"))
            return;

        ResourceHolderRegistry<ModelTemplateTag> holders;
        registry->SetModelTemplateHolders(&holders);

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-3 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        const void *owner = reinterpret_cast<const void *>(0x1234);
        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, 100, owner),
              "MT-3 前置：无份额时退休必须受理");

        ResourceHolderShare<ModelTemplateTag> share;
        Check(!registry->AcquireModelTemplateShare(handle, share),
              "MT-3 已退休（不可解析）的身份不得发行份额");
        Check(!share.IsValid(), "MT-3 被拒的发行不得交付有效份额");

        Check(!registry->AcquireModelTemplateShare(ModelTemplateHandle(), share),
              "MT-3 无效身份必须拒绝发行");
    }

    // ── MT-4：`ReleaseID` 不得绕过份额门（fix-model-template-retire）────────
    void TestReleaseIdRespectsShares()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-4 前置：host-backed 注册表必须能初始化"))
            return;

        ResourceHolderRegistry<ModelTemplateTag> holders;
        registry->SetModelTemplateHolders(&holders);

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-4 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        ResourceHolderShare<ModelTemplateTag> share;
        if (!Check(registry->AcquireModelTemplateShare(handle, share),
                   "MT-4 前置：必须能取得份额"))
            return;

        // 有消费者 ⇒ 回滚入口也不得销毁（否则「已发布模板」可被静默拆掉）。
        Check(!registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, tid),
              "MT-4 有在世份额时 ReleaseID 必须拒绝（不得绕过份额门）");
        Check(registry->ResolveModelTemplateID(handle) == tid,
              "MT-4 被拒的回滚不得让身份失效");

        // 无份额（构建失败回滚路径）⇒ 仍可用，行为与接入前一致。
        share.Release();
        Check(registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, tid),
              "MT-4 无份额时 ReleaseID 必须仍可用于构建失败回滚");
    }

    // ── MT-5：解绑后重新绑定必须能再次取得份额（占位必须可撤销）──────────
    void TestRebindAfterLastReturn()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-5 前置：host-backed 注册表必须能初始化"))
            return;

        ResourceHolderRegistry<ModelTemplateTag> holders;
        registry->SetModelTemplateHolders(&holders);

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-5 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        ResourceHolderShare<ModelTemplateTag> first;
        if (!Check(registry->AcquireModelTemplateShare(handle, first), "MT-5 前置：首份份额必须发行"))
            return;

        Check(first.Release() == HolderReleaseStatus::ReleasedLast,
              "MT-5 归还最后一份必须报 ReleasedLast");
        Check(!registry->ModelTemplateHasShares(handle), "MT-5 归还后不得再报有份额");

        // 模板仍活着（退休由调用方驱动）⇒ 必须能重新绑定。
        ResourceHolderShare<ModelTemplateTag> second;
        Check(registry->AcquireModelTemplateShare(handle, second),
              "MT-5 模板仍存活时必须能重新取得份额（无退休意图的占位必须撤销）");
        Check(registry->ModelTemplateShareCount(handle) == 1,
              "MT-5 重新取得后份额数必须为 1");
        Check(second.Release() == HolderReleaseStatus::ReleasedLast,
              "MT-5 第二份归还同样必须可判定");
    }

    // ── MT-6：退休预检必须无副作用，且不替代份额判据 ─────────────────────
    void TestPreflight()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-6 前置：host-backed 注册表必须能初始化"))
            return;

        ResourceHolderRegistry<ModelTemplateTag> holders;
        registry->SetModelTemplateHolders(&holders);

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-6 前置：模板必须登记成功"))
            return;

        Check(scene::ModelTemplateManager::CanRetireModelTemplate(registry, tid),
              "MT-6 有效模板的退休预检必须成功");
        Check(!scene::ModelTemplateManager::CanRetireModelTemplate(registry, kInvalid)
           && !scene::ModelTemplateManager::CanRetireModelTemplate(registry, 9999u),
              "MT-6 无效模板的退休预检必须失败");

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        ResourceHolderShare<ModelTemplateTag> share;
        if (!Check(registry->AcquireModelTemplateShare(handle, share), "MT-6 前置：份额必须发行"))
            return;

        // 预检只看行状态，不看份额 —— 它不能替代份额判据。
        Check(scene::ModelTemplateManager::CanRetireModelTemplate(registry, tid),
              "MT-6 预检不得因有份额而改变结论（份额是另一道门）");

        const void *owner = reinterpret_cast<const void *>(0x1234);
        Check(!scene::ModelTemplateManager::RetireModelTemplate(registry, tid, 100, owner),
              "MT-6 有份额时退休仍必须被拒绝（预检通过不等于可退休）");
        Check(registry->ResolveModelTemplateID(handle) == tid,
              "MT-6 预检与拒绝都必须无副作用（身份仍解析到本行）");
    }

    // ── MT-7：发布态独立于份额（c44b）────────────────────────────────────
    // 缺陷背景：`ReleaseID` 只查「此刻是否有份额」，于是「已发布但恰好没人持份额」
    // 的模板行可以被构建回滚路径当未发布行直接回收，绑定表却还指着它。
    void TestPublishedBlocksReleaseID()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-7 前置：host-backed 注册表必须能初始化"))
            return;

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-7 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);
        const void *owner = reinterpret_cast<const void *>(0x1234);

        Check(!registry->IsModelTemplatePublished(tid),
              "MT-7 新建模板不得自称已发布");

        registry->MarkModelTemplatePublished(tid);
        Check(registry->IsModelTemplatePublished(tid),
              "MT-7 登记绑定后必须处于发布态");
        Check(!registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, tid),
              "MT-7 已发布模板不得用 ReleaseID 回滚（即使当前无份额）");
        Check(registry->ResolveModelTemplateID(handle) == tid,
              "MT-7 被拒的回滚不得让身份失效");

        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, 100, owner),
              "MT-7 已发布模板必须能走退休入口");
        Check(registry->ResolveModelTemplateID(handle) == kInvalid,
              "MT-7 退休受理后身份必须失效");
        Check(!registry->IsModelTemplatePublished(tid),
              "MT-7 身份失效必须同时清掉发布态（行号复用时从干净状态开始）");
    }

    // ── MT-8：受理退休即关闭准入（c44b）──────────────────────────────────
    void TestClosingRejectsNewShares()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-8 前置：host-backed 注册表必须能初始化"))
            return;

        ResourceHolderRegistry<ModelTemplateTag> holders;
        registry->SetModelTemplateHolders(&holders);

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-8 前置：模板必须登记成功"))
            return;

        const ModelTemplateHandle handle = registry->GetModelTemplateHandle(tid);

        registry->MarkModelTemplateClosing(tid);
        Check(registry->IsModelTemplateClosing(tid), "MT-8 受理退休后必须报关闭");

        ResourceHolderShare<ModelTemplateTag> late;
        Check(!registry->AcquireModelTemplateShare(handle, late),
              "MT-8 已受理退休必须拒绝新份额（部分提交中的模板不得再被取用）");
        Check(!late.IsValid(), "MT-8 被拒的发行不得交付有效份额");

        registry->ClearModelTemplateClosing(tid);
        Check(!registry->IsModelTemplateClosing(tid), "MT-8 撤销关闭必须生效（退回未受理）");
        Check(registry->AcquireModelTemplateShare(handle, late),
              "MT-8 撤销关闭后必须能重新取得份额（调用方可恢复重试）");
    }

    // ── MT-9：部分提交的退休由管理侧续做（c44b）────────────────────────────
    void TestPendingRetirementHandoff()
    {
        scene::GraphModuleManager mgr;
        auto *registry = MakeRegistry(mgr);

        if (!Check(registry != nullptr, "MT-9 前置：host-backed 注册表必须能初始化"))
            return;

        const uint32_t tid = MakeTemplate(registry);
        if (!Check(tid != kInvalid, "MT-9 前置：模板必须登记成功"))
            return;

        auto *row = registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
            scene::GlobalSSBOType::ModelTemplatePool, tid);

        if (!Check(row != nullptr && row->part_count == 2u, "MT-9 前置：模板行必须有两个部件"))
            return;

        const uint32_t first = row->part_offset;
        const void *owner = reinterpret_cast<const void *>(0x1234);

        auto *parts = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
        if (!Check(parts != nullptr, "MT-9 前置：部件池必须存在"))
            return;

        // 模拟「第 0 行已提交、第 1 行失败」：已提交前缀不可回滚。
        Check(parts->ReleaseDeferred(first, 100, owner),
              "MT-9 前置：首行必须能进延迟回收");
        Check(registry->HandoffModelTemplateRetire(tid, 100, owner, first, 2, 1),
              "MT-9 待续事务必须能登记");
        Check(registry->PendingModelTemplateRetireCount() == 1,
              "MT-9 交接后必须有一条待续记录");

        Check(registry->PumpPendingModelTemplateRetires() == 1,
              "MT-9 待续事务必须一次续做完成");
        Check(registry->PendingModelTemplateRetireCount() == 0,
              "MT-9 续做完成后待续记录必须清空");
        Check(registry->ResolveModelTemplateID(registry->GetModelTemplateHandle(tid)) == kInvalid,
              "MT-9 续做完成后模板身份必须失效");
        Check(parts->IsPendingRelease(first) && parts->IsPendingRelease(first + 1u),
              "MT-9 两个部件行都必须进入延迟回收（不得只提交前缀）");
    }

    // ── MT-C：源码契约 ────────────────────────────────────────────────────
    void TestSourceContract()
    {
        AnsiString hdr, ctx_cpp, ctx_hdr, table_hdr, table_cpp, builder_cpp;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"), hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_cpp)
                && ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr)
                && ReadSource(OS_TEXT("inc/hgl/ecs/support/material/ModelTemplateMaterialTable.h"), table_hdr)
                && ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateMaterialTable.cpp"), table_cpp)
                && ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateBuilder.cpp"), builder_cpp),
                   "MT-C0 必须能读到模板注册表 / 上下文 / 绑定表源码（cwd = 仓库根）"))
            return;

        // 判据必须早于「受理退休」：一旦 ReleaseDeferred 成功，行就进了延迟回收队列，
        // 再想等消费者归还就得复活已失效的身份 —— 做不到的。
        Check(SegmentContains(hdr, "bool RetireModelTemplateDeferred(",
                              "void SetModelTemplateHolders(",
                              "ModelTemplateHasShares(GetModelTemplateHandle(template_id))"),
              "MT-C1 份额判据必须在退休受理之前");
        Check(SegmentContains(hdr, "bool RetireModelTemplateDeferred(",
                              "void SetModelTemplateHolders(", "pool->ReleaseDeferred(")
           && OrderedBefore(hdr, "ModelTemplateHasShares(GetModelTemplateHandle(template_id))",
                            "InvalidateModelTemplateIdentity(template_id);"),
              "MT-C2 份额判据必须早于身份失效（拒绝必须无副作用）");

        Check(hdr.Contains("ResourceHolderRegistry<ModelTemplateTag> *model_template_holders_"),
              "MT-C3 注册表必须持有份额注册表的非拥有指针");

        // 声明序即寿命序：份额注册表必须比模块成员活得久。
        Check(OrderedBefore(ctx_hdr, "ResourceHolderRegistry<ModelTemplateTag> model_template_holders_;",
                            "::hgl::mtl::MaterialDataBlockRegistry material_data_block_registry_;"),
              "MT-C4 上下文的份额注册表必须先于注册表类成员声明");

        Check(ctx_cpp.Contains("global_ssbo_registry->SetModelTemplateHolders(&model_template_holders_);"),
              "MT-C5 上下文必须把份额注册表接进 SSBO 注册表");

        Check(table_hdr.Contains("ResourceHolderShare<ModelTemplateTag> share;"),
              "MT-C6 模板绑定必须持有消费者份额");

        Check(SegmentContains(table_cpp,
                              "bool ModelTemplateMaterialTable::RegisterBinding(",
                              "bool ModelTemplateMaterialTable::UnregisterBinding(",
                              "AcquireModelTemplateShare("),
              "MT-C7 登记绑定必须取份额（取不到就拒绝登记）");

        // 退休前必须先交份额，否则会被自己的份额挡住。
        Check(TailContains(table_cpp, "bool ModelTemplateMaterialTable::Clear(",
                           "ReleaseTemplateShare(id)"),
              "MT-C8 清表必须在自己退休之前交份额");
        Check(TailContains(builder_cpp, "bool DestroyMultiMaterialModelTemplate(",
                           "ReleaseTemplateShare(template_id)"),
              "MT-C9 销毁模板必须在自己退休之前交份额");
        Check(OrderedBefore(builder_cpp, "table->ReleaseTemplateShare(template_id)",
                            "scene::ModelTemplateManager::RetireModelTemplate("),
              "MT-C10 交份额必须早于退休受理");

        // 管理层也必须自己问一次：它是**唯一**会把部件行先提交出去的地方，
        // 只靠 `RetireModelTemplateDeferred` 的判据会留下「部件行已退休、模板行没退」。
        AnsiString manager_cpp;
        if (!Check(ReadSource(OS_TEXT("src/Scene/vulkan/assets/ModelTemplateManager.cpp"), manager_cpp),
                   "MT-C11 必须能读到模板管理器源码"))
            return;

        Check(OrderedBefore(manager_cpp, "Retirement rejected: invalid template",
                            "ModelTemplateHasShares(registry->GetModelTemplateHandle(template_id))")
           && OrderedBefore(manager_cpp,
                            "ModelTemplateHasShares(registry->GetModelTemplateHandle(template_id))",
                            "parts->ReleaseDeferred(first + p, ready_epoch, owner)"),
              "MT-C12 管理层的份额判据必须早于任何部件行提交（否则退休不可回滚）");

        // 负向：不得装最后归还钩子（模板退休是调用方驱动，装钩子会造出第二条退休轨道）。
        Check(!hdr.Contains("SetLastReturnHook"),
              "MT-C13 模板份额不得装最后归还钩子（退休由调用方驱动）");

        // 负向：模板不得持纹理/几何份额（行里只有行号与代理 id，没有跨资产身份）。
        Check(!hdr.Contains("ResourceHolderRegistry<TextureAssetTag>")
           && !hdr.Contains("ResourceHolderRegistry<GeometryAssetTag>"),
              "MT-C14 模板不得持其它资产的份额（跨资源关系由依赖图表达）");

        // ── fix-model-template-retire ──────────────────────────────────────
        // ① `ReleaseID` 不得绕过份额门（它只承担构建失败回滚）。
        Check(SegmentContains(hdr, "bool ReleaseID(::hgl::scene::GlobalSSBOType type",
                              "const bool accepted = pool->Release(id, ready_epoch);",
                              "ModelTemplateHasShares(GetModelTemplateHandle(id))"),
              "MT-C15 ReleaseID 必须先问份额（已发布模板不得被静默拆掉）");

        // ② 解绑后重新绑定必须能再次取得份额（无退休意图的占位必须撤销）。
        Check(SegmentContains(hdr, "bool AcquireModelTemplateShare(",
                              "bool Write(::hgl::scene::GlobalSSBOType type",
                              "WithdrawPendingReturn(handle)"),
              "MT-C16 发行份额必须先撤销无退休意图的待交接占位");

        // ③ 交份额之前必须有预检 + 「只有我这一份」的判据；失败必须恢复份额。
        Check(OrderedBefore(builder_cpp,
                            "ModelTemplateManager::CanRetireModelTemplate(registry, template_id)",
                            "table->ReleaseTemplateShare(template_id)")
           && OrderedBefore(builder_cpp,
                            "ModelTemplateShareCount(template_handle) > 1",
                            "table->ReleaseTemplateShare(template_id)"),
              "MT-C17 销毁模板必须先预检、再确认没有别的消费者，才交份额");

        Check(TailContains(builder_cpp, "bool DestroyMultiMaterialModelTemplate(",
                           "table->AcquireTemplateShare(template_id)"),
              "MT-C18 退休失败必须恢复本表份额（不得留无保护的绑定）");

        Check(OrderedBefore(table_cpp,
                            "CanRetireModelTemplate(registry, id)",
                            "ReleaseTemplateShare(id)")
           && TailContains(table_cpp, "bool ModelTemplateMaterialTable::Clear(",
                           "AcquireTemplateShare(id)"),
              "MT-C19 清表必须同样先预检/数份额再交份额，失败就地恢复");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestModelTemplateShares"));

    TestSharesBlockRetirement();
    TestRetirementWithoutRegistry();
    TestRejectsDeadIdentity();
    TestReleaseIdRespectsShares();
    TestRebindAfterLastReturn();
    TestPreflight();
    TestPublishedBlocksReleaseID();
    TestClosingRejectsNewShares();
    TestPendingRetirementHandoff();
    TestSourceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestModelTemplateShares: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestModelTemplateShares: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
