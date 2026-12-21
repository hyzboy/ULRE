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
//   B17 关闭被阻塞时必须逐项给出「谁在挡」（借用 / 在途任务 / 在世租约 / 依赖边）；
//   B18 仅依赖租约在场也要阻塞关闭，手动边不阻塞但可按域归因清理；
//   B19 跨 owner 生存与同址（同槽换代、新域新 owner）重建都不得让旧身份复活；
//   B20 违约关闭（带着占用析构）不 UAF、不吞回收任务，且与准入关闭可区分。
//   B21 槽表寿命凭据与存储寿命分离：表析构后凭据必须关闭，即使存储仍被借用钉住。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceBorrow`，退出码 0 = 全部通过。

#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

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

    // ── B21：槽表寿命凭据必须与「存储还活着」可区分（rh-p1c-table-lifetime）────
    //
    // 控制存储被借用租约持着强引用时，`WeakPtr::lock()` 成功只证明控制块内存有效，
    // 不证明包裹它的 facade 还在世。遥测曾把前者当后者用，导致在已析构的槽表上取统计。
    void TestTableLifetimeIsDistinctFromStoreLifetime()
    {
        static Payload payload;

        AutoDelete<GeoMap> owner(new GeoMap());
        InitMap(*owner);

        const GeometryHandle handle = owner->Acquire(&payload);
        Check(handle.IsValid(), "B21 前置：登记必须成功");

        SharedPtr<GeoMap::Store> store = owner->ShareControlStore();
        Check(store.valid() && store->IsTableAlive(),
              "B21 槽表在世时寿命凭据必须为真");

        GeoBorrow borrow(*owner, handle);
        Check(borrow.IsValid(), "B21 前置：借用可用");

        // 所有者先死，借用后还 —— 这条既有契约正是「存储寿命 > 槽表寿命」的来源。
        owner = nullptr;

        Check(store.valid(), "B21 借用未归还时控制存储必须仍存活");
        Check(!store->IsTableAlive(),
              "B21 槽表析构后寿命凭据必须关闭（存储活着不等于表活着）");

        borrow.Reset();
        Check(!store->IsTableAlive(), "B21 归还不得让已析构的槽表复活");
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

    // ── B17：关闭阻塞必须逐项可归因，占用清完后按顺序重试（rh2-domain-close-leases）──
    void TestCloseBlockersAreAttributable()
    {
        static Payload geo_payload;
        static Payload tpl_payload;
        static Payload late_payload;

        GeoMap map;
        InitMap(map);

        GenerationalSlotMap<ModelTemplateTag, Payload> templates;
        templates.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        ResourceDependencyGraph graph;
        ResourceReleaseContext  release_context(4);
        map.BindReleaseContext(&release_context);

        const GeometryHandle geo = map.Acquire(&geo_payload);
        const auto           tpl = templates.Acquire(&tpl_payload);
        Check(geo.IsValid() && tpl.IsValid(), "B17 前置：两端登记必须成功");

        GeoBorrow borrow(map, geo);
        Check(borrow.IsValid(), "B17 前置：借用必须成功");

        ResourceDependencyLease lease;
        Check(graph.Acquire(ResourceRef::Of(tpl), ResourceRef::Of(geo), "geometry", lease),
              "B17 前置：字段级租约必须登记成功");

        ReleaseTicket ticket;
        Check(release_context.Reserve(1, ticket), "B17 前置：释放任务必须预留成功");
        Check(release_context.Submit(ticket), "B17 前置：释放任务必须提交成功");

        // 只读窥探：先看清「谁在挡」，且不得改变任何状态
        const GeoMap::CloseBlockers peek = map.PeekCloseBlockers(&graph);
        Check(1 == peek.borrow_slots, "B17 窥探必须报出借用槽数");
        Check(1 == peek.pending_release_tasks, "B17 窥探必须报出在途回收任务数");
        Check(1 == peek.dependency_leases, "B17 窥探必须报出指向本域的在世租约数");
        Check(1 == peek.dependency_edges, "B17 窥探必须报出指向本域的依赖边数");
        Check(!map.ClosedViaAdmission(), "B17 窥探不得把域记成已准入关闭");
        Check(borrow.Get() == &geo_payload, "B17 窥探不得影响既有借用");

        // 三种占用同时在场：租约单独归因，绝不再和借用混成一个笼统结论
        GeoMap::CloseBlockers blockers;
        Check(GeoMap::CloseResult::BlockedByLeases == map.TryClose(&graph, &blockers),
              "B17 在世租约在场时关闭必须返回 BlockedByLeases");
        Check(1 == blockers.borrow_slots && 1 == blockers.pending_release_tasks &&
              1 == blockers.dependency_leases,
              "B17 阻塞结论必须逐项给出占用数");
        Check(1 == blockers.dependency_edges, "B17 阻塞结论必须同时报出依赖边数");
        Check(!map.ClosedViaAdmission(), "B17 被阻塞的关闭不得算作准入通过");
        Check(borrow.Get() == &geo_payload, "B17 阻塞期间借用载荷必须仍可读");
        Check(1 == map.PendingReleaseTaskCount(), "B17 在途任务不得被关闭吞掉");
        Check(!map.IsAlive(geo), "B17 关闭尝试必须立刻禁止新解析");

        Payload *probe = &geo_payload;
        Check(BorrowStatus::Ok != map.TryBorrow(geo, probe), "B17 Closing 域不得允许新借用");
        Check(nullptr == probe, "B17 被拒的借用不得交出载荷");
        Check(!map.Acquire(&late_payload).IsValid(),
              "B17 Closing 域不得允许新登记（第一步就挡住新生产）");

        // 归还租约 → 结论改成「借用/任务」阻塞，且逐项衰减可见
        Check(lease.Release(), "B17 租约必须能正常归还");
        Check(GeoMap::CloseResult::BlockedByUses == map.TryClose(&graph, &blockers),
              "B17 租约归还后应只剩借用与任务阻塞");
        Check(0 == blockers.dependency_leases, "B17 归还后在世租约必须清零");
        Check(1 == blockers.borrow_slots && 1 == blockers.pending_release_tasks,
              "B17 剩余占用必须继续逐项可归因");
        Check(0 == graph.LiveLeasesOnDomain(map.GetDomain()), "B17 归还后本域在世租约普查必须为 0");

        // 归还借用 → 只剩任务
        borrow.Reset();
        Check(GeoMap::CloseResult::BlockedByUses == map.TryClose(&graph, &blockers),
              "B17 在途任务仍在场时必须继续阻塞");
        Check(0 == blockers.borrow_slots, "B17 借用归还后借用数必须清零");
        Check(1 == blockers.pending_release_tasks, "B17 任务数不得因归还借用而消失");

        // 完成任务 → 关闭成功并留痕
        Check(ReleaseResultCode::Accepted == release_context.AcceptResult(ticket, 1),
              "B17 任务必须可正常完成");
        Check(GeoMap::CloseResult::Closed == map.TryClose(&graph, &blockers),
              "B17 全部占用清空后重试关闭必须成功");
        Check(!blockers.Any(), "B17 成功关闭时阻塞占用必须全为 0");
        Check(map.ClosedViaAdmission(), "B17 经准入的关闭必须留痕");
        Check(GeoMap::CloseResult::AlreadyClosed == map.TryClose(&graph),
              "B17 关闭后重复调用必须判定为 AlreadyClosed");

        uint32 stale = 12345;
        Check(0 == graph.RemoveAllAsDependencyOnDomain(map.GetDomain(), &stale),
              "B17 租约归还后不应留下指向本域的残留边");
        Check(0 == stale, "B17 无残留边时陈旧租约必须为 0");

        map.BindReleaseContext(nullptr);
    }

    // ── B18：只有租约在场时也必须阻塞；手动边不阻塞但可归因、可按域清理 ─────────
    void TestLeaseOnlyBlocksAndEdgesArePurgeable()
    {
        static Payload geo_payload;
        static Payload tpl_payload;

        GeoMap map;
        InitMap(map);

        GenerationalSlotMap<ModelTemplateTag, Payload> templates;
        templates.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        ResourceDependencyGraph graph;

        const GeometryHandle geo = map.Acquire(&geo_payload);
        const auto           tpl = templates.Acquire(&tpl_payload);
        const auto           tpl_other = templates.Acquire(&tpl_payload);

        // 手动登记的边：属于依赖方的生命周期，不阻塞关闭，但必须被报出来
        Check(graph.Add(ResourceRef::Of(tpl_other), ResourceRef::Of(geo), "manual"),
              "B18 前置：手动依赖边必须登记成功");

        ResourceDependencyLease lease;
        Check(graph.Acquire(ResourceRef::Of(tpl), ResourceRef::Of(geo), "field", lease),
              "B18 前置：字段级租约必须登记成功");
        Check(lease.IsValid(), "B18 前置：租约必须处于在世状态");

        // 只有「一条租约 + 一条手动边」，没有借用也没有在途任务
        GeoMap::CloseBlockers blockers;
        Check(GeoMap::CloseResult::BlockedByLeases == map.TryClose(&graph, &blockers),
              "B18 仅在世租约在场时关闭也必须被阻塞（修复前此处返回 Closed）");
        Check(1 == blockers.dependency_leases, "B18 必须归因到在世租约");
        Check(2 == blockers.dependency_edges, "B18 手动边与租约边都要计入依赖边归因");
        Check(0 == blockers.borrow_slots && 0 == blockers.pending_release_tasks,
              "B18 无借用无任务时不得虚报占用");
        Check(blockers.Any(), "B18 存在在世租约时 Any() 必须为真");

        Check(1 == graph.LiveLeasesOnDomain(map.GetDomain()), "B18 按域普查租约必须为 1");
        Check(2 == graph.DependentsOnDomain(map.GetDomain()), "B18 按域普查依赖边必须为 2");
        Check(0 == graph.LiveLeasesOnDomain(0), "B18 域 0 的普查必须为空");

        Check(lease.Release(), "B18 租约必须能正常归还");
        Check(GeoMap::CloseResult::Closed == map.TryClose(&graph, &blockers),
              "B18 租约归还后重试关闭必须成功");
        Check(!blockers.Any(), "B18 成功关闭时阻塞占用必须为 0");
        Check(1 == blockers.dependency_edges, "B18 成功关闭仍须如实报出残留手动边");
        Check(map.ClosedViaAdmission(), "B18 准入关闭必须可判定");

        // 残留边由图的持有者按域清掉（槽表不越权改图）
        uint32 stale = 12345;
        Check(1 == graph.RemoveAllAsDependencyOnDomain(map.GetDomain(), &stale),
              "B18 关闭后必须能按域清掉残留手动边");
        Check(0 == stale, "B18 准入关闭不得带着在世租约清边");
        Check(0 == graph.DependentsOnDomain(map.GetDomain()), "B18 清理后不得再有边指向本域");
    }

    // ── B19：跨 owner 生存与同址/同槽重建，旧身份一律不得复活 ───────────────────
    void TestCrossOwnerSurvivalAndRebuild()
    {
        static Payload payload_a;
        static Payload payload_b;

        // (1) 同一张表内：槽位（乃至载荷地址）复用后，旧句柄不得复活
        {
            GeoMap map;
            InitMap(map);

            const GeometryHandle first = map.Acquire(&payload_a);
            Check(first.IsValid(), "B19 前置：首次登记必须成功");
            Check(nullptr != map.Release(first), "B19 前置：无借用时释放必须立即交还载荷");

            const GeometryHandle reused = map.Acquire(&payload_a);
            Check(reused.IsValid(), "B19 同址重建：槽位复用后必须能重新登记");
            Check(map.IsAlive(reused), "B19 新句柄必须在世");
            Check(!map.IsAlive(first), "B19 旧句柄不得因槽位复用而复活");
            Check(first.LowWord() != reused.LowWord(), "B19 复用槽位必须换代际，身份字不得相同");
            Check(first.HighWord() == reused.HighWord(), "B19 同域内重建的域字必须相同");

            Payload *raw = &payload_a;
            Check(BorrowStatus::Ok != map.TryBorrow(first, raw), "B19 旧身份不得借到新载荷");
            Check(nullptr == raw, "B19 失败的借用不得交出载荷");
            Check(0 == map.PeekCloseBlockers(nullptr).borrow_slots, "B19 新表此刻不该有借用占用");
        }

        // (2) 跨 owner：旧 owner 的借用与残留边，一律不得算到新 owner 头上
        {
            ResourceDependencyGraph graph;

            GenerationalSlotMap<ModelTemplateTag, Payload> templates;
            templates.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));
            const auto tpl = templates.Acquire(&payload_b);

            GeometryHandle old_handle;
            uint64         old_domain = 0;
            SharedPtr<GeoMap::Store> old_store;

            AutoDelete<GeoMap> owner_a(new GeoMap());
            InitMap(*owner_a);
            old_domain = owner_a->GetDomain();
            old_handle = owner_a->Acquire(&payload_a);
            old_store  = owner_a->ShareControlStore();

            Check(graph.Add(ResourceRef::Of(tpl), ResourceRef::Of(old_handle), "manual"),
                  "B19 前置：指向旧域的依赖边必须登记成功");

            GeoBorrow carry(*owner_a, old_handle);
            Check(carry.IsValid(), "B19 前置：跨越 owner 生死的借用必须成功");

            owner_a = nullptr;   // 带着占用析构：兜底关闭，域必须死透

            Check(carry.Get() == &payload_a, "B19 owner 死后借用载荷必须仍可读");
            Check(nullptr == ResolveLiveResource<GeometryAssetTag, Payload>(old_handle),
                  "B19 owner 死后旧句柄必须 fail-closed");

            AutoDelete<GeoMap> owner_b(new GeoMap());
            InitMap(*owner_b);

            Check(owner_b->GetDomain() != old_domain, "B19 域 id 单调分配，绝不回收");
            Check(!owner_b->IsAlive(old_handle), "B19 新 owner 不得解析旧 owner 的句柄");
            Check(!owner_b->ClosedViaAdmission(), "B19 新 owner 不该带上关闭结论");

            const GeoMap::CloseBlockers fresh = owner_b->PeekCloseBlockers(&graph);
            Check(0 == fresh.dependency_edges, "B19 旧域的残留边不得算到新 owner 头上");
            Check(0 == fresh.borrow_slots, "B19 旧 owner 的借用不得算到新 owner 头上");
            Check(1 == graph.DependentsOnDomain(old_domain), "B19 残留边必须仍按旧域归因");

            carry.Reset();
            Check(1 == old_store->GetStats().borrow_released, "B19 跨 owner 的借用必须恰好归还一次");
            Check(0 == old_store->GetStats().borrowed_count, "B19 归还后旧控制存储借用计数必须归零");

            uint32 stale = 12345;
            Check(1 == graph.RemoveAllAsDependencyOnDomain(old_domain, &stale),
                  "B19 旧域关闭后残留边必须可按旧域清掉");
            Check(0 == stale, "B19 手动边不该带出陈旧租约");
        }
    }

    // ── B20：违约关闭（带着占用析构）必须不 UAF、不吞任务、可归因 ───────────────
    void TestBreachCloseIsAttributableAndSafe()
    {
        static Payload geo_payload;
        static Payload tpl_payload;

        const uint32 breaches_before = GeoMap::BreachCloseCount();

        ResourceDependencyGraph graph;
        ResourceReleaseContext  release_context(4);

        GenerationalSlotMap<ModelTemplateTag, Payload> templates;
        templates.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        GeoMap *owner = new GeoMap();
        InitMap(*owner);

        const uint64 domain = owner->GetDomain();
        owner->BindReleaseContext(&release_context);

        const GeometryHandle handle = owner->Acquire(&geo_payload);
        SharedPtr<GeoMap::Store> store = owner->ShareControlStore();

        GeoBorrow borrow(*owner, handle);
        Check(borrow.IsValid(), "B20 前置：借用必须成功");

        const auto tpl = templates.Acquire(&tpl_payload);
        ResourceDependencyLease lease;
        Check(graph.Acquire(ResourceRef::Of(tpl), ResourceRef::Of(handle), "geometry", lease),
              "B20 前置：字段级租约必须登记成功");

        ReleaseTicket ticket;
        Check(release_context.Reserve(1, ticket), "B20 前置：释放任务必须预留成功");
        Check(release_context.Submit(ticket), "B20 前置：释放任务必须提交成功");

        delete owner;   // 违约：带着借用、任务、租约析构

        Check(breaches_before + 1 == GeoMap::BreachCloseCount(),
              "B20 带着占用析构必须计入一次违约关闭");
        Check(borrow.Get() == &geo_payload, "B20 违约关闭后借用载荷必须仍可读");
        Check(1 == store->GetStats().borrowed_count, "B20 违约关闭不得替借用归还");
        Check(nullptr == ResolveLiveResource<GeometryAssetTag, Payload>(handle),
              "B20 违约关闭后旧句柄不得再解析到任何东西");
        Check(!GetResourceAuthorityDirectory().Find(domain).valid(),
              "B20 违约关闭后目录条目必须注销");

        // 在途任务不编造结论：owner 已死，任务仍可正常完成（也可由上下文按 Lost 收尾）
        Check(ReleaseResultCode::Accepted == release_context.AcceptResult(ticket, 1),
              "B20 在途回收任务不得被违约关闭吞掉");

        // 残留边带租约被强行清掉：归还是空操作并计入陈旧归还，绝不 UAF
        uint32 stale = 12345;
        Check(1 == graph.RemoveAllAsDependencyOnDomain(domain, &stale),
              "B20 必须能按域清掉指向死域的残留边");
        Check(1 == stale, "B20 带着在世租约清边必须报为泄漏");
        Check(!lease.IsEdgeAlive(), "B20 边被撤销后租约必须判定边已不在世");
        Check(!lease.Release(), "B20 已撤销边的归还必须是空操作");
        Check(1 == graph.GetStats().stale_lease_releases, "B20 陈旧归还必须单独计数");

        borrow.Reset();
        Check(1 == store->GetStats().borrow_released, "B20 违约关闭后借用仍须恰好归还一次");
        Check(0 == store->GetStats().borrowed_count, "B20 归还后控制存储借用计数必须归零");

        // 兜底路径与准入路径必须可区分：正常析构不留准入痕迹
        {
            GeoMap      clean;
            InitMap(clean);
            Payload     p;
            const auto  h = clean.Acquire(&p);
            GeoBorrow   r(clean, h);
            Check(!clean.ClosedViaAdmission(), "B20 未关闭时不得报告准入通过");
        }
        Check(breaches_before + 1 == GeoMap::BreachCloseCount(),
              "B20 干净收尾的析构不得计入违约关闭");
    }

    // ── B22：借用归还钩子不得递归、不得漏结算 ────────────────────────────
    // 钩子在归还线程上同步执行；若钩子内部又归还了同一表的另一个借用，
    // 不得递归进入钩子（会无限递归/重入收割）。被嵌套归还的载荷仍然要入表，
    // 只是不再次触发钩子，由所有者入口（RetryPendingReleases）对账。
    struct HookCtx
    {
        GeoMap *map = nullptr;
        GeometryHandle other;
        int calls = 0;
    };

    void ReentrantHook(void *user)
    {
        HookCtx *ctx = static_cast<HookCtx *>(user);
        ++ctx->calls;

        if (ctx->calls == 1)
            ctx->map->ReturnBorrow(ctx->other);
    }

    void TestBorrowReturnHookReentrancy()
    {
        GeoMap map; InitMap(map);

        Payload payload_a, payload_b;
        const GeometryHandle ha = map.Acquire(&payload_a);
        const GeometryHandle hb = map.Acquire(&payload_b);
        Check(ha.IsValid() && hb.IsValid(), "B22 前置：两条登记必须成功");

        GeoBorrow borrow_a(map, ha);
        GeoBorrow borrow_b(map, hb);
        Check(borrow_a.IsValid() && borrow_b.IsValid(), "B22 前置：两条借用必须成功");

        Payload *out_a = nullptr;
        Payload *out_b = nullptr;
        Check(map.ReleaseSlot(ha, out_a) == GeoMap::ReleaseResult::DeferredUses,
              "B22 前置：A 有借用时必须推迟释放");
        Check(map.ReleaseSlot(hb, out_b) == GeoMap::ReleaseResult::DeferredUses,
              "B22 前置：B 有借用时必须推迟释放");

        HookCtx ctx;
        ctx.map = &map;
        ctx.other = hb;
        map.SetBorrowReturnHook(ReentrantHook, &ctx);

        borrow_a.Reset();   // 触发钩子；钩子内部再归还 B

        // 钩子内部归还 B 会产生新的待收割项。它不能递归进钩子，但也不能被静默
        // 滞留到「永远没有下一次入口」，所以同一归还调用内有界重跑钩子。
        Check(ctx.calls >= 2,
              "B22 钩子内部产生的待收割载荷必须在本调用内再次通知所有者");
        Check(ctx.calls <= static_cast<int>(GeoMap::kBorrowHookRounds),
              "B22 重跑钩子必须有界，不得无限递归");
        Check(map.GetStats().borrow_hook_backlog == 1,
              "B22 钩子一直不收割时必须如实记录积压");
        Check(map.PendingReleaseCount() == 2,
              "B22 两次结算的载荷都必须入推迟表");
        Check(map.RetryPendingReleases() == 0,
              "B22 已结算的槽位不得被重复结算");

        ValueArray<Payload *> taken;
        map.TakePendingReleased(taken);
        Check(taken.GetCount() == 2, "B22 推迟表必须恰好交出两个载荷");
        Check((taken[0] == &payload_a && taken[1] == &payload_b) ||
              (taken[0] == &payload_b && taken[1] == &payload_a),
              "B22 交出的必须正是两条原载荷");

        borrow_b.Reset();   // B 已结算：归还只清引用，不得再触发钩子
        Check(ctx.calls <= static_cast<int>(GeoMap::kBorrowHookRounds),
              "B22 已结算后的归还不得再次触发钩子");

        map.SetBorrowReturnHook(nullptr, nullptr);
    }

    // ── B22b：会收割的钩子必须在一次归还内收敛，不留积压 ─────────────────
    struct DrainingHookCtx
    {
        GeoMap *map = nullptr;
        GeometryHandle other;
        int calls = 0;
        int harvested = 0;
    };

    void DrainingHook(void *user)
    {
        DrainingHookCtx *ctx = static_cast<DrainingHookCtx *>(user);
        ++ctx->calls;

        if (ctx->calls == 1)
            ctx->map->ReturnBorrow(ctx->other);

        ValueArray<Payload *> taken;
        ctx->map->TakePendingReleased(taken);
        ctx->harvested += taken.GetCount();
    }

    void TestBorrowReturnHookConverges()
    {
        GeoMap map; InitMap(map);

        Payload payload_a, payload_b;
        const GeometryHandle ha = map.Acquire(&payload_a);
        const GeometryHandle hb = map.Acquire(&payload_b);

        GeoBorrow borrow_a(map, ha);
        GeoBorrow borrow_b(map, hb);

        Payload *out_a = nullptr;
        Payload *out_b = nullptr;
        Check(map.ReleaseSlot(ha, out_a) == GeoMap::ReleaseResult::DeferredUses,
              "B22b 前置：A 有借用时必须推迟释放");
        Check(map.ReleaseSlot(hb, out_b) == GeoMap::ReleaseResult::DeferredUses,
              "B22b 前置：B 有借用时必须推迟释放");

        DrainingHookCtx ctx;
        ctx.map = &map;
        ctx.other = hb;
        map.SetBorrowReturnHook(DrainingHook, &ctx);

        borrow_a.Reset();

        Check(ctx.harvested == 2, "B22b 钩子必须把两次结算的载荷都收割掉");
        Check(map.PendingReleaseCount() == 0, "B22b 收敛后不得残留推迟载荷");
        Check(map.GetStats().borrow_hook_backlog == 0,
              "B22b 真正收割干净的钩子不得报告积压");
        Check(!map.HasSettleableWork(), "B22b 收敛后不得仍有可结算工作");

        borrow_b.Reset();
        Check(ctx.harvested == 2 && map.PendingReleaseCount() == 0,
              "B22b 已收割的归还不得再产生载荷");

        map.SetBorrowReturnHook(nullptr, nullptr);
    }

    // ── B25：深借用链必须由所有者入口收敛（热路径轮数不够不是丢失责任）────
    // 热路径只跑 kBorrowHookRounds 轮；更深的链会留下待收敛标记，由关闭/泵动
    // 等入口调用 DrainSettleableWork() 继续推进。若没有这个入口，深链就会
    // 永远停在“还有可结算工作”，无后续帧时无人回收。
    struct ChainHookCtx
    {
        GeoMap *map = nullptr;
        GeoBorrow *borrows = nullptr;
        int count = 0;
        int next = 1;        ///< borrows[0] 由测试主动归还
        int calls = 0;
        int harvested = 0;
    };

    void ChainHook(void *user)
    {
        ChainHookCtx *ctx = static_cast<ChainHookCtx *>(user);
        ++ctx->calls;

        // 先收割上一轮产生的载荷：这样每轮结束时都还留着“可结算但未收割”的工作，
        // 才能真实检验热路径轮数耗尽后的收敛入口（而不是靠钩子一口气跑完）。
        ValueArray<Payload *> taken;
        ctx->map->TakePendingReleased(taken);
        ctx->harvested += taken.GetCount();

        if (ctx->next < ctx->count)
        {
            ctx->borrows[ctx->next].Reset();
            ++ctx->next;
        }
    }

    void TestDeepHookChainNeedsOwnerDrain()
    {
        constexpr int kChain = 8;    // > kBorrowHookRounds(4)
        GeoMap map; InitMap(map);

        Payload payloads[kChain];
        GeometryHandle handles[kChain];

        for (int i = 0; i < kChain; ++i)
        {
            handles[i] = map.Acquire(&payloads[i]);
            Check(handles[i].IsValid(), "B25 前置：登记必须成功");
        }

        GeoBorrow borrows[kChain];

        for (int i = 0; i < kChain; ++i)
        {
            borrows[i] = GeoBorrow(map, handles[i]);
            Check(borrows[i].IsValid(), "B25 前置：借用必须成功");

            Payload *out = nullptr;
            Check(map.ReleaseSlot(handles[i], out) == GeoMap::ReleaseResult::DeferredUses,
                  "B25 前置：有借用时必须推迟释放");
        }

        ChainHookCtx ctx;
        ctx.map     = &map;
        ctx.borrows = borrows;
        ctx.count   = kChain;

        map.SetBorrowReturnHook(ChainHook, &ctx);

        borrows[0].Reset();     // 触发钩子，钩子逐轮归还剩余借用

        // 热路径有界：8 层链在 4 轮内跑不完，且每轮结束都还有可结算工作。
        Check(ctx.calls == static_cast<int>(GeoMap::kBorrowHookRounds),
              "B25 热路径必须跑满有界轮数后停止");
        Check(map.NeedsDrain(), "B25 深链必须留下待收敛标记");
        Check(map.HasSettleableWork(), "B25 深链不得被当成已收敛");
        Check(map.GetStats().borrow_hook_backlog >= 1,
              "B25 热路径未收敛必须如实计积压");

        // 所有者入口（关闭/泵动）继续推进，无后续帧也必须收敛。
        const uint32 rounds = map.DrainSettleableWork();

        Check(rounds > 0, "B25 主动收敛必须实际运行钩子");
        Check(!map.NeedsDrain(), "B25 收敛后不得仍要求继续");
        Check(!map.HasSettleableWork(), "B25 收敛后不得仍有可结算工作");
        Check(map.PendingReleaseCount() == 0, "B25 收敛后不得残留推迟载荷");
        Check(ctx.harvested == kChain, "B25 全部载荷必须在收敛过程中被收割");
        Check(ctx.next == kChain, "B25 钩子必须逐层归还完整条链");

        map.SetBorrowReturnHook(nullptr, nullptr);
    }

    // ── B27：无后续帧的重试责任——阻塞必须显式，轮数必须如实（c02-retry-convergence）──
    /// 重入探针：钩子内部再次调用所有者入口，必须被识别为阻塞而不是递归推进。
    struct DrainReentrantCtx
    {
        GeoMap *map = nullptr;
        bool    inner_progressed = false;
    };

    void DrainReentrantHook(void *user)
    {
        DrainReentrantCtx *ctx = static_cast<DrainReentrantCtx *>(user);
        if (!ctx || !ctx->map)
            return;

        // 内部重入：必须返回 0（只置标记），不得真的再推进一轮。
        if (ctx->map->DrainSettleableWork() != 0)
            ctx->inner_progressed = true;
    }

    void TestDrainReportsBlockedAndRounds()
    {
        constexpr int kChain = 2;

        GeoMap map; InitMap(map);

        Payload payloads[kChain];
        GeometryHandle handles[kChain];

        for (int i = 0; i < kChain; ++i)
        {
            handles[i] = map.Acquire(&payloads[i]);
            Check(handles[i].IsValid(), "B27 前置：登记必须成功");
        }

        GeoBorrow borrows[kChain];

        for (int i = 0; i < kChain; ++i)
        {
            borrows[i] = GeoBorrow(map, handles[i]);
            Check(borrows[i].IsValid(), "B27 前置：借用必须成功");

            Payload *out = nullptr;
            Check(map.ReleaseSlot(handles[i], out) == GeoMap::ReleaseResult::DeferredUses,
                  "B27 前置：有借用时必须推迟释放");
        }

        // 27a：没有钩子 ⇒ 必须「明确报告阻塞并保责」，而不是静默返回 0 当成已收敛。
        // 可结算工作的判据是「借用已归零 + 已请求释放」：最后一份借用归还后成立。
        for (int i = 0; i < kChain; ++i)
            borrows[i].Reset();

        Check(map.HasSettleableWork(), "B27 前置：必须有可结算工作");

        const uint64 blocked_before = map.GetStats().drain_blocked_no_hook;
        Check(map.DrainSettleableWork() == 0, "B27 无钩子时不得报告已推进工作");
        Check(map.GetStats().drain_blocked_no_hook == blocked_before + 1,
              "B27 无钩子必须计入阻塞（可归因，不是静默）");
        Check(map.NeedsDrain() && map.HasSettleableWork(),
              "B27 阻塞时必须保留责任与待收敛标记");

        // 27b：装上钩子后必须能真正推进，且轮数如实（跑了几轮就报几轮）。
        ChainHookCtx ctx;
        ctx.map     = &map;
        ctx.borrows = borrows;
        ctx.count   = kChain;

        map.SetBorrowReturnHook(ChainHook, &ctx);

        const uint64 rounds_before = map.GetStats().drain_rounds_total;
        const uint32 rounds = map.DrainSettleableWork();

        Check(rounds >= 1, "B27 装钩子后必须真的执行至少一轮（不得把一轮报成 0）");
        Check(map.GetStats().drain_rounds_total == rounds_before + rounds,
              "B27 累计轮数必须等于本次报告值");
        Check(!map.NeedsDrain() && !map.HasSettleableWork(),
              "B27 收敛后不得仍要求继续");
        Check(map.PendingReleaseCount() == 0, "B27 收敛后不得残留推迟载荷");

        // 27c：卸载钩子后再次出现责任 ⇒ 仍然阻塞保责（不得因为曾经收敛过就放过）。
        Payload fresh_payload;
        const GeometryHandle fresh = map.Acquire(&fresh_payload);
        Check(fresh.IsValid(), "B27 前置：新身份必须可登记");

        GeoBorrow fresh_borrow(map, fresh);
        Check(fresh_borrow.IsValid(), "B27 前置：新身份必须可借用");

        Payload *out = nullptr;

        map.SetBorrowReturnHook(nullptr, nullptr);
        Check(map.ReleaseSlot(fresh, out) == GeoMap::ReleaseResult::DeferredUses,
              "B27 前置：有借用时必须推迟释放");

        fresh_borrow.Reset();

        Check(map.HasSettleableWork(), "B27 卸载钩子后必须仍有可结算工作");
        Check(map.DrainSettleableWork() == 0, "B27 卸载钩子后不得报告已推进");
        Check(map.NeedsDrain(), "B27 卸载钩子后必须保留待收敛标记");

        // 27d：重入调用只置标记、不递归、不丢责任。
        DrainReentrantCtx rctx;
        rctx.map = &map;

        map.SetBorrowReturnHook(DrainReentrantHook, &rctx);

        const uint32 reentrant_rounds = map.DrainSettleableWork();

        Check(!rctx.inner_progressed,
              "B27 钩子内部重入 drain 必须被拒绝（不得递归推进）");
        Check(reentrant_rounds >= 1, "B27 重入场景下外层仍必须执行轮次");

        map.SetBorrowReturnHook(nullptr, nullptr);
    }

    // ── B28：入表失败的责任必须被**真实归还事件**重新推进 ────────────────
    // 「下一次 `RetryPendingReleases()`」在旧实现里只有所有者显式入口才会发生；
    // 若此后没有任何人调用 drain/关闭，责任就永久扣在槽位上。真实生产里另一次
    // 借用归还是必然发生的事件，它必须同时成为重试点 —— 不需要任何人手工补调用。
    struct HarvestCtx
    {
        GeoMap *map = nullptr;
        int     harvested = 0;
    };

    void HarvestHook(void *user)
    {
        HarvestCtx *ctx = static_cast<HarvestCtx *>(user);
        if (!ctx || !ctx->map)
            return;

        ValueArray<Payload *> taken;
        ctx->map->TakePendingReleased(taken);
        ctx->harvested += taken.GetCount();
    }

    void TestStalledReleaseRetriedByNextReturn()
    {
        GeoMap map; InitMap(map);

        Payload stalled_payload, other_payload;
        const GeometryHandle h_stalled = map.Acquire(&stalled_payload);
        const GeometryHandle h_other   = map.Acquire(&other_payload);

        Check(h_stalled.IsValid() && h_other.IsValid(), "B28 前置：登记必须成功");

        GeoBorrow b_stalled(map, h_stalled);
        GeoBorrow b_other(map, h_other);

        Check(b_stalled.IsValid() && b_other.IsValid(), "B28 前置：借用必须成功");

        Payload *out = nullptr;

        Check(map.ReleaseSlot(h_stalled, out) == GeoMap::ReleaseResult::DeferredUses,
              "B28 前置：stalled 槽位必须推迟释放");
        Check(map.ReleaseSlot(h_other, out) == GeoMap::ReleaseResult::DeferredUses,
              "B28 前置：other 槽位必须推迟释放");

        HarvestCtx ctx;
        ctx.map = &map;
        map.SetBorrowReturnHook(HarvestHook, &ctx);

        // 第一次真实归还：入表失败，责任留在槽位（旧实现的已知行为）。
        map.SetFaultInjectionForTesting(false, false, false, true);
        b_stalled.Reset();
        map.SetFaultInjectionForTesting(false, false, false, false);

        Check(map.GetStats().pending_release_stalled == 1,
              "B28 前置：入表失败必须被诊断");
        Check(map.UnsettledReleaseCount() == 2,
              "B28 前置：已请求释放的槽位（含仍被借用者）都必须可见");
        Check(ctx.harvested == 0, "B28 入表失败时不得假装已可收割");

        // 第二次真实归还（另一个身份）：必须同时把上次失败的那份重新推进。
        // 这里**不调用** RetryPendingReleases / DrainSettleableWork。
        b_other.Reset();

        Check(map.UnsettledReleaseCount() == 0,
              "B28 下一次真实归还必须重试上次入表失败的槽位（不得等所有者显式入口）");
        Check(map.PendingReleaseCount() == 0,
              "B28 重试成功后必须由钩子当场收割，不得留在推迟表");
        Check(ctx.harvested == 2,
              "B28 两份载荷都必须被收割（失败的那份不得被漏掉）");

        map.SetBorrowReturnHook(nullptr, nullptr);
    }

    // ── B29：关闭必须把「未结算的释放责任」算作阻塞，而不是静默丢掉 ────────
    void TestCloseReportsUnsettledRelease()
    {
        GeoMap map; InitMap(map);

        Payload payload;
        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "B29 前置：登记必须成功");

        GeoBorrow borrow(map, handle);

        Payload *out = nullptr;
        Check(map.ReleaseSlot(handle, out) == GeoMap::ReleaseResult::DeferredUses,
              "B29 前置：有借用时必须推迟释放");

        // 最后归还时入表失败：载荷留在槽位上，借用已归零。
        map.SetFaultInjectionForTesting(false, false, false, true);
        borrow.Reset();
        map.SetFaultInjectionForTesting(false, false, false, false);

        Check(map.UnsettledReleaseCount() == 1,
              "B29 前置：入表失败的槽位必须被单独计数");

        // 关闭前的只读普查必须看得见这份责任。
        const GeoMap::CloseBlockers blockers = map.PeekCloseBlockers();
        Check(blockers.unsettled_releases == 1,
              "B29 关闭普查必须报告未结算的释放责任");
        Check(blockers.Any(), "B29 未结算责任必须让 Blockers 非空");
        Check(blockers.borrow_slots == 0,
              "B29 这不是借用阻塞，必须归因到未结算释放");

        // 重试结算之后，普查才允许报告干净。
        Check(map.RetryPendingReleases() == 1, "B29 重试必须结算该载荷");
        Check(map.PeekCloseBlockers().unsettled_releases == 0,
              "B29 结算后普查不得仍报告未结算责任");
        Check(!map.PeekCloseBlockers().Any(), "B29 结算后不得再有关闭阻塞");
    }

    // ── B26：重建必须查 Store 自己的权威，而不是全局域表 ────────────────
    void TestResetStoreUsesStoreAuthority()
    {
        ResourceDomainRegistry authority;

        GeoMap map;
        Check(map.SetDomainAuthority(&authority), "B26 前置：设置自定义权威");
        Check(map.BindDomain(authority.Allocate(
                  ResourceDomainDesc::CpuOnly(ResourceKind::Geometry))),
              "B26 前置：绑定自定义权威分配的域");

        Payload payload;
        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "B26 前置：登记必须成功");

        Payload *out = nullptr;
        Check(map.ReleaseSlot(handle, out) == GeoMap::ReleaseResult::Released && out == &payload,
              "B26 前置：无借用时必须交出载荷");

        // 旧域还开着：必须拒绝（这条在旧实现里也“碰巧”通过，因为全局表查不到）。
        Check(!map.ResetStore(), "B26 自定义权威下旧域仍开时必须拒绝重建");

        Check(authority.MarkClosed(map.GetDomain()), "B26 前置：关闭自定义权威的旧域");

        // 旧实现查全局表恒失败 ⇒ 这里必然误拒；正确实现查 Store 自身权威。
        Check(map.ResetStore(), "B26 必须按 Store 自身权威判定旧域已关闭");

        const uint64 fresh = authority.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        Check(fresh != 0 && map.BindDomain(fresh), "B26 重建后必须能绑定同一权威的新域");

        // 重建后的存储必须**继承旧存储的自定义权威**：否则新域被登记进全局表，
        // 后续每次登记/解析都会拿全局表判存活（查不到 ⇒ 判死），身份根本不可用。
        Check(map.GetDomainAuthority() == &authority,
              "B26 重建后必须继承原 Store 的自定义权威（不得回落全局表）");

        ResourceDomainInfo fresh_info;
        Check(authority.Query(fresh, fresh_info) &&
              fresh_info.state == ResourceDomainState::Alive,
              "B26 新域必须登记在继承来的权威里且处于 Alive");

        Payload second;
        const GeometryHandle h2 = map.Acquire(&second);
        Check(h2.IsValid(), "B26 重建后登记必须成功（权威必须认识新域）");
        Check(map.FindHandle(&second) == h2,
              "B26 重建后载荷→句柄反查必须命中");

        GeoBorrow borrow(map, h2);
        Check(bool(borrow) && borrow.Get() == &second,
              "B26 重建后借用必须可用（存活判定必须走继承的权威）");
        borrow.Reset();
    }

    // ── B23：身份域重建必须可证明静默 ────────────────────────────────────
    // ResetStore 早先把「旧域已关闭、载荷已处置」当前置交给调用方自觉；一旦漏了，
    // 换掉存储就会把仍在世的身份、未归还的借用或待取走的推迟载荷直接丢掉。
    void TestResetStoreRequiresQuiescence()
    {
        // (0) 身份域还开着就不得换存储：旧域里仍在册的身份会失去唯一权威
        {
            GeoMap map; InitMap(map);
            Payload payload;
            const GeometryHandle handle = map.Acquire(&payload);

            Payload *out = nullptr;
            Check(map.ReleaseSlot(handle, out) == GeoMap::ReleaseResult::Released,
                  "B23 前置：无借用时必须交出载荷");

            Check(!map.ResetStore(), "B23 旧域仍在世时必须拒绝重建");

            Check(GetResourceDomainRegistry().MarkClosed(map.GetDomain()),
                  "B23 前置：关闭旧域");
            Check(map.ResetStore(), "B23 旧域关闭且静默后必须允许重建");
        }

        // (1) 借用未归还 / 仍有在世身份
        {
            GeoMap map; InitMap(map);
            Payload payload;
            const GeometryHandle handle = map.Acquire(&payload);

            GeoBorrow borrow(map, handle);
            Check(!map.ResetStore(), "B23 有未归还借用时必须拒绝重建");

            borrow.Reset();
            Check(!map.ResetStore(), "B23 仍有在世身份时必须拒绝重建");

            Payload *out = nullptr;
            Check(map.ReleaseSlot(handle, out) == GeoMap::ReleaseResult::Released && out == &payload,
                  "B23 前置：无借用时必须交出载荷");

            Check(GetResourceDomainRegistry().MarkClosed(map.GetDomain()),
                  "B23 前置：关闭旧域");

            Check(map.ResetStore(), "B23 静默后必须允许重建");
            Check(map.BindDomain(GetResourceDomainRegistry().Allocate(
                      ResourceDomainDesc::CpuOnly(ResourceKind::Geometry))),
                  "B23 重建后必须能绑定新域");
        }

        // (2) 推迟表中的载荷尚未被取走
        {
            GeoMap map; InitMap(map);
            Payload payload;
            const GeometryHandle handle = map.Acquire(&payload);

            GeoBorrow borrow(map, handle);
            Payload *out = nullptr;
            Check(map.ReleaseSlot(handle, out) == GeoMap::ReleaseResult::DeferredUses,
                  "B23 前置：有借用时必须推迟释放");
            borrow.Reset();

            Check(map.PendingReleaseCount() == 1, "B23 前置：载荷必须仍在推迟表中");
            Check(!map.ResetStore(), "B23 推迟载荷未取走时必须拒绝重建");

            ValueArray<Payload *> taken;
            map.TakePendingReleased(taken);
            Check(taken.GetCount() == 1 && taken[0] == &payload,
                  "B23 前置：取走的必须正是原载荷");

            Check(GetResourceDomainRegistry().MarkClosed(map.GetDomain()),
                  "B23 前置：关闭旧域");

            Check(map.ResetStore(), "B23 取走推迟载荷后必须允许重建");
        }

        // (3) 借用已全部归还、但载荷未能进入推迟表（入表失败）⇒ 不得重建
        {
            GeoMap map; InitMap(map);
            Payload payload;
            const GeometryHandle handle = map.Acquire(&payload);

            {
                GeoBorrow borrow(map, handle);

                Payload *out = nullptr;
                Check(map.ReleaseSlot(handle, out) == GeoMap::ReleaseResult::DeferredUses,
                      "B23 前置：有借用时必须推迟释放");

                map.SetFaultInjectionForTesting(false, false, false, true);  // 已预留但入表失败
                borrow.Reset();                                            // 最后归还：入表失败
                map.SetFaultInjectionForTesting(false, false, false, false);

                Check(map.PendingReleaseCount() == 0,
                      "B23 前置：入表失败时推迟表必须为空");
                Check(map.UnsettledReleaseCount() == 1,
                      "B23 入表失败的槽位必须被单独计数");
                Check(map.GetStats().pending_release_stalled == 1,
                      "B23 入表失败必须可诊断");
            }

            Check(GetResourceDomainRegistry().MarkClosed(map.GetDomain()),
                  "B23 前置：关闭旧域");

            Check(!map.ResetStore(),
                  "B23 零借用但仍挂着载荷时必须拒绝重建（否则责任被静默丢掉）");

            Check(map.RetryPendingReleases() == 1, "B23 重试必须把该载荷结算入表");
            Check(map.UnsettledReleaseCount() == 0, "B23 重试后不得仍有未结算槽位");

            ValueArray<Payload *> taken;
            map.TakePendingReleased(taken);
            Check(taken.GetCount() == 1 && taken[0] == &payload,
                  "B23 重试结算的必须正是原载荷");

            Check(map.ResetStore(), "B23 责任结清后必须允许重建");
        }
    }

    // ── B24：诊断遍历必须看见「零借用但仍挂着」的载荷 ─────────────────────
    // 只遍历「有借用」的槽位会把入表失败的载荷漏掉：那种槽位借用已归零，
    // 载荷却还在，正是最需要被诊断看见的责任。
    void TestPendingReleaseVisitorSeesStalled()
    {
        GeoMap map; InitMap(map);

        Payload borrowed_payload, stalled_payload;
        const GeometryHandle hb = map.Acquire(&borrowed_payload);
        const GeometryHandle hs = map.Acquire(&stalled_payload);

        int seen = 0;
        int seen_with_borrow = 0;
        int seen_stalled = 0;

        map.VisitPendingReleaseSlots([&](const GeometryHandle, const Payload *,
                                         const uint32 borrows)
        {
            ++seen;
            if (borrows != 0) ++seen_with_borrow; else ++seen_stalled;
        });
        Check(seen == 0, "B24 前置：没有待释放时不得报告任何行");

        // 有借用：推迟释放，借用未归还
        GeoBorrow borrow(map, hb);
        Payload *out = nullptr;
        Check(map.ReleaseSlot(hb, out) == GeoMap::ReleaseResult::DeferredUses,
              "B24 前置：有借用时必须推迟释放");

        // 无借用：借用归还时入表失败，载荷留在槽位
        {
            GeoBorrow borrow2(map, hs);
            Check(map.ReleaseSlot(hs, out) == GeoMap::ReleaseResult::DeferredUses,
                  "B24 前置：有借用时必须推迟释放");

            map.SetFaultInjectionForTesting(false, false, false, true);
            borrow2.Reset();
            map.SetFaultInjectionForTesting(false, false, false, false);
        }

        map.VisitPendingReleaseSlots([&](const GeometryHandle, const Payload *,
                                         const uint32 borrows)
        {
            ++seen;
            if (borrows != 0) ++seen_with_borrow; else ++seen_stalled;
        });

        Check(seen == 2, "B24 两个待释放槽位都必须出现在诊断遍历中");
        Check(seen_with_borrow == 1, "B24 仍有借用的行必须可见");
        Check(seen_stalled == 1,
              "B24 借用已归零但仍挂着载荷的行必须可见（只按借用过滤会漏）");
        Check(map.UnsettledReleaseCount() == 2,
              "B24 未结算计数必须与遍历口径一致");

        ValueArray<Payload *> taken;
        map.TakePendingReleased(taken);
        Check(taken.GetCount() == 0,
              "B24 借用未归还前推迟表不得含该载荷（它还没被交出来）");

        borrow.Reset();

        // 这次真实归还同时是**重试点**：之前入表失败的滞留载荷会被一并结算，
        // 因此推迟表里是两条，而不是「本次一条 + 滞留一条仍挂着」。
        Check(map.PendingReleaseCount() == 2,
              "B24 借用归还后载荷必须进入推迟表，且同时重试滞留载荷");
        Check(map.RetryPendingReleases() == 0,
              "B24 真实归还已重试过，不得再报告有待重试的滞留载荷");
        Check(map.UnsettledReleaseCount() == 0, "B24 结算后不得仍有未结算槽位");
    }

    // 回归：`TryClose` 内部 InvalidateAll 会清掉无借用槽位的载荷指针，之后的
    // `TakeAllAlive` 恒为空 —— 任何「先 TryClose 再 TakeAllAlive」的所有者回收
    // 都会把载荷全部漏掉。本用例钉死原子接管入口的语义。
    void TestCloseHandsOutPayloads()
    {
        static Payload a;
        static Payload b;

        // (1) 无占用：关闭成功，全部载荷一次移交
        {
            GeoMap map;
            InitMap(map);

            const auto ha = map.Acquire(&a);
            const auto hb = map.Acquire(&b);
            Check(ha.IsValid() && hb.IsValid(), "B21 前置：两条登记必须成功");

            ValueArray<Payload *> handed;
            GeoMap::CloseBlockers blockers;

            Check(GeoMap::CloseResult::Closed == map.TryCloseAndTakeAlive(handed, nullptr, &blockers),
                  "B21 无占用时必须准入关闭成功");
            Check(2 == handed.GetCount(), "B21 关闭必须把两个载荷全部移交（不得漏）");
            Check(2 == handed.GetCount() && handed[0] == &a && handed[1] == &b,
                  "B21 移交必须按槽位序给出原载荷");
            Check(!map.IsAlive(ha) && !map.IsAlive(hb), "B21 移交同时身份必须失效");
            Check(map.ClosedViaAdmission(), "B21 移交路径必须记为准入关闭");

            ValueArray<Payload *> leftover;
            map.TakeAllAlive(leftover);
            Check(0 == leftover.GetCount(), "B21 移交后不得再有「存活但未交出」的载荷");
        }

        // (2) 有借用：关闭被阻塞，但无借用载荷仍须移交，被借载荷绝不提前交出
        {
            GeoMap map;
            InitMap(map);

            const auto ha = map.Acquire(&a);
            const auto hb = map.Acquire(&b);
            Check(ha.IsValid() && hb.IsValid(), "B21 前置：两条登记必须成功");

            GeoBorrow borrow(map, ha);
            Check(borrow.IsValid(), "B21 前置：借用必须成功");

            ValueArray<Payload *> handed;
            GeoMap::CloseBlockers blockers;

            Check(GeoMap::CloseResult::BlockedByUses == map.TryCloseAndTakeAlive(handed, nullptr, &blockers),
                  "B21 有借用时关闭必须被阻塞");
            Check(1 == blockers.borrow_slots, "B21 阻塞必须归因到借用数");
            Check(1 == handed.GetCount() && handed[0] == &b,
                  "B21 被阻塞时无借用载荷仍须移交（不能漏）");

            ValueArray<Payload *> pending;
            map.TakePendingReleased(pending);
            Check(0 == pending.GetCount(), "B21 借用未归还前不得提前交出被借载荷");
            Check(borrow.Get() == &a, "B21 借用载荷在归还前必须仍可读");

            borrow.Reset();
            map.TakePendingReleased(pending);
            Check(1 == pending.GetCount() && pending[0] == &a,
                  "B21 借用归还后推迟载荷必须恰好交出一次");

            ValueArray<Payload *> again;
            Check(GeoMap::CloseResult::Closed == map.TryCloseAndTakeAlive(again, nullptr, &blockers),
                  "B21 占用清空后重试关闭必须成功");
            Check(0 == again.GetCount(), "B21 重试不得重复移交已回收的载荷");
        }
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
    TestCloseBlockersAreAttributable();
    TestLeaseOnlyBlocksAndEdgesArePurgeable();
    TestCrossOwnerSurvivalAndRebuild();
    TestBreachCloseIsAttributableAndSafe();
    TestTableLifetimeIsDistinctFromStoreLifetime();
    TestCloseHandsOutPayloads();
    TestBorrowReturnHookReentrancy();
    TestBorrowReturnHookConverges();
    TestDeepHookChainNeedsOwnerDrain();
    TestDrainReportsBlockedAndRounds();
    TestResetStoreRequiresQuiescence();
    TestStalledReleaseRetriedByNextReturn();
    TestCloseReportsUnsettledRelease();
    TestResetStoreUsesStoreAuthority();
    TestPendingReleaseVisitorSeesStalled();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceBorrow: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceBorrow: %d 项全部通过 ===", g_passed);
    return 0;
}
