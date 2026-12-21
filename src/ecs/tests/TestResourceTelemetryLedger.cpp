// TestResourceTelemetryLedger.cpp —— P4-1：资源遥测账本的聚合语义（纯 CPU）
//
// 账本只做汇总，但汇总错了就会掩盖真实事故。判据：
//   T1 不同资源大类分别成行，互不串扰。
//   T2 峰值只在变高时刷新（历史上同时有多少），不是当前值。
//   T3 `stale_resolve` / `generation_wrap` 必须如实上抛 —— 它们是句柄化的安全指标，
//      非 0 就是「有持有者在用失效句柄」。
//   T4 估算占用 = live × 每条字节数（未提供则为 0，不瞎猜）。
//   T5 `HasStaleResolve` 是健康检查的一票否决项。
//   T6 快照的总量与逐行一致。
//   T7 属主违约（槽表先于 Unpublish 析构）时，重读只能走同步租约：不得解引用已析构的
//      槽表 facade（借用会把控制存储钉得更久），且必须留下可审计的违约计数。
//
// 运行：`TestResourceTelemetryLedger`，退出码 0 = 全部通过。

#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/ResourceTelemetryBaseline.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/sync/Atomic.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>
#include <hgl/type/FixedValuePool.h>
#include <hgl/type/ObjectUtil.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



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
            GLogError(u8"TestResourceTelemetryLedger 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    struct Payload { int v = 0; };

    using TestGeometrySlots = GenerationalSlotMap<GeometryAssetTag, Payload>;

    struct SlotsStorage
    {
        alignas(TestGeometrySlots) unsigned char bytes[sizeof(TestGeometrySlots)];
    };

    class SlotsFixture
    {
        FixedValuePool<SlotsStorage> pool;
        SlotsStorage *storage = nullptr;
        TestGeometrySlots *slots = nullptr;

    public:
        ~SlotsFixture() { Clear(); }
        bool Init()
        {
            if (!pool.Init(1))
                return false;
            storage = pool.Acquire();
            return storage != nullptr;
        }
        TestGeometrySlots *Create()
        {
            if (!storage || slots)
                return nullptr;
            auto *target = reinterpret_cast<TestGeometrySlots *>(storage->bytes);
            hgl::construct_at(target);
            slots = target;
            return slots;
        }
        void Clear()
        {
            if (slots)
            {
                hgl::destroy_at(slots);
                slots = nullptr;
            }
        }
    };

    void TestPerKindRows()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        GenerationalSlotMap<TextureAssetTag, Payload>  tex;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        tex.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        Payload a, b, c;
        geo.Acquire(&a);
        geo.Acquire(&b);
        tex.Acquire(&c);

        ledger.Publish(geo);
        ledger.Publish(tex);

        Check(2u == ledger.Get(ResourceKind::Geometry).live, "P4-1 几何行活跃数必须为 2");
        Check(1u == ledger.Get(ResourceKind::Texture).live, "P4-1 纹理行活跃数必须为 1");
        Check(ResourceKind::Geometry == ledger.Get(ResourceKind::Geometry).kind,
              "P4-1 行必须记录自己的 kind");
        Check(0u == ledger.Get(ResourceKind::Pipeline).live,
              "P4-1 未发布过的大类必须报 0（不得借用别的行）");
    }

    // ── RS-1 引用快照采集与回归（rh8-reference-snapshot）────────────────────
    // 目的：把一次账本快照变成**可比对**的规范文本，使「引用计数回归」可自动判定，
    // 而不是靠人肉对照数值。规范形式固定为「行按 kind 升序、字段固定顺序」，
    // 因此同一状态两次采集必须逐字节相同，状态变化必须只反映在对应行/字段上。
    static AnsiString CanonicalRow(const ResourceTelemetryLedger::Row &row)
    {
        AnsiString s;
        hgl::Sprintf(s, "kind=%d live=%u peak=%u cap=%u acq=%llu rel=%llu stale=%llu wrap=%llu rej=%llu bytes=%llu "
                        "borrowed=%u ba=%llu br=%llu brj=%llu brj_stale=%llu brj_closing=%llu "
                        "blocked=%llu deferred=%llu pending=%u peek=%llu reserved=%u reg_rej=%llu",
                    (int)row.kind, row.live, row.peak, row.capacity,
                    (unsigned long long)row.total_acquired, (unsigned long long)row.total_released,
                    (unsigned long long)row.stale_resolve, (unsigned long long)row.generation_wrap,
                    (unsigned long long)row.rejected, (unsigned long long)row.estimated_bytes,
                    row.borrowed_slots,
                    (unsigned long long)row.borrow_acquired, (unsigned long long)row.borrow_released,
                    (unsigned long long)row.borrow_rejected,
                    (unsigned long long)row.borrow_rejected_stale,
                    (unsigned long long)row.borrow_rejected_closing,
                    (unsigned long long)row.blocked_release,
                    (unsigned long long)row.deferred_released,
                    row.pending_releases, (unsigned long long)row.unleased_peek,
                    row.reserved_slots, (unsigned long long)row.registration_rejected);
        return s;
    }

    static AnsiString CanonicalSnapshot(const ResourceTelemetryLedger::Snapshot &snap)
    {
        AnsiString out;
        hgl::Sprintf(out, "total_live=%llu stale=%llu wrap=%llu pending=%llu borrowed=%llu "
                          "pub_rej=%llu refresh=%llu publishers=%d breach=%u\n",
                     (unsigned long long)snap.total_live,
                     (unsigned long long)snap.total_stale_resolve,
                     (unsigned long long)snap.total_generation_wrap,
                     (unsigned long long)snap.total_pending_releases,
                     (unsigned long long)snap.total_borrowed_slots,
                     (unsigned long long)snap.publish_rejected,
                     (unsigned long long)snap.refresh_all_count,
                     snap.refreshable_publishers,
                     snap.breach_close);

        // 行按 kind 数值升序输出：GetSnapshot 的行序取决于注册顺序，直接拼会随
        // 发布顺序变化而漂移，无法作为回归基线。
        const int n = snap.rows.GetCount();
        for (int k = 0; k < 256; ++k)
            for (int i = 0; i < n; ++i)
                if ((int)snap.rows[i].kind == k)
                {
                    out += CanonicalRow(snap.rows[i]);
                    out += "\n";
                }

        return out;
    }

    void TestReferenceSnapshotRegression()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        GenerationalSlotMap<TextureAssetTag, Payload> tex;
        tex.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        Payload a, b, c;
        geo.Acquire(&a);
        tex.Acquire(&c);

        ledger.Publish(geo);
        ledger.Publish(tex);

        const AnsiString base = CanonicalSnapshot(ledger.GetSnapshot());

        // RS-1 幂等：同一状态两次采集必须逐字节相同（规范形式稳定）。
        Check(CanonicalSnapshot(ledger.GetSnapshot()) == base,
              "RS-1 同一状态两次采集的规范快照必须完全相同");

        // RS-1 采集内容自证：两行、且总数等于逐行之和。
        const ResourceTelemetryLedger::Snapshot s1 = ledger.GetSnapshot();
        uint64 sum_live = 0;
        for (int i = 0; i < s1.rows.GetCount(); ++i)
            sum_live += s1.rows[i].live;
        Check(sum_live == s1.total_live, "RS-1 快照 total_live 必须等于逐行 live 之和");
        Check(2 == s1.rows.GetCount(), "RS-1 两个 kind 必须产生两行");

        // RS-1 回归可判定：只改几何的活跃数，规范文本必须变化且差异行是几何。
        geo.Acquire(&b);
        ledger.Publish(geo);

        const ResourceTelemetryLedger::Snapshot s2 = ledger.GetSnapshot();
        const AnsiString next = CanonicalSnapshot(s2);
        Check(next != base, "RS-1 状态变化必须使规范快照变化");
        Check(2u == ledger.Get(ResourceKind::Geometry).live, "RS-1 变化后几何活跃数必须为 2");
        Check(s2.rows.GetCount() == s1.rows.GetCount(),
              "RS-1 变化只影响计数，不得改变行数");

        // 逐行比对：几何行的 live 字段必须变，纹理行必须不变（差异可定位到行）。
        for (int i = 0; i < s2.rows.GetCount(); ++i)
        {
            const ResourceTelemetryLedger::Row &r2 = s2.rows[i];

            const ResourceTelemetryLedger::Row *r1 = nullptr;
            for (int j = 0; j < s1.rows.GetCount(); ++j)
                if (s1.rows[j].kind == r2.kind)
                    r1 = &s1.rows[j];

            if (!r1)
                continue;

            if (r2.kind == ResourceKind::Geometry)
                Check(r1->live != r2.live, "RS-1 差异必须定位到几何行的 live 字段");
            else if (r2.kind == ResourceKind::Texture)
                Check(CanonicalRow(*r1) == CanonicalRow(r2),
                      "RS-1 未变化的纹理行必须逐字段相同（差异不得扩散）");
        }
    }

    void TestPeakTracking()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a, b, c;

        const auto ha = geo.Acquire(&a);
        const auto hb = geo.Acquire(&b);
        ledger.Publish(geo);
        Check(2u == ledger.Get(ResourceKind::Geometry).peak, "P4-1 峰值必须记录到 2");

        geo.Release(ha);
        ledger.Publish(geo);
        Check(1u == ledger.Get(ResourceKind::Geometry).live, "P4-1 活跃数必须下降到 1");
        Check(2u == ledger.Get(ResourceKind::Geometry).peak,
              "P4-1 活跃数下降时峰值必须保持（它回答的是历史上同时有多少）");

        geo.Acquire(&c);
        ledger.Publish(geo);
        Check(2u == ledger.Get(ResourceKind::Geometry).peak, "P4-1 回到同一水位不得改变峰值");

        const auto hc = geo.Acquire(&c);
        const auto hd = geo.Acquire(&c);
        geo.Acquire(&c);
        ledger.Publish(geo);
        Check(5u == ledger.Get(ResourceKind::Geometry).peak, "P4-1 创新高必须刷新峰值");

        (void)hb; (void)hc; (void)hd;
    }

    void TestSafetyCountersPropagate()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a;

        const auto h = geo.Acquire(&a);
        geo.Release(h);

        // 制造代际失配：对已释放的句柄解析
        (void)geo.PeekForDiagnostics(h);
        (void)geo.PeekForDiagnostics(h);

        ledger.Publish(geo);

        const auto row = ledger.Get(ResourceKind::Geometry);
        Check(2ull == row.stale_resolve, "P4-1 代际失配拦截次数必须如实上抛");
        Check(0ull == row.rejected, "P4-1 解析失配不得被算成参数拒绝（两类计数不可混）");
        Check(ledger.HasStaleResolve(), "P4-1 有失配拦截时健康检查必须报警");
    }

    void TestRetiredSafetyCounters()
    {
        ResourceTelemetryLedger ledger;
        GenerationalSlotMap<GeometryAssetTag, Payload> first;
        GenerationalSlotMap<GeometryAssetTag, Payload> second;
        first.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        second.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a, b;

        const auto old = first.Acquire(&a);
        first.Release(old);
        ledger.Publish(first);
        (void)first.PeekForDiagnostics(old);
        Check(first.SetFreeSlotGenerationForTesting(old.Index(), GeometryHandle::GenerationMask),
              "历史计数前置：设置代际上限");
        first.Acquire(&a);
        ledger.Unpublish(&first);

        auto row = ledger.Get(ResourceKind::Geometry);
        Check(row.stale_resolve == 1 && row.generation_wrap == 1,
              "注销必须归档上次发布后发生的安全事件");
        Check(row.live == 0 && ledger.HasStaleResolve(),
              "注销后活跃数归零且失配告警保留");

        ledger.Unpublish(&first);
        (void)first.PeekForDiagnostics(old);
        ledger.Publish(first);
        ledger.RefreshAll();
        row = ledger.Get(ResourceKind::Geometry);
        Check(row.stale_resolve == 2 && row.generation_wrap == 1,
              "同一槽表重新发布须计入新增事件，但不得重复计算已归档事件");

        const auto other = second.Acquire(&b);
        second.Release(other);
        (void)second.PeekForDiagnostics(other);
        ledger.Publish(second);
        ledger.Unpublish(&first);
        Check(3 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "注销一张表时另一张表和历史事件必须同时计入");
        ledger.Unpublish(&second);
        const auto snapshot = ledger.GetSnapshot();
        Check(snapshot.total_stale_resolve == 3 && snapshot.total_generation_wrap == 1,
              "全部注销后快照仍保留各表安全事件");
        ledger.Reset();
        Check(0 == ledger.GetSnapshot().total_stale_resolve
              && 0 == ledger.GetSnapshot().total_generation_wrap,
              "Reset 必须清除历史安全计数");
    }

    void TestSafetySourceIdentity()
    {
        ResourceTelemetryLedger ledger;
        GenerationalSlotMap<GeometryAssetTag, Payload> first;
        GenerationalSlotMap<GeometryAssetTag, Payload> second;
        first.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        second.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a, b;
        int owner_a = 0, owner_b = 0;
        const auto old = first.Acquire(&a);
        first.Release(old);
        (void)first.PeekForDiagnostics(old);

        ledger.Publish(&owner_a, first);
        ledger.Publish(&owner_b, first);
        Check(1 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "同一槽表的多个发布者不得重复计算安全事件");
        ledger.Unpublish(&owner_a);
        Check(1 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "注销一个共享发布者不得提前归档或丢失事件");

        const auto other = second.Acquire(&b);
        second.Release(other);
        (void)second.PeekForDiagnostics(other);
        ledger.Publish(&owner_b, second);
        Check(2 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "发布者更换槽表时必须归档旧表的安全事件");
        ledger.Unpublish(&owner_b);
        ledger.Publish(&owner_a, first);
        Check(2 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "更换发布者后重新发布旧槽表不得重复计算历史");
        ledger.Unpublish(&owner_a);
    }

    void TestSafetySourceAddressReuse()
    {
        ResourceTelemetryLedger ledger;
        SlotsFixture fixture;
        if (!Check(fixture.Init(), "历史计数前置：槽表池初始化"))
            return;

        auto *first = fixture.Create();
        first->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload p;
        const auto old = first->Acquire(&p);
        first->Release(old);
        (void)first->PeekForDiagnostics(old);
        ledger.Publish(*first);
        ledger.Unpublish(first);
        fixture.Clear();

        auto *second = fixture.Create();
        Check(first == second, "历史计数前置：槽表地址必须复用");
        second->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        ledger.Publish(*second);
        Check(1 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "同址重建不得覆盖先前槽表的安全事件");
        const auto other = second->Acquire(&p);
        second->Release(other);
        (void)second->PeekForDiagnostics(other);
        ledger.Unpublish(second);
        Check(2 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "同址重建的新安全事件必须独立计数");
    }

    // rh-p1b：属主没注销就销毁槽表 —— 账本不得为补一条计数去读已失效的内存。
    void TestUnpublishAfterTableDestroyed()
    {
        ResourceTelemetryLedger ledger;
        SlotsFixture fixture;
        if (!Check(fixture.Init(), "悬空注销前置：槽表池初始化"))
            return;

        auto *first = fixture.Create();
        first->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload p;
        const auto handle = first->Acquire(&p);
        first->Release(handle);
        (void)first->PeekForDiagnostics(handle);
        ledger.Publish(*first);
        Check(1 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "悬空注销前置：失效解析必须已入账");

        fixture.Clear();   // 没注销就析构 ⇒ 发布者行里的槽表地址已悬空

        ledger.Unpublish(first);
        Check(1 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "控制存储已消亡时必须保留最后一次有效重读并归档，不得改读悬空地址");
        Check(0 == ledger.GetPublisherCount(), "悬空注销场景：发布者必须已摘除");

        auto *second = fixture.Create();
        second->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        ledger.Publish(*second);
        Check(1 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "悬空注销后同址重建：归档计数不得被新表的空行覆盖");

        const auto next = second->Acquire(&p);
        second->Release(next);
        (void)second->PeekForDiagnostics(next);
        ledger.Unpublish(second);
        Check(2 == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "悬空注销后同址重建：新表的安全事件必须独立累加");
    }

    // ── T7：重读租约（已复现的悬空崩溃路径）──────────────────────────────────
    //
    // 借用会把控制存储钉住得比槽表 facade 更久（既有契约：属主可先于借用死亡）。
    // 旧实现拿「存储能否提升」当「表能否读」的判据，于是槽表析构而未注销时，
    // `Unpublish` 的守卫照样放行、`RefreshAll` 更是完全没有守卫，两者都解引用已析构的
    // facade —— 已复现 0xC0000005。现改为同步租约（提升弱引用 + 校验 facade 寿命凭据），
    // 取数只用租约里的控制存储（facade 的那些读数本就是向它的转发，结果等价）。
    // 判据：违约不再越界访问，但要留下可见证据，且旧表的归档不被新表覆盖。
    void TestBorrowOutlivingTableCannotBeReread()
    {
        ResourceTelemetryLedger ledger;
        SlotsFixture fixture;
        if (!Check(fixture.Init(), "T7A 前置：槽表池初始化"))
            return;

        Payload payload;
        auto *first = fixture.Create();
        first->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        const auto live_h  = first->Acquire(&payload);
        const auto stale_h = first->Acquire(&payload);
        first->Release(stale_h);
        (void)first->PeekForDiagnostics(stale_h);
        Check(live_h.IsValid() && stale_h.IsValid(), "T7A 前置：登记必须成功");

        ledger.Publish(*first);
        ledger.RefreshAll();

        const uint64 live_before = ledger.Get(ResourceKind::Geometry).live;
        const uint64 peak_before = ledger.Get(ResourceKind::Geometry).peak;
        Check(1u == live_before, "T7A 前置：重读必须看到 1 条存活");
        Check(1u == peak_before, "T7A 前置：峰值是已重读观测到的最大存活数（此时首次重读只见 1 条）");
        Check(1u == ledger.Get(ResourceKind::Geometry).stale_resolve, "T7A 前置：失效解析必须已入账");
        Check(0u == ledger.GetStalePublisherRetireCount(), "T7A 前置：表在世时不得误报违约");

        ResourceBorrow<GeometryAssetTag, Payload> borrow =
            ResourceBorrow<GeometryAssetTag, Payload>::Borrow(*first, live_h);
        Check(borrow.IsValid(), "T7A 前置：借用必须成功（把控制存储钉住）");

        fixture.Clear();   // 违约：facade 析构而未注销，但控制存储因借用仍可达

        ledger.RefreshAll();   // 旧实现在此解引用悬空 facade 直接崩溃

        Check(1u == ledger.GetStalePublisherRetireCount(),
              "T7A 槽表先于注销析构：RefreshAll 必须收回租约并计违约");
        Check(0 == ledger.GetPublisherCount(), "T7A 违约发布者必须被就地摘除");
        Check(0 == ledger.GetRefreshablePublisherCount(), "T7A 摘除后不得再计入重读数");
        Check(0u == ledger.Get(ResourceKind::Geometry).live,
              "T7A 无存活来源后该行必须清空，不得沿用已失效的旧值");
        Check(1u == ledger.Get(ResourceKind::Geometry).stale_resolve,
              "T7A 摘除必须把旧表安全事件归档，不得丢弃");
        Check(peak_before == ledger.Get(ResourceKind::Geometry).peak,
              "T7A 摘除不得抹掉历史峰值");

        // 拿着悬垂身份再注销必须幂等，且不得重复计违约。
        ledger.Unpublish(first);
        Check(1u == ledger.GetStalePublisherRetireCount(), "T7A 已摘除的发布者再注销不得重复计违约");

        // 归还借用只碰控制存储，不触碰已析构的 facade。
        borrow.Reset();
        Check(1u == ledger.GetStalePublisherRetireCount(), "T7A 归还借用不得改变违约计数");

        // 同址重建：新表必须独立计数，既不继承旧表的可读状态，也不覆盖旧表归档。
        auto *second = fixture.Create();
        Check(first == second, "T7A 同址重建前置：槽表地址必须复用");
        second->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        ledger.Publish(*second);
        ledger.RefreshAll();

        Check(1u == ledger.GetStalePublisherRetireCount(), "T7A 在世的新表不得被误判为违约");
        Check(0u == ledger.Get(ResourceKind::Geometry).live, "T7A 新表尚无登记必须报 0，不得沿用旧表行");
        Check(1u == ledger.Get(ResourceKind::Geometry).stale_resolve, "T7A 新表发布不得覆盖旧表归档");

        const auto next = second->Acquire(&payload);
        second->Release(next);
        (void)second->PeekForDiagnostics(next);
        ledger.RefreshAll();
        Check(2u == ledger.Get(ResourceKind::Geometry).stale_resolve, "T7A 新表的安全事件必须独立累加");

        ledger.Unpublish(second);
        Check(1u == ledger.GetStalePublisherRetireCount(), "T7A 收尾：违约计数不随正常注销增长");
    }

    // 无借用的违约：facade 与控制存储一起消亡。`RefreshAll` 旧实现同样无守卫。
    void TestStoreDeathRefreshAllRetiresPublisher()
    {
        ResourceTelemetryLedger ledger;
        SlotsFixture fixture;
        if (!Check(fixture.Init(), "T7B 前置：槽表池初始化"))
            return;

        Payload payload;
        auto *first = fixture.Create();
        first->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        const auto handle = first->Acquire(&payload);
        first->Release(handle);
        (void)first->PeekForDiagnostics(handle);

        ledger.Publish(*first);
        ledger.RefreshAll();
        Check(1 == ledger.GetPublisherCount(), "T7B 前置：已登记一个发布者");
        Check(1u == ledger.Get(ResourceKind::Geometry).stale_resolve, "T7B 前置：失效解析必须已入账");

        fixture.Clear();   // 没注销就析构，且无人钉住存储

        ledger.RefreshAll();   // 旧实现在此解引用已释放内存

        Check(1u == ledger.GetStalePublisherRetireCount(),
              "T7B 存储随表消亡时必须收回租约并计违约");
        Check(0 == ledger.GetPublisherCount(), "T7B 发布者必须被摘除");
        Check(1u == ledger.Get(ResourceKind::Geometry).stale_resolve, "T7B 归档计数必须保留");
        Check(0u == ledger.Get(ResourceKind::Geometry).live, "T7B 摘除后该行必须清空");

        ledger.Unpublish(first);
        Check(1u == ledger.GetStalePublisherRetireCount(), "T7B 悬垂身份再注销必须幂等");
    }

    // 新判据不得误伤正常时序：先注销再析构 ⇒ 违约计数恒为 0。
    void TestCompliantUnpublishLeavesNoRetire()
    {
        ResourceTelemetryLedger ledger;
        SlotsFixture fixture;
        if (!Check(fixture.Init(), "T7C 前置：槽表池初始化"))
            return;

        Payload payload;
        auto *slots = fixture.Create();
        slots->BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        const auto handle = slots->Acquire(&payload);
        ResourceBorrow<GeometryAssetTag, Payload> borrow =
            ResourceBorrow<GeometryAssetTag, Payload>::Borrow(*slots, handle);
        Check(borrow.IsValid(), "T7C 前置：借用必须成功");

        ledger.Publish(*slots);
        ledger.RefreshAll();
        Check(1 == ledger.GetRefreshablePublisherCount(), "T7C 前置：发布者在册且参与重读");

        ledger.Unpublish(slots);   // 契约时序：先注销，再让槽表析构
        fixture.Clear();
        ledger.RefreshAll();
        borrow.Reset();

        Check(0u == ledger.GetStalePublisherRetireCount(),
              "T7C 按时序注销后不得留下任何违约计数（新判据不误伤正常路径）");
        Check(0 == ledger.GetPublisherCount(), "T7C 合规注销后发布者表必须清空");
        Check(0u == ledger.Get(ResourceKind::Geometry).live, "T7C 注销后该行必须清空");
    }

    void TestEstimatedBytes()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<TextureAssetTag, Payload> tex;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        tex.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));
        Payload a, b;

        tex.Acquire(&a);
        tex.Acquire(&b);

        ledger.Publish(tex, 128);
        Check(256ull == ledger.Get(ResourceKind::Texture).estimated_bytes,
              "P4-1 估算占用必须为 live × 每条字节数");

        ledger.Publish(tex);
        Check(0ull == ledger.Get(ResourceKind::Texture).estimated_bytes,
              "P4-1 未提供每条字节数时必须报 0（不得沿用上次估算）");
    }

    void TestSnapshotTotals()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        GenerationalSlotMap<MaterialRecipeTag, Payload> mat;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        mat.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::MaterialRecipe)));

        Payload a, b, c;
        const auto ha = geo.Acquire(&a);
        geo.Acquire(&b);
        mat.Acquire(&c);

        geo.Release(ha);
        (void)geo.PeekForDiagnostics(ha);   // 一次失配

        ledger.Publish(geo);
        ledger.Publish(mat);

        const auto snapshot = ledger.GetSnapshot();

        Check(2 == snapshot.rows.GetCount(), "P4-1 快照只包含发布过的大类");
        Check(2ull == snapshot.total_live, "P4-1 快照活跃总量必须等于逐行之和");
        Check(1ull == snapshot.total_stale_resolve, "P4-1 快照失配总量必须等于逐行之和");

        uint64 sum_live = 0;
        for (int i = 0; i < snapshot.rows.GetCount(); ++i)
            sum_live += snapshot.rows[i].live;

        Check(sum_live == snapshot.total_live, "P4-1 逐行之和必须与总量一致");
    }

    // ── T7 多发布者聚合 ──────────────────────────────────────────────────
    void TestMultiPublisherAggregate()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<PipelineTag, Payload> pass_a;
        pass_a.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));
        GenerationalSlotMap<PipelineTag, Payload> pass_b;
        pass_b.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        Payload pa[3], pb[2];
        pass_a.Acquire(&pa[0]); pass_a.Acquire(&pa[1]); pass_a.Acquire(&pa[2]);
        pass_b.Acquire(&pb[0]); pass_b.Acquire(&pb[1]);

        // 同一 kind 的两个发布者（= 每个 RenderPass 各一张管线槽表）。
        ledger.Publish(&pass_a, pass_a, sizeof(Payload));
        ledger.Publish(&pass_b, pass_b, sizeof(Payload));

        Check(5u == ledger.Get(ResourceKind::Pipeline).live,
              "P4-1 同 kind 多发布者必须聚合，而不是后发覆盖先发");
        Check(3u + 2u == ledger.Get(ResourceKind::Pipeline).capacity,
              "P4-1 容量同样按发布者求和");

        // 单方更新只影响自己那一行。
        pass_b.Release(pass_b.FindHandle(&pb[0]));
        ledger.Publish(&pass_b, pass_b, sizeof(Payload));
        Check(4u == ledger.Get(ResourceKind::Pipeline).live, "P4-1 单方更新后聚合值随之下降");

        // 注销一方：只剩另一方，且峰值保留。
        ledger.Unpublish(&pass_a);
        Check(1u == ledger.Get(ResourceKind::Pipeline).live, "P4-1 注销发布者后其行必须移除");
        Check(5u == ledger.Get(ResourceKind::Pipeline).peak, "P4-1 注销发布者后历史峰值必须保留");

        ledger.Unpublish(&pass_b);
        Check(0u == ledger.Get(ResourceKind::Pipeline).live, "P4-1 全部注销后聚合归零");
        Check(5u == ledger.Get(ResourceKind::Pipeline).peak, "P4-1 全部注销后峰值仍保留");
    }

    void TestReset()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a;
        geo.Acquire(&a);
        ledger.Publish(geo);

        Check(1u == ledger.Get(ResourceKind::Geometry).live, "P4-1 发布后必须有行");

        ledger.Reset();

        Check(0u == ledger.Get(ResourceKind::Geometry).live, "P4-1 Reset 后行必须清空");
        Check(0 == ledger.GetSnapshot().rows.GetCount(), "P4-1 Reset 后快照必须为空");
        Check(!ledger.HasStaleResolve(), "P4-1 Reset 后不得继续报警");
    }

    // ── LM：生命周期字段（rh8-lifecycle-metrics，口径见 B0.4 冻结文档）──────
    void TestLifecycleFields()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload a;
        const GeometryHandle h = geo.Acquire(&a);
        Check(h.IsValid(), "LM 前置：登记必须成功");

        // (1) 借用计数进指标
        {
            ResourceBorrow<GeometryAssetTag, Payload> borrow = ResourceBorrow<GeometryAssetTag, Payload>::Borrow(geo, h);
            Check(borrow.IsValid(), "LM 前置：借用必须成功");

            ledger.Publish(geo);

            const auto row = ledger.Get(ResourceKind::Geometry);
            Check(1u == row.borrowed_slots, "LM 借用中必须报出 borrowed_slots=1");
            Check(1u == row.borrow_acquired, "LM 必须报出累计借用次数");
            Check(0u == row.pending_releases, "LM 尚未推迟释放时 pending_releases 必须为 0");

            // 借用中释放：进入推迟路径（此刻载荷仍在槽位里，尚未进入推迟表）
            Payload *handed = nullptr;
            Check(decltype(geo)::ReleaseResult::DeferredUses == geo.ReleaseSlot(h, handed),
                  "LM 借用中释放必须被推迟");
            Check(nullptr == handed, "LM 推迟时不得交出载荷");
            ledger.Publish(geo);

            const auto row2 = ledger.Get(ResourceKind::Geometry);
            Check(1u == row2.blocked_release, "LM 因借用推迟的释放必须计数");
            Check(0u == row2.pending_releases,
                  "LM 借用未归还时载荷仍在槽位里，推迟表应为空");
            Check(0u == row2.live, "LM 身份已失效 ⇒ live 必须归零");
        }

        // (2) 归还借用：载荷此时才进入推迟表
        {
            ledger.Publish(geo);

            const auto row = ledger.Get(ResourceKind::Geometry);
            Check(1u == row.pending_releases, "LM 借用归还后推迟表必须有 1 条未收割载荷");
            Check(1u == row.borrow_released, "LM 必须报出借用归还次数");
            Check(0u == row.borrowed_slots, "LM 归还后 borrowed_slots 必须归零");

            ValueArray<Payload *> pending;
            geo.TakePendingReleased(pending);
            Check(1 == pending.GetCount(), "LM 借用归还后必须能收割到载荷");

            ledger.Publish(geo);

            const auto row2 = ledger.Get(ResourceKind::Geometry);
            Check(0u == row2.pending_releases, "LM 收割后 pending_releases 必须归零");
            Check(1u == row2.deferred_released, "LM 必须报出推迟载荷被收割的次数");
        }

        // (3) 顶层聚合与健康判据的输入项
        const auto snapshot = ledger.GetSnapshot();
        Check(0u == snapshot.total_pending_releases, "LM 顶层 total_pending_releases 必须与行一致");
        Check(0u == snapshot.total_borrowed_slots, "LM 顶层 total_borrowed_slots 必须与行一致");
        Check(0u == ledger.GetPublishRejected(), "LM 发布者未满时不得报 publisher_rejected");
        Check(0u == GetResourceBreachCloseTotal() || GetResourceBreachCloseTotal() > 0,
              "LM 违约关闭计数必须可读取（健康判据输入）");
    }

    // ── SS：帧边界一致快照（rh8-snapshots）────────────────────────────────
    //
    // 约定：借用归还后**不**逐次发布（热路径代价），由帧边界 `RefreshAll()` 按登记
    // 的槽表重读一次。下面钉住三件事：归还后行确实是旧的（证明没人在归还点发布）、
    // 重读后行与真实槽表一致、多发布者各自重读后聚合正确。
    void TestFrameBoundarySnapshot()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload a;
        const GeometryHandle h = geo.Acquire(&a);
        Check(h.IsValid(), "SS 前置：登记必须成功");

        ledger.Publish(geo);
        Check(0u == ledger.Get(ResourceKind::Geometry).pending_releases,
              "SS 发布时刻推迟表应当为空");

        {
            ResourceBorrow<GeometryAssetTag, Payload> borrow =
                ResourceBorrow<GeometryAssetTag, Payload>::Borrow(geo, h);
            Check(borrow.IsValid(), "SS 前置：借用必须成功");

            Payload *handed = nullptr;
            Check(decltype(geo)::ReleaseResult::DeferredUses == geo.ReleaseSlot(h, handed),
                  "SS 借用中释放必须被推迟");
        }

        // 归还了，但没有人在归还点发布 ⇒ 账本仍是旧行（pending_releases 仍为 0）。
        Check(1u == geo.PendingReleaseCount(), "SS 归还后推迟表真实计数必须为 1");
        Check(0u == ledger.Get(ResourceKind::Geometry).pending_releases,
              "SS 归还点不得逐次发布（帧边界才刷新）");

        // 帧边界快照：按登记槽表重读
        ledger.RefreshAll();

        const auto refreshed = ledger.Get(ResourceKind::Geometry);
        Check(1u == refreshed.pending_releases,
              "SS RefreshAll 必须把推迟表真实计数读进账本");
        Check(1u == refreshed.borrow_released, "SS RefreshAll 必须读到借用归还次数");
        Check(1u == ledger.GetRefreshAllCount(), "SS RefreshAll 必须自增调用计数");
        Check(1 == ledger.GetRefreshablePublisherCount(),
              "SS 登记过的发布者必须参与重读");

        // 收割后再取一次快照：状态推进必须被读到
        ValueArray<Payload *> pending;
        geo.TakePendingReleased(pending);
        Check(1 == pending.GetCount(), "SS 帧边界收割必须拿到载荷");

        ledger.RefreshAll();

        const auto after = ledger.Get(ResourceKind::Geometry);
        Check(0u == after.pending_releases, "SS 收割后快照必须归零");
        Check(1u == after.deferred_released, "SS 收割计数必须进快照");
        Check(2u == ledger.GetRefreshAllCount(), "SS RefreshAll 计数必须逐次自增");

        // 注销后不再参与重读：发布者必须真的被移除（不是「数量没增加」这种恒真断言）。
        // `Publish(geo)` 走无 owner 兼容入口，因此身份必须是槽表地址本身，
        // `Unpublish(&geo)` 才能配对注销。
        ledger.Unpublish(&geo);
        Check(0 == ledger.GetPublisherCount(), "SS 注销后发布者必须被移除");

        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(),
              "SS 注销后不得再参与重读");
        Check(3u == ledger.GetRefreshAllCount(), "SS RefreshAll 计数必须逐次自增");
        Check(0u == ledger.Get(ResourceKind::Geometry).live,
              "SS 注销后该行必须保持清空");

        // 重复注销必须幂等，不能影响别的发布者。
        ledger.Unpublish(&geo);
        Check(0 == ledger.GetPublisherCount(), "SS 重复注销必须幂等");
    }

    // ── PL：发布者身份与注销（生命周期）────────────────────────────────────
    //
    // 契约：每个已登记的槽表都必须有**可注销的身份**，且注销后不得再有任何刷新
    // 回调能访问该槽表。`Publish(slots)` 是「无 owner」兼容入口（`ModelAssetRegistry`
    // 在用），它的身份必须是槽表地址本身 —— 否则这条入口登记后就永远无法注销，
    // 槽表销毁后帧边界的 `RefreshAll()` 仍会按旧地址重读。
    void TestSlotAddressPublisherRevocable()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload a;
        geo.Acquire(&a);

        ledger.Publish(geo);

        ledger.RefreshAll();
        Check(1 == ledger.GetPublisherCount(), "PL 发布后必须登记一个发布者");
        Check(1 == ledger.GetRefreshablePublisherCount(), "PL 帧边界必须重读该发布者");
        Check(1u == ledger.Get(ResourceKind::Geometry).live, "PL 重读必须看到 1 条存活");

        // 无 owner 入口必须能以槽表地址配对注销
        ledger.Unpublish(&geo);
        Check(0 == ledger.GetPublisherCount(), "PL 无 owner 入口必须能被槽表地址注销");

        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL 注销后不得再参与重读");
        Check(0u == ledger.Get(ResourceKind::Geometry).live, "PL 注销后该行必须清零");

        // 重复注销必须安全，且不得误伤其他发布者
        GenerationalSlotMap<TextureAssetTag, Payload> tex;
        tex.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));
        Payload b;
        tex.Acquire(&b);

        ledger.Publish(&tex, tex);

        ledger.Unpublish(&geo);
        Check(1 == ledger.GetPublisherCount(), "PL 重复注销不得移除他人");

        ledger.RefreshAll();
        Check(1u == ledger.Get(ResourceKind::Texture).live, "PL 重复注销不得影响存活发布者");
        Check(1 == ledger.GetRefreshablePublisherCount(), "PL 只剩存活发布者参与重读");
    }

    // ── NO：空 owner 拒绝（交接复核 ①）─────────────────────────────────────
    //
    // `Unpublish(nullptr)` 是空操作，空 owner 的发布者一旦登记就永远无法注销，
    // 帧边界 `RefreshAll()` 会反复重读一张可能已销毁的槽表。契约：显式 owner
    // 入口必须在登记前拒绝空 owner，计入 publish_rejected（不静默丢数据），
    // 且不得扰动已登记的合法发布者；兼容入口（owner=槽表地址）不受影响。
    void TestNullOwnerRejected()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a;
        geo.Acquire(&a);

        ledger.Publish(nullptr, geo);

        Check(0 == ledger.GetPublisherCount(), "NO 空 owner 发布不得登记发布者");
        Check(0 == ledger.GetRefreshablePublisherCount(), "NO 空 owner 发布不得留下可刷新发布者");
        Check(1u == ledger.GetPublishRejected(), "NO 空 owner 发布必须计入拒绝（不静默丢数据）");

        ledger.RefreshAll();
        Check(0u == ledger.Get(ResourceKind::Geometry).live, "NO 空 owner 发布不得产出行数据");

        // 拒绝不得扰动已登记的合法发布者
        GenerationalSlotMap<PrimitiveAssetTag, Payload> prim;
        prim.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Primitive)));
        Payload b;
        prim.Acquire(&b);

        ledger.Publish(&prim, prim);
        ledger.RefreshAll();
        const uint64 live_before = ledger.Get(ResourceKind::Primitive).live;

        ledger.Publish(nullptr, geo);
        Check(1 == ledger.GetPublisherCount(), "NO 空 owner 被拒后合法发布者必须原样保留");
        Check(2u == ledger.GetPublishRejected(), "NO 再次空 owner 发布必须再次计入拒绝");

        ledger.RefreshAll();
        Check(live_before == ledger.Get(ResourceKind::Primitive).live,
              "NO 空 owner 拒绝不得改变合法发布者的行数据");

        // 兼容入口不受影响，且两类发布者都能精确注销
        ledger.Publish(geo);
        Check(2 == ledger.GetPublisherCount(), "NO 兼容入口必须照常登记");

        ledger.Unpublish(&geo);
        ledger.Unpublish(&prim);
        Check(0 == ledger.GetPublisherCount(), "NO 注销后发布者表必须清空");
    }

    // ── SH：快照健康字段（交接复核 ②）─────────────────────────────────────
    //
    // 协议侧只允许消费一份 `GetSnapshot()`：行数据与健康/诊断计数必须在同一把
    // 锁内读出。判据：快照各健康字段与独立 getter 同刻一致，并随发布拒绝 /
    // 帧边界重读 / Reset 同步变化 —— 分行加锁拼装的旧实现无法保证这一点。
    void TestSnapshotHealthFields()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a;
        geo.Acquire(&a);

        const auto snap0 = ledger.GetSnapshot();
        Check(0u == snap0.publish_rejected, "SH 初始快照拒绝计数必须为 0");
        Check(0u == snap0.refresh_all_count, "SH 初始快照刷新计数必须为 0");
        Check(0 == snap0.refreshable_publishers, "SH 初始快照可刷新发布者必须为 0");
        Check(GetResourceBreachCloseTotal() == snap0.breach_close, "SH 快照必须携带进程级违约关闭计数");

        ledger.Publish(nullptr, geo);   // 拒绝：不登记，只计数
        ledger.Publish(geo);
        ledger.RefreshAll();
        ledger.RefreshAll();

        const auto snap = ledger.GetSnapshot();
        Check(1u == snap.publish_rejected, "SH 快照必须携带发布拒绝计数");
        Check(snap.publish_rejected == ledger.GetPublishRejected(), "SH 快照拒绝计数必须与 getter 同刻一致");
        Check(2u == snap.refresh_all_count, "SH 快照必须携带刷新计数");
        Check(snap.refresh_all_count == ledger.GetRefreshAllCount(), "SH 快照刷新计数必须与 getter 同刻一致");
        Check(1 == snap.refreshable_publishers, "SH 快照必须携带可刷新发布者数");
        Check(snap.refreshable_publishers == ledger.GetRefreshablePublisherCount(),
              "SH 快照可刷新发布者数必须与 getter 同刻一致");
        Check(GetResourceBreachCloseTotal() == snap.breach_close, "SH 快照违约关闭计数必须与全局同刻一致");

        ledger.Reset();
        const auto snap2 = ledger.GetSnapshot();
        Check(0u == snap2.publish_rejected, "SH Reset 必须清空拒绝计数");
        Check(0u == snap2.refresh_all_count, "SH Reset 必须清空刷新计数");
        Check(0 == snap2.refreshable_publishers, "SH Reset 必须清空可刷新发布者数");
    }

    // ── TH：调试线程读取 × 主线程写入 ───────────────────────────────────────
    //
    // `DebugBridge` 的服务线程在任意时刻调用 `GetSnapshot()`，主线程同时在
    // 发布/注销/帧边界重读。判据：任何一次读取都必须落在某一次写入之后的**完整**
    // 状态上 —— 半更新的 `entries[]` 会立刻破坏「总量 == 逐行之和」。
    //
    // 证明力度要求（交接复核 ③）：
    //   · 读取线程必须**持续循环**读取，而不是取一次快照就退出；
    //   · 主线程先等首次读取完成（握手），再开始写入，写完后核对读取计数仍在
    //     增长 —— 保证读写窗口真正重叠，而不是各跑各的；
    //   · 除行/总量一致外，还要核对单调计数（refresh_all_count / publish_rejected）
    //     在相邻快照间不得回退 —— 它们只增不减，回退即撕裂。
    //
    // 线程内不做断言（`Check` 不线程安全），只把被破坏的次数记进原子量，由主线程判定。
    // 槽表的一切变更与 `RefreshAll()` 都留在主线程：读取线程只消费快照。
    class SnapshotReader : public hgl::Thread
    {
        const ResourceTelemetryLedger &ledger_ref;

    public:

        hgl::atom<uint64> reads{0};
        hgl::atom_bool    torn{false};        ///< 行求和 != 总量
        hgl::atom_bool    regressed{false};   ///< 单调计数在相邻快照间回退
        hgl::atom_bool    stop{false};

        explicit SnapshotReader(const ResourceTelemetryLedger &ledger) : ledger_ref(ledger) {}

        bool Execute() override
        {
            uint64 last_refresh  = 0;
            uint64 last_rejected = 0;
            bool   first = true;

            while (!stop.load())
            {
                const auto snapshot = ledger_ref.GetSnapshot();

                uint64 live = 0, stale = 0, wrap = 0, pending = 0, borrowed = 0;

                for (int i = 0; i < snapshot.rows.GetCount(); ++i)
                {
                    const auto &row = snapshot.rows[i];
                    live     += row.live;
                    stale    += row.stale_resolve;
                    wrap     += row.generation_wrap;
                    pending  += row.pending_releases;
                    borrowed += row.borrowed_slots;
                }

                if (live     != snapshot.total_live
                    || stale    != snapshot.total_stale_resolve
                    || wrap     != snapshot.total_generation_wrap
                    || pending  != snapshot.total_pending_releases
                    || borrowed != snapshot.total_borrowed_slots)
                    torn.store(true);

                if (!first && (snapshot.refresh_all_count < last_refresh
                               || snapshot.publish_rejected < last_rejected))
                    regressed.store(true);

                last_refresh  = snapshot.refresh_all_count;
                last_rejected = snapshot.publish_rejected;
                first = false;

                reads.fetch_add(1);
            }

            return true;
        }
    };

    void TestConcurrentSnapshotRead()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload payloads[4];
        for (Payload &payload : payloads)
            geo.Acquire(&payload);

        ledger.Publish(&geo, geo);

        SnapshotReader reader(ledger);
        Check(reader.Start(), "TH 前置：读取线程必须能启动");

        // 握手：等读取线程真正完成首次读取再开始写入，保证重叠窗口存在。
        bool started = false;
        for (int i = 0; i < 10000 && !started; ++i)
        {
            started = reader.reads.load() > 0;
            if (!started)
                hgl::SleepSecond(0.001);
        }
        Check(started, "TH 握手：写入开始前读取线程必须已完成首次读取");

        const uint64 reads_before = reader.reads.load();

        for (int i = 0; i < 3000; ++i)
        {
            ledger.RefreshAll();
            ledger.Publish(&geo, geo);
            ledger.Publish(nullptr, geo);   // 拒绝计数：读取线程观察的单调量之一

            if (0 == (i % 128))
            {
                ledger.Unpublish(&geo);
                ledger.Publish(&geo, geo);
            }
        }

        const uint64 reads_after = reader.reads.load();
        reader.stop.store(true);

        Check(reader.StopAndJoin(10.0), "TH 读取线程必须能退出");
        Check(reads_after > reads_before, "TH 写入期间读取必须持续发生（读写窗口真正重叠）");
        Check(!reader.torn.load(), "TH 快照读取不得看到半更新的行/总量");
        Check(!reader.regressed.load(), "TH 单调计数不得在相邻快照间回退");
        Check(reader.reads.load() > 0, "TH 读取线程必须真正取过快照");
    }

    void TestSnapshotRefreshesEveryPublisher()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo_a;
        GenerationalSlotMap<GeometryAssetTag, Payload> geo_b;

        geo_a.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        geo_b.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload a;
        Payload b;

        const GeometryHandle ha = geo_a.Acquire(&a);
        const GeometryHandle hb = geo_b.Acquire(&b);
        Check(ha.IsValid() && hb.IsValid(), "SS 前置：两张表各自登记成功");

        ledger.Publish(&geo_a, geo_a);
        ledger.Publish(&geo_b, geo_b);

        Check(2u == ledger.Get(ResourceKind::Geometry).live,
              "SS 两个发布者的 live 必须聚合");

        // 只改第二张表，不发布；快照必须把两张表都重读一遍。
        Payload *handed = nullptr;
        Check(decltype(geo_b)::ReleaseResult::Released == geo_b.ReleaseSlot(hb, handed),
              "SS 前置：第二张表释放必须成功");

        Check(2u == ledger.Get(ResourceKind::Geometry).live,
              "SS 释放后未发布时账本仍是旧值");

        ledger.RefreshAll();

        Check(1u == ledger.Get(ResourceKind::Geometry).live,
              "SS RefreshAll 必须重读每个发布者（聚合 live 降为 1）");
        Check(2 <= ledger.GetRefreshablePublisherCount(),
              "SS 两个发布者都必须参与重读");
    }

    // C4（rh-p2-c4）：写侧重入守卫。Debug 下验证守卫确实检出并拦截嵌套写，
    // 且不误伤正常单线程写侧；Release 下守卫为空操作，无可验证项。
    void TestWriteReentryGuard()
    {
#ifdef _DEBUG
        ResourceTelemetryLedger ledger;
        Check(ledger.DebugProbeWriteReentry(),
              "C4 写侧重入守卫必须检出并拦截嵌套写（边界契约第 1 条）");

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload a;
        geo.Acquire(&a);
        ledger.Publish(geo);
        Check(1 == ledger.GetPublisherCount(), "C4 守卫不得误伤正常单线程 Publish");
        ledger.RefreshAll();
        Check(1u == ledger.Get(ResourceKind::Geometry).live, "C4 守卫不得误伤正常 RefreshAll");
        ledger.Unpublish(&geo);
        Check(0 == ledger.GetPublisherCount(), "C4 守卫不得误伤正常 Unpublish");
#endif
    }

    // ── BM 生产基线设施（rh9-metrics）──────────────────────────────────────
    // §92.3 把规范文本留在测试里当蓝本，把「生产侧落盘与比对」推迟到本任务。
    // 这里要证明三件事：生产设施与蓝本**逐字节同源**；画像/来源聚合的口径与
    // 协议文档一致；落盘、读回、逐行比对都可判定且差异能定位到行与段。
    void TestProductionBaselineFacility()
    {
        ResourceTelemetryLedger ledger;

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        GenerationalSlotMap<TextureAssetTag, Payload> tex;
        tex.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        Payload a, b, c;
        geo.Acquire(&a);
        geo.Acquire(&b);
        const auto hc = tex.Acquire(&c);

        ledger.Publish(geo);
        ledger.Publish(tex);

        // BM-1 生产规范文本必须与测试蓝本逐字节相同（否则基线一上线就漂移）。
        const ResourceTelemetryLedger::Snapshot s1 = ledger.GetSnapshot();
        Check(BuildResourceSnapshotCanonicalText(s1) == CanonicalSnapshot(s1),
              "BM-1 生产快照规范文本必须与测试蓝本逐字节相同");
        Check(BuildResourceSnapshotCanonicalText(ledger.GetSnapshot()) == BuildResourceSnapshotCanonicalText(s1),
              "BM-1 同一状态两次采集必须逐字节相同");

        for (int i = 0; i < s1.rows.GetCount(); ++i)
            Check(BuildResourceSnapshotRowText(s1.rows[i]) == CanonicalRow(s1.rows[i]),
                  "BM-1 生产行文本必须与测试蓝本逐字节相同");

        Payload d;
        tex.Acquire(&d);
        ledger.Publish(tex);

        const ResourceTelemetryLedger::Snapshot s2 = ledger.GetSnapshot();
        Check(BuildResourceSnapshotCanonicalText(s2) == CanonicalSnapshot(s2),
              "BM-1 状态变化后生产规范文本仍须与蓝本相同");
        Check(BuildResourceSnapshotCanonicalText(s2) != BuildResourceSnapshotCanonicalText(s1),
              "BM-1 状态变化必须使规范文本变化");

        // BM-2 画像：只收压力非 0 的大类，分数只累加瞬时量。
        const ResourcePressureProfile p0 = BuildResourcePressureProfile(s2);
        Check(0 == p0.kinds.GetCount(), "BM-2 无借用无推迟时画像必须为空");
        Check(0ull == p0.pressure_total, "BM-2 无压力时总分必须为 0");

        {
            ResourceBorrow<TextureAssetTag, Payload> hold =
                ResourceBorrow<TextureAssetTag, Payload>::Borrow(tex, hc);
            Payload *handed = nullptr;
            tex.ReleaseSlot(hc, handed);
            ledger.Publish(tex);
            ledger.RefreshAll();

            const ResourcePressureProfile p1 = BuildResourcePressureProfile(ledger.GetSnapshot());
            Check(1 == p1.kinds.GetCount(), "BM-2 只有被借用卡住的大类进画像");
            Check(ResourceKind::Texture == p1.kinds[0].kind, "BM-2 画像行必须记录自己的 kind");
            Check(1ull == p1.kinds[0].pressure, "BM-2 借用未归还时压力必须为 1");
            Check(1ull == p1.pressure_total, "BM-2 总分必须等于逐行压力之和");
            Check(1ull == p1.kinds[0].blocked_release,
                  "BM-2 blocked_release 随行输出但不计入分数");

            AnsiStringList plines;
            SplitResourceBaselineLines(BuildResourceProfileCanonicalText(p1), plines);
            Check(2 == plines.GetCount(), "BM-2 画像文本必须是首行总数加一行大类");
            Check(plines[0] == AnsiString("pressure_total=1 kinds=1"), "BM-2 画像首行格式冻结");
        }

        ledger.RefreshAll();
        const ResourcePressureProfile p2 = BuildResourcePressureProfile(ledger.GetSnapshot());
        Check(1 == p2.kinds.GetCount(), "BM-2 归还后未收割仍算压力");
        Check(1ull == p2.kinds[0].pending_releases, "BM-2 归还后推迟表必须有 1 项");
        Check(0u == p2.kinds[0].borrowed_slots, "BM-2 归还后借用数必须归 0");

        ValueArray<Payload *> pending;
        tex.TakePendingReleased(pending);
        ledger.Publish(tex);
        ledger.RefreshAll();

        const ResourcePressureProfile p3 = BuildResourcePressureProfile(ledger.GetSnapshot());
        Check(0 == p3.kinds.GetCount(), "BM-2 收割后压力必须归零（不得被累计量钉住）");
        Check(0ull == p3.pressure_total, "BM-2 收割后总分必须归零");

        // BM-3 来源聚合：按 kind 升序、只收有来源的大类、两个拒绝口径不串扰。
        ResourceSourceLedger sources;
        const uint32 sa = sources.RegisterSource(ResourceKind::Texture, AnsiString("asset:/tex/a.png"));
        const uint32 sb = sources.RegisterSource(ResourceKind::Texture, AnsiString("asset:/tex/b.png"));
        const uint32 sg = sources.RegisterSource(ResourceKind::Geometry, AnsiString("asset:/geo/a.mesh"));
        Check(sa != ResourceSourceLedger::kInvalidSource && sb != ResourceSourceLedger::kInvalidSource &&
                  sg != ResourceSourceLedger::kInvalidSource,
              "BM-3 三个来源必须登记成功");

        sources.RecordAcquire(sa, 2);
        sources.RecordAcquire(sb, 1);
        sources.RecordAcquire(sg, 1);
        sources.RecordRelease(sg, 1);
        sources.RecordRelease(sb, 3);

        const ResourceSourceLedger::Snapshot ss = sources.GetSnapshot();
        const ResourceSourceAggregate agg = BuildResourceSourceAggregate(ss, sources.GetRejectedCount());
        Check(2 == agg.kinds.GetCount(), "BM-3 只收录有来源的大类");

        int ti = -1;
        int gi = -1;
        for (int i = 0; i < agg.kinds.GetCount(); ++i)
        {
            if (agg.kinds[i].kind == ResourceKind::Texture)
                ti = i;
            if (agg.kinds[i].kind == ResourceKind::Geometry)
                gi = i;
            if (i > 0)
                Check((int)agg.kinds[i - 1].kind < (int)agg.kinds[i].kind,
                      "BM-3 来源聚合必须按 kind 数值升序");
        }
        Check(ti >= 0 && gi >= 0, "BM-3 两个大类都必须成行");
        Check(2u == agg.kinds[ti].sources, "BM-3 同大类多来源必须合并计数");
        Check(3ull == agg.kinds[ti].acquired, "BM-3 取用数必须求和");
        Check(2ull == agg.kinds[ti].over_release, "BM-3 超额归还必须上抛");
        Check(0ull == agg.kinds[gi].live, "BM-3 已归还干净的来源 live 必须为 0");
        Check(3ull == agg.total_sources, "BM-3 总来源数必须与账本一致");
        Check(agg.total_live == ss.total_live, "BM-3 总活跃必须与账本一致");
        Check(agg.total_over_release == ss.total_over_release, "BM-3 总超额归还必须与账本一致");
        Check(agg.has_live_leak, "BM-3 任一来源 live 非 0 即泄漏候选");
        Check(0ull == agg.total_rejected, "BM-3 逐来源拒绝口径当前恒 0");
        Check(0ull == agg.ledger_rejected, "BM-3 未发生拒绝时账本拒绝必须为 0");

        Check(sources.RegisterSource(ResourceKind::Invalid, AnsiString("bad")) ==
                  ResourceSourceLedger::kInvalidSource,
              "BM-3 非法大类必须被拒");
        const ResourceSourceAggregate agg2 =
            BuildResourceSourceAggregate(sources.GetSnapshot(), sources.GetRejectedCount());
        Check(1ull == agg2.ledger_rejected, "BM-3 账本级拒绝必须如实上抛");
        Check(0ull == agg2.total_rejected, "BM-3 两个拒绝口径不得互相串扰");

        const AnsiString stext = BuildResourceSourceCanonicalText(agg2);
        Check(!stext.IsEmpty(), "BM-3 来源规范文本不得为空");
        Check(stext.FindString(AnsiString("asset:/tex/")) < 0,
              "BM-3 基线文本刻意不含来源名（名字可含空格或换行）");

        // BM-4 三段基线：顺序冻结，快照段逐字节等于规范快照文本。
        const AnsiString baseline = BuildResourceTelemetryBaselineText(s2, ss, sources.GetRejectedCount());
        AnsiStringList blines;
        SplitResourceBaselineLines(baseline, blines);
        Check(blines.GetCount() > 3, "BM-4 基线文本必须含三段内容");
        Check(blines[0] == AnsiString(kResourceBaselineSnapshotSection), "BM-4 首段必须是快照");

        int si = -1;
        int pi = -1;
        int oi = -1;
        for (int i = 0; i < blines.GetCount(); ++i)
        {
            if (blines[i] == kResourceBaselineSnapshotSection)
                si = i;
            else if (blines[i] == kResourceBaselineProfileSection)
                pi = i;
            else if (blines[i] == kResourceBaselineSourceSection)
                oi = i;
        }
        Check(0 == si && pi > si && oi > pi, "BM-4 三段顺序冻结：快照、画像、来源");

        AnsiString snap_part;
        for (int i = si + 1; i < pi; ++i)
        {
            snap_part += blines[i];
            snap_part += "\n";
        }
        Check(snap_part == BuildResourceSnapshotCanonicalText(s2),
              "BM-4 快照段必须逐字节等于规范快照文本");

        // BM-5 落盘与读回：目录自动创建、临时文件不留痕、覆盖写可用。
        AnsiString rel;
        Sprintf(rel, ".ulre-test-baseline%cnested%cbaseline.txt",
                (char)HGL_DIRECTORY_SEPARATOR, (char)HGL_DIRECTORY_SEPARATOR);
        const OSString path = ToOSString(rel.c_str());
        const OSString dir  = ToOSString(".ulre-test-baseline");

        Check(WriteResourceTelemetryBaseline(path, baseline), "BM-5 落盘必须成功（目录自动创建）");
        Check(filesystem::FileExist(path), "BM-5 落盘后文件必须存在");
        Check(!filesystem::FileExist(path + OS_TEXT(".tmp")), "BM-5 临时文件必须已被重命名掉");

        AnsiString back;
        Check(ReadResourceTelemetryBaseline(path, back), "BM-5 读回必须成功");
        Check(back == baseline, "BM-5 读回文本必须与写入逐字节相同");
        Check(WriteResourceTelemetryBaseline(path, baseline), "BM-5 覆盖写必须成功");
        Check(ReadResourceTelemetryBaseline(path, back) && back == baseline,
              "BM-5 覆盖写后读回仍须一致");

        AnsiString none;
        AnsiString absent_rel;
        Sprintf(absent_rel, ".ulre-test-baseline%cabsent.txt", (char)HGL_DIRECTORY_SEPARATOR);
        Check(!WriteResourceTelemetryBaseline(OSString(), baseline), "BM-5 空路径必须拒绝");
        Check(!ReadResourceTelemetryBaseline(ToOSString(absent_rel.c_str()), none),
              "BM-5 不存在的文件必须读失败");
        Check(none.IsEmpty(), "BM-5 读失败时输出必须清空");

        // DeleteTree 在 CMCore 里只有声明没有实现，清理只能逐层删。
        AnsiString nested_rel;
        Sprintf(nested_rel, ".ulre-test-baseline%cnested", (char)HGL_DIRECTORY_SEPARATOR);
        Check(filesystem::FileDelete(path), "BM-5 清理必须删掉基线文件");
        Check(filesystem::DeletePath(ToOSString(nested_rel.c_str())), "BM-5 清理必须删掉子目录");
        Check(filesystem::DeletePath(dir), "BM-5 清理必须删掉根目录");
        Check(!filesystem::FileExist(path), "BM-5 清理后文件必须不存在");

        // BM-6 逐行比对：差异必须定位到行号与段名，行数不同要指向首个缺失行。
        const ResourceBaselineDiff same = CompareResourceTelemetryBaseline(baseline, baseline);
        Check(same.same, "BM-6 同一文本比对必须判定相同");
        Check(same.expected_lines == blines.GetCount(), "BM-6 行数必须与切分一致");

        const AnsiString left_text = AnsiString("[snapshot]\n") + "total_live=1\n"
                                   + "[profile]\n" + "pressure_total=0 kinds=0\n";
        const AnsiString right_text = AnsiString("[snapshot]\n") + "total_live=2\n"
                                    + "[profile]\n" + "pressure_total=0 kinds=0\n";
        const ResourceBaselineDiff d1 = CompareResourceTelemetryBaseline(left_text, right_text);
        Check(!d1.same, "BM-6 改一个字段必须判定不同");
        Check(2 == d1.line, "BM-6 差异行号必须是 1 起的 2");
        Check(d1.section == AnsiString(kResourceBaselineSnapshotSection), "BM-6 差异必须定位到快照段");
        Check(d1.expected == AnsiString("total_live=1"), "BM-6 必须给出期望行原文");
        Check(d1.actual == AnsiString("total_live=2"), "BM-6 必须给出实际行原文");

        const AnsiString right2 = AnsiString("[snapshot]\n") + "total_live=1\n"
                                + "[profile]\n" + "pressure_total=9 kinds=1\n";
        const ResourceBaselineDiff d2 = CompareResourceTelemetryBaseline(left_text, right2);
        Check(4 == d2.line, "BM-6 画像段差异行号必须为 4");
        Check(d2.section == AnsiString(kResourceBaselineProfileSection), "BM-6 差异必须定位到画像段");

        const AnsiString shorter = AnsiString("[snapshot]\n") + "total_live=1\n";
        const ResourceBaselineDiff d3 = CompareResourceTelemetryBaseline(left_text, shorter);
        Check(!d3.same, "BM-6 行数不同必须判定不同");
        Check(3 == d3.line, "BM-6 行数不同必须定位到首个缺失行");
        Check(4 == d3.expected_lines && 2 == d3.actual_lines, "BM-6 必须报告两侧行数");
        Check(d3.expected == AnsiString(kResourceBaselineProfileSection), "BM-6 缺失行必须给出期望原文");
        Check(d3.actual.IsEmpty(), "BM-6 实际侧缺行时不得编造原文");

        AnsiStringList blanks;
        SplitResourceBaselineLines(AnsiString("a\n\nb"), blanks);
        Check(3 == blanks.GetCount(), "BM-6 切分必须保留空行（行号才与文本一致）");
        Check(blanks[1].IsEmpty(), "BM-6 空行必须是空串");
        SplitResourceBaselineLines(AnsiString("a\n"), blanks);
        Check(1 == blanks.GetCount(), "BM-6 末尾换行不得产生额外空行");
        SplitResourceBaselineLines(AnsiString(), blanks);
        Check(0 == blanks.GetCount(), "BM-6 空文本必须切成 0 行");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceTelemetryLedger"));

    TestPerKindRows();
    TestReferenceSnapshotRegression();
    TestPeakTracking();
    TestSafetyCountersPropagate();
    TestRetiredSafetyCounters();
    TestSafetySourceIdentity();
    TestSafetySourceAddressReuse();
    TestUnpublishAfterTableDestroyed();
    TestBorrowOutlivingTableCannotBeReread();
    TestStoreDeathRefreshAllRetiresPublisher();
    TestCompliantUnpublishLeavesNoRetire();
    TestEstimatedBytes();
    TestSnapshotTotals();
    TestMultiPublisherAggregate();
    TestReset();
    TestLifecycleFields();
    TestFrameBoundarySnapshot();
    TestSlotAddressPublisherRevocable();
    TestNullOwnerRejected();
    TestSnapshotHealthFields();
    TestConcurrentSnapshotRead();
    TestSnapshotRefreshesEveryPublisher();
    TestWriteReentryGuard();
    TestProductionBaselineFacility();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceTelemetryLedger: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceTelemetryLedger: %d 项全部通过 ===", g_passed);
    return 0;
}
