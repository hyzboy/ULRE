// TestResourceHolderRights.cpp —— B02：共享持有份额的独立归还与最后一份判定
//
// 背景：句柄拷贝和借用都不表达「长期持有份额」。本门禁冻结以下结论：
//   H1 同一身份多份份额互相独立；只有最后一份归还返回 ReleasedLast；
//   H2 份额析构即归还，重复归还不重复减计；
//   H3 移动是交换，归还义务不会凭空消失；
//   H4 容量耗尽必须显式拒绝，且不改变已有份额；
//   H5 身份作废（Forget）后旧份额归还得 StaleShare，不得影响新代际份额；
//   H6 注册表先于份额销毁时归还 fail-closed，不访问已析构对象。
//
// 纯 CPU：不依赖设备。运行 `TestResourceHolderRights`，退出码 0 = 通过。

#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/thread/Thread.h>
#include <hgl/sync/Mutex.h>
#include <hgl/sync/CondVar.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    using Registry = ResourceHolderRegistry<GeometryAssetTag>;
    using Share    = ResourceHolderShare<GeometryAssetTag>;
    using Handle   = GeometryHandle;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceHolderRights 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    Handle MakeHandle(const uint32 index, const uint32 generation)
    {
        return Handle::Make(7, Handle::SlotRef{index, generation});
    }

    // ── H1：多份份额互相独立，最后一份可判定 ─────────────────────────────
    void TestIndependentShares()
    {
        Registry registry;
        const Handle handle = MakeHandle(3, 1);

        Share a, b;

        Check(registry.Acquire(handle, a) == HolderAcquireStatus::Ok, "H1 第一份份额必须成功");
        Check(registry.Acquire(handle, b) == HolderAcquireStatus::Ok, "H1 第二份份额必须成功");
        Check(registry.Count(handle) == 2, "H1 同一身份必须计两份");
        Check(registry.LiveShareCount() == 2, "H1 在世份额必须为 2");

        Check(a.Release() == HolderReleaseStatus::Released, "H1 归还第一份不得报最后一份");
        Check(registry.Count(handle) == 1, "H1 归还第一份后必须剩一份");
        Check(!registry.HasPendingReturn(handle), "仍有份额时不得进入待交接");

        Check(b.Release() == HolderReleaseStatus::ReleasedLast, "H1 归还最后一份必须可判定");
        Check(registry.Count(handle) == 0, "H1 全部归还后份额必须归零");
        Check(!registry.HasAny(handle), "H1 全部归还后不得仍报有份额");
    }

    // ── H2：析构归还与重复归还 ───────────────────────────────────────────
    void TestDestructorAndIdempotentRelease()
    {
        Registry registry;
        const Handle handle = MakeHandle(4, 1);

        Share share;
        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok, "H2 前置：份额必须取得");

        {
            Share inner(static_cast<Share &&>(share));
            Check(registry.Count(handle) == 1, "H2 移动不得改变份额数");
        }

        Check(registry.Count(handle) == 0, "H2 析构必须归还份额");
        Check(registry.HasPendingReturn(handle), "H2 析构归还必须保留待退休身份");
        Check(!share.IsValid(), "H2 移动后的源份额必须无效");

        // 已归还的份额再归还：不得把计数减成负数。
        Check(share.Release() == HolderReleaseStatus::AlreadyReleased, "H2 重复归还必须报 AlreadyReleased");
        Check(registry.Count(handle) == 0, "H2 重复归还不能影响计数");
        Check(registry.GetStats().live_shares == 0, "H2 重复归还不能减少在世份额");
    }

    // ── H3：移动是交换，归还义务不丢失 ───────────────────────────────────
    void TestMoveSwapsObligations()
    {
        Registry registry;
        const Handle first  = MakeHandle(5, 1);
        const Handle second = MakeHandle(6, 1);

        Share a, b;
        Check(registry.Acquire(first, a) == HolderAcquireStatus::Ok, "H3 前置：a 必须取得");
        Check(registry.Acquire(second, b) == HolderAcquireStatus::Ok, "H3 前置：b 必须取得");

        a = static_cast<Share &&>(b);

        Check(registry.Count(first) == 1, "H3 移动赋值不得丢失源对象的旧份额");
        Check(registry.Count(second) == 1, "H3 移动赋值后目标必须持有多出的份额");
        Check(a.GetHandle() == second, "H3 目标必须指向被移动的份额");
        Check(b.GetHandle() == first, "H3 源必须接收旧份额而非悬空");

        Check(a.Release() == HolderReleaseStatus::ReleasedLast, "H3 second 的最后一份必须可判定");
        Check(b.Release() == HolderReleaseStatus::ReleasedLast, "H3 first 的最后一份必须可判定");
    }

    // ── H4：容量耗尽显式拒绝且状态不变 ───────────────────────────────────
    void TestCapacityIsExplicit()
    {
        Registry registry;
        Check(registry.SetCapacityLimitForTesting(1), "H4 上限必须可收缩");

        Share a, b;
        const Handle handle = MakeHandle(7, 1);

        Check(registry.Acquire(handle, a) == HolderAcquireStatus::Ok, "H4 上限内必须成功");
        Check(registry.Acquire(handle, b) == HolderAcquireStatus::Capacity, "H4 超限必须显式拒绝");
        Check(registry.Count(handle) == 1, "H4 拒绝不得改变份额计数");
        Check(!b.IsValid(), "H4 拒绝不得发行份额");
        Check(registry.GetStats().rejected_capacity == 1, "H4 拒绝必须可归因");

        // 出参仍有效时必须拒绝，且不得改动出参。
        Share held;
        Check(registry.SetCapacityLimitForTesting(2), "H4 放宽上限必须成功");
        Check(registry.Acquire(handle, held) == HolderAcquireStatus::Ok, "H4 放宽后可再取得");
        Check(registry.Acquire(handle, held) == HolderAcquireStatus::ShareBusy, "H4 出参有效必须拒绝");
        Check(registry.Count(handle) == 2, "H4 ShareBusy 不得改变计数");
    }

    // ── H5：身份作废后旧份额不得影响新代际 ───────────────────────────────
    void TestForgetInvalidatesOldShares()
    {
        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        int old_payload = 1;
        int new_payload = 2;
        Registry registry;

        const Handle old_handle = map.Acquire(&old_payload);

        Share old_a, old_b;
        Check(registry.Acquire(old_handle, old_a) == HolderAcquireStatus::Ok, "H5 前置：旧份额必须取得");
        Check(registry.Acquire(old_handle, old_b) == HolderAcquireStatus::Ok, "H5 前置：旧份额必须取得");

        Check(registry.Forget(old_handle).status == HolderForgetStatus::IdentityAlive &&
              registry.Count(old_handle) == 2,
              "H5 在世身份不得作废份额");
        Check(map.Release(old_handle) == &old_payload, "H5 前置：旧身份确实失效");
        const HolderForgetResult forgotten = registry.Forget(old_handle);
        Check(forgotten.status == HolderForgetStatus::Forgotten && forgotten.forgotten_shares == 2,
              "H5 作废必须报告被作废的份额数");
        Check(registry.Count(old_handle) == 0, "H5 作废后旧身份不得仍有份额");

        const Handle new_handle = map.Acquire(&new_payload);
        Check(new_handle.Index() == old_handle.Index() && new_handle != old_handle,
              "H5 前置：同槽身份必须换代");
        Share fresh;
        Check(registry.Acquire(new_handle, fresh) == HolderAcquireStatus::Ok, "H5 新代际必须可取得");
        Check(registry.Count(new_handle) == 1, "H5 新代际份额必须为 1");

        Check(old_a.Release() == HolderReleaseStatus::StaleShare, "H5 第一份旧份额归还必须报 StaleShare");
        Check(registry.Count(new_handle) == 1, "H5 旧份额归还不能减掉新代际份额");

        Check(fresh.Release() == HolderReleaseStatus::ReleasedLast, "H5 新代际仍须能正常归还");
        Check(old_b.Release() == HolderReleaseStatus::StaleShare, "H5 第二份旧份额归还必须报 StaleShare");

        Check(registry.GetStats().stale_releases == 2, "H5 两次陈旧归还都必须可归因");
    }

    // ── H6：注册表先销毁时 fail-closed ───────────────────────────────────
    void TestReleaseAfterRegistryDestroyed()
    {
        Share escaped;
        const Handle handle = MakeHandle(9, 1);

        {
            Registry registry;
            Check(registry.Acquire(handle, escaped) == HolderAcquireStatus::Ok,
                  "H6 前置：份额必须取得");
        }

        // 注册表已析构；归还不能解引用它，只能确定失败。
        Check(escaped.Release() == HolderReleaseStatus::StaleShare,
              "H6 注册表析构后归还必须 fail-closed");
        Check(!escaped.IsValid(), "H6 失败归还后份额必须失效");
    }

    void TestLastReturnRetainsResponsibility()
    {
        Registry registry;
        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        int payload = 1;
        const Handle handle = map.Acquire(&payload);
        const Handle next = Handle::Make(handle.Domain(),
            Handle::SlotRef{handle.Index(), handle.Generation() + 1});
        Check(registry.SetCapacityLimitForTesting(1), "前置：限制容量");
        {
            Share share;
            Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok, "前置：取得份额");
        }

        Check(registry.PendingReturnCount() == 1, "析构必须保留一条待交接身份");
        uint32 visited = 0;
        registry.VisitPendingReturns([&](const Handle item)
        {
            if (item == handle)
                ++visited;
        });
        Check(visited == 1, "管理器必须能枚举待交接身份");
        Share denied;
        Check(registry.Acquire(handle, denied) == HolderAcquireStatus::Closing,
              "最后归还后不得再次发行份额");
        Check(registry.Acquire(next, denied) == HolderAcquireStatus::Capacity,
              "待交接身份必须占用容量");

        ResourceDependencyGraph graph;
        ResourceRetireBook<GeometryAssetTag> book(graph);
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::WrongDomain, "未绑定管理域的退休簿不得受理交接");
        Check(book.BindDomain(handle.Domain()), "前置：退休簿绑定管理域");
        Check(!book.BindDomain(handle.Domain() + 1), "已绑定的退休簿不得改域");
        Check(registry.HandoffPendingReturn(handle, handle.Domain() + 1, book) ==
              HolderHandoffStatus::WrongDomain, "错误管理域不得交接");
        Check(book.Request(Handle::Make(handle.Domain() + 1,
              Handle::SlotRef{handle.Index(), handle.Generation()})) == RetireAcceptStatus::RejectedInvalid,
              "已绑定退休簿不得直接受理其他域");
        Check(book.PendingCount() == 0 && registry.HasPendingReturn(handle),
              "错误管理域不得修改退休簿或丢失记录");
        Check(book.SetCapacityLimitForTesting(0), "前置：退休簿容量耗尽");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::RejectedCapacity, "退休登记应被拒绝");
        Check(registry.HasPendingReturn(handle), "退休登记失败不得丢失责任");
        Check(book.SetCapacityLimitForTesting(1), "前置：恢复退休簿容量");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::Accepted, "恢复容量后可登记");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::AlreadyPending, "重复交接必须幂等");
        int different_context = 0;
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book, &different_context) ==
              HolderHandoffStatus::ContextConflict, "不同上下文不得冒充已交接");
        Check(registry.HasPendingReturn(handle) && book.PendingCount() == 1,
              "上下文冲突不得丢失记录或重复登记");
        Check(registry.HasPendingReturn(handle), "登记后仍应阻止本表重新发行");
        Check(registry.Forget(next).status == HolderForgetStatus::Forgotten &&
              registry.HasPendingReturn(handle),
              "不同代际不得移除待交接身份");
        Check(registry.Forget(handle).status == HolderForgetStatus::IdentityAlive &&
              registry.HasPendingReturn(handle),
              "在世身份不得清除待交接责任");
        Check(map.Release(handle) == &payload, "前置：真实身份已失效");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::StaleIdentity, "身份失效后不得重新交接");
        Check(registry.HasPendingReturn(handle), "身份校验失败不得丢失记录");
        Check(book.Clear() == 1, "身份失效后退休簿可清理旧记录");
        Check(registry.Forget(handle).pending_removed, "失效身份清账应报告待交接记录");
        Check(!registry.HasPendingReturn(handle), "身份失效后可清除待交接记录");
        Check(registry.Acquire(next, denied) == HolderAcquireStatus::Ok,
              "旧身份清除后容量可供新代际使用");
    }

    /**
     * 最后一份归还的钩子必须在**份额归零之前**执行：此时新份额已被拒绝，
     * 退休簿已受理并关闭图准入。旧实现先清份额、后调钩子，中间存在
     * 「身份已无份额但仍可被新持有者登记依赖」的窗口。
     */
    struct LastReturnProbe
    {
        Registry *registry = nullptr;
        ResourceRetireBook<GeometryAssetTag> *book = nullptr;
        uint64 domain = 0;

        bool               invoked          = false;
        uint32             count_seen       = 0;
        HolderAcquireStatus acquire_seen    = HolderAcquireStatus::Ok;
        uint32             book_pending_seen= 0;

        static bool OnLastReturn(void *user, const Handle h) noexcept
        {
            LastReturnProbe *const self = static_cast<LastReturnProbe *>(user);

            if (!self || !self->registry || !self->book)
                return false;

            self->invoked       = true;
            self->count_seen    = self->registry->Count(h);

            Share probe;
            self->acquire_seen  = self->registry->Acquire(h, probe);

            const bool accepted = self->registry->HandoffPendingReturn(h, self->domain, *self->book)
                == HolderHandoffStatus::Accepted;

            self->book_pending_seen = self->book->PendingCount();
            return accepted;
        }
    };

    void TestHandoffClosesAdmissionBeforeCountZero()
    {
        Registry registry;
        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload = 1;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        ResourceRetireBook<GeometryAssetTag> book(graph);
        Check(book.BindDomain(handle.Domain()), "前置：退休簿绑定管理域");

        LastReturnProbe probe;
        probe.registry = &registry;
        probe.book     = &book;
        probe.domain   = handle.Domain();

        Share share;
        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok, "前置：取得唯一份额");

        registry.SetLastReturnHook(&LastReturnProbe::OnLastReturn, &probe);

        Check(share.Release() == HolderReleaseStatus::ReleasedLast, "最后一份归还必须可判定");

        Check(probe.invoked, "最后归还必须同步调用交接钩子");
        Check(probe.count_seen == 1,
              "钩子执行时份额计数必须尚未归零（否则已出现无份额窗口）");
        Check(probe.acquire_seen == HolderAcquireStatus::Closing,
              "钩子执行期间新份额必须已被拒绝");
        Check(probe.book_pending_seen == 1, "钩子内必须已把请求交给退休簿");

        Check(registry.Count(handle) == 0, "归还完成后份额必须归零");
        Check(registry.HasPendingReturn(handle), "归还完成后责任仍留在注册表");
        Check(book.PendingCount() == 1, "归还完成后退休簿必须持有请求");
        Check(book.IsClosing(handle), "最后份额归还后图准入必须已关闭");

        registry.SetLastReturnHook(nullptr, nullptr);
    }

    void TestUnavailableAuthorityKeepsReturn()
    {
        Registry registry;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        const Handle handle = Handle::Make(domain, Handle::SlotRef{0, 1});
        {
            Share share;
            Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok, "前置：取得份额");
        }
        ResourceRetireBook<GeometryAssetTag> book;
        Check(book.BindDomain(domain), "前置：退休簿绑定管理域");
        Check(registry.HandoffPendingReturn(handle, domain, book) ==
              HolderHandoffStatus::AuthorityUnavailable, "缺少权威后端时必须拒绝交接");
        Check(registry.HasPendingReturn(handle) && book.PendingCount() == 0,
              "权威不可用时必须保留责任");
        Check(registry.Forget(handle).status == HolderForgetStatus::AuthorityUnavailable &&
              registry.HasPendingReturn(handle), "权威不可用时不得清除待交接记录");
    }

    void TestClearRetainsEachIdentity()
    {
        Registry registry;
        const Handle a = MakeHandle(11, 1);
        const Handle b = MakeHandle(12, 1);
        Share first, second, third;
        Check(registry.Acquire(a, first) == HolderAcquireStatus::Ok &&
              registry.Acquire(a, second) == HolderAcquireStatus::Ok &&
              registry.Acquire(b, third) == HolderAcquireStatus::Ok, "前置：取得三份权益");
        Check(registry.BeginClose() == 3, "关闭时必须报告三个在世份额");
        Check(registry.LiveShareCount() == 3 && registry.PendingReturnCount() == 0,
              "关闭不得作废仍在使用的份额或提前创建退休责任");
        Share denied;
        Check(registry.Acquire(MakeHandle(13, 1), denied) == HolderAcquireStatus::Closing &&
              registry.GetStats().closing, "关闭后不得为其他身份发行新份额");
        Check(first.Release() == HolderReleaseStatus::Released &&
              second.Release() == HolderReleaseStatus::ReleasedLast &&
              third.Release() == HolderReleaseStatus::ReleasedLast,
              "关闭后既有份额仍须正常归还");
        Check(registry.PendingReturnCount() == 2 &&
              registry.HasPendingReturn(a) && registry.HasPendingReturn(b),
              "最后归还后每个身份必须保留一条待交接记录");
        Check(registry.Clear() == 0 && registry.PendingReturnCount() == 2,
              "重复关闭不得丢失待交接记录");
    }
    void TestReapStalePendingReturns()
    {
        Registry registry;
        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        int payload_a = 0;
        int payload_b = 0;
        const Handle a = map.Acquire(&payload_a);
        const Handle b = map.Acquire(&payload_b);

        {
            Share share;
            Check(registry.Acquire(a, share) == HolderAcquireStatus::Ok, "前置：取得 a 的份额");
        }
        {
            Share share;
            Check(registry.Acquire(b, share) == HolderAcquireStatus::Ok, "前置：取得 b 的份额");
        }

        Check(registry.PendingReturnCount() == 2, "前置：两条待交接记录");
        Check(registry.ReapStalePendingReturns() == 0 &&
              registry.PendingReturnCount() == 2,
              "在世身份的待交接记录不得被清掉");

        Check(map.Release(a) == &payload_a, "前置：a 身份失效");
        Check(registry.ReapStalePendingReturns() == 1 &&
              registry.PendingReturnCount() == 1 &&
              !registry.HasPendingReturn(a) && registry.HasPendingReturn(b),
              "只清理已证明失效身份的待交接记录");
        Check(registry.GetStats().pending_reaped == 1, "清理必须可归因");
        Check(registry.ReapStalePendingReturns() == 0, "重复清理必须幂等");
    }

    // ── H7：拥有者线程守卫把契约变成可执行事实 ──────────────────────────────
    //
    // 注册表本身不加锁。启用守卫后，非拥有者线程的发行/计数/归还都必须被拒绝
    // （fail-closed：不发份额、不改计数、不清份额），并计入可观察计数；拥有者
    // 线程的合法路径必须不受影响。
    // ── c-share-close：关闭期「先收割失效待交接，再封口」的协议 ──────────────
    //
    // 缺陷现场（LoadGeometry / LoadModel 关闭报告各报 3 条未履行份额）：
    // 最后一份份额归还后留下 `pending_return`（等待按凭据单条退休），而关闭期
    // 走的是整表回收，没有人消费这些记录；若直接封口，它们会被当成
    // 「没人归还」转入台账 —— 假阳性。
    //
    // 协议：① 身份已死（模块/槽表已关闭）⇒ ② ReapStalePendingReturns()
    //       ⇒ ③ SealAndTransferResponsibility()，台账只留真正的未履行责任。
    void TestCloseProtocolReapsBeforeSeal()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Registry registry;
        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload_a = 0;
        int payload_b = 0;
        const Handle a = map.Acquire(&payload_a);
        const Handle b = map.Acquire(&payload_b);

        {
            Share share;
            Check(registry.Acquire(a, share) == HolderAcquireStatus::Ok, "关闭协议：取得 a 的份额");
        }
        {
            Share share;
            Check(registry.Acquire(b, share) == HolderAcquireStatus::Ok, "关闭协议：取得 b 的份额");
        }

        Check(registry.LiveShareCount() == 0 && registry.PendingReturnCount() == 2,
              "关闭协议前置：份额已全部归还，只剩待退休交接");

        // 关闭期整表回收：身份先失效。
        Check(map.Release(a) == &payload_a && map.Release(b) == &payload_b,
              "关闭协议前置：两个身份都已回收");

        Check(registry.ReapStalePendingReturns() == 2 && registry.PendingReturnCount() == 0,
              "身份已死的待交接记录必须被收割，而不是留给封口转成未履行责任");

        registry.SealAndTransferResponsibility();

        uint32 residual = 0;
        Check(Ledger::Instance().SnapshotFor(registry.OwnerID(), nullptr, &residual) && residual == 0u,
              "已归还且身份已死的份额不得在台账里变成未履行责任");
    }

    void TestOwnerThreadGuard()
    {
        Registry registry;
        const Handle handle = MakeHandle(9, 1);

        Check(registry.EnableOwnerThreadGuard(), "H7 必须能在拥有者线程启用守卫");
        Check(registry.IsOwnerThreadGuardEnabled(), "H7 守卫必须已启用");

        Share owner_share;

        Check(registry.Acquire(handle, owner_share) == HolderAcquireStatus::Ok,
              "H7 拥有者线程必须可以发行份额");

        struct ForeignWorker : public hgl::Thread
        {
            Registry *registry = nullptr;
            Handle    handle;
            Share    *share = nullptr;

            hgl::atom_int acquire_status{999};
            hgl::atom_int release_status{999};
            hgl::atom_int count_value{-1};

            bool Execute() override
            {
                Share local;

                acquire_status = static_cast<int>(registry->Acquire(handle, local));
                count_value    = static_cast<int>(registry->Count(handle));
                release_status = static_cast<int>(share->Release());
                return false;
            }
        };

        ForeignWorker worker;
        worker.registry = &registry;
        worker.handle   = handle;
        worker.share    = &owner_share;

        Check(worker.Start(), "H7 越界线程必须启动");

        if (!Check(worker.Join(10.0), "H7 越界线程必须在限时内结束"))
            worker.StopAndJoin(10.0);

        Check(worker.acquire_status.load() == static_cast<int>(HolderAcquireStatus::WrongThread),
              "H7 非拥有者线程发行必须返回 WrongThread");
        Check(worker.count_value.load() == -1,
              "H7 非拥有者线程计数必须返回保守值（不当作 0）");
        Check(worker.release_status.load() == static_cast<int>(HolderReleaseStatus::WrongThread),
              "H7 非拥有者线程归还必须返回 WrongThread");

        Check(owner_share.IsValid(), "H7 被拒的越界归还不得清掉份额");
        Check(registry.Count(handle) == 1, "H7 被拒的越界调用不得改变计数");
        Check(registry.ForeignThreadCallCount() >= 3, "H7 每次越界调用都必须被记录");

        Check(owner_share.Release() == HolderReleaseStatus::ReleasedLast,
              "H7 拥有者线程归还必须成功");
        Check(registry.Count(handle) == 0, "H7 拥有者线程归还后份额归零");
    }

    // ── H9：非拥有者线程析构份额不得丢责（孤儿归还）──────────────────────────
    //
    // 显式归还被拒时份额还在、调用方可重试；析构归还被拒则对象消失，责任会永久
    // 丢失。这里让份额移交给越界线程并在该线程析构，判据：
    //   · 拥有者线程的 Count 必须归零（责任已被收割，不是留在槽里）；
    //   · 最后一份归还必须留下待交接占位（HasPendingReturn），供管理侧受理退休；
    //   · 计数不得退化为保守值（说明没有溢出）。
    void TestForeignThreadDestroyAdopts() 
    {
        Registry registry;
        const Handle handle = MakeHandle(11, 1);

        Check(registry.EnableOwnerThreadGuard(), "H9 必须能在拥有者线程启用守卫");

        Share owner_share;
        Check(registry.Acquire(handle, owner_share) == HolderAcquireStatus::Ok,
              "H9 拥有者线程必须取得份额");
        Check(registry.Count(handle) == 1, "H9 前置：在世份额为 1");

        struct ForeignDestroyer : public hgl::Thread
        {
            Share *incoming = nullptr;
            hgl::atom_bool destroyed{false};

            bool Execute() override
            {
                Share local = std::move(*incoming);   // 责任随份额转交本线程
                destroyed = true;
                return false;                          // local 在本线程析构
            }
        };

        ForeignDestroyer worker;
        worker.incoming = &owner_share;

        Check(worker.Start(), "H9 越界析构线程必须启动");

        if (!Check(worker.Join(10.0), "H9 越界析构线程必须在限时内结束"))
            worker.StopAndJoin(10.0);

        Check(worker.destroyed.load(), "H9 份额必须真的在越界线程析构");
        Check(!owner_share.IsValid(), "H9 移动后源份额必须失效");

        // 只读查询不再隐式收割：未泵动前必须给保守结果。
        Check(registry.Count(handle) == UINT32_MAX,
              "H9 未显式泵动时 Count 必须保守，不得把未收割责任当成已归零");
        Check(registry.OrphanPendingCount() == 1, "H9 前置：必须有一条待收割责任");

        Check(registry.DrainOrphans(), "H9 拥有者线程显式泵动必须收割责任");
        Check(registry.Count(handle) == 0, "H9 越界析构后拥有者线程必须收割责任，份额归零");
        Check(registry.HasPendingReturn(handle),
              "H9 最后一份归还必须留下待交接占位（否则退休永不建立）");
        Check(!registry.HasOrphanOverflow(), "H9 单条孤儿收养不得触发溢出保守");
    }

    // ── H8：关闭准入期间的交接责任不得丢失 ─────────────────────────────────
    //
    // 关闭只是停止**新份额**，不改变已有待交接身份的责任。交接前后的失败/重试
    // 必须幂等：重复交接不得重复登记，关闭也不得把待交接记录清掉。
    void TestHandoffDuringCloseKeepsResponsibility()
    {
        Registry registry;
        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload = 1;
        const Handle handle = map.Acquire(&payload);

        {
            Share share;
            Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "H8 前置：取得份额");
        }

        Check(registry.HasPendingReturn(handle), "H8 前置：最后归还留下待交接");

        ResourceDependencyGraph graph;
        ResourceRetireBook<GeometryAssetTag> book(graph);
        Check(book.BindDomain(handle.Domain()), "H8 前置：退休簿绑定管理域");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::Accepted, "H8 首次交接必须受理");

        Check(registry.BeginClose() == 0, "H8 关闭准入报告在世份额数（此时 0）");

        Share denied;
        Check(registry.Acquire(handle, denied) == HolderAcquireStatus::Closing,
              "H8 关闭后不得发行新份额");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::AlreadyPending,
              "H8 关闭期间重复交接必须幂等，不得丢责任");
        Check(registry.HasPendingReturn(handle), "H8 关闭不得清掉待交接记录");
        Check(book.PendingCount() == 1, "H8 关闭不得重复登记");

        Check(map.Release(handle) == &payload, "H8 前置：身份失效");
        Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
              HolderHandoffStatus::StaleIdentity,
              "H8 已失效身份不得再交接新责任");
        Check(registry.HasPendingReturn(handle), "H8 身份失效后仍由本表保留记录");
        Check(registry.Forget(handle).pending_removed, "H8 失效身份清账可移除记录");
        Check(!registry.HasPendingReturn(handle), "H8 清账后记录归零");
    }

    // ── H10：远超原孤儿环容量的跨线程析构不得丢责 ──────────────────────────
    //
    // 原实现只有 64 项孤儿环，满后清空份额并置永久保守位：责任既不可定位
    // 也不可能恢复。发行时预留交接能力后，容量与在世份额同阶，256 份同时
    // 越界析构仍必须全部收回。
    void TestOrphanCapacityScalesWithShares()
    {
        constexpr uint32 kThreads   = 8;
        constexpr uint32 kPerThread = 32;
        constexpr uint32 kTotal     = kThreads * kPerThread;

        Registry registry;
        const Handle handle = MakeHandle(21, 1);

        // 守卫把"只在拥有者线程操作"从注释变成可执行事实：启用后，跨线程析构
        // 才会走孤儿交接路径；未启用时是契约外用法（直接改槽表），不能用来
        // 验证孤儿容量。
        Check(registry.EnableOwnerThreadGuard(), "H10 必须能在拥有者线程启用守卫");

        struct BatchDestroyer : public hgl::Thread
        {
            Share incoming[kPerThread];
            hgl::atom_uint32 destroyed{0};

            bool Execute() override
            {
                for (uint32 i = 0; i < kPerThread; ++i)
                {
                    {
                        Share local = static_cast<Share &&>(incoming[i]);
                    }

                    destroyed.fetch_add(1);
                }

                return false;
            }
        };

        Share shares[kTotal];

        for (uint32 i = 0; i < kTotal; ++i)
        {
            if (!Check(registry.Acquire(handle, shares[i]) == HolderAcquireStatus::Ok,
                       "H10 预设：必须发行全部份额"))
                return;
        }

        Check(registry.Count(handle) == kTotal, "H10 前置：全部份额都在世");

        BatchDestroyer workers[kThreads];
        bool started = true;

        for (uint32 t = 0; t < kThreads; ++t)
        {
            for (uint32 i = 0; i < kPerThread; ++i)
                workers[t].incoming[i] = static_cast<Share &&>(shares[t * kPerThread + i]);

            started = workers[t].Start() && started;
        }

        Check(started, "H10 越界析构线程必须全部启动");

        uint32 destroyed = 0;

        for (uint32 t = 0; t < kThreads; ++t)
        {
            if (!Check(workers[t].Join(30.0), "H10 越界析构线程必须在限时内结束"))
                workers[t].StopAndJoin(10.0);

            destroyed += workers[t].destroyed.load();
        }

        Check(destroyed == kTotal, "H10 每份份额都必须真的在越界线程析构");

        // 只读查询不再隐式收割：256 条责任在泵动前必须保守。
        Check(registry.Count(handle) == UINT32_MAX,
              "H10 未泵动时 256 条未收割责任必须让 Count 保守");
        Check(registry.OrphanPendingCount() == kTotal,
              "H10 每份越界析构都必须留下可定位责任");

        // 显式泵动（拥有者线程）：256 条责任必须全部收回。
        Check(registry.DrainOrphans(), "H10 显式泵动必须收割全部交接责任");
        Check(registry.Count(handle) == 0, "H10 全部跨线程析构后责任必须归零");
        Check(!registry.HasOrphanOverflow(), "H10 预留容量不得触发溢出保守");
        Check(registry.OrphanPendingCount() == 0, "H10 收割后不得残留孤儿责任");
        Check(registry.HasPendingReturn(handle), "H10 最后一份必须留下待交接责任");
    }

    // ── H11：最后归还钩子失败必须保留责任并可原地重试 ──────────────────────
    namespace
    {
        bool RejectLastReturnHandoff(void *, Handle) noexcept { return false; }
        bool AcceptLastReturnHandoff(void *, Handle) noexcept { return true; }
    }

    void TestLastReturnHookFailureRetries()
    {
        Registry registry;
        const Handle handle = MakeHandle(22, 1);

        Share share;
        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "H11 前置：取得唯一份额");

        registry.SetLastReturnHook(&RejectLastReturnHandoff, nullptr);

        Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
              "H11 钩子拒绝时必须返回 HandoffDeferred");
        Check(share.IsValid(), "H11 钩子拒绝后份额必须仍然有效");
        Check(registry.Count(handle) == 1, "H11 钩子拒绝后份额计数不得减少");
        Check(registry.PendingReturnCount() == 1,
              "H11 钩子拒绝必须保留一份待交接预留（不得重复累加）");

        registry.SetLastReturnHook(&AcceptLastReturnHandoff, nullptr);

        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "H11 恢复后原地重试必须完成最后归还");
        Check(registry.Count(handle) == 0, "H11 重试成功后份额必须归零");
        Check(registry.HasPendingReturn(handle), "H11 重试成功后仍须保留待交接责任");
        Check(registry.PendingReturnCount() == 1, "H11 重试不得重复登记待交接");
        Check(registry.GetStats().last_return_handoff_ok == 1,
              "H11 成功交接必须可归因");

        registry.SetLastReturnHook(nullptr, nullptr);
    }

    // ── H12：一次越界析构交接只允许进入发布门一次 ───────────────────────────
    //
    // 析构归还已经先取得发布资格；若「写交接格子」再进入一次发布门，注册表
    // 可能恰在两次准入之间封口，第二次失败会让份额被清空而责任丢失。
    void TestDestroyHandoffPublishesOnce()
    {
        Registry registry;
        const Handle handle = MakeHandle(31, 1);

        Check(registry.EnableOwnerThreadGuard(), "H12 必须能启用拥有者线程守卫");

        Share share;
        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "H12 前置：取得唯一份额");

        struct ForeignDestroyer : public hgl::Thread
        {
            Share *incoming = nullptr;

            bool Execute() override
            {
                Share local = static_cast<Share &&>(*incoming);
                return false;                      // local 在本线程析构
            }
        };

        const uint64 before = registry.PublishEntryCount();

        ForeignDestroyer worker;
        worker.incoming = &share;

        Check(worker.Start(), "H12 越界析构线程必须启动");

        if (!Check(worker.Join(10.0), "H12 越界析构线程必须在限时内结束"))
            worker.StopAndJoin(10.0);

        Check(registry.PublishEntryCount() == before + 1,
              "H12 一次越界析构交接必须只进入发布门一次");
        Check(registry.OrphanPendingCount() == 1,
              "H12 交接责任必须写入预留格子");
        Check(registry.DrainOrphans(), "H12 显式泵动必须收割责任");
        Check(registry.Count(handle) == 0, "H12 泵动后份额必须归零");
    }

    // ── H13：封口恰发生在析构交接期间，责任仍必须保留 ───────────────────────
    struct PublishBarrier
    {
        hgl::Mutex   lock;
        hgl::CondVar cond;
        bool entered  = false;
        bool released = false;
    };

    void PublishBarrierEnter(void *user)
    {
        PublishBarrier *const barrier = static_cast<PublishBarrier *>(user);

        hgl::MutexLock guard(&barrier->lock);

        barrier->entered = true;
        barrier->cond.Broadcast();

        while (!barrier->released)
            barrier->cond.Wait(&barrier->lock, 1.0);
    }

    void TestSealDuringDestroyHandoffKeepsResponsibility()
    {
        Registry registry;
        const Handle handle = MakeHandle(32, 1);

        Check(registry.EnableOwnerThreadGuard(), "H13 必须能启用拥有者线程守卫");

        PublishBarrier barrier;
        registry.SetPublishBarrierForTesting(&PublishBarrierEnter, &barrier);

        Share share;
        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "H13 前置：取得唯一份额");

        struct ForeignDestroyer : public hgl::Thread
        {
            Share *incoming = nullptr;

            bool Execute() override
            {
                Share local = static_cast<Share &&>(*incoming);
                return false;
            }
        };

        ForeignDestroyer worker;
        worker.incoming = &share;

        Check(worker.Start(), "H13 越界析构线程必须启动");

        // 等待交接暂停在「已持有发布资格、尚未写格子」处。
        {
            hgl::MutexLock guard(&barrier.lock);
            const double deadline = GetTimeSec() + 10.0;

            while (!barrier.entered && GetTimeSec() < deadline)
                barrier.cond.Wait(&barrier.lock, 0.05);

            Check(barrier.entered, "H13 交接必须暂停到可控同步点");
        }

        struct Sealer : public hgl::Thread
        {
            Registry *registry = nullptr;
            hgl::atom_bool started{false};
            hgl::atom_bool sealed{false};

            bool Execute() override
            {
                started = true;
                registry->SealForTesting();
                sealed = true;
                return false;
            }
        };

        Sealer sealer;
        sealer.registry = &registry;

        Check(sealer.Start(), "H13 封口线程必须启动");

        {
            const double deadline = GetTimeSec() + 10.0;

            while (!sealer.started.load() && GetTimeSec() < deadline)
                SleepSecond(0.001);
        }

        SleepSecond(0.05);

        // 封口必须等在飞发布退出：这正是旧实现二次准入会失败的窗口。
        Check(!sealer.sealed.load(), "H13 注册表封口必须等待在飞析构交接退出");

        {
            hgl::MutexLock guard(&barrier.lock);
            barrier.released = true;
            barrier.cond.Broadcast();
        }

        Check(worker.Join(10.0), "H13 越界析构线程必须在限时内结束");

        if (!Check(sealer.Join(10.0), "H13 封口线程必须在限时内结束"))
            sealer.StopAndJoin(1.0);

        registry.SetPublishBarrierForTesting(nullptr, nullptr);

        Check(registry.OrphanPendingCount() == 1,
              "H13 封口期间完成的交接责任不得丢失");
        Check(!registry.HasOrphanOverflow(), "H13 不得触发交接不变量破坏");
    }
    // ── H14：注册表/cookie 真实析构后，责任由持久台账承接 ───────────────────
    //
    // H13 只证明「封口期间能写邮箱」，但真实析构会连同邮箱一起销毁。本用例
    // 跨越注册表析构：晚到的归还/析构必须把责任写入更长寿命的台账，并由
    // 显式泵动消费 —— 而不是随 cookie 消失。
    void TestResponsibilitySurvivesRegistryDestruction()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const Handle handle = MakeHandle(33, 1);

        Share escaped;

        {
            Registry registry;
            Check(registry.EnableOwnerThreadGuard(), "H14 必须能启用拥有者线程守卫");
            Check(registry.Acquire(handle, escaped) == HolderAcquireStatus::Ok,
                  "H14 前置：取得唯一份额");
        }

        Check(Ledger::Instance().PendingCount() == 0,
              "H14 仍有在世份额时不得把责任当成已交接");

        // 注册表已析构：显式归还仍按 fail-closed 报告，但责任必须落账。
        Check(escaped.Release() == HolderReleaseStatus::StaleShare,
              "H14 注册表已死时归还仍须 fail-closed");
        Check(Ledger::Instance().PendingCount() == 1,
              "H14 责任必须由持久台账承接，不得随注册表/cookie 消失");
        Check(!Ledger::Instance().HasOverflow(), "H14 台账不得溢出");

        Check(Ledger::Instance().Drain() == 1, "H14 显式泵动必须消费孤儿责任");
        Check(Ledger::Instance().PendingCount() == 0, "H14 泵动后不得残留");

        // 另一条路径：份额析构（而非显式归还）发生在注册表析构之后。
        Share late;

        {
            Registry registry;
            Check(registry.EnableOwnerThreadGuard(), "H14(析构) 必须能启用拥有者线程守卫");
            Check(registry.Acquire(handle, late) == HolderAcquireStatus::Ok,
                  "H14(析构) 前置：取得份额");
        }

        {
            Share local(static_cast<Share &&>(late));
        }

        Check(Ledger::Instance().PendingCount() == 1,
              "H14 注册表析构后的份额析构也必须落账");
        Check(Ledger::Instance().Drain() == 1, "H14 第二次泵动必须消费");
    }

    // ── H15：台账按注册表 owner 分域，互不串账 ─────────────────────────────
    void TestOrphanLedgerIsOwnerScoped()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const Handle h1 = MakeHandle(40, 1);
        const Handle h2 = MakeHandle(41, 1);

        uint64 owner1 = 0;
        uint64 owner2 = 0;

        Share a, b;

        {
            Registry registry;
            Check(registry.EnableOwnerThreadGuard(), "H15 第一个注册表必须启用守卫");
            owner1 = registry.OwnerID();
            Check(registry.Acquire(h1, a) == HolderAcquireStatus::Ok, "H15 前置：第一份份额");
        }

        {
            Registry registry;
            Check(registry.EnableOwnerThreadGuard(), "H15 第二个注册表必须启用守卫");
            owner2 = registry.OwnerID();
            Check(registry.Acquire(h2, b) == HolderAcquireStatus::Ok, "H15 前置：第二份份额");
        }

        Check(owner1 != owner2, "H15 不同注册表实例必须有不同的 owner_id");

        Check(a.Release() == HolderReleaseStatus::StaleShare, "H15 第一个晚到归还必须 fail-closed");
        Check(b.Release() == HolderReleaseStatus::StaleShare, "H15 第二个晚到归还必须 fail-closed");
        Check(Ledger::Instance().PendingCount() == 2, "H15 两份责任必须都落账");

        ValueArray<Ledger::OrphanRecord> out;
        Check(Ledger::Instance().DrainFor(owner1, &out) == 1,
              "H15 按 owner 消费只能拿到本注册表的一条");
        Check(out.GetCount() == 1 && out[0].handle == h1,
              "H15 消费结果必须带回正确身份");
        Check(Ledger::Instance().PendingCountFor(owner2) == 1,
              "H15 消费第一个 owner 不得影响第二个");
        Check(Ledger::Instance().PendingCountFor(owner1) == 0,
              "H15 第一个 owner 消费后必须归零");

        Check(Ledger::Instance().DrainFor(owner2) == 1, "H15 第二个 owner 必须仍可单独消费");
        Check(Ledger::Instance().PendingCount() == 0, "H15 全部消费后不得残留");
    }

    // ── H16：已交给退休簿的待交接身份不得被记为“遗弃” ──────────────────────
    void TestHandedOffResponsibilityIsNotAbandoned()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload = 1;
        int payload2 = 2;

        const Handle handed = map.Acquire(&payload);
        const Handle loose  = map.Acquire(&payload2);

        ResourceDependencyGraph graph;
        ResourceRetireBook<GeometryAssetTag> book(graph);
        Check(book.BindDomain(handed.Domain()), "H16 前置：退休簿绑定管理域");

        uint64 handed_owner = 0;

        {
            Registry registry;
            Check(registry.EnableOwnerThreadGuard(), "H16 交接场景必须启用守卫");
            handed_owner = registry.OwnerID();

            Share share;
            Check(registry.Acquire(handed, share) == HolderAcquireStatus::Ok,
                  "H16 前置：取得待交接份额");
            Check(share.Release() == HolderReleaseStatus::ReleasedLast,
                  "H16 前置：最后一份归还必须进入待交接");
            Check(registry.HandoffPendingReturn(handed, handed.Domain(), book) ==
                  HolderHandoffStatus::Accepted, "H16 前置：退休簿必须受理交接");
        }

        Check(Ledger::Instance().PendingCountFor(handed_owner) == 0,
              "H16 已交给退休簿的待交接身份不得被记为遗弃");

        uint64 loose_owner = 0;

        {
            Registry registry;
            Check(registry.EnableOwnerThreadGuard(), "H16 未交接场景必须启用守卫");
            loose_owner = registry.OwnerID();

            Share share;
            Check(registry.Acquire(loose, share) == HolderAcquireStatus::Ok,
                  "H16 前置：取得未交接份额");
            Check(share.Release() == HolderReleaseStatus::ReleasedLast,
                  "H16 前置：未交接身份进入待交接");
        }

        Check(Ledger::Instance().PendingCountFor(loose_owner) == 1,
              "H16 从未交接的 pending_return 必须被记为遗弃");
        Check(Ledger::Instance().DrainFor(loose_owner) == 1,
              "H16 未交接责任必须可按 owner 消费");
    }

    // ── H17：非拥有者线程封口也必须把责任转入台账 ──────────────────────────
    //
    // 旧实现先置「已转交」位，再因线程不符返回：责任既没落账，拥有者也无法
    // 重试，注册表析构后槽表连同责任一起消失。现在转交读取独立加锁的镜像，
    // 任意线程都能完成。
    void TestSealOffOwnerThreadKeepsResponsibility()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const Handle handle = MakeHandle(52, 1);

        Registry *registry = new Registry();
        Check(registry->EnableOwnerThreadGuard(), "H17 必须能启用拥有者线程守卫");

        const uint64 owner = registry->OwnerID();

        Share share;
        Check(registry->Acquire(handle, share) == HolderAcquireStatus::Ok,
              "H17 前置：取得唯一份额");
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "H17 前置：最后一份归还进入待交接");

        struct ForeignSealer : public hgl::Thread
        {
            Registry *registry = nullptr;
            hgl::atom_bool done{false};

            bool Execute() override
            {
                registry->SealAndTransferResponsibility();
                done = true;
                return false;
            }
        };

        ForeignSealer sealer;
        sealer.registry = registry;

        Check(sealer.Start(), "H17 非拥有者封口线程必须启动");

        if (!Check(sealer.Join(10.0), "H17 封口线程必须在限时内结束"))
            sealer.StopAndJoin(1.0);

        Check(sealer.done.load(), "H17 封口必须执行完成");

        Check(Ledger::Instance().PendingCountFor(owner) == 1,
              "H17 非拥有者线程封口必须把待交接责任转入台账");

        // 拥有者线程随后的析构是幂等的，不得重复落账。
        delete registry;

        Check(Ledger::Instance().PendingCountFor(owner) == 1,
              "H17 析构重复封口不得重复记录同一责任");
        Check(Ledger::Instance().DrainFor(owner) == 1,
              "H17 责任必须可按 owner 消费");
    }

    // ── H18：台账溢出必须按 owner 归因，无法归因的部分单列 ──────────────────
    void TestOrphanLedgerOverflowIsAttributed()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint64 owner_a = 9001;
        const uint64 owner_b = 9002;

        auto record_for = [](const uint64 owner, const uint32 index)
        {
            Ledger::Instance().Record(owner, MakeHandle(index, 1), index + 1, index);
        };

        for (int i = 0; i < Ledger::kMaxRecords; ++i)
            record_for(owner_a, static_cast<uint32>(i));

        Check(Ledger::Instance().PendingCountFor(owner_a) ==
                  static_cast<uint32>(Ledger::kMaxRecords),
              "H18 前置：主记录必须全部计入 owner A");

        // 两个不同 owner 的溢出不得合并到「最后一个」名下。
        record_for(owner_a, 70001);
        record_for(owner_b, 70002);

        Check(Ledger::Instance().PendingCountFor(owner_a) ==
                  static_cast<uint32>(Ledger::kMaxRecords) + 1u,
              "H18 owner A 的溢出必须仍归 owner A");
        Check(Ledger::Instance().PendingCountFor(owner_b) == 1u,
              "H18 owner B 的溢出不得被并入 owner A");
        Check(Ledger::Instance().UnattributedCount() == 0,
              "H18 未超出归因桶上限时不得产生未知残留");

        Check(Ledger::Instance().DrainFor(owner_b) == 1u,
              "H18 只消费本 owner 的溢出");
        Check(Ledger::Instance().PendingCountFor(owner_b) == 0u,
              "H18 owner B 消费后必须归零");
        Check(Ledger::Instance().PendingCountFor(owner_a) ==
                  static_cast<uint32>(Ledger::kMaxRecords) + 1u,
              "H18 消费 owner B 不得影响 owner A");

        Ledger::Instance().Drain();

        // 归因桶也满：剩余责任必须成为全局未知残留，不得冒名归给某个 owner。
        for (int i = 0; i < Ledger::kMaxRecords; ++i)
            record_for(owner_a, static_cast<uint32>(i));

        for (int i = 0; i <= Ledger::kMaxOwnerBuckets; ++i)
            record_for(100000 + static_cast<uint64>(i), 80000 + static_cast<uint32>(i));

        Check(Ledger::Instance().UnattributedCount() == 1u,
              "H18 归因桶溢出必须单列为无法归因的残留");
        Check(Ledger::Instance().PendingCountFor(owner_a) ==
                  static_cast<uint32>(Ledger::kMaxRecords),
              "H18 无法归因的残留不得计入任一 owner");

        for (int i = 0; i < Ledger::kMaxOwnerBuckets; ++i)
            Ledger::Instance().DrainFor(100000 + static_cast<uint64>(i));

        Check(Ledger::Instance().UnattributedCount() == 1u,
              "H18 按 owner 消费不得吞掉无法归因的残留");

        Check(Ledger::Instance().Drain() ==
                  static_cast<uint32>(Ledger::kMaxRecords) + 1u,
              "H18 只有全局泵动能消费剩余责任");
        Check(Ledger::Instance().PendingCount() == 0u, "H18 全局泵动后不得残留");
    }

    // ── H19：退休簿先于请求消亡时，责任必须转回台账 ────────────────────────
    //
    // H16 只覆盖「退休簿仍活着」的情况。若簿先析构，旧实现只留下槽位上的
    // `handed_off` 布尔位，责任随簿一起消失。现在簿析构时按 owner 转回台账。
    void TestRetireBookDestructionReturnsResponsibility()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload = 1;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;

        uint64 owner = 0;

        Registry registry;
        Check(registry.EnableOwnerThreadGuard(), "H19 必须能启用拥有者线程守卫");
        owner = registry.OwnerID();

        {
            ResourceRetireBook<GeometryAssetTag> book(graph);
            Check(book.BindDomain(handle.Domain()), "H19 前置：退休簿绑定管理域");

            Share share;
            Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "H19 前置：取得唯一份额");
            Check(share.Release() == HolderReleaseStatus::ReleasedLast,
                  "H19 前置：最后一份归还进入待交接");
            Check(registry.HandoffPendingReturn(handle, handle.Domain(), book) ==
                  HolderHandoffStatus::Accepted, "H19 前置：退休簿受理交接");

            Check(Ledger::Instance().PendingCountFor(owner) == 0u,
                  "H19 簿受理期间责任不得同时算作孤儿");
        }

        Check(Ledger::Instance().PendingCountFor(owner) == 1u,
              "H19 退休簿消亡必须把未完成责任转回台账");

        Check(Ledger::Instance().DrainFor(owner) == 1u,
              "H19 转回的责任必须可按 owner 消费");
    }

    // ── H20：封口并消费之后晚到的责任仍必须可被发现 ────────────────────────
    //
    // `GraphicsContext::Close` 只在封口时消费一次；其后释放的份额仍会写台账。
    // 旧实现没有任何后续消费者，责任只进不出。
    void TestLateResponsibilityAfterSealIsStillVisible()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const Handle handle = MakeHandle(55, 1);

        Registry registry;
        Check(registry.EnableOwnerThreadGuard(), "H20 必须能启用拥有者线程守卫");

        const uint64 owner = registry.OwnerID();

        Share late;
        Check(registry.Acquire(handle, late) == HolderAcquireStatus::Ok,
              "H20 前置：取得唯一份额");

        registry.SealAndTransferResponsibility();

        Check(Ledger::Instance().DrainFor(owner) == 0u,
              "H20 封口时仍无待交接责任");

        // 封口后才归还：责任只能进入台账，且必须仍可按 owner 发现。
        Check(late.Release() == HolderReleaseStatus::StaleShare,
              "H20 封口后的归还必须 fail-closed");

        Check(Ledger::Instance().PendingCountFor(owner) == 1u,
              "H20 晚到责任必须可由本 owner 发现");
        Check(Ledger::Instance().DrainFor(owner) == 1u,
              "H20 晚到责任必须可消费");

        // 进程级收尾是最后的消费者：再次晚到时也能被发现并清空。
        Share later;
        {
            Registry second;
            Check(second.EnableOwnerThreadGuard(), "H20 第二个注册表必须可启用守卫");
            Check(second.Acquire(MakeHandle(56, 1), later) == HolderAcquireStatus::Ok,
                  "H20 第二个注册表必须发份额");
            second.SealAndTransferResponsibility();
        }

        Check(later.Release() == HolderReleaseStatus::StaleShare,
              "H20 第二个注册表封口后归还必须 fail-closed");

        uint32 late_residue = 0;
        Check(DrainAllRegisteredOrphanLedgers(late_residue) && late_residue >= 1u,
              "H20 进程收尾必须能发现晚到的孤儿责任");
        Check(Ledger::Instance().PendingCount() >= 1u,
              "H20 收尾只报告、不消费：台账记录必须保留到责任真正被履行");
        Check(Ledger::Instance().PendingCountFor(owner) == 0u,
              "H20 已按 owner 消费过的记录不得重新出现");
    }
    // ── H21：同一责任从两条路径到达时只记一条 ──────────────────────────────
    //
    // 封口扫描与封口后晚到的份额归还可能各记一次；它们描述同一份义务。
    void TestOrphanLedgerDeduplicatesIdentity()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint64 owner = 9101;
        const Handle handle = MakeHandle(61, 1);

        Ledger::Instance().Record(owner, handle, 7, 3);
        Ledger::Instance().Record(owner, handle, 7, 3);

        Check(Ledger::Instance().PendingCountFor(owner) == 1u,
              "H21 同一身份的重复记录必须去重为一条责任");

        // 不同 serial = 不同代际 = 另一份责任，不能被合并。
        Ledger::Instance().Record(owner, handle, 8, 4);

        Check(Ledger::Instance().PendingCountFor(owner) == 2u,
              "H21 不同代际的责任必须分别计数");

        Ledger::Instance().Drain();
    }

    // ── H22：台账容量不足时必须在发行前拒绝，而不是事后丢责任 ───────────────
    void TestIssuanceRefusedWhenLedgerIsFull()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint64 owner = 9102;

        for (int i = 0; i < Ledger::kMaxRecords; ++i)
            Ledger::Instance().Record(owner, MakeHandle(static_cast<uint32>(10000 + i), 1),
                                      static_cast<uint64>(i + 1), static_cast<uint32>(i));

        Check(Ledger::Instance().PendingCountFor(owner) ==
                  static_cast<uint32>(Ledger::kMaxRecords),
              "H22 前置：台账必须已满");

        Registry registry;
        Check(registry.EnableOwnerThreadGuard(), "H22 必须能启用拥有者线程守卫");

        Share share;
        const Handle handle = MakeHandle(62, 1);

        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Capacity,
              "H22 台账无法预留责任时发行必须被拒绝");
        Check(!share.IsValid(), "H22 被拒绝的发行不得留下份额");

        const Registry::Stats stats = registry.GetStats();
        Check(stats.live_shares == 0u && stats.live_identities == 0u,
              "H22 被拒绝的发行不得改变任何计数");

        // 释放台账后同一路径必须能正常发行：拒绝是可用性收缩，不是永久失效。
        Ledger::Instance().Drain();

        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "H22 台账恢复容量后发行必须成功");
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "H22 恢复后的份额必须能正常归还");

        Ledger::Instance().Drain();
    }

    // ── H23：非最后份额归还必须归还自己的预留（不得随循环累积）──────────────
    void TestReservationReleasedOnNonLastRelease()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        Registry registry;
        Check(registry.EnableOwnerThreadGuard(), "H23 必须能启用拥有者线程守卫");

        // 必须与长期份额同身份：`is_last` 按身份判定，不同身份每次都是最后一份。
        const Handle handle = MakeHandle(70, 1);

        Share keep;
        Check(registry.Acquire(handle, keep) == HolderAcquireStatus::Ok,
              "H23 前置：长期份额必须发行成功");

        const uint32 baseline = Ledger::Instance().ReservedCount();

        bool all_ok = true;

        // 超过台账容量（4096），证明预留不随「发行-归还」循环增长。
        for (int i = 0; i < 5000; ++i)
        {
            Share temp;

            if (registry.Acquire(handle, temp) != HolderAcquireStatus::Ok)
            {
                all_ok = false;
                break;
            }

            if (temp.Release() != HolderReleaseStatus::Released)
            {
                all_ok = false;
                break;
            }

            if (Ledger::Instance().ReservedCount() != baseline)
            {
                all_ok = false;
                break;
            }
        }

        Check(all_ok, "H23 循环发行/归还 5000 次且预留不得增长");
        Check(Ledger::Instance().ReservedCount() == baseline,
              "H23 循环结束后预留必须回到基线");

        Check(keep.Release() == HolderReleaseStatus::ReleasedLast,
              "H23 最后一份归还必须进入待交接");
        Check(Ledger::Instance().ReservedCount() == baseline,
              "H23 最后份额的责任保留其预留直到被履行");

        // 清理：封口把责任落账，再显式清空台账，避免污染后续用例。
        registry.SealAndTransferResponsibility();
        Ledger::Instance().Drain();
    }

    // ── H26：作废身份必须归还自己的凭据（反复作废不得耗尽台账容量）──────────
    void TestForgetReleasesReservation()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Registry registry;

        const uint32 baseline = Ledger::Instance().ReservedCount();

        bool all_ok = true;

        // 超过 kMaxRecords：旧实现在作废在世槽位时不归还凭据，跑到 4096 次
        // 后发行会被永久拒绝。
        for (int i = 0; i < 5000; ++i)
        {
            int payload = i;
            const Handle handle = map.Acquire(&payload);

            Share share;
            if (registry.Acquire(handle, share) != HolderAcquireStatus::Ok)
            {
                all_ok = false;
                break;
            }

            if (map.Release(handle) != &payload)
            {
                all_ok = false;
                break;
            }

            const HolderForgetResult forgotten = registry.Forget(handle);

            if (forgotten.status != HolderForgetStatus::Forgotten ||
                forgotten.forgotten_shares != 1)
            {
                all_ok = false;
                break;
            }

            if (Ledger::Instance().ReservedCount() != baseline)
            {
                all_ok = false;
                break;
            }
        }

        Check(all_ok, "H26 反复作废/复用身份不得泄漏台账预留");
        Check(Ledger::Instance().ReservedCount() == baseline,
              "H26 结束后预留必须回到基线");

        // 份额随后析构：身份已死，归还只能是 StaleShare，不得再动预留。
        Ledger::Instance().Drain();
    }

    // ── H27：凭据只消费自己那份 —— 未知/重复凭据不得吞掉别人的容量 ──────────
    void TestReservationIsTokenScoped()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint32 baseline = Ledger::Instance().ReservedCount();

        const OrphanReservation a = Ledger::Instance().ReserveResponsibility();
        const OrphanReservation b = Ledger::Instance().ReserveResponsibility();

        Check(a != 0 && b != 0 && a != b, "H27 两次预留必须给出不同凭据");
        Check(Ledger::Instance().ReservedCount() == baseline + 2,
              "H27 前置：两份预留都必须记账");

        // 重复归还 + 未知凭据：都不得扣到 b 头上。
        Ledger::Instance().ReleaseReservation(a);
        Ledger::Instance().ReleaseReservation(a);
        Ledger::Instance().ReleaseReservation(a + 1000000);

        Check(Ledger::Instance().ReservedCount() == baseline + 1,
              "H27 重复/未知凭据不得消费他人预留");

        const Handle handle = MakeHandle(95, 1);

        Ledger::Instance().Record(9301, handle, 1, 0, b);

        Check(Ledger::Instance().ReservedCount() == baseline,
              "H27 记录必须消费自己的凭据");
        Check(Ledger::Instance().PendingCountFor(9301) == 1u,
              "H27 记录必须落账");

        Ledger::Instance().Drain();
    }

    // ── H28：每个待交接槽位都保留自己的凭据（镜像容量覆盖全部槽位）────────
    void TestMultiplePendingResponsibilitiesKeepReservations()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        Registry registry;

        const uint32 baseline = Ledger::Instance().ReservedCount();

        const Handle handles[3] = {MakeHandle(96, 1), MakeHandle(97, 1), MakeHandle(98, 1)};
        Share shares[3];

        bool acquired = true;

        for (int i = 0; i < 3; ++i)
            if (registry.Acquire(handles[i], shares[i]) != HolderAcquireStatus::Ok)
                acquired = false;

        Check(acquired, "H28 前置：三个身份都必须能发行");
        Check(Ledger::Instance().ReservedCount() == baseline + 3,
              "H28 每个在世份额必须各自持有预留");

        bool released = true;

        for (int i = 0; i < 3; ++i)
            if (shares[i].Release() != HolderReleaseStatus::ReleasedLast)
                released = false;

        Check(released, "H28 三份最后归还都必须进入待交接");
        Check(!registry.HasOrphanOverflow(),
              "H28 多个待交接责任不得破坏镜像不变量");
        Check(registry.PendingReturnCount() == 3,
              "H28 三个待交接责任必须同时可见");

        registry.SealAndTransferResponsibility();

        Check(Ledger::Instance().PendingCountFor(registry.OwnerID()) == 3u,
              "H28 封口必须把三份责任各自落账");
        Check(Ledger::Instance().ReservedCount() == baseline,
              "H28 每条记录必须只消费自己的凭据");

        Ledger::Instance().Drain();
    }


    // ── H29：无凭据责任不得挤占预留容量（身份明细不得被溢出掩盖）──────────
    void TestUnbackedRecordsDoNotConsumeReservedCapacity()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint32 baseline_reserved = Ledger::Instance().ReservedCount();

        const OrphanReservation token = Ledger::Instance().ReserveResponsibility();

        Check(token != 0, "H29 前置：必须取得预留凭据");

        const uint64 filler_owner = 9401;

        for (int i = 0; i < Ledger::kMaxRecords + 8; ++i)
            Ledger::Instance().Record(filler_owner, MakeHandle(static_cast<uint32>(i), 1),
                                      static_cast<uint64>(i) + 1, 0);

        uint32 filler_total = 0;
        uint32 filler_overflow = 0;
        ValueArray<Ledger::OrphanRecord> filler_detail;

        Check(Ledger::Instance().SnapshotFor(filler_owner, &filler_detail, &filler_total),
              "H29 填充记录必须可查询");

        const uint32 expected_detail =
            static_cast<uint32>(Ledger::kMaxRecords) - baseline_reserved - 1u;

        Check(filler_detail.GetCount() == static_cast<int>(expected_detail),
              "H29 无凭据记录必须为预留容量让位");

        filler_overflow = filler_total - static_cast<uint32>(filler_detail.GetCount());

        Check(filler_total == static_cast<uint32>(Ledger::kMaxRecords + 8) &&
                  filler_overflow == static_cast<uint32>(Ledger::kMaxRecords + 8) -
                                         expected_detail,
              "H29 被拒的无凭据记录必须如实计入溢出，不得静默丢失");

        const Handle reserved_handle = MakeHandle(1800, 1);

        Ledger::Instance().Record(9402, reserved_handle, 1, 0, token);

        uint32 reserved_count = 0;
        ValueArray<Ledger::OrphanRecord> detail;

        Check(Ledger::Instance().SnapshotFor(9402, &detail, &reserved_count) &&
                  reserved_count == 1u && detail.GetCount() == 1 &&
                  detail[0].handle == reserved_handle && detail[0].serial == 1,
              "H29 有凭据的责任必须保留身份明细，不得被无凭据记录挤成溢出");

        Ledger::Instance().Drain();
    }

    // ── H30：owner 绑定不得先于凭据冲突判定 ─────────────────────────────
    void TestOwnerBindingAfterReservationConflictIsTransactional()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint32 baseline_reserved = Ledger::Instance().ReservedCount();

        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload = 1;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;

        {
            ResourceRetireBook<GeometryAssetTag> book(graph);

            Check(book.BindDomain(handle.Domain()), "H30 前置：退休簿必须绑定域");

            int user = 1;

            const OrphanReservation first  = Ledger::Instance().ReserveResponsibility();
            const OrphanReservation second = Ledger::Instance().ReserveResponsibility();

            Check(first != 0 && second != 0, "H30 前置：两份凭据必须取得");

            Check(book.Request(handle, &user, 0, first) == RetireAcceptStatus::Accepted,
                  "H30 前置：零 owner 记录必须受理");

            Check(book.Request(handle, &user, 7777, second) ==
                      RetireAcceptStatus::ContextConflict,
                  "H30 不同凭据必须返回冲突");

            const auto *records = book.GetRecords();

            Check(records && records->GetCount() == 1 &&
                      (*records)[0].owner_id == 0 &&
                      (*records)[0].reservation == first,
                  "H30 冲突不得先把 owner 绑定到新值");

            Ledger::Instance().ReleaseReservation(second);

            // book 在此析构：owner=0 且持有凭据的记录必须归还凭据（不得泄漏）。
        }

        Check(Ledger::Instance().ReservedCount() == baseline_reserved,
              "H30 零 owner 记录消亡时必须归还凭据");
    }


    // ── H25：查询失败必须表现为「不可判定」，不得冒充「没有责任」────────────
    void TestLedgerQueryFailureIsVisible()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        const uint64 owner = 9201;
        Ledger::Instance().Record(owner, MakeHandle(80, 1), 1, 0);

        uint32 count = 0;
        Check(Ledger::Instance().SnapshotFor(owner, nullptr, &count) && count == 1u,
              "H25 前置：正常快照必须成功且计数正确");

        Ledger::Instance().SetSnapshotFailureForTesting(true);

        count = 0;
        Check(!Ledger::Instance().SnapshotFor(owner, nullptr, &count),
              "H25 快照失败必须返回不可判定");
        Check(!DrainAllRegisteredOrphanLedgers(count),
              "H25 全局泵动查询失败必须返回不可判定");

        Ledger::Instance().SetSnapshotFailureForTesting(false);

        Check(DrainAllRegisteredOrphanLedgers(count) && count >= 1u,
              "H25 恢复后必须能重新查询到责任");

        Ledger::Instance().Drain();
    }

    // ── H24：上下文冲突不得先改写 owner / 预留 / 交接标志 ──────────────────
    void TestOwnerConflictIsTransactional()
    {
        using Ledger = ResourceHolderOrphanLedger<GeometryAssetTag>;

        Ledger::Instance().Drain();

        GenerationalSlotMap<GeometryAssetTag, int> map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        int payload = 1;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;

        Registry registry;
        Check(registry.EnableOwnerThreadGuard(), "H24 必须能启用拥有者线程守卫");

        const uint64 owner = registry.OwnerID();

        Share share;
        Check(registry.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "H24 前置：取得唯一份额");
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "H24 前置：最后一份归还进入待交接");

        const uint32 reserved_before = Ledger::Instance().ReservedCount();

        {
            ResourceRetireBook<GeometryAssetTag> book(graph);
            Check(book.BindDomain(handle.Domain()), "H24 前置：退休簿绑定管理域");

            // 直接以 user A 受理（owner 为零）。
            int user_a = 1;
            int user_b = 2;

            Check(book.Request(handle, &user_a) == RetireAcceptStatus::Accepted,
                  "H24 前置：直接受理必须成功");

            // user B 交接：上下文冲突，且任何字段都不许被改写。
            Check(registry.HandoffPendingReturn(handle, handle.Domain(), book, &user_b) ==
                      HolderHandoffStatus::ContextConflict,
                  "H24 不同 user 的交接必须报告 ContextConflict");

            const auto *records = book.GetRecords();

            Check(records && records->GetCount() == 1 &&
                      (*records)[0].owner_id == 0 &&
                      !(*records)[0].HoldsReservation(),
                  "H24 冲突不得改写 owner 或预留归属");
            Check(Ledger::Instance().ReservedCount() == reserved_before,
                  "H24 冲突不得释放或转移预留");
            Check(registry.HasPendingReturn(handle),
                  "H24 冲突后待交接责任必须原样保留");

            // user A 接管：绑定 owner 并转移预留。
            Check(registry.HandoffPendingReturn(handle, handle.Domain(), book, &user_a) ==
                      HolderHandoffStatus::AlreadyPending,
                  "H24 相容上下文必须幂等接管");
            Check((*records)[0].owner_id == owner,
                  "H24 接管必须补登记 owner");
            Check((*records)[0].HoldsReservation(),
                  "H24 接管必须转移预留归属");
            Check(Ledger::Instance().ReservedCount() == reserved_before,
                  "H24 转移不得归还台账容量");

            // 簿在此析构：未完成记录必须按 owner 落账。
        }

        Check(Ledger::Instance().PendingCountFor(owner) == 1u,
              "H24 簿先析构必须把责任转回台账");

        Ledger::Instance().Drain();
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceHolderRights"));

    TestIndependentShares();
    TestDestructorAndIdempotentRelease();
    TestMoveSwapsObligations();
    TestCapacityIsExplicit();
    TestForgetInvalidatesOldShares();
    TestReleaseAfterRegistryDestroyed();
    TestLastReturnRetainsResponsibility();
    TestHandoffClosesAdmissionBeforeCountZero();
    TestUnavailableAuthorityKeepsReturn();
    TestClearRetainsEachIdentity();
    TestReapStalePendingReturns();
    TestCloseProtocolReapsBeforeSeal();
    TestOwnerThreadGuard();
    TestForeignThreadDestroyAdopts();
    TestHandoffDuringCloseKeepsResponsibility();
    TestOrphanCapacityScalesWithShares();
    TestLastReturnHookFailureRetries();
    TestDestroyHandoffPublishesOnce();
    TestSealDuringDestroyHandoffKeepsResponsibility();
    TestResponsibilitySurvivesRegistryDestruction();
    TestOrphanLedgerIsOwnerScoped();
    TestHandedOffResponsibilityIsNotAbandoned();
    TestSealOffOwnerThreadKeepsResponsibility();
    TestOrphanLedgerOverflowIsAttributed();
    TestRetireBookDestructionReturnsResponsibility();
    TestLateResponsibilityAfterSealIsStillVisible();
    TestOrphanLedgerDeduplicatesIdentity();
    TestReservationReleasedOnNonLastRelease();
    TestForgetReleasesReservation();
    TestReservationIsTokenScoped();
    TestMultiplePendingResponsibilitiesKeepReservations();
    TestUnbackedRecordsDoNotConsumeReservedCapacity();
    TestOwnerBindingAfterReservationConflictIsTransactional();
    TestOwnerConflictIsTransactional();
    TestLedgerQueryFailureIsVisible();

    TestIssuanceRefusedWhenLedgerIsFull();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceHolderRights: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceHolderRights: %d 项全部通过 ===", g_passed);
    return 0;
}
