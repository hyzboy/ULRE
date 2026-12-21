/**
 * TestModelAssetOwnership —— `ModelAssetRegistry` 代际身份层的**所有权契约**（rh4-model-owner）。
 *
 * ── 被钉死的行为 ────────────────────────────────────────────────────────────
 *
 * 场景句柄表原先只有一个裸 `ValueArray<ModelAsset *> assets`：请求去重靠遍历 URI，
 * 对外发裸指针，清表时无条件 `delete`。这带来三类缺陷：
 *   · 跨帧持有裸指针 ⇒ 清表/重建后 use-after-free；
 *   · 两张表（或表销毁后重建）的身份无法区分 ⇒ 旧句柄静默命中新对象；
 *   · 清表时若有消费方仍借住载荷，无条件 delete 就是借用者手上的 UAF。
 *
 * 现在每条入表资产经两阶段事务登记进**独立注册域**的 `GenerationalSlotMap`，对外只发
 * `ModelAssetHandle` + RAII 借用租约；清表按三态结论分流，被借用扣留的载荷转入保活名单，
 * 由 `DrainDeferredReleases()` 在自然泵点接回并**恰好销毁一次**。
 *
 * ── 三层判定 ────────────────────────────────────────────────────────────────
 *   · MO-1 身份机制在**生产同一个** `GenerationalSlotMap<ModelAssetTag,ModelAsset>`
 *     上验证。`ModelAsset` 构造私有（friend 注册器），载荷一律经公开 `Request()` 取得，
 *     析构是纯 CPU 空操作，不触碰任何 Vulkan API ⇒ 无需真实设备。
 *   · MO-2 注册器公开 API 的 fail-closed / 清表借用推迟 / 跨域失效直接运行期验证。
 *   · MO-3 注册器接线（唯一入表点 / 三态分流 / 失效顺序 / 清域）用源码契约钉死。
 *
 * `ModelAsset` 无析构计数器（纯 CPU、`= default` 析构），故「恰好销毁一次」由
 * 「借用持有期载荷仍可安全读取」+「接回后无在途回收占用」+ Debug CRT 双重释放即 abort
 * 共同保证，并以 MO-3 源码契约钉死单 delete 结构。
 */

#include <hgl/scene/vulkan/assets/ModelAsset.h>
#include "LifecycleTestAccess.h"
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using hgl::scene::ModelAssetRegistryTestAccess;
    using hgl::scene::ModelAsset;
    using hgl::scene::ModelAssetRegistry;

    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestModelAssetOwnership 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    using ModelSlotMap = GenerationalSlotMap<ModelAssetTag,ModelAsset>;
    using ModelTx      = ResourceRegistryTransaction<ModelAssetTag,ModelAsset>;
    using ModelBorrow  = ResourceBorrow<ModelAssetTag,ModelAsset>;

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

    /// 与生产 `RegisterAsset` 同一套两阶段登记：失败不留半登记。
    ModelAssetHandle RegisterModel(ModelSlotMap &map, ModelAsset *asset)
    {
        ModelTx tx;

        if (tx.PrepareUnnamed(map, asset) != RegistryPrepareResult::Ok)
            return ModelAssetHandle();

        return tx.Commit();
    }

    // ── MO-1：身份机制（生产同一槽表 + 真实载荷）─────────────────────────────

    void TestModelIdentityBorrow()
    {
        ModelAssetRegistry registry;
        ModelSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelAsset)));

        ModelAsset *a = registry.Request("pack(res):MO/A.model");
        ModelAsset *b = registry.Request("pack(res):MO/B.model");

        if (!Check(a != nullptr && b != nullptr, "MO-1 前置：两条资产都必须经 Request 入表"))
            return;

        const ModelAssetHandle ha = RegisterModel(map, a);
        const ModelAssetHandle hb = RegisterModel(map, b);

        Check(ha.IsValid(), "MO-1 登记必须给出有效身份");
        Check(hb.IsValid(), "MO-1 第二条登记必须给出有效身份");
        Check(ha != hb, "MO-1 两个资产的身份必须互不相同");
        Check(map.PeekForDiagnostics(ha) == a, "MO-1 身份必须解析到登记的那个对象");
        Check(map.FindHandle(a) == ha, "MO-1 反查必须给出同一身份");
        Check(map.GetStats().live_count == 2, "MO-1 两条登记后存活数应为 2");

        {
            ModelBorrow borrow = ModelBorrow::Borrow(map, ha);
            Check(borrow.Get() == a, "MO-1 借用必须拿到载荷");

            ModelAsset *handed = nullptr;
            Check(map.ReleaseSlot(ha, handed) == ModelSlotMap::ReleaseResult::DeferredUses,
                  "MO-1 有借用在手时物理交还必须推迟");
            Check(handed == nullptr, "MO-1 推迟时不得交出载荷");
            Check(!map.IsAlive(ha), "MO-1 推迟不等于仍可解析：身份必须立刻失效");
            Check(map.PeekForDiagnostics(ha) == nullptr, "MO-1 失效后新的解析必须失败");
            Check(borrow.Get() == a, "MO-1 已借出的载荷在归还前仍然安全");
            Check(borrow->GetURI() == AnsiString("pack(res):MO/A.model"),
                  "MO-1 借用持有期载荷必须仍可安全读取（不得提前销毁）");
        }

        Check(map.IsAlive(hb), "MO-1 释放一条不得波及另一条");
        Check(map.FindHandle(a).IsValid() == false, "MO-1 已失效资产不得再被反查出身份");

        // 全表失效必须先于销毁：这是 Clear() 顺序契约在身份表侧的等价判定。
        map.InvalidateAll();
        Check(!map.IsAlive(hb), "MO-1 InvalidateAll 必须让剩余身份全部失效");
        Check(map.FindHandle(b).IsValid() == false, "MO-1 全表失效后反查必须为空");
        Check(map.GetStats().live_count == 0, "MO-1 全表失效后存活数应归零");
    }

    void TestModelIdentityGeneration()
    {
        ModelAssetRegistry registry;
        ModelSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelAsset)));

        ModelAsset *first = registry.Request("pack(res):MO/first.model");
        if (!Check(first != nullptr, "MO-1 前置：首条资产必须入表"))
            return;

        const ModelAssetHandle old_handle = RegisterModel(map, first);
        Check(old_handle.IsValid(), "MO-1 前置：首条登记必须成功");

        ModelAsset *handed = nullptr;
        Check(map.ReleaseSlot(old_handle, handed) == ModelSlotMap::ReleaseResult::Released,
              "MO-1 无借用时必须立即交出载荷");
        Check(handed == first, "MO-1 交出的必须是登记的那个对象");

        // 同址重建：槽位可以复用，但代际必须换 —— 否则旧句柄会静默命中新对象。
        ModelAsset *rebuilt = registry.Request("pack(res):MO/rebuilt.model");
        if (!Check(rebuilt != nullptr, "MO-1 前置：重建资产必须入表"))
            return;

        const ModelAssetHandle new_handle = RegisterModel(map, rebuilt);

        Check(new_handle.IsValid(), "MO-1 重建登记必须成功");
        Check(new_handle.Index() == old_handle.Index(), "MO-1 释放后的槽位应被复用");
        Check(new_handle.Generation() != old_handle.Generation(), "MO-1 槽位复用必须换代");
        Check(map.PeekForDiagnostics(old_handle) == nullptr, "MO-1 旧代际句柄不得命中重建对象");
        Check(map.PeekForDiagnostics(new_handle) == rebuilt, "MO-1 新身份必须解析到重建对象");

        // 失败回滚：取消预留后不得留下任何身份或存活计数。
        const uint64 live_before = map.GetStats().live_count;
        ModelAsset *rolled_back = registry.Request("pack(res):MO/rolled.model");
        if (!Check(rolled_back != nullptr, "MO-1 前置：回滚探针资产必须入表"))
            return;
        {
            ModelTx tx;
            Check(tx.PrepareUnnamed(map, rolled_back) == RegistryPrepareResult::Ok,
                  "MO-1 预留本身应成功");
            tx.Abort();
        }
        Check(map.GetStats().live_count == live_before, "MO-1 取消预留不得留下存活身份");
        Check(map.FindHandle(rolled_back).IsValid() == false, "MO-1 取消预留不得留下可反查的身份");
    }

    // ── MO-2：注册器公开 API fail-closed / 跨域 / 清表借用推迟 ────────────────

    void TestModelRegistryFailClosed()
    {
        ModelAssetRegistry registry;

        Check(registry.HandleOf(nullptr).IsValid() == false, "MO-2 空资产反查必须给出无效句柄");
        Check(!registry.IsModelAssetHandleAlive(ModelAssetHandle()), "MO-2 空句柄必须解析失败");
        Check(registry.BorrowModelAsset(ModelAssetHandle()).Get() == nullptr, "MO-2 空句柄借用必须失败");
        Check(registry.GetHandleStats().live_count == 0, "MO-2 未登记任何资产时存活数应为 0");

        // 未经本表入表的对象（另一张表的资产）不得在本表有身份。
        ModelAssetRegistry other;
        ModelAsset *outsider = other.Request("pack(res):MO/outsider.model");
        if (!Check(outsider != nullptr, "MO-2 前置：另一张表必须能入表"))
            return;
        Check(registry.HandleOf(outsider).IsValid() == false,
              "MO-2 未经本表 RegisterAsset 入表的对象不得有身份");

        // 清域走准入：空域无占用 ⇒ 放行；此后任何借用都确定失败。
        ModelAssetRegistry::HandleSlotMap::CloseBlockers blockers;
        Check(registry.CloseHandles(nullptr, &blockers) == ModelAssetRegistry::HandleSlotMap::CloseResult::Closed,
              "MO-2 空域清域必须准入通过");
        Check(!registry.IsModelAssetHandleAlive(ModelAssetHandle()), "MO-2 清域后句柄仍须解析失败");
        Check(registry.CloseHandles() == ModelAssetRegistry::HandleSlotMap::CloseResult::AlreadyClosed,
              "MO-2 清域必须幂等");

        // 两张表是两个独立注册域：一张清域不得影响另一张。
        ModelAssetRegistry another;
        Check(another.GetHandleStats().live_count == 0, "MO-2 新表起始存活数应为 0");
        Check(another.CloseHandles() == ModelAssetRegistry::HandleSlotMap::CloseResult::Closed,
              "MO-2 另一张表必须能独立清域");
    }

    void TestModelCrossDomainAndRebuild()
    {
        // 跨表：同一 URI 在两张表里是两个独立身份，旧表句柄不得在新表解析。
        ModelAssetRegistry r1;
        ModelAssetRegistry r2;
        ModelAsset *a1 = r1.Request("pack(res):MO/shared.model");
        ModelAsset *a2 = r2.Request("pack(res):MO/shared.model");
        if (!Check(a1 != nullptr && a2 != nullptr, "MO-2 前置：两张表都必须能入表"))
            return;

        const ModelAssetHandle h1 = r1.HandleOf(a1);
        const ModelAssetHandle h2 = r2.HandleOf(a2);
        Check(h1.IsValid() && h2.IsValid(), "MO-2 两张表各自给出有效身份");
        Check(h1 != h2, "MO-2 独立注册域 ⇒ 同 URI 身份必须互不相同");
        Check(!r2.IsModelAssetHandleAlive(h1), "MO-2 跨表旧句柄必须解析失败");
        Check(r2.BorrowModelAsset(h1).Get() == nullptr, "MO-2 跨表借用必须失败");
        Check(r1.BorrowModelAsset(h1).Get() == a1, "MO-2 本表借用必须命中本表载荷");

        // 重建：表销毁后域关闭，旧句柄在新表确定失效。
        ModelAssetHandle old_handle;
        {
            ModelAssetRegistry temp;
            ModelAsset *a = temp.Request("pack(res):MO/rebuild.model");
            if (!Check(a != nullptr, "MO-2 前置：临时表必须能入表"))
                return;
            old_handle = temp.HandleOf(a);
            Check(old_handle.IsValid(), "MO-2 临时表身份必须有效");
        }   // temp 析构 ⇒ CloseDomain

        ModelAssetRegistry fresh;
        Check(!fresh.IsModelAssetHandleAlive(old_handle), "MO-2 重建后旧句柄必须失效");
        Check(fresh.BorrowModelAsset(old_handle).Get() == nullptr, "MO-2 重建后旧句柄借用必须失败");
    }

    void TestModelClearBorrowDeferral()
    {
        ModelAssetRegistry registry;

        ModelAsset *borrowed = registry.Request("pack(res):MO/clear-borrowed.model");
        ModelAsset *free     = registry.Request("pack(res):MO/clear-free.model");
        if (!Check(borrowed != nullptr && free != nullptr, "MO-2 前置：两条资产都必须成功入表"))
            return;

        const ModelAssetHandle handle_borrowed = registry.HandleOf(borrowed);
        const ModelAssetHandle handle_free     = registry.HandleOf(free);
        Check(handle_borrowed.IsValid() && handle_free.IsValid(), "MO-2 前置：两条身份必须有效");

        {
            ModelAssetRegistry::ModelAssetBorrow borrow = registry.BorrowModelAsset(handle_borrowed);
            Check(borrow.Get() == borrowed, "MO-2 借用必须拿到载荷");

            ModelAssetRegistryTestAccess::Clear(registry);

            Check(registry.GetCount() == 0, "MO-2 Clear 后 assets 必须清空");
            Check(!registry.IsModelAssetHandleAlive(handle_borrowed), "MO-2 Clear 必须让被借用身份失效");
            Check(!registry.IsModelAssetHandleAlive(handle_free), "MO-2 Clear 必须让未借用身份失效");
            Check(registry.HandleOf(borrowed).IsValid() == false, "MO-2 Clear 后被借用资产不得再被反查");

            // 被借用扣留的载荷在 Clear 后仍安全（无借用的那条已当场销毁，不得再触碰）。
            Check(borrow.Get() == borrowed, "MO-2 被借用扣留的载荷指针在 Clear 后不变");
            Check(borrow->GetURI() == AnsiString("pack(res):MO/clear-borrowed.model"),
                  "MO-2 借用持有期载荷必须仍可安全读取（Clear 不得提前销毁 ⇒ 否则 UAF）");
        }   // 借用归还 ⇒ 载荷进入 pending_released

        // 自然泵点：接回扣留载荷并恰好销毁一次。
        ModelAsset *pump = registry.Request("pack(res):MO/pump.model");
        Check(pump != nullptr, "MO-2 泵点 Request 必须成功");

        // 接回完成 ⇒ 无在途回收占用、无未归还借用（载荷已恰好销毁一次的正面判据）。
        ModelAssetRegistry::HandleSlotMap::CloseBlockers blockers;
        registry.SampleHandleOccupancy(blockers);
        Check(blockers.pending_release_tasks == 0, "MO-2 接回后不得有在途回收任务（载荷已恰好销毁一次）");
        Check(blockers.borrow_slots == 0, "MO-2 借用必须已全部归还");
        Check(!blockers.Any(), "MO-2 接回后不得残留任何关闭占用");

        // 再泵一次不得二次销毁（幂等）：占用仍为零。
        registry.Request("pack(res):MO/pump2.model");
        registry.SampleHandleOccupancy(blockers);
        Check(blockers.pending_release_tasks == 0, "MO-2 二次泵不得产生新的在途回收（不得二次销毁）");
    }

    void TestModelRegisterRollback()
    {
        ModelAssetRegistry registry;

        // 空指针登记必须 fail-closed，不留半登记。
        Check(hgl::scene::ModelAssetRegistryTestAccess::RegisterOwned(registry,nullptr) == false, "MO-2 空资产登记必须失败");
        Check(registry.GetHandleStats().live_count == 0, "MO-2 失败登记不得留下存活身份");
        Check(registry.GetCount() == 0, "MO-2 失败登记不得入表");

        // 正常登记后反查/借用一致；清表后身份确定失效。
        ModelAsset *a = registry.Request("pack(res):MO/rollback.model");
        if (!Check(a != nullptr, "MO-2 前置：资产必须入表"))
            return;
        const ModelAssetHandle h = registry.HandleOf(a);
        Check(h.IsValid(), "MO-2 入表资产必须有身份");
        Check(registry.GetHandleStats().live_count == 1, "MO-2 一条入表后存活数应为 1");

        ModelAssetRegistryTestAccess::Clear(registry);
        Check(registry.GetHandleStats().live_count == 0, "MO-2 Clear 后存活数应归零");
        Check(!registry.IsModelAssetHandleAlive(h), "MO-2 Clear 后身份必须失效");
        Check(registry.BorrowModelAsset(h).Get() == nullptr, "MO-2 Clear 后借用必须失败");
    }

    // ── MO-3：接线源码契约 ──────────────────────────────────────────────────

    void TestModelOwnerSourceContract()
    {
        AnsiString hdr, cpp;

        if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/ModelAsset.h"), hdr)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/ModelAsset.cpp"), cpp))
        {
            Check(false, "MO-3 源码契约：必须能读到注册器头文件与实现");
            return;
        }

        Check(CountOccurrences(hdr, "GenerationalSlotMap<ModelAssetTag,ModelAsset> slot_map") == 1,
              "MO-3 注册器必须持有唯一一张场景身份表");
        Check(CountOccurrences(hdr, "PeekForDiagnostics") == 0,
              "MO-3 注册器不得新开无租约裸指针解析入口");
        Check(CountOccurrences(hdr, "bool RegisterOwnedAsset(ModelAsset *asset)") == 1,
              "MO-3 受控登记入口仍然存在（失败所有权仍在调用方）");
        // G-3：入口本身保留（表外载荷合法缺口），但对业务层关闭 —— 只对测试访问器开放。
        {
            const char *decl = strstr(hdr.c_str(), "bool RegisterOwnedAsset(ModelAsset *asset)");
            const char *peer = decl ? strstr(hdr.c_str(), "friend struct ModelAssetRegistryTestAccess;") : nullptr;
            const char *priv = nullptr;

            for (const char *p = hdr.c_str(); p && (!decl || p < decl); p = strstr(p + 1, "private:"))
                priv = p;

            Check(decl != nullptr && peer != nullptr && priv != nullptr,
                  "MO-3 受控登记入口已收为 private，只对 ModelAssetRegistryTestAccess 开放");
        }

        // 唯一入表点：assets.Add 只允许出现在 RegisterAsset 内，且走两阶段事务 + 先备容量。
        // 前导空格把所有权表入表与保活名单 `deferred_assets.Add(asset)` 区分开
        // （后者以 `_` 紧邻 assets，不含「空格 + assets.Add」）。
        Check(CountOccurrences(cpp, " assets.Add(asset)") == 1,
              "MO-3 assets 入表只允许出现在唯一入表点里");
        Check(SegmentContains(cpp, "bool ModelAssetRegistry::RegisterAsset",
                              "void ModelAssetRegistry::DrainDeferredReleases",
                              "assets.Add(asset)"),
              "MO-3 那一次入表必须落在 RegisterAsset 内");
        Check(SegmentContains(cpp, "bool ModelAssetRegistry::RegisterAsset",
                              "void ModelAssetRegistry::DrainDeferredReleases",
                              "PrepareUnnamed(slot_map,asset)"),
              "MO-3 入表点必须走两阶段登记事务");
        Check(SegmentContains(cpp, "bool ModelAssetRegistry::RegisterAsset",
                              "void ModelAssetRegistry::DrainDeferredReleases",
                              "assets.Reserve(assets.GetCount() + 1)"),
              "MO-3 提交前必须先备齐容器容量");

        // 创建入口经唯一入表点，失败自行销毁（不留半登记）；开头有自然泵点。
        Check(SegmentContains(cpp, "ModelAsset *ModelAssetRegistry::Request(const AnsiString &uri)",
                              "int ModelAssetRegistry::GetPendingCount",
                              "if (!RegisterAsset(asset))"),
              "MO-3 Request 必须经唯一入表点");
        Check(SegmentContains(cpp, "ModelAsset *ModelAssetRegistry::Request(const AnsiString &uri)",
                              "int ModelAssetRegistry::GetPendingCount",
                              "delete asset"),
              "MO-3 Request 登记失败必须自行销毁（所有权仍在调用方）");
        Check(SegmentContains(cpp, "ModelAsset *ModelAssetRegistry::Request(const AnsiString &uri)",
                              "int ModelAssetRegistry::GetPendingCount",
                              "DrainDeferredReleases();"),
              "MO-3 Request 开头必须有自然泵点");

        // 接回：TakePendingReleased + 从保活名单认领 + 恰好销毁一次。
        Check(SegmentContains(cpp, "void ModelAssetRegistry::DrainDeferredReleases()",
                              "ModelAsset *ModelAssetRegistry::Request",
                              "slot_map.TakePendingReleased(handed_back);"),
              "MO-3 接回必须用 TakePendingReleased");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::DrainDeferredReleases()",
                              "ModelAsset *ModelAssetRegistry::Request",
                              "deferred_assets.Remove(asset)"),
              "MO-3 接回必须从保活名单认领（唯一所有者）");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::DrainDeferredReleases()",
                              "ModelAsset *ModelAssetRegistry::Request",
                              "delete asset"),
              "MO-3 接回后必须销毁载荷");

        // Clear：逐条三态分流，失效先于销毁，未交还转入保活，兜底 InvalidateAll + 泵。
        Check(SegmentContains(cpp, "void ModelAssetRegistry::Clear()",
                              "void SetDefaultModelAssetRegistry",
                              "slot_map.ReleaseSlot(handle,handed_back)"),
              "MO-3 Clear 必须逐条走 ReleaseSlot 取三态结论（InvalidateAll 分不出哪条被扣留）");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::Clear()",
                              "void SetDefaultModelAssetRegistry",
                              "hgl::SlotReleaseResult::Released == identity"),
              "MO-3 Clear 必须按 Released 结论分流");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::Clear()",
                              "void SetDefaultModelAssetRegistry",
                              "deferred_assets.Add(asset)"),
              "MO-3 载荷未交还的资产必须转入保活名单，绝不在借用持有期 delete");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::Clear()",
                              "assets.Clear();",
                              "slot_map.ReleaseSlot(handle,handed_back)"),
              "MO-3 Clear 的身份失效必须先于 assets.Clear / delete");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::Clear()",
                              "void SetDefaultModelAssetRegistry",
                              "slot_map.InvalidateAll();"),
              "MO-3 Clear 必须兜底让全部身份失效");
        Check(SegmentContains(cpp, "void ModelAssetRegistry::Clear()",
                              "void SetDefaultModelAssetRegistry",
                              "DrainDeferredReleases();"),
              "MO-3 Clear 末尾必须接回已归还的扣留载荷");

        // 域绑定与清域：构造绑定独立域，析构关闭域。
        Check(SegmentContains(cpp, "ModelAssetRegistry::ModelAssetRegistry()",
                              "ModelAssetRegistry::~ModelAssetRegistry()",
                              "ResourceDomainDesc::CpuOnly(ResourceKind::ModelAsset)"),
              "MO-3 构造必须按 ModelAsset 类型分配独立注册域");
        Check(SegmentContains(cpp, "ModelAssetRegistry::ModelAssetRegistry()",
                              "ModelAssetRegistry::~ModelAssetRegistry()",
                              "slot_map.BindDomain("),
              "MO-3 构造必须绑定注册域");
        Check(SegmentContains(cpp, "ModelAssetRegistry::~ModelAssetRegistry()",
                              "ModelAsset *ModelAssetRegistry::FindByURI",
                              "slot_map.CloseDomain();"),
              "MO-3 析构必须关闭注册域");
        Check(SegmentContains(cpp, "ModelAssetRegistry::~ModelAssetRegistry()",
                              "ModelAsset *ModelAssetRegistry::FindByURI",
                              "Clear();"),
              "MO-3 析构必须先 Clear 再关域");
    }

    // ── RL：遥测发布者必须随槽表一起注销（生命周期）──────────────────────
    //
    // `ModelAssetRegistry` 是唯一走「无 owner」兼容入口的生产发布者
    // （`Publish(slot_map, sizeof(ModelAsset))`）。槽表随注册表析构，若账本里仍留着
    // 它的地址，下一次帧边界 `RefreshAll()` 就会按旧地址重读已释放的内存。
    // 这里反复创建/销毁，验证：登记 → 注销 → 再刷新，且发布者表不被耗尽。
    void TestTelemetryPublisherLifetime()
    {
        auto &ledger = GetResourceTelemetryLedger();

        ledger.RefreshAll();
        const int    baseline          = ledger.GetPublisherCount();
        const uint64 baseline_rejected = ledger.GetPublishRejected();

        for (int i = 0; i < 100; ++i)
        {
            {
                ModelAssetRegistry registry;
                const AnsiString   uri = AnsiString("test://telemetry/") + AnsiString::numberOf(i);

                Check(registry.Request(uri) != nullptr, "RL 前置：场景句柄必须登记成功");
                Check(baseline + 1 == ledger.GetPublisherCount(),
                      "RL 登记后账本必须多一个发布者");
            }

            if (ledger.GetPublisherCount() != baseline)
            {
                // 残留发布者指向已释放的槽表：继续 RefreshAll 就是解引用悬垂地址。
                Check(false, "RL 注册表销毁后发布者必须注销（不得残留）");
                break;
            }
        }

        const int leaked = ledger.GetPublisherCount() - baseline;

        Check(0 == leaked, "RL 全部销毁后不得残留发布者");
        Check(baseline_rejected == ledger.GetPublishRejected(),
              "RL 反复创建销毁不得耗尽发布者表");

        // 有残留发布者时不得再刷新：它的槽表已经释放，重读就是解引用悬垂地址。
        if (0 == leaked)
            ledger.RefreshAll();

        Check(baseline == ledger.GetRefreshablePublisherCount(),
              "RL 帧边界不得再重读已销毁的槽表");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestModelAssetOwnership"));

    TestModelIdentityBorrow();
    TestModelIdentityGeneration();
    TestModelRegistryFailClosed();
    TestModelCrossDomainAndRebuild();
    TestModelClearBorrowDeferral();
    TestModelRegisterRollback();
    TestModelOwnerSourceContract();
    TestTelemetryPublisherLifetime();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestModelAssetOwnership: %d 项全部通过 ===", g_passed);
    }
    else
    {
        GLogError(u8"=== TestModelAssetOwnership: %d 项通过，%d 项失败 ===", g_passed, g_failed);
    }

    return (g_failed == 0) ? 0 : 1;
}