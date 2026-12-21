/**
 * TestMaterialDataBlockLifecycle —— c42-material-data：数据块的**身份级退休**与消费者份额。
 *
 * ── 接入前缺什么 ────────────────────────────────────────────────────────────
 *
 * `MaterialDataBlockRegistry` 只有 `ManagedArray` + 裸观察指针：
 *   · 同一地址重建的块与旧观察者无法区分（ABA）；
 *   · 唯一的淘汰出口是 `Clear()`（整表），没有「淘汰一份」；
 *   · 没有任何东西能回答「还有消费者在用它」。
 *
 * 本步补的三件事（与 `TextureAssetTable` / `MaterialRecipeRegistry` 同一形状）：
 *   · `GenerationalSlotMap<MaterialDataTag, …>`：跨帧持有的是身份；
 *   · `ResourceRetireBook<MaterialDataTag>`：单块退休的准入权威；
 *   · `ResourceHolderRegistry<MaterialDataTag>`：消费者份额 + 最后归还钩子。
 *
 * ── 刻意**没有**做的事 ─────────────────────────────────────────────────────
 *
 * 数据块与纹理 / 配方之间**没有**份额关系。数据块只拥有自己那段 SSBO 行区间，
 * 不引用任何别的资产身份；给它加反向份额会把「行区间何时可回收」绑到无关资源
 * 的寿命上，破坏 `MaterialDataRowRetireEpoch` 的有界退休。
 *
 * 运行：`TestMaterialDataBlockLifecycle`（仓库根），退出码 0 = 全部通过。
 */

#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/vulkan/assets/MaterialDataBlockObject.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceHolderRights.h>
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
    using namespace hgl::mtl;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[MDL] 失败: %s", what);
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

    /// 从 `begin_needle` 起到**文件结尾**内判断先后（用于最后一个成员函数）。
    bool TailOrdered(const AnsiString &src, const char *begin_needle,
                     const char *first, const char *second)
    {
        const char *begin = std::strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *a = std::strstr(begin, first);
        if (!a)
            return false;

        const char *b = std::strstr(begin, second);
        return b && a < b;
    }

    /// 两行最小合法数据块（无 GPU 也能停在 `Parsed`）
    constexpr char kBlock[] =
        "schema = 1\n"
        "name = \"mdl_base\"\n"
        "target = \"PBRSurface\"\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.0, 0.0, 0.0, 1.0]\n"
        "metallic = 0.0\n"
        "roughness = 0.05\n"
        "\n"
        "[[rows]]\n"
        "base_color = [1.0, 1.0, 1.0, 1.0]\n"
        "metallic = 1.0\n"
        "roughness = 1.0\n";

    /// 注册一份块并交付身份
    bool RegisterBlock(MaterialDataBlockRegistry &registry, MaterialDataHandle &out_handle,
                       const os_char *label = OS_TEXT("mdl-test.material_data.toml"),
                       const char *name = "mdl_base")
    {
        MaterialDataBlockAsset *asset = registry.RegisterFromToml(
            label, kBlock, static_cast<int>(std::strlen(kBlock)));

        if (!asset)
            return false;

        out_handle = registry.HandleOf(asset);
        return out_handle.IsValid();
    }

    // ── MDL-1：身份出入口必须自洽 ──────────────────────────────────────────
    void TestIdentityRoundTrip()
    {
        MaterialDataBlockRegistry registry;

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-1 前置：数据块必须注册成功"))
            return;

        Check(handle.IsValid(), "MDL-1 注册后必须交付有效身份");
        Check(registry.IsHandleAlive(handle), "MDL-1 在世身份必须报存活");
        Check(registry.Resolve(handle) != nullptr, "MDL-1 在世身份必须可解析");
        Check(registry.HandleOf(registry.Resolve(handle)) == handle,
              "MDL-1 身份与载荷必须一一对应（往返稳定）");

        Check(registry.HandleAt(0) == handle, "MDL-1 按下标取必须命中同一身份");
        Check(!registry.HandleAt(1).IsValid(), "MDL-1 越界下标必须交付无效身份");
        Check(!registry.HandleAt(-1).IsValid(), "MDL-1 负下标必须交付无效身份");

        Check(registry.FindHandleByName("mdl_base") == handle,
              "MDL-1 句柄版按名字查必须命中");
        Check(!registry.FindHandleByName("mdl_absent").IsValid(),
              "MDL-1 未注册的名字必须交付无效身份");

        ValueArray<MaterialDataHandle> handles;
        Check(registry.SnapshotHandles(handles) == 1, "MDL-1 快照必须交付全部身份");
        Check(handles.GetCount() == 1 && handles[0] == handle,
              "MDL-1 快照内容必须就是该身份");

        // 无效身份一律 fail-closed。
        Check(registry.Resolve(MaterialDataHandle()) == nullptr,
              "MDL-1 无效身份必须解析失败");
        Check(!registry.IsHandleAlive(MaterialDataHandle()),
              "MDL-1 无效身份不得报存活");
        Check(!registry.HandleOf(nullptr).IsValid(),
              "MDL-1 空载荷必须交付无效身份");
    }

    // ── MDL-2：有在世份额 ⇒ 退休必须等待 ───────────────────────────────────
    void TestSharesBlockRetirement()
    {
        MaterialDataBlockRegistry registry;
        ResourceHolderRegistry<MaterialDataTag> holders;

        registry.SetHolders(&holders);

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-2 前置：数据块必须注册成功"))
            return;

        ResourceHolderShare<MaterialDataTag> share;

        if (!Check(registry.AcquireShare(handle, share), "MDL-2 必须能取得份额"))
            return;

        Check(registry.HasShares(handle), "MDL-2 有份额时 HasShares 必须为真");
        Check(holders.LiveShareCount() == 1, "MDL-2 前置：在世份额必须为 1");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MDL-2 退休请求必须被受理（受理只关准入，不等于已销毁）");

        // 受理后准入必须立刻关闭：新份额被拒，这是份额机制的核心保护。
        ResourceHolderShare<MaterialDataTag> late_share;
        Check(!registry.AcquireShare(handle, late_share),
              "MDL-2 受理后不得再发行新份额");
        Check(!late_share.IsValid(), "MDL-2 被拒的发行不得交付有效份额");

        Check(registry.IsClosing(handle), "MDL-2 受理后身份必须处于 Closing");
        Check(registry.PumpRetirement() == 0,
              "MDL-2 仍有在世份额时泵动不得退休");
        Check(registry.Resolve(handle) != nullptr,
              "MDL-2 等待期间资产必须仍可解析（不得提前失效）");
        Check(registry.GetCount() == 1, "MDL-2 等待期间表项数不得变化");

        // 最后一份归还 ⇒ 钩子重新受理（已 Closing 时直接确认）⇒ 下一次泵动退休。
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "MDL-2 归还最后一份必须可判定");
        Check(registry.PumpRetirement() == 1,
              "MDL-2 份额归零后泵动必须真正退休");

        Check(registry.Resolve(handle) == nullptr, "MDL-2 退休后身份必须解析失败");
        Check(registry.GetCount() == 0, "MDL-2 退休后表项必须摘除");
        Check(registry.PendingRetirementCount() == 0,
              "MDL-2 退休后不得残留待退休记录");
        Check(holders.LiveShareCount() == 0, "MDL-2 退休后在世份额必须归零");
    }

    // ── MDL-3：无份额 ⇒ 一次泵动即退休 ─────────────────────────────────────
    void TestRetirementWithoutShares()
    {
        MaterialDataBlockRegistry registry;
        ResourceHolderRegistry<MaterialDataTag> holders;

        registry.SetHolders(&holders);

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-3 前置：数据块必须注册成功"))
            return;

        Check(!registry.HasShares(handle), "MDL-3 未发行份额时 HasShares 必须为假");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MDL-3 退休请求必须被受理");
        Check(registry.PumpRetirement() == 1, "MDL-3 无份额时泵动必须一次退休到位");
        Check(registry.Resolve(handle) == nullptr, "MDL-3 退休后身份必须解析失败");
        Check(registry.GetCount() == 0, "MDL-3 退休后表项必须摘除");

        ValueArray<MaterialDataHandle> handles;
        Check(registry.SnapshotHandles(handles) == 0, "MDL-3 退休后快照必须为空");

        // 幂等：重复泵动不得重复退休。
        Check(registry.PumpRetirement() == 0, "MDL-3 重复泵动不得再退休任何记录");
    }

    // ── MDL-4：未注入份额注册表时，退休走同一条路（份额门自动放行）────────
    void TestRetirementWithoutRegistry()
    {
        MaterialDataBlockRegistry registry;

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-4 前置：数据块必须注册成功"))
            return;

        ResourceHolderShare<MaterialDataTag> share;
        Check(!registry.AcquireShare(handle, share),
              "MDL-4 未注入份额注册表时必须拒绝发行（fail-closed）");
        Check(!share.IsValid(), "MDL-4 被拒的发行不得交付有效份额");
        Check(!registry.HasShares(handle),
              "MDL-4 未注入注册表时 HasShares 必须为假（不声称有证据）");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MDL-4 退休请求必须被受理");
        Check(registry.PumpRetirement() == 1, "MDL-4 泵动必须退休");
    }

    // ── MDL-5：借用期内退休 ⇒ 身份立刻失效，载荷推迟到归还 ─────────────────
    void TestBorrowDefersPayload()
    {
        MaterialDataBlockRegistry registry;
        ResourceHolderRegistry<MaterialDataTag> holders;

        registry.SetHolders(&holders);

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-5 前置：数据块必须注册成功"))
            return;

        MaterialDataBlockAsset *const original = registry.Resolve(handle);
        if (!Check(original != nullptr, "MDL-5 前置：载荷必须可解析"))
            return;

        {
            auto borrow = registry.Borrow(handle);

            if (!Check(borrow.IsValid(), "MDL-5 借用必须交付载荷"))
                return;

            Check(borrow.Get() == original, "MDL-5 借用必须交付同一载荷");

            Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
                  "MDL-5 借用期内退休请求必须被受理");
            Check(registry.PumpRetirement() == 1,
                  "MDL-5 借用不得阻止身份退役（载荷由槽表扣留）");

            Check(registry.Resolve(handle) == nullptr,
                  "MDL-5 退役后身份必须立刻解析失败（不等借用归还）");
            Check(borrow.Get() == original,
                  "MDL-5 退役后借用仍必须看到原载荷（不得悬空）");

            // 归还：责任清空，载荷由槽表收割。
        }

        Check(registry.Resolve(handle) == nullptr, "MDL-5 借用归还后身份仍必须解析失败");
        Check(registry.GetCount() == 0, "MDL-5 借用归还后表项必须为空");
        Check(registry.GetRetainedCount() == 0,
              "MDL-5 正常退役不得计入残留（残留只用于关闭拒绝）");
    }

    // ── MDL-6：Clear() 之后份额必须失效，且在世计数归零（不得泄漏容量）─────
    void TestClearInvalidatesShares()
    {
        MaterialDataBlockRegistry registry;
        ResourceHolderRegistry<MaterialDataTag> holders;

        registry.SetHolders(&holders);

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-6 前置：数据块必须注册成功"))
            return;

        ResourceHolderShare<MaterialDataTag> share;

        if (!Check(registry.AcquireShare(handle, share), "MDL-6 必须能取得份额"))
            return;

        Check(holders.LiveShareCount() == 1, "MDL-6 前置：在世份额必须为 1");

        // R2-b：整体清理与单条退休共用同一份额门 —— 持份额时 Clear 必须被拒绝，
        // 且一个字节都不动。
        Check(!MaterialDataBlockRegistryTestAccess::Clear(registry), "MDL-6 持份额时 Clear 必须被拒绝");
        Check(registry.Resolve(handle) != nullptr, "MDL-6 拒绝后身份必须仍可解析");
        Check(registry.GetCount() == 1, "MDL-6 拒绝后表项必须保留");
        Check(holders.HasAny(handle), "MDL-6 拒绝后份额记录不得被作废");

        share.Release();

        Check(holders.LiveShareCount() == 0, "MDL-6 归还后份额必须归零");

        Check(MaterialDataBlockRegistryTestAccess::Clear(registry), "MDL-6 归还后 Clear 必须被受理");
        Check(registry.Resolve(handle) == nullptr, "MDL-6 Clear 后身份必须解析失败");
        Check(registry.GetCount() == 0, "MDL-6 Clear 后表项必须为空");
        Check(!holders.HasAny(handle),
              "MDL-6 Clear 后份额记录必须已被作废（不得等到容量耗尽）");
        Check(holders.LiveShareCount() == 0,
              "MDL-6 Clear 后作废份额必须使在世计数归零");
        Check(!registry.HasShares(handle), "MDL-6 Clear 后不得再报有份额");

        // 清表后表可复用：新身份不会命中旧身份。
        MaterialDataHandle fresh;
        if (!Check(RegisterBlock(registry, fresh, OS_TEXT("mdl-fresh.material_data.toml")),
                   "MDL-6 清表后必须能重新注册"))
            return;

        Check(fresh != handle, "MDL-6 重建后必须交付不同身份（防 ABA）");
        Check(registry.Resolve(handle) == nullptr, "MDL-6 旧身份不得命中新载荷");
    }

    // ── MDL-7：无效/未受理的退休请求必须 fail-closed ───────────────────────
    void TestRejectsInvalidRequests()
    {
        MaterialDataBlockRegistry registry;

        Check(registry.RequestRelease(MaterialDataHandle()) == RetireAcceptStatus::RejectedInvalid,
              "MDL-7 无效身份必须拒绝受理");
        Check(registry.PumpRetirement() == 0, "MDL-7 空簿泵动必须无事发生");

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-7 前置：数据块必须注册成功"))
            return;

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MDL-7 首次受理必须成功");

        // 已受理的身份再请求：必须是 AlreadyPending（幂等），不能重复记账。
        Check(registry.RequestRelease(handle) == RetireAcceptStatus::AlreadyPending,
              "MDL-7 重复请求必须报 AlreadyPending（幂等、不重复记账）");
        Check(registry.PendingRetirementCount() == 1,
              "MDL-7 重复请求不得重复记账");

        registry.PumpRetirement();

        // 已退休的身份再请求 ⇒ 无效（身份已死，不是「待退休」）。
        Check(registry.RequestRelease(handle) == RetireAcceptStatus::RejectedInvalid,
              "MDL-7 已退休身份再请求必须判为无效（不得留下永远无法执行的记录）");
    }

    // ── MDL-8：`MaterialDataBlockObject` 外壳持份额 ⇒ 挡住退休直到外壳析构 ──
    void TestObjectShellHoldsShare()
    {
        MaterialDataBlockRegistry registry;
        ResourceHolderRegistry<MaterialDataTag> holders;

        registry.SetHolders(&holders);

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-8 前置：数据块必须注册成功"))
            return;

        MaterialDataBlockAsset *const original = registry.Resolve(handle);
        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(OS_TEXT("mtldata:@mdl_base"),
                                        hgl::asset::AssetType::MaterialData);

        {
            MaterialDataBlockObject shell(&registry, handle, uri);

            Check(shell.IsValid(), "MDL-8 外壳必须持有效身份与份额");
            Check(shell.GetHandle() == handle, "MDL-8 外壳持有的身份必须就是请求的那一个");
            Check(shell.GetMaterialDataBlockAsset() == original,
                  "MDL-8 外壳解析必须拿到表里那份载荷");
            Check(shell.GetAssetName() == "mdl_base", "MDL-8 外壳名字必须来自载荷");
            Check(holders.LiveShareCount() == 1, "MDL-8 外壳必须持一份在世份额");

            // 外壳在世 ⇒ 退休必须等待（这正是份额存在的理由）。
            Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
                  "MDL-8 退休请求必须被受理");
            Check(registry.PumpRetirement() == 0,
                  "MDL-8 外壳持份额时泵动不得退休");
            Check(registry.Resolve(handle) == original,
                  "MDL-8 等待期间载荷必须仍在表里");
        }

        // 外壳析构 ⇒ 份额归还 ⇒ 钩子重新受理 ⇒ 下一次泵动退休。
        Check(holders.LiveShareCount() == 0, "MDL-8 外壳析构必须归还份额");
        Check(registry.PumpRetirement() == 1, "MDL-8 外壳析构后泵动必须退休");
        Check(registry.Resolve(handle) == nullptr, "MDL-8 退休后身份必须解析失败");
    }

    // ── MDL-9：外壳在份额接线缺失时必须判为不成立（fail-closed）────────────
    void TestObjectShellFailsClosed()
    {
        MaterialDataBlockRegistry registry;     // 没有 SetHolders

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-9 前置：数据块必须注册成功"))
            return;

        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(OS_TEXT("mtldata:@mdl_base"),
                                        hgl::asset::AssetType::MaterialData);

        MaterialDataBlockObject shell(&registry, handle, uri);

        Check(!shell.IsValid(),
              "MDL-9 拿不到份额时外壳必须判为不成立（不得声称持有）");
        Check(shell.GetHandle() == handle,
              "MDL-9 身份本身仍是请求的那一个（失败点是份额，不是身份）");
    }

    // ── MDL-11：无退休意图的最后归还不得销毁资产（fix-last-return-intent）──
    void TestLastReturnWithoutIntent()
    {
        MaterialDataBlockRegistry registry;
        ResourceHolderRegistry<MaterialDataTag> holders;

        registry.SetHolders(&holders);

        MaterialDataHandle handle;
        if (!Check(RegisterBlock(registry, handle), "MDL-11 前置：数据块必须注册成功"))
            return;

        ResourceHolderShare<MaterialDataTag> share;
        if (!Check(registry.AcquireShare(handle, share), "MDL-11 前置：份额必须发行成功"))
            return;

        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "MDL-11 无钩子时最后一份归还必须报 ReleasedLast");
        Check(holders.HasPendingReturn(handle),
              "MDL-11 归零必须留下待交接占位（责任不得凭空消失）");

        Check(registry.PumpRetirement() == 0,
              "MDL-11 没有退休意图时泵动不得销毁任何资产");
        Check(registry.Resolve(handle) != nullptr,
              "MDL-11 归零后的资产必须仍可解析");
        Check(holders.PendingReturnCount() == 0,
              "MDL-11 泵动必须撤销无退休意图的占位");

        ResourceHolderShare<MaterialDataTag> again;
        Check(registry.AcquireShare(handle, again),
              "MDL-11 撤销占位后必须能重新发行份额");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MDL-11 显式退休请求必须被受理");
        again.Release();
        Check(registry.PumpRetirement() == 1,
              "MDL-11 有退休意图时份额归零后泵动必须退休");
        Check(registry.Resolve(handle) == nullptr,
              "MDL-11 退休后身份必须解析失败");
    }

    // ── MDL-C：源码契约 ────────────────────────────────────────────────────
    void TestSourceContract()
    {
        AnsiString hdr, cpp;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h"), hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/assets/MaterialDataBlockRegistry.cpp"), cpp),
                   "MDL-C0 必须能读到数据块注册表源码（cwd = 仓库根）"))
            return;

        Check(hdr.Contains("GenerationalSlotMap<MaterialDataTag, MaterialDataBlockAsset> slot_map"),
              "MDL-C1 表必须持有代际身份槽（跨帧持有的是身份而非裸指针）");

        Check(hdr.Contains("ResourceRetireBook<MaterialDataTag> retire_book_"),
              "MDL-C2 表必须持有身份级退休簿");

        Check(hdr.Contains("ResourceHolderRegistry<MaterialDataTag> *holders_"),
              "MDL-C3 表必须持有份额注册表的非拥有指针");

        // 声明序即寿命序：图必须比簿活得久（簿按引用绑定图）。
        Check(OrderedBefore(hdr, "ResourceDependencyGraph identity_graph_",
                            "ResourceRetireBook<MaterialDataTag> retire_book_"),
              "MDL-C4 依赖图必须先于退休簿声明（退休簿按引用绑定它）");

        Check(SegmentContains(hdr, "RetireAcceptStatus RequestRelease(",
                              "uint32 PumpRetirement()", "retire_book_.Request(handle)"),
              "MDL-C5 退休请求必须交给退休簿（不得就地销毁）");

        Check(SegmentContains(hdr, "RetireAcceptStatus RequestRelease(",
                              "uint32 PumpRetirement()", "retire_book_bound_"),
              "MDL-C6 无准入权威时必须 fail-closed 拒绝受理");

        Check(SegmentContains(cpp, "RetireExecuteStatus MaterialDataBlockRegistry::OnExecuteRetirement(",
                              "\n    void MaterialDataBlockRegistry::DetachFromBlocks(",
                              "HasShares(handle)"),
              "MDL-C7 退休执行器必须先判份额（有份额就等待，不得销毁）");

        // 行区间必须在身份失效之前退休（RetireRows 需要块自己的租约）。
        Check(SegmentContains(cpp, "RetireExecuteStatus MaterialDataBlockRegistry::OnExecuteRetirement(",
                              "\n    void MaterialDataBlockRegistry::DetachFromBlocks(",
                              "asset->RetireRows(")
           && OrderedBefore(cpp, "asset->RetireRows(",
                            "self->slot_map.ReleaseSlot(handle, handed_back)"),
              "MDL-C8 GPU 行区间必须早于身份失效退休（否则拿不到块的租约）");

        Check(SegmentContains(cpp, "RetireExecuteStatus MaterialDataBlockRegistry::OnExecuteRetirement(",
                              "\n    void MaterialDataBlockRegistry::DetachFromBlocks(",
                              "DetachFromBlocks("),
              "MDL-C9 物理销毁前必须先从拥有型数组摘除所有权（责任唯一）");

        // ── 最后归还的语义（fix-last-return-intent）────────────────────────────
        Check(!SegmentContains(hdr, "void SetHolders(",
                              "bool HasShares(", "SetLastReturnHook("),
              "MDL-C10 注入份额注册表不得安装「归零即退休」的最后归还钩子");

        Check(SegmentContains(hdr, "bool AcquireShare(",
                              "bool IsClosing(", "WithdrawPendingReturn(handle)"),
              "MDL-C10b 无退休意图的待交接占位必须在发行前撤销");

        Check(SegmentContains(hdr, "uint32 PumpRetirement()",
                              "void ReconcileLastReturns();", "ReconcileLastReturns();"),
              "MDL-C10c 泵动必须先撤销无退休意图的占位，再推进退休簿");

        Check(SegmentContains(cpp, "void MaterialDataBlockRegistry::ReconcileLastReturns()",
                              "RetireExecuteStatus MaterialDataBlockRegistry::OnExecuteRetirement(",
                              "IsClosing(handle)"),
              "MDL-C10d 撤销占位必须先排除已受理退休的身份");

        // 份额作废必须在身份已不可解析之后：权威仍判存活时 Forget 会拒绝。
        Check(OrderedBefore(hdr, "slot_map.InvalidateAll();", "ForgetShares(share_handles);"),
              "MDL-C11 关闭路径必须等身份失效后再作废份额");

        Check(TailOrdered(hdr, "        bool Clear()",
                          "slot_map.InvalidateAll();", "ForgetShares(share_handles);"),
              "MDL-C12 清表路径必须等身份失效后再作废份额");

        // 两阶段登记：身份预留 + 提交全部成功才算入表，失败必须回滚所有权。
        Check(hdr.Contains("ResourceRegistryTransaction<MaterialDataTag, MaterialDataBlockAsset>")
           || cpp.Contains("ResourceRegistryTransaction<MaterialDataTag, MaterialDataBlockAsset>"),
              "MDL-C13 建身份必须走两阶段登记（不得留下半登记）");
        Check(SegmentContains(cpp, "MaterialDataBlockRegistry::Attach(",
                              "\n    MaterialDataBlockAsset *MaterialDataBlockRegistry::CommitParsed(",
                              "blocks.DetachByValue(detached);"),
              "MDL-C14 登记失败必须回滚所有权（摘表 + 释放记录）");

        // 负向：不得给纹理/配方加份额（数据块只拥有自己的行区间，无跨资源边）。
        Check(!hdr.Contains("ResourceHolderRegistry<TextureAssetTag>")
           && !hdr.Contains("ResourceHolderRegistry<MaterialRecipeTag>"),
              "MDL-C15 数据块不得持纹理/配方份额（无跨资源依赖边）");

        // 负向：数据块是 GPU 行区间所有者，没有用途集合语义。
        Check(!hdr.Contains("DeclareFullCoverage("),
              "MDL-C16 数据块侧不得声明用途覆盖完整");

        // 负向：生产跨帧持有不得再退化为裸指针返回（HandleOf 是唯一身份出口）。
        Check(hdr.Contains("SnapshotHandles(ValueArray<MaterialDataHandle> &out)"),
              "MDL-C17 整表遍历必须交付身份（裸指针不得外存）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialDataBlockLifecycle"));

    TestIdentityRoundTrip();
    TestSharesBlockRetirement();
    TestRetirementWithoutShares();
    TestRetirementWithoutRegistry();
    TestBorrowDefersPayload();
    TestClearInvalidatesShares();
    TestRejectsInvalidRequests();
    TestObjectShellHoldsShare();
    TestObjectShellFailsClosed();
    TestLastReturnWithoutIntent();
    TestSourceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestMaterialDataBlockLifecycle: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestMaterialDataBlockLifecycle: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
