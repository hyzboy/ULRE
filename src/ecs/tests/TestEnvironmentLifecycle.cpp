/**
 * TestEnvironmentLifecycle —— c52-environment：环境资产的身份级退休与消费者份额。
 *
 * ── 接入前缺什么 ────────────────────────────────────────────────────────────
 *
 * `EnvironmentAssetRegistry` 只有 `ManagedArray<EnvironmentAsset>` + 裸观察指针：
 *   · 同一地址重建的环境资产与旧观察者无法区分（ABA）；
 *   · 唯一的淘汰出口是 `Clear()`（整表），运行期无法淘汰单份环境；
 *   · 没有任何东西能回答「还有消费者在用它」—— 而 `EnvironmentAssetObject`
 *     （`AssetFactory` 外壳）正是跨帧持有环境资产的那个消费者。
 *
 * 本步补的三件事（与 `MaterialDataBlockRegistry` / `MaterialRecipeRegistry` 同一形状）：
 *   · `GenerationalSlotMap`：跨帧持有的是身份；
 *   · `ResourceRetireBook<EnvironmentTag>`：单资产退休的准入权威；
 *   · `ResourceHolderRegistry<EnvironmentTag>`：消费者份额 + 最后归还钩子。
 *
 * ── 域边界（不要混）───────────────────────────────────────────────────────
 *
 * 本表只有 CPU 侧参数（`EnvironmentSpec`）。GPU 侧的 env profile（`ambient_env`
 * 参数块 / 天空贴图句柄）归 `scene::EnvironmentManager`（`GraphicsContext` 模块）。
 * 两者之间**没有**份额：`SetupSkyEnvironment()` 在**同一次调用内**把 spec 拷进
 * `SkyEnvironmentConfig`，删掉一份环境资产不会让任何 profile 失效。
 *
 * 运行：`TestEnvironmentLifecycle`（仓库根），退出码 0 = 全部通过。
 */

#include <hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/vulkan/assets/EnvironmentAssetObject.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[ENV] 失败: %s", what);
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

    /// 最小合法环境（无纹理 URI ⇒ 无设备也能注册成功）
    constexpr char kEnv[] =
        "schema = 1\n"
        "name = \"Sky34.EnvTest\"\n"
        "\n"
        "[visual]\n"
        "recipe = \"IBLEnvironment.Sky\"\n"
        "\n"
        "[ambient]\n"
        "mode = \"cubemap_ibl\"\n";

    bool RegisterEnv(EnvironmentAssetRegistry &registry, EnvironmentHandle &out_handle,
                     const os_char *label = OS_TEXT("env-test.env.toml"),
                     const char *content = kEnv)
    {
        EnvironmentAsset *asset = registry.RegisterFromToml(
            label, content, static_cast<int>(std::strlen(content)));

        if (!asset)
            return false;

        out_handle = registry.HandleOf(asset);
        return out_handle.IsValid();
    }

    // ── ENV-1：身份出入口必须自洽 ─────────────────────────────────────────
    void TestIdentityRoundTrip()
    {
        EnvironmentAssetRegistry registry;

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-1 前置：环境必须注册成功"))
            return;

        Check(handle.IsValid(), "ENV-1 注册后必须交付有效身份");
        Check(registry.IsHandleAlive(handle), "ENV-1 在世身份必须报存活");
        Check(registry.Resolve(handle) != nullptr, "ENV-1 在世身份必须可解析");
        Check(registry.HandleOf(registry.Resolve(handle)) == handle,
              "ENV-1 身份与载荷必须一一对应（往返稳定）");

        Check(registry.HandleAt(0) == handle, "ENV-1 按下标取必须命中同一身份");
        Check(!registry.HandleAt(1).IsValid(), "ENV-1 越界下标必须交付无效身份");
        Check(!registry.HandleAt(-1).IsValid(), "ENV-1 负下标必须交付无效身份");

        Check(registry.FindHandleByName("Sky34.EnvTest") == handle,
              "ENV-1 句柄版按名字查必须命中");
        Check(!registry.FindHandleByName("Sky34.Absent").IsValid(),
              "ENV-1 未注册的名字必须交付无效身份");

        ValueArray<EnvironmentHandle> handles;
        Check(registry.SnapshotHandles(handles) == 1, "ENV-1 快照必须交付全部身份");
        Check(handles.GetCount() == 1 && handles[0] == handle,
              "ENV-1 快照内容必须就是该身份");

        // 无效身份一律 fail-closed。
        Check(registry.Resolve(EnvironmentHandle()) == nullptr,
              "ENV-1 无效身份必须解析失败");
        Check(!registry.IsHandleAlive(EnvironmentHandle()),
              "ENV-1 无效身份不得报存活");
        Check(!registry.HandleOf(nullptr).IsValid(),
              "ENV-1 空载荷必须交付无效身份");
    }

    // ── ENV-2：有在世份额 ⇒ 退休必须等待 ───────────────────────────────────
    void TestSharesBlockRetirement()
    {
        EnvironmentAssetRegistry registry;
        ResourceHolderRegistry<EnvironmentTag> holders;

        registry.SetHolders(&holders);

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-2 前置：环境必须注册成功"))
            return;

        ResourceHolderShare<EnvironmentTag> share;

        if (!Check(registry.AcquireShare(handle, share), "ENV-2 必须能取得份额"))
            return;

        Check(registry.HasShares(handle), "ENV-2 有份额时 HasShares 必须为真");
        Check(holders.LiveShareCount() == 1, "ENV-2 前置：在世份额必须为 1");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "ENV-2 退休请求必须被受理（受理只关准入，不等于已销毁）");

        // 受理后准入必须立刻关闭：新份额被拒，这是份额机制的核心保护。
        ResourceHolderShare<EnvironmentTag> late_share;
        Check(!registry.AcquireShare(handle, late_share),
              "ENV-2 受理后不得再发行新份额");
        Check(!late_share.IsValid(), "ENV-2 被拒的发行不得交付有效份额");

        Check(registry.IsClosing(handle), "ENV-2 受理后身份必须处于 Closing");
        Check(registry.PumpRetirement() == 0,
              "ENV-2 仍有在世份额时泵动不得退休");
        Check(registry.Resolve(handle) != nullptr,
              "ENV-2 等待期间资产必须仍可解析（不得提前失效）");
        Check(registry.GetCount() == 1, "ENV-2 等待期间表项数不得变化");

        // 最后一份归还 ⇒ 钩子重新受理（已 Closing 时直接确认）⇒ 下一次泵动退休。
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "ENV-2 归还最后一份必须可判定");
        Check(registry.PumpRetirement() == 1,
              "ENV-2 份额归零后泵动必须真正退休");

        Check(registry.Resolve(handle) == nullptr, "ENV-2 退休后身份必须解析失败");
        Check(registry.GetCount() == 0, "ENV-2 退休后表项必须摘除");
        Check(registry.PendingRetirementCount() == 0,
              "ENV-2 退休后不得残留待退休记录");
        Check(holders.LiveShareCount() == 0, "ENV-2 退休后在世份额必须归零");
    }

    // ── ENV-3：无份额 ⇒ 一次泵动即退休 ─────────────────────────────────────
    void TestRetirementWithoutShares()
    {
        EnvironmentAssetRegistry registry;
        ResourceHolderRegistry<EnvironmentTag> holders;

        registry.SetHolders(&holders);

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-3 前置：环境必须注册成功"))
            return;

        Check(!registry.HasShares(handle), "ENV-3 未发行份额时 HasShares 必须为假");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "ENV-3 退休请求必须被受理");
        Check(registry.PumpRetirement() == 1, "ENV-3 无份额时泵动必须一次退休到位");
        Check(registry.Resolve(handle) == nullptr, "ENV-3 退休后身份必须解析失败");
        Check(registry.GetCount() == 0, "ENV-3 退休后表项必须摘除");

        ValueArray<EnvironmentHandle> handles;
        Check(registry.SnapshotHandles(handles) == 0, "ENV-3 退休后快照必须为空");

        // 幂等：重复泵动不得重复退休。
        Check(registry.PumpRetirement() == 0, "ENV-3 重复泵动不得再退休任何记录");
    }

    // ── ENV-4：未注入份额注册表时，退休走同一条路（份额门自动放行）────────
    void TestRetirementWithoutRegistry()
    {
        EnvironmentAssetRegistry registry;

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-4 前置：环境必须注册成功"))
            return;

        ResourceHolderShare<EnvironmentTag> share;
        Check(!registry.AcquireShare(handle, share),
              "ENV-4 未注入份额注册表时必须拒绝发行（fail-closed）");
        Check(!share.IsValid(), "ENV-4 被拒的发行不得交付有效份额");
        Check(!registry.HasShares(handle),
              "ENV-4 未注入注册表时 HasShares 必须为假（不声称有证据）");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "ENV-4 退休请求必须被受理");
        Check(registry.PumpRetirement() == 1, "ENV-4 泵动必须退休");
    }

    // ── ENV-5：借用期内退休 ⇒ 身份立刻失效，载荷推迟到归还 ─────────────────
    void TestBorrowDefersPayload()
    {
        EnvironmentAssetRegistry registry;
        ResourceHolderRegistry<EnvironmentTag> holders;

        registry.SetHolders(&holders);

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-5 前置：环境必须注册成功"))
            return;

        EnvironmentAsset *const original = registry.Resolve(handle);
        if (!Check(original != nullptr, "ENV-5 前置：载荷必须可解析"))
            return;

        {
            auto borrow = registry.Borrow(handle);

            if (!Check(borrow.IsValid(), "ENV-5 借用必须交付载荷"))
                return;

            Check(borrow.Get() == original, "ENV-5 借用必须交付同一载荷");

            Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
                  "ENV-5 借用期内退休请求必须被受理");
            Check(registry.PumpRetirement() == 1,
                  "ENV-5 借用不得阻止身份退役（载荷由槽表扣留）");

            Check(registry.Resolve(handle) == nullptr,
                  "ENV-5 退役后身份必须立刻解析失败（不等借用归还）");
            Check(borrow.Get() == original,
                  "ENV-5 退役后借用仍必须看到原载荷（不得悬空）");
        }

        Check(registry.Resolve(handle) == nullptr, "ENV-5 借用归还后身份仍必须解析失败");
        Check(registry.GetCount() == 0, "ENV-5 借用归还后表项必须为空");
    }

    // ── ENV-6：Clear() 之后份额必须失效，且在世计数归零（不得泄漏容量）─────
    void TestClearInvalidatesShares()
    {
        EnvironmentAssetRegistry registry;
        ResourceHolderRegistry<EnvironmentTag> holders;

        registry.SetHolders(&holders);

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-6 前置：环境必须注册成功"))
            return;

        ResourceHolderShare<EnvironmentTag> share;

        if (!Check(registry.AcquireShare(handle, share), "ENV-6 必须能取得份额"))
            return;

        Check(holders.LiveShareCount() == 1, "ENV-6 前置：在世份额必须为 1");

        // R2-b：整体清理与单条退休共用同一份额门 —— 持份额时 Clear 必须被拒绝，
        // 且一个字节都不动（身份、载荷、份额记录全保留）。
        Check(!EnvironmentAssetRegistryTestAccess::Clear(registry), "ENV-6 持份额时 Clear 必须被拒绝");
        Check(registry.Resolve(handle) != nullptr, "ENV-6 拒绝后身份必须仍可解析");
        Check(registry.GetCount() == 1, "ENV-6 拒绝后表项必须保留");
        Check(holders.HasAny(handle), "ENV-6 拒绝后份额记录不得被作废");

        share.Release();

        Check(holders.LiveShareCount() == 0, "ENV-6 归还后份额必须归零");

        // 归还之后才被受理：身份失效、表项清空、份额记录作废（否则反复
        // 「注册 → 清表」会把份额容量耗在历史记录上）。
        Check(EnvironmentAssetRegistryTestAccess::Clear(registry), "ENV-6 归还后 Clear 必须被受理");
        Check(registry.Resolve(handle) == nullptr, "ENV-6 Clear 后身份必须解析失败");
        Check(registry.GetCount() == 0, "ENV-6 Clear 后表项必须为空");
        Check(!holders.HasAny(handle),
              "ENV-6 Clear 后份额记录必须已被作废（不得等到容量耗尽）");
        Check(holders.LiveShareCount() == 0,
              "ENV-6 Clear 后作废份额必须使在世计数归零");
        Check(!registry.HasShares(handle), "ENV-6 Clear 后不得再报有份额");

        // 清表后表可复用：新身份不会命中旧身份。
        EnvironmentHandle fresh;
        if (!Check(RegisterEnv(registry, fresh, OS_TEXT("env-fresh.env.toml")),
                   "ENV-6 清表后必须能重新注册"))
            return;

        Check(fresh != handle, "ENV-6 重建后必须交付不同身份（防 ABA）");
        Check(registry.Resolve(handle) == nullptr, "ENV-6 旧身份不得命中新载荷");
    }

    // ── ENV-7：Clear() 在借用期内不得销毁载荷 ──────────────────────────────
    void TestClearDefersBorrowedPayload()
    {
        EnvironmentAssetRegistry registry;

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-7 前置：环境必须注册成功"))
            return;

        EnvironmentAsset *const original = registry.Resolve(handle);
        if (!Check(original != nullptr, "ENV-7 前置：载荷必须可解析"))
            return;

        {
            auto borrow = registry.Borrow(handle);

            if (!Check(borrow.IsValid(), "ENV-7 借用必须交付载荷"))
                return;

            EnvironmentAssetRegistryTestAccess::Clear(registry);

            Check(registry.Resolve(handle) == nullptr,
                  "ENV-7 Clear 后身份必须立刻解析失败");
            Check(borrow.Get() == original,
                  "ENV-7 Clear 后借用必须仍看到原载荷（不得提前销毁）");
        }
    }

    // ── ENV-8：无效/未受理的退休请求必须 fail-closed ───────────────────────
    void TestRejectsInvalidRequests()
    {
        EnvironmentAssetRegistry registry;

        Check(registry.RequestRelease(EnvironmentHandle()) == RetireAcceptStatus::RejectedInvalid,
              "ENV-8 无效身份必须拒绝受理");
        Check(registry.PumpRetirement() == 0, "ENV-8 空簿泵动必须无事发生");

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-8 前置：环境必须注册成功"))
            return;

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "ENV-8 首次受理必须成功");

        // 已受理的身份再请求：必须是 AlreadyPending（幂等），不能重复记账。
        Check(registry.RequestRelease(handle) == RetireAcceptStatus::AlreadyPending,
              "ENV-8 重复请求必须报 AlreadyPending（幂等、不重复记账）");
        Check(registry.PendingRetirementCount() == 1,
              "ENV-8 重复请求不得重复记账");

        registry.PumpRetirement();

        // 已退休的身份再请求 ⇒ 无效（身份已死，不是「待退休」）。
        Check(registry.RequestRelease(handle) == RetireAcceptStatus::RejectedInvalid,
              "ENV-8 已退休身份再请求必须判为无效（不得留下永远无法执行的记录）");
    }

    // ── ENV-9：`EnvironmentAssetObject` 外壳持份额 ⇒ 挡住退休直到外壳析构 ────
    void TestObjectShellHoldsShare()
    {
        EnvironmentAssetRegistry registry;
        ResourceHolderRegistry<EnvironmentTag> holders;

        registry.SetHolders(&holders);

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-9 前置：环境必须注册成功"))
            return;

        EnvironmentAsset *const original = registry.Resolve(handle);
        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(OS_TEXT("env:@Sky34.EnvTest"),
                                        hgl::asset::AssetType::Environment);

        {
            EnvironmentAssetObject shell(&registry, handle, uri);

            Check(shell.IsValid(), "ENV-9 外壳必须持有效身份与份额");
            Check(shell.GetHandle() == handle, "ENV-9 外壳持有的身份必须就是请求的那一个");
            Check(shell.GetEnvironmentAsset() == original,
                  "ENV-9 外壳解析必须拿到表里那份载荷");
            Check(shell.GetAssetName() == "Sky34.EnvTest", "ENV-9 外壳名字必须来自载荷");
            Check(holders.LiveShareCount() == 1, "ENV-9 外壳必须持一份在世份额");

            // 外壳在世 ⇒ 退休必须等待（这正是份额存在的理由）。
            Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
                  "ENV-9 退休请求必须被受理");
            Check(registry.PumpRetirement() == 0,
                  "ENV-9 外壳持份额时泵动不得退休");
            Check(registry.Resolve(handle) == original,
                  "ENV-9 等待期间载荷必须仍在表里");
        }

        // 外壳析构 ⇒ 份额归还 ⇒ 钩子重新受理 ⇒ 下一次泵动退休。
        Check(holders.LiveShareCount() == 0, "ENV-9 外壳析构必须归还份额");
        Check(registry.PumpRetirement() == 1, "ENV-9 外壳析构后泵动必须退休");
        Check(registry.Resolve(handle) == nullptr, "ENV-9 退休后身份必须解析失败");
    }

    // ── ENV-10：外壳在份额接线缺失时必须判为不成立（fail-closed）──────────
    void TestObjectShellFailsClosed()
    {
        EnvironmentAssetRegistry registry;      // 没有 SetHolders

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-10 前置：环境必须注册成功"))
            return;

        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(OS_TEXT("env:@Sky34.EnvTest"),
                                        hgl::asset::AssetType::Environment);

        EnvironmentAssetObject shell(&registry, handle, uri);

        Check(!shell.IsValid(),
              "ENV-10 拿不到份额时外壳必须判为不成立（不得声称持有）");
        Check(shell.GetHandle() == handle,
              "ENV-10 身份本身仍是请求的那一个（失败点是份额，不是身份）");
    }

    // ── ENV-11：无退休意图的最后归还不得销毁资产（fix-last-return-intent）──
    void TestLastReturnWithoutIntent()
    {
        EnvironmentAssetRegistry registry;
        ResourceHolderRegistry<EnvironmentTag> holders;

        registry.SetHolders(&holders);

        EnvironmentHandle handle;
        if (!Check(RegisterEnv(registry, handle), "ENV-11 前置：环境必须注册成功"))
            return;

        ResourceHolderShare<EnvironmentTag> share;
        if (!Check(registry.AcquireShare(handle, share), "ENV-11 前置：份额必须发行成功"))
            return;

        // 没有 RequestRelease ⇒ 这是「消费者用完了」，不是「管理侧要销毁」。
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "ENV-11 无钩子时最后一份归还必须报 ReleasedLast");
        Check(holders.HasPendingReturn(handle),
              "ENV-11 归零必须留下待交接占位（责任不得凭空消失）");

        Check(registry.PumpRetirement() == 0,
              "ENV-11 没有退休意图时泵动不得销毁任何资产");
        Check(registry.Resolve(handle) != nullptr,
              "ENV-11 归零后的资产必须仍可解析");
        Check(registry.GetCount() == 1, "ENV-11 表项数不得变化");
        Check(holders.PendingReturnCount() == 0,
              "ENV-11 泵动必须撤销无退休意图的占位（否则台账容量被历史记录占满）");

        // 撤销占位后必须能重新持有：仍存活、可复用的身份不得永久锁死。
        ResourceHolderShare<EnvironmentTag> again;
        Check(registry.AcquireShare(handle, again),
              "ENV-11 撤销占位后必须能重新发行份额");

        // 反证：这次真的发起退休 ⇒ 归零后泵动必须退休。
        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "ENV-11 显式退休请求必须被受理");
        again.Release();
        Check(registry.PumpRetirement() == 1,
              "ENV-11 有退休意图时份额归零后泵动必须退休");
        Check(registry.Resolve(handle) == nullptr,
              "ENV-11 退休后身份必须解析失败");
    }

    // ── ENV-C：源码契约 ────────────────────────────────────────────────────
    void TestSourceContract()
    {
        AnsiString hdr, cpp, system_hdr, system_cpp;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h"), hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/assets/EnvironmentAssetRegistry.cpp"), cpp)
                && ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h"),
                              system_hdr)
                && ReadSource(OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"),
                              system_cpp),
                   "ENV-C0 必须能读到环境资产表与系统源码（cwd = 仓库根）"))
            return;

        Check(hdr.Contains("using EnvironmentSlotMap = GenerationalSlotMap<EnvironmentTag, EnvironmentAsset>")
           && hdr.Contains("EnvironmentSlotMap              slot_map;"),
              "ENV-C1 表必须持有代际身份槽（跨帧持有的是身份而非裸指针）");

        Check(hdr.Contains("ResourceRetireBook<EnvironmentTag> retire_book_"),
              "ENV-C2 表必须持有身份级退休簿");

        Check(hdr.Contains("ResourceHolderRegistry<EnvironmentTag> *holders_"),
              "ENV-C3 表必须持有份额注册表的非拥有指针");

        // 声明序即寿命序：图必须比簿活得久（簿按引用绑定图）。
        Check(OrderedBefore(hdr, "ResourceDependencyGraph         identity_graph_",
                            "ResourceRetireBook<EnvironmentTag> retire_book_"),
              "ENV-C4 依赖图必须先于退休簿声明（退休簿按引用绑定它）");

        Check(SegmentContains(hdr, "RetireAcceptStatus RequestRelease(",
                              "uint32 PumpRetirement()", "retire_book_.Request(handle)"),
              "ENV-C5 退休请求必须交给退休簿（不得就地销毁）");

        Check(SegmentContains(hdr, "RetireAcceptStatus RequestRelease(",
                              "uint32 PumpRetirement()", "retire_book_bound_"),
              "ENV-C6 无准入权威时必须 fail-closed 拒绝受理");

        Check(SegmentContains(cpp, "RetireExecuteStatus EnvironmentAssetRegistry::OnExecuteRetirement(",
                              "\n    void EnvironmentAssetRegistry::DetachFromAssets(",
                              "HasShares(handle)"),
              "ENV-C7 退休执行器必须先判份额（有份额就等待，不得销毁）");

        Check(SegmentContains(cpp, "RetireExecuteStatus EnvironmentAssetRegistry::OnExecuteRetirement(",
                              "\n    void EnvironmentAssetRegistry::DetachFromAssets(",
                              "DetachFromAssets("),
              "ENV-C8 物理销毁前必须先从拥有型数组摘除所有权（责任唯一）");

        // ── 最后归还的语义（fix-last-return-intent）────────────────────────────
        // 归零 ≠ 管理侧决定退休。装一个「归零即受理退休」的钩子会让仍被引用的
        // 资产被销毁；因此 SetHolders 不得装钩子，占位必须由管理侧在**无退休
        // 意图**时撤销（与 BufferManager 同一口径）。
        Check(!SegmentContains(hdr, "void SetHolders(",
                              "bool HasShares(", "SetLastReturnHook("),
              "ENV-C9 注入份额注册表不得安装「归零即退休」的最后归还钩子");

        Check(SegmentContains(hdr, "bool AcquireShare(",
                              "bool IsClosing(", "WithdrawPendingReturn(handle)"),
              "ENV-C9b 无退休意图的待交接占位必须在发行前撤销（否则身份永久取不到份额）");

        Check(SegmentContains(hdr, "uint32 PumpRetirement()",
                              "bool Clear()", "ReconcileLastReturns();"),
              "ENV-C9c 泵动必须先撤销无退休意图的占位，再推进退休簿");

        // 已受理退休的身份**不得**撤销占位（撤销等于丢责任）。
        Check(OrderedBefore(cpp, "void EnvironmentAssetRegistry::ReconcileLastReturns()",
                            "holders_->WithdrawPendingReturn(handle);")
           && SegmentContains(cpp, "void EnvironmentAssetRegistry::ReconcileLastReturns()",
                              "RetireExecuteStatus EnvironmentAssetRegistry::OnExecuteRetirement(",
                              "IsClosing(handle)"),
              "ENV-C9d 撤销占位必须先排除已受理退休的身份");

        // 份额作废必须在身份已不可解析之后：权威仍判存活时 Forget 会拒绝。
        Check(OrderedBefore(cpp, "slot_map.InvalidateAll();", "ForgetShares(share_handles);"),
              "ENV-C10 清表路径必须等身份失效后再作废份额");

        // 两阶段登记：身份预留 + 提交全部成功才算入表，失败必须回滚所有权。
        Check(cpp.Contains("ResourceRegistryTransaction<EnvironmentTag, EnvironmentAsset>")
           && SegmentContains(cpp, "EnvironmentAsset *EnvironmentAssetRegistry::Attach(",
                              "EnvironmentAsset *EnvironmentAssetRegistry::RegisterFromToml(",
                              "assets.DetachByValue(detached);"),
              "ENV-C11 登记失败必须回滚所有权（摘表 + 释放记录）");

        // 系统必须把份额注册表接进表（否则份额机制在生产里永不生效）。
        Check(system_hdr.Contains("ResourceHolderRegistry<EnvironmentTag> environment_holders;"),
              "ENV-C12 系统必须持有环境份额注册表");
        Check(system_cpp.Contains("environment_registry.SetHolders(&environment_holders);"),
              "ENV-C13 系统必须把份额注册表接进环境资产表");

        // 负向：环境资产不引用任何 GPU 资源 ⇒ 不得持纹理/配方/数据块份额。
        Check(!hdr.Contains("ResourceHolderRegistry<TextureAssetTag>")
           && !hdr.Contains("ResourceHolderRegistry<MaterialRecipeTag>")
           && !hdr.Contains("ResourceHolderRegistry<MaterialDataTag>"),
              "ENV-C14 环境资产表不得持其它资产的份额（参数来源与 GPU 侧 profile 无份额关系）");

        // 负向：环境资产是纯 CPU 参数，没有用途集合语义。
        Check(!hdr.Contains("DeclareFullCoverage("),
              "ENV-C15 环境侧不得声明用途覆盖完整");

        // 整表遍历只许走身份（裸指针不得外存）。
        Check(hdr.Contains("SnapshotHandles(ValueArray<EnvironmentHandle> &out)"),
              "ENV-C16 整表遍历必须交付身份（裸指针不得外存）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestEnvironmentLifecycle"));

    TestIdentityRoundTrip();
    TestSharesBlockRetirement();
    TestRetirementWithoutShares();
    TestRetirementWithoutRegistry();
    TestBorrowDefersPayload();
    TestClearInvalidatesShares();
    TestClearDefersBorrowedPayload();
    TestRejectsInvalidRequests();
    TestObjectShellHoldsShare();
    TestObjectShellFailsClosed();
    TestLastReturnWithoutIntent();
    TestSourceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestEnvironmentLifecycle: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestEnvironmentLifecycle: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
