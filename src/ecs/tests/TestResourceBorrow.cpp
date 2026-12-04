// TestResourceBorrow.cpp —— R2-1：CPU 短借用必须推迟物理回收，且恰好归还一次
//
// 背景：句柄化把「逻辑失效」与「物理回收」解耦。CPU 侧还需要一个中间态：
// 调用方正在读这块数据，资源却被判定失效 —— 此时立刻销毁就是 UAF。
//
// 契约：
//   B1 有效句柄可借用；失效句柄借用失败并计入失配；
//   B2 借用期间 Release：句柄立即失效（新借用失败），但载荷**不**交还；
//   B3 最后一次借用归还后，载荷才进入 pending_released，且恰好一次；
//   B4 多次借用：载荷保留到最后一次归还；期间槽位不得被复用；
//   B5 RAII 移动语义不得造成双重归还；
//   B6 InvalidateAll（关闭/设备重建）同样推迟到借用归还；
//   B7 重复归还被拒，不得减少别人的借用计数；
//   B8 pending_released 可被取走并清空；
//   B9 借用不得让已失效的资源重新可解析。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceBorrow`，退出码 0 = 全部通过。

#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using GeoMap    = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using GeoBorrow = ResourceBorrow<GeometryAssetTag, Payload>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceBorrow 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void InitMap(GeoMap &map)
    {
        map.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    }

    // ── B1：基本借用 ─────────────────────────────────────────────────────
    void TestBorrowBasics()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        {
            GeoBorrow borrow(map, handle);

            Check(borrow.IsValid(), "B1 有效句柄必须可借用");
            Check(borrow.Get() == &payload, "B1 借用必须解析到同一载荷");
            Check(borrow.GetHandle() == handle, "B1 借用必须保留原句柄");
            Check(map.GetStats().borrowed_count == 1, "B1 借用计数必须为 1");
        }

        Check(map.GetStats().borrowed_count == 0, "B1 析构后借用计数必须归零");
        Check(map.GetStats().borrow_acquired == 1, "B1 必须记录一次借用");
        Check(map.GetStats().borrow_released == 1, "B1 必须记录一次归还");

        // 失效句柄借用失败，并且原因可归因。
        GeometryHandle bogus = GeometryHandle::Make(map.GetDomain(), GeometryHandle::SlotRef{999, 1});

        BorrowStatus reason = BorrowStatus::Ok;
        GeoBorrow failed(map, bogus);
        Check(!failed.IsValid(), "B1 失效句柄借用必须失败");
        Check(failed.GetStatus() == BorrowStatus::StaleIdentity,
              "B1 失败借用必须给出 StaleIdentity 原因");
        Check(map.GetStats().borrow_rejected_stale >= 1, "B1 失败借用必须计入失配");

        ResourceBorrow<GeometryAssetTag, Payload> via_factory =
            GeoBorrow::TryBorrow(map, bogus, &reason);
        Check(!via_factory.IsValid() && reason == BorrowStatus::StaleIdentity,
              "B1 TryBorrow 必须把原因交给调用方");
    }

    // ── B2/B3：借用期间释放 -> 推迟，归还后交还 ──────────────────────────
    void TestReleaseDuringBorrowIsDeferred()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        GeoBorrow borrow(map, handle);
        Check(borrow.IsValid(), "B2 前置：必须已借用");

        // 借用期间请求释放。
        Check(map.Release(handle) == nullptr,
              "B2 借用期间释放不得交还载荷");
        Check(map.GetStats().blocked_release_count == 1,
              "B2 推迟释放必须计数");

        // 逻辑失效立即生效。
        Check(nullptr == map.PeekForDiagnostics(handle), "B2 释放后句柄必须立即失效");
        Check(map.GetStats().live_count == 0, "B2 逻辑存活数必须归零");

        // 载荷仍然有效，借用方可继续读完。
        Check(borrow.Get() == &payload, "B2 借用期内载荷必须仍然有效");
        Check(payload.tag == 0, "B2 借用期内载荷内容必须可读");

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(0 == pending.GetCount(),
              "B3 借用未归还时不得进入推迟释放表");

        // 归还是由析构触发的。
        borrow.Reset();

        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "B3 最后一次归还后必须交出载荷");
        Check(pending[0] == &payload, "B3 交出的必须是原载荷");
        Check(map.GetStats().deferred_released == 1, "B3 推迟释放必须恰好一次");

        // 取走后表内不再持有。
        GeoMap::Stats s = map.GetStats();
        Check(s.free_count == 1, "B3 载荷交出后槽位必须变为可复用");
    }

    // ── B4：多次借用必须等到最后一次 ─────────────────────────────────────
    void TestMultipleBorrows()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        GeoBorrow first(map, handle);
        GeoBorrow second(map, handle);

        Check(map.GetStats().borrowed_count == 2, "B4 两次借用必须计数为 2");

        Check(map.Release(handle) == nullptr, "B4 释放必须被推迟");

        first.Reset();

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(0 == pending.GetCount(),
              "B4 还剩一个借用时不得交出载荷（否则另一个借用就是 UAF）");
        Check(map.GetStats().live_count == 0, "B4 逻辑失效已生效");
        Check(second.IsValid(), "B4 剩余借用必须仍然有效");

        second.Reset();

        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "B4 最后一次归还后才交出载荷");
    }

    // ── B4：借用期间槽位不得被复用 ───────────────────────────────────────
    void TestSlotNotReusedWhileBorrowed()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const uint32 index = ha.Index();

        GeoBorrow borrow(map, ha);
        map.Release(ha);
        Check(borrow.IsValid(), "B4 前置：借用仍有效");

        // 再分配：如果槽位被复用，借用方就会看到 b。
        const GeometryHandle hb = map.Acquire(&b);
        Check(hb.IsValid(), "B4 必须仍能分配新槽位");

        Check(hb.Index() != index,
              "B4 借用中的槽位绝不能被复用（否则借用方读到别人的对象）");
        Check(borrow.Get() == &a, "B4 借用载荷不得被替换");
    }

    // ── B4b：控制块在索引扩容后地址不变（rh1-control-store）────────────
    void TestControlBlockStableAcrossGrowth()
    {
        GeoMap map; InitMap(map);

        // 用堆上独立样例值，避免 1000 个局部对象一起析构的顺序干扰。
        static Payload first_payload;
        static Payload others[1024];

        const GeometryHandle first = map.Acquire(&first_payload);
        Check(first.IsValid(), "B4b 首个登记必须成功");

        GeoBorrow borrow(map, first);
        Check(borrow.IsValid() && borrow.Get() == &first_payload, "B4b 前置：借用可用");

        int acquired = 0;
        for (int i = 0; i < 1024; ++i)
        {
            const GeometryHandle h = map.Acquire(&others[i]);
            if (!h.IsValid())
                break;
            ++acquired;
        }

        Check(acquired == 1024, "B4b 扩容期间必须全部登记成功");
        Check(map.Capacity() >= 1025, "B4b 索引必须确实扩容过");

        // 控制块地址稳定：扩容后借用仍指向同一载荷，且归还仍能定位到槽位。
        Check(borrow.Get() == &first_payload, "B4b 扩容不得搬迁控制块（借用载荷必须不变）");
        Check(map.PeekForDiagnostics(first) == &first_payload, "B4b 扩容后句柄必须仍可解析");

        Payload *released = map.Release(first);
        Check(released == nullptr, "B4b 借用中的释放必须被推迟");
        Check(map.GetStats().blocked_release_count == 1, "B4b 必须计入推迟释放");

        borrow.Reset();
        Check(map.GetStats().borrow_released == 1, "B4b 归还必须被记录");

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(pending.GetCount() == 1 && pending[0] == &first_payload,
              "B4b 最后一次归还后必须交出同一载荷");
    }

    // ── B5：移动语义恰好归还一次 ─────────────────────────────────────────
    void TestMoveReturnsExactlyOnce()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);

        GeoBorrow outer(map, handle);
        Check(outer.IsValid(), "B5 前置：必须已借用");

        {
            GeoBorrow inner = static_cast<GeoBorrow &&>(outer);
            Check(inner.IsValid(), "B5 移动后目标必须有效");
            Check(!outer.IsValid(), "B5 移动后源必须为空");

            map.Release(handle);

            Check(map.GetStats().borrowed_count == 1,
                  "B5 移动不得增加借用计数");
        }   // inner 析构：归还一次

        Check(map.GetStats().borrowed_count == 0, "B5 必须恰好归还一次");
        Check(map.GetStats().borrow_released == 1, "B5 归还次数必须为 1");
        Check(map.GetStats().deferred_released == 1, "B5 载荷必须恰好交出一次");

        // 源对象析构不得再归还一次。
        Check(map.GetStats().borrow_released == 1,
              "B5 被移动的源对象析构不得重复归还");
    }

    // ── B6：InvalidateAll 同样推迟 ───────────────────────────────────────
    void TestInvalidateAllDefersForBorrows()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);

        GeoBorrow borrow(map, ha);

        map.InvalidateAll();

        Check(map.GetStats().live_count == 0, "B6 InvalidateAll 必须让逻辑全部失效");
        Check(borrow.Get() == &a, "B6 借用中的载荷必须仍然有效");
        Check(hb.IsValid(), "B6 前置：另一个句柄曾是有效的");

        ValueArray<Payload *> pending;
        map.TakePendingReleased(pending);
        Check(0 == pending.GetCount(),
              "B6 还有借用时不得交出任何载荷");

        borrow.Reset();

        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "B6 借用归还后必须交出借用中的载荷");
        Check(pending[0] == &a, "B6 交出的必须是借用中的那个载荷");
    }

    // ── B7：重复归还必须被拒 ─────────────────────────────────────────────
    void TestDuplicateReturnRejected()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        const GeometryHandle other  = map.Acquire(&payload);

        GeoBorrow first(map, handle);
        GeoBorrow second(map, other);

        Check(first.IsValid() && first.Get() == &payload, "B7 前置：借用必须成功");
        Check(second.IsValid() && second.Get() == &payload, "B7 前置：第二次借用必须成功");

        Check(map.ReturnBorrow(handle), "B7 首次归还必须成功");
        Check(!map.ReturnBorrow(handle), "B7 重复归还必须被拒");

        Check(map.GetStats().borrowed_count == 1,
              "B7 重复归还不得减少别人的借用计数");
        Check(map.GetStats().borrow_released == 1, "B7 归还计数不得重复累加");

        Check(map.ReturnBorrow(other), "B7 另一个借用仍必须可正常归还");
        Check(map.GetStats().borrowed_count == 0, "B7 全部归还后计数必须归零");
    }

    // ── B9：借用不得让失效资源重新可解析 ─────────────────────────────────
    void TestBorrowDoesNotRevive()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        GeoBorrow borrow(map, handle);

        map.Release(handle);

        Check(nullptr == map.PeekForDiagnostics(handle),
              "B9 借用不得让已失效的资源重新可解析");
        Check(!map.IsAlive(handle), "B9 IsAlive 必须仍为假");

        GeoBorrow again(map, handle);
        Check(!again.IsValid(), "B9 失效后不得再取得新借用");
    }

    // ── B10：owner 先销毁，借用归还仍必须安全（rh1-control-store）────────
    void TestOwnerDestructionKeepsBorrowSafe()
    {
        static Payload payload;

        AutoDelete<GeoMap> owner(new GeoMap());
        InitMap(*owner);

        const GeometryHandle handle = owner->Acquire(&payload);
        Check(handle.IsValid(), "B10 前置：登记必须成功");

        // 借用与控制存储共享所有权：先把强引用留下，模拟外部观察者。
        SharedPtr<GeoMap::Store> store = owner->ShareControlStore();
        Check(store.valid(), "B10 必须能取到共享控制存储");

        GeoBorrow borrow(*owner, handle);
        Check(borrow.IsValid() && borrow.Get() == &payload, "B10 前置：借用可用");

        // 借用期内请求释放：推迟到归还，且句柄立即失效。
        Check(nullptr == owner->Release(handle), "B10 借用期内释放必须被推迟");
        Check(!owner->IsAlive(handle), "B10 释放后句柄必须立即失效");

        // 所有者先销毁：旧实现这里会让借用保存的 Map* 悬空。
        owner = nullptr;

        Check(borrow.IsValid(), "B10 owner 销毁后借用载荷必须仍然有效");
        Check(borrow.Get() == &payload, "B10 owner 销毁后不得换载荷");
        Check(payload.tag == 0, "B10 owner 销毁后载荷内容必须仍可读");

        // 身份已经无法通过原表解析，但借用归还必须成功且不触碰已死 owner。
        borrow.Reset();

        Check(store->GetStats().borrow_released == 1, "B10 归还必须被记录");
        Check(store->GetStats().deferred_released == 1,
              "B10 归还后控制存储必须走完推迟释放（说明它仍存活）");
        Check(store->GetStats().borrowed_count == 0, "B10 归还后借用计数必须归零");

        ValueArray<Payload *> pending;
        store->TakePendingReleased(pending);
        Check(1 == pending.GetCount() && pending[0] == &payload,
              "B10 推迟释放的载荷必须可被观察者取走（不 UAF、不丢失）");
    }

    // ── B11：独立活目录解析（rh1-authority-access）─────────────────────────
    void TestAuthorityDirectoryResolution()
    {
        static Payload payload;

        AutoDelete<GeoMap> owner(new GeoMap());
        InitMap(*owner);

        const GeometryHandle handle = owner->Acquire(&payload);
        Check(handle.IsValid(), "B11 前置：登记必须成功");

        Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == &payload,
              "B11 活目录必须能只凭句柄解析载荷");
        Check(GetResourceAuthorityDirectory().Find(handle.Domain()).valid(),
              "B11 登记后目录必须能查到该域");

        // 用原始字伪造一个「类型不同」的句柄：运行时 kind 校验必须拒绝。
        const TextureHandle forged =
            TextureHandle::FromRaw(handle.LowWord(), handle.HighWord());
        Check(ResolveLiveResource<TextureAssetTag, Payload>(forged) == nullptr,
              "B11 伪造 kind 的解析必须拒绝");

        // owner 析构：目录条目必须注销，旧句柄不得再解析到任何东西。
        const uint64 domain = handle.Domain();
        owner = nullptr;

        Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == nullptr,
              "B11 owner 析构后旧句柄必须 fail-closed（不访问已死表）");
        Check(!GetResourceAuthorityDirectory().Find(domain).valid(),
              "B11 owner 析构后目录条目必须注销");
    }

    // ── B12：借用未归还时关闭必须阻塞，归还后可重试（rh2-domain-close-leases）──
    void TestTryCloseBlockedByBorrow()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        Payload other;

        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "B12 前置：登记必须成功");

        GeoBorrow borrow(map, handle);
        Check(borrow.IsValid(), "B12 前置：借用必须成功");

        Check(map.TryClose() == GeoMap::CloseResult::BlockedByUses,
              "B12 有借用时关闭必须返回 BlockedByUses");
        Check(!map.IsAlive(handle), "B12 关闭尝试必须立即禁止新解析");
        Check(!map.Acquire(&other).IsValid(), "B12 Closing 域禁止新登记");
        Check(borrow.Get() == &payload, "B12 被阻塞时借用载荷必须仍然有效");

        // 阻塞状态下必须仍可归还，归还后重试成功。
        borrow.Reset();
        Check(map.TryClose() == GeoMap::CloseResult::Closed,
              "B12 归还后重试关闭必须成功");
        Check(map.TryClose() == GeoMap::CloseResult::AlreadyClosed,
              "B12 重复关闭必须可判定为 AlreadyClosed");
    }
    // ── B13：关闭中的域拒绝新借用，已有借用仍可读可归还（rh2-borrow）──────
    void TestClosingRejectsNewBorrow()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "B13 前置：登记必须成功");

        GeoBorrow existing(map, handle);
        Check(existing.IsValid(), "B13 前置：借用必须成功");

        // 关闭尝试：已有借用使其阻塞，但域已进入 Closing。
        Check(map.TryClose() == GeoMap::CloseResult::BlockedByUses,
              "B13 有借用时关闭必须被阻塞");

        const uint64 before_rejected_closing = map.GetStats().borrow_rejected_closing;

        BorrowStatus reason = BorrowStatus::Ok;
        Payload *      raw    = &payload;

        const BorrowStatus status = map.TryBorrow(handle, raw);
        Check(status == BorrowStatus::Closing,
              "B13 Closing 域的新借用必须给出 Closing 原因，而不是笼统失败");
        Check(raw == nullptr, "B13 失败借用不得交出载荷");
        Check(map.GetStats().borrow_rejected_closing == before_rejected_closing + 1,
              "B13 Closing 拒绝必须单独计数");

        GeoBorrow rejected = GeoBorrow::TryBorrow(map, handle, &reason);
        Check(!rejected.IsValid() && reason == BorrowStatus::Closing,
              "B13 工厂路径同样必须报告 Closing");

        // 已有借用不受影响：仍可读，仍可归还。
        Check(existing.Get() == &payload, "B13 已有借用必须仍然有效");
        Check(map.GetStats().borrowed_count == 1,
              "B13 被拒的新借用不得改变借用计数");

        existing.Reset();
        Check(map.GetStats().borrowed_count == 0, "B13 归还后借用计数必须归零");
        Check(map.GetStats().borrow_released >= 1, "B13 归还必须被记录");

        // 归还后重试关闭必须能完成。
        Check(map.TryClose() == GeoMap::CloseResult::Closed,
              "B13 归还后重试关闭必须成功");
    }
    // ── B14：在途释放任务同样阻塞关闭（rh2-domain-close-leases）────────────
    void TestTryCloseBlockedByReleaseTask()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        ResourceReleaseContext release_context(4);
        map.BindReleaseContext(&release_context);

        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "B14 前置：登记必须成功");

        ReleaseTicket ticket;
        Check(release_context.Reserve(1, ticket), "B14 前置：释放任务必须预留成功");
        Check(release_context.Submit(ticket), "B14 前置：释放任务必须提交成功");

        Check(map.TryClose() == GeoMap::CloseResult::BlockedByUses,
              "B14 有在途释放任务时必须返回 BlockedByUses");
        Check(!map.IsAlive(handle), "B14 关闭尝试必须立即禁止新解析");
        Check(map.PendingReleaseTaskCount() == 1, "B14 任务不得被关闭吞掉");

        // 任务完成后重试关闭必须成功。
        Check(release_context.AcceptResult(ticket, 1) == ReleaseResultCode::Accepted,
              "B14 任务必须可正常完成");
        Check(map.PendingReleaseTaskCount() == 0, "B14 完成后不得再有在途任务");
        Check(map.TryClose() == GeoMap::CloseResult::Closed,
              "B14 任务完成后重试关闭必须成功");

        map.BindReleaseContext(nullptr);
    }

    // ── B15：归还后结论必须是 Released，不得继续报告 Ok（rh2-borrow）────────
    void TestResetReportsReleasedNotOk()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "B15 前置：登记必须成功");

        GeoBorrow borrow(map, handle);
        Check(borrow.GetStatus() == BorrowStatus::Ok, "B15 前置：成功借用的结论必须是 Ok");

        borrow.Reset();
        Check(!borrow.IsValid(), "B15 归还后不得仍是有效租约");
        Check(borrow.GetStatus() == BorrowStatus::Released,
              "B15 归还后结论必须改成 Released（旧实现仍报告 Ok）");
        Check(nullptr == borrow.Get(), "B15 归还后不得再交出载荷");

        // 重复 Reset 安全，结论保持 Released。
        borrow.Reset();
        Check(borrow.GetStatus() == BorrowStatus::Released, "B15 重复归还后结论不得改写");

        // 移动赋值同样要先归还旧租约，结论随后跟随新租约。
        GeoBorrow first(map, handle);
        GeoBorrow second(map, handle);
        Check(second.GetStatus() == BorrowStatus::Ok, "B15 前置：第二份借用必须成功");
        second = static_cast<GeoBorrow &&>(first);
        Check(second.GetStatus() == BorrowStatus::Ok, "B15 移动后结论必须跟随新租约");
        Check(first.GetStatus() == BorrowStatus::StoreUnavailable,
              "B15 被移动走的对象不得冒充有效租约");

        // 借用失败的结论必须保留真实原因，不能被归还路径改写成 Released。
        const GeometryHandle forged = GeometryHandle::FromRaw(0, handle.HighWord());
        GeoBorrow failed(map, forged);
        Check(!failed.IsValid(), "B15 前置：伪造句柄不得借用成功");
        Check(failed.GetStatus() != BorrowStatus::Ok && failed.GetStatus() != BorrowStatus::Released,
              "B15 失败结论必须保留原因码（不冒充已归还）");
        failed.Reset();
        Check(failed.GetStatus() != BorrowStatus::Ok, "B15 失败对象 Reset 后不得报告 Ok");
    }

    // ── B16：裸指针窥探逐次计数，租约借用不计入（rh2-borrow）───────────────
    void TestUnleasedPeekIsAttributable()
    {
        GeoMap map; InitMap(map);
        Payload a;
        Payload b;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);
        Check(ha.IsValid() && hb.IsValid(), "B16 前置：两份登记必须成功");
        Check(0 == map.GetUnleasedPeekCount(), "B16 前置：新表不得有窥探计数");

        Check(map.PeekForDiagnostics(ha) == &a, "B16 窥探必须解析到载荷");
        Check(1 == map.GetUnleasedPeekCount(), "B16 每次裸指针窥探必须计数");

        const GeoMap &const_map = map;
        Check(nullptr != const_map.PeekForDiagnostics(hb), "B16 常量视图同样必须解析");
        Check(2 == map.GetUnleasedPeekCount(), "B16 常量路径同样必须计数");

        const uint64 before = map.GetUnleasedPeekCount();
        {
            GeoBorrow borrow = GeoBorrow::Borrow(map, hb);
            Check(borrow.IsValid() && borrow.Get() == &b, "B16 Borrow 工厂必须给出可用租约");
            Check(before == map.GetUnleasedPeekCount(), "B16 走租约的解析不得计入窥探");
        }

        Check(map.GetStats().borrow_acquired == 1, "B16 走租约的解析必须计入借用");
        Check(before == map.GetUnleasedPeekCount(), "B16 归还租约也不得计入窥探");

        // 失效句柄的窥探同样计数：生产路径的每次裸指针访问都可归因，含失败访问。
        Check(nullptr != map.Release(ha), "B16 前置：无借用时释放必须立即交还载荷");
        Check(nullptr == map.PeekForDiagnostics(ha), "B16 失效句柄必须解析为空");
        Check(before + 1 == map.GetUnleasedPeekCount(),
              "B16 对失效句柄的窥探同样必须计数（失败也要可归因）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceBorrow"));

    TestBorrowBasics();
    TestReleaseDuringBorrowIsDeferred();
    TestMultipleBorrows();
    TestSlotNotReusedWhileBorrowed();
    TestControlBlockStableAcrossGrowth();
    TestMoveReturnsExactlyOnce();
    TestInvalidateAllDefersForBorrows();
    TestDuplicateReturnRejected();
    TestBorrowDoesNotRevive();
    TestOwnerDestructionKeepsBorrowSafe();
    TestAuthorityDirectoryResolution();
    TestTryCloseBlockedByBorrow();
    TestClosingRejectsNewBorrow();
    TestTryCloseBlockedByReleaseTask();
    TestResetReportsReleasedNotOk();
    TestUnleasedPeekIsAttributable();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceBorrow: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceBorrow: %d 项全部通过 ===", g_passed);
    return 0;
}
