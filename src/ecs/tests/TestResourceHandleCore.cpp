// TestResourceHandleCore.cpp —— `ResourceHandle` / `GenerationalSlotMap` 的语义判据（纯 CPU）
//
// 这不是"跑通就行"的冒烟测试：句柄化的全部价值在于**失效是确定的**。
// 因此每条断言都在钉一个具体的失效条件，任何一条放宽都会让悬挂引用重新变成
// "读到别的对象"而不是"解析失败"。断言编号与计划 R1 的 G1..G10 对应。
//
// 128 位改造要点：
//   - 身份 = domain(64) | kind(8) | slot(24) | generation(32)，恰好两个字；
//   - 域由调用方显式绑定；**未绑定域的表拒绝分配**（否则身份可被别的表猜中）；
//   - 设备代际不在句柄里，由域记录保存；表侧只能靠"让旧句柄全部失效"表达换代；
//   - 代际耗尽时**封存槽位**，绝不回绕复用。
//
// 运行：`TestResourceHandleCore`，退出码 0 = 全部通过。

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/GenerationalSlotMap.h>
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

    using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;

    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceHandleCore 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 每个用例用独立域，避免用例之间共享身份。
    uint64 NewDomain(const ResourceKind kind = ResourceKind::Geometry)
    {
        return GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(kind));
    }

    /// 建一个已绑定域的槽表。
    void InitMap(GeoMap &map)
    {
        map.BindDomain(NewDomain());
    }

    // ── G1：零开销句柄布局 ───────────────────────────────────────────────
    void TestLayout()
    {
        Check(16u == sizeof(GeometryHandle), "G1 sizeof(ResourceHandle) 必须为 16（两个 uint64）");
        Check(sizeof(GeometryHandle) == 2u * sizeof(uint64),
              "G1 句柄必须恰为两个 uint64");
        Check(GeometryHandle::IndexBits == 24, "G1 slot_index 必须是 24 位");
        Check(GeometryHandle::GenerationBits == 32, "G1 slot_generation 必须是 32 位");
        Check(GeometryHandle::MaxSlotCount == (1u << 24),
              "G1 槽位上限必须是 2^24（超出必须显式分片）");

        Check(ResourceKind::Geometry == GeometryHandle::Kind, "G1 GeometryHandle 的 kind 必须是 Geometry");
        Check(ResourceKind::Texture == TextureHandle::Kind, "G1 TextureHandle 的 kind 必须是 Texture");
    }

    // ── G2：分配 → 可解析 ────────────────────────────────────────────────
    void TestAcquireAndResolve()
    {
        GeoMap map; InitMap(map);
        Payload a;

        Check(!GeometryHandle().IsValid(), "G2 默认构造的句柄必须无效");

        const GeometryHandle h = map.Acquire(&a);

        Check(h.IsValid(), "G2 Acquire 必须给出有效句柄");
        Check(h.IsKindOfTag(), "G2 句柄的 kind 必须与本类型标签一致");
        Check(h.Domain() == map.GetDomain(), "G2 句柄必须携带本表的域身份");
        Check(map.PeekForDiagnostics(h) == &a, "G2 有效句柄必须解析到同一载荷");
        Check(map.IsAlive(h), "G2 IsAlive 必须与 Resolve 一致");

        const GeoMap::Stats s = map.GetStats();
        Check(1u == s.live_count, "G2 存活计数必须随 Acquire 增加");
        Check(1ull == s.total_acquired, "G2 历史分配数必须累加");
        Check(0u == s.stale_resolve_count, "G2 正常解析不得计入失配");
    }

    // ── G3：释放 → 立即失效 ──────────────────────────────────────────────
    void TestReleaseInvalidatesImmediately()
    {
        GeoMap map; InitMap(map);
        Payload a;

        const GeometryHandle h = map.Acquire(&a);
        Payload *returned = map.Release(h);

        Check(returned == &a, "G3 Release 必须把载荷交还调用方（不得在此析构）");
        Check(nullptr == map.PeekForDiagnostics(h), "G3 释放后同一句柄必须解析失败");
        Check(!map.IsAlive(h), "G3 释放后 IsAlive 必须为假");

        const GeoMap::Stats s = map.GetStats();
        Check(1u == s.stale_resolve_count, "G3 释放后的解析必须计入失配拦截");
        Check(0u == s.live_count, "G3 释放后存活计数必须归零");
        Check(1ull == s.total_released, "G3 释放计数必须累加");

        Check(nullptr == map.Release(h), "G3 重复释放必须返回 nullptr");
        Check(1ull == map.GetStats().reject_count, "G3 重复释放必须计入拒绝计数");
    }

    // ── G4：ABA —— 槽位复用后旧句柄仍必须失效 ────────────────────────────
    void TestSlotReuseIsNotAba()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle first = map.Acquire(&a);
        const uint32 first_index = first.Index();

        map.Release(first);

        const GeometryHandle second = map.Acquire(&b);

        Check(second.Index() == first_index, "G4 释放后必须复用同一槽位（否则本用例失去判据）");
        Check(second != first, "G4 复用同一槽位必须产生不同的句柄（代际已变）");
        Check(nullptr == map.PeekForDiagnostics(first), "G4 复用后**旧句柄**必须仍然解析失败");
        Check(map.PeekForDiagnostics(second) == &b, "G4 新句柄必须解析到新载荷");
        Check(map.PeekForDiagnostics(first) != map.PeekForDiagnostics(second), "G4 绝不允许旧句柄命中新对象");
    }

    // ── G5：代际耗尽必须**封存槽位**，不得回绕复用 ────────────────────────
    void TestGenerationExhaustionSealsSlot()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle first = map.Acquire(&a);
        Check(first.IsValid(), "G5 首次分配必须成功");

        const uint32 index = first.Index();
        Check(map.Release(first) == &a, "G5 释放必须成功");

        // 把该空闲槽位推到「下一次分配就会回绕」的位置。
        Check(map.SetFreeSlotGenerationForTesting(index, 0xFFFFFFFFu),
              "G5 必须能把空闲槽位推到代际末尾");

        // 封存槽不再阻断本次分配：应换到新槽位，且绝不复活旧代际。
        const GeometryHandle wrapped = map.Acquire(&b);
        Check(wrapped.IsValid(), "G5 封存槽不能阻断本次分配（应换新槽）");
        Check(wrapped.Index() != index, "G5 代际耗尽绝不允许回绕复用原槽位");
        Check(wrapped.Generation() != 0, "G5 新身份不得回绕成 generation=0");

        const GeoMap::Stats s = map.GetStats();
        Check(1ull == s.generation_wrap_count, "G5 代际耗尽必须计入安全指标");
        Check(1u == s.sealed_count, "G5 该槽位必须被永久封存");

        // 后续分配必须继续换**新**槽位，绝不复活封存槽。
        const GeometryHandle next = map.Acquire(&b);
        Check(next.IsValid(), "G5 封存后仍应在其它槽位上分配成功");
        Check(next.Index() != index, "G5 封存槽位绝不能被再次分配");
        Check(map.PeekForDiagnostics(next) == &b, "G5 新槽位必须解析到正确载荷");
    }

    // ── G6：设备换代 —— 全部旧句柄必须失效 ───────────────────────────────
    void TestDeviceGenerationInvalidatesAll()
    {
        GeoMap map; InitMap(map);
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);

        map.AdvanceDeviceGeneration();

        Check(nullptr == map.PeekForDiagnostics(ha), "G6 设备换代后旧句柄必须解析失败");
        Check(nullptr == map.PeekForDiagnostics(hb), "G6 设备换代后全部旧句柄必须解析失败");
        Check(2u == map.GetStats().stale_resolve_count, "G6 两次失效解析都必须计入拦截");
        Check(1ull == map.GetDeviceGeneration(), "G6 设备代际必须推进");

        // 设备重建必须建立**新域**：旧表不得再接受任何分配（fail-closed）。
        const GeometryHandle hc = map.Acquire(&a);
        Check(!hc.IsValid(), "G6 设备重建后旧表必须拒绝新分配");
        Check(map.PeekForDiagnostics(hc) == nullptr, "G6 旧表拒绝分配后不得产生可解析句柄");

        // 新域 + 新表：完全独立的身份空间。
        GeoMap rebuilt; InitMap(rebuilt);
        const GeometryHandle hd = rebuilt.Acquire(&a);
        Check(hd.IsValid(), "G6 新域必须可正常分配");
        Check(rebuilt.PeekForDiagnostics(hd) == &a, "G6 新域句柄必须解析成功");
        Check(hd.Domain() != ha.Domain(), "G6 新域身份必须不同（不可原地改代际复用）");
    }

    // ── G7：类型防护 —— 跨类型误用必须解析失败 ───────────────────────────
    void TestCrossTypeIsRejected()
    {
        GeoMap map; InitMap(map);
        Payload a;

        const GeometryHandle geo = map.Acquire(&a);

        // 绕过类型系统：把几何句柄的两个原始字塞进纹理句柄。
        const TextureHandle forged = TextureHandle::FromRaw(geo.LowWord(), geo.HighWord());

        Check(!forged.IsKindOfTag(), "G7 跨类型句柄的 kind 必须与目标标签不符");

        GenerationalSlotMap<TextureAssetTag, Payload> texture_map;
        texture_map.BindDomain(NewDomain(ResourceKind::Texture));

        Check(nullptr == texture_map.PeekForDiagnostics(forged), "G7 纹理表必须拒绝携带几何 kind 的句柄");
        Check(1u == texture_map.GetStats().stale_resolve_count, "G7 跨类型解析必须计入拦截");
    }

    // ── G8：原始双字往返与字段宽度 ───────────────────────────────────────
    void TestRawRoundtrip()
    {
        const uint64 domain = 0xDEADBEEFCAFEBABEull;
        const GeometryHandle h = GeometryHandle::Make(domain, GeometryHandle::SlotRef{0xABCDEFu, 0x12345678u});

        Check(h.IsValid(), "G8 合法参数必须得到有效句柄");
        Check(h.Domain() == domain, "G8 域身份必须完整 64 位还原（不得截断）");
        Check(h.Index() == 0xABCDEFu, "G8 index 必须按 24 位还原");
        Check(h.Generation() == 0x12345678u, "G8 generation 必须按 32 位还原");

        Check(GeometryHandle::FromRaw(h.LowWord(), h.HighWord()) == h,
              "G8 有效句柄原始双字往返必须逐位一致");

        const GeometryHandle empty;
        Check(GeometryHandle::FromRaw(empty.LowWord(), empty.HighWord()) == empty,
              "G8 无效句柄原始双字往返必须逐位一致");
        Check(!GeometryHandle::FromRaw(0ull, 0ull).IsValid(), "G8 全零必须解析为无效句柄");

        // 域为 0 ⇒ 无效；index 越界 ⇒ 无效（不得掩码截断成合法值）。
        Check(!GeometryHandle::Make(0, GeometryHandle::SlotRef{1, 1}).IsValid(), "G8 域 0 必须无效");
        Check(!GeometryHandle::Make(domain, GeometryHandle::SlotRef{GeometryHandle::MaxSlotCount, 1}).IsValid(),
              "G8 越界 index 必须无效（禁止掩码截断）");
        Check(GeometryHandle::Make(domain, GeometryHandle::SlotRef{GeometryHandle::MaxSlotCount - 1u, 1}).IsValid(),
              "G8 最大合法 index 必须被接受");

        // 代际 0 保留给无效句柄；超出 32 位必须拒绝而不是静默截断。
        Check(!GeometryHandle::Make(domain, GeometryHandle::SlotRef{1, 0}).IsValid(),
              "G8 generation 0 必须无效（保留给无效句柄）");
        Check(!GeometryHandle::Make(domain, GeometryHandle::SlotRef{1, 0x100000000ull}).IsValid(),
              "G8 generation 超过 32 位必须无效（禁止掩码截断）");
        Check(GeometryHandle::Make(domain, GeometryHandle::SlotRef{1, GeometryHandle::GenerationMask}).IsValid(),
              "G8 最大合法 generation 必须被接受");

        // 未知 kind（原始字被篡改）不得被当成有效身份。
        const GeometryHandle unknown_kind = GeometryHandle::FromRaw(
            (h.LowWord() & ~static_cast<uint64>(0xFF)) | 200ull, h.HighWord());
        Check(!unknown_kind.IsValid(), "G8 未知 kind 必须无效");
        Check(!unknown_kind.IsKindOfTag(), "G8 未知 kind 不得被当成目标类型");

        // 0 代际的原始字同样无效。
        const GeometryHandle zero_generation = GeometryHandle::FromRaw(
            h.LowWord() & ~(0xFFFFFFFFull << GeometryHandle::GenerationShift), h.HighWord());
        Check(!zero_generation.IsValid(), "G8 原始字 generation=0 必须无效");
    }

    // ── G9：哈希必须覆盖整个 128 位 ──────────────────────────────────────
    void TestHashSensitivity()
    {
        const ResourceHandleHasher hasher;

        const GeometryHandle base            = GeometryHandle::Make(100, GeometryHandle::SlotRef{2, 3});
        const GeometryHandle other_index     = GeometryHandle::Make(100, GeometryHandle::SlotRef{3, 3});
        const GeometryHandle other_generation= GeometryHandle::Make(100, GeometryHandle::SlotRef{2, 4});
        const GeometryHandle other_domain    = GeometryHandle::Make(101, GeometryHandle::SlotRef{2, 3});

        Check(hasher(base) != hasher(other_index), "G9 哈希必须对 index 敏感");
        Check(hasher(base) != hasher(other_generation), "G9 哈希必须对 generation 敏感");
        Check(hasher(base) != hasher(other_domain),
              "G9 哈希必须对 domain 敏感（同槽位不同域不得落到同桶）");
        Check(hasher(base) == hasher(GeometryHandle::Make(100, GeometryHandle::SlotRef{2, 3})),
              "G9 同一句柄的哈希必须稳定");
    }

    // ── G10：域绑定 —— 跨表/未绑定域必须 fail-closed ─────────────────────
    void TestDomainBinding()
    {
        // 未绑定域：拒绝分配（不给出任何可能被别的表猜中的身份）。
        GeoMap unbound;
        Payload a;

        Check(unbound.GetDomain() == 0, "G10 新表默认未绑定域");
        Check(!unbound.Acquire(&a).IsValid(), "G10 未绑定域的表必须拒绝分配");
        Check(1ull == unbound.GetStats().reject_count, "G10 未绑定域的拒绝必须计数");

        // 绑定幂等；不同域被拒。
        GeoMap map;
        const uint64 domain = NewDomain();
        Check(map.BindDomain(domain), "G10 首次绑定必须成功");
        Check(map.BindDomain(domain), "G10 同域重复绑定必须幂等成功");
        Check(!map.BindDomain(domain + 1), "G10 不同域不得覆盖已绑定域");
        Check(map.GetDomain() == domain, "G10 绑定后域身份不得改变");

        // 已发过身份后不得改域。
        GeoMap late;
        Check(late.Acquire(&a).IsValid() == false, "G10 未绑定不得分配（前置条件）");
        Check(late.BindDomain(NewDomain()), "G10 分配前绑定必须成功");
        const GeometryHandle h = late.Acquire(&a);
        Check(h.IsValid(), "G10 绑定后必须可分配");
        Check(!late.BindDomain(domain), "G10 已分配后不得改域");

        // 跨表：A 表发出的句柄在 B 表必须解析失败（即使槽位/代际完全相同）。
        GeoMap left; InitMap(left);
        GeoMap right; InitMap(right);

        Payload pa, pb;
        const GeometryHandle hl = left.Acquire(&pa);
        const GeometryHandle hr = right.Acquire(&pb);

        Check(hl.Domain() != hr.Domain(), "G10 两个同类型表的域身份必须不同");
        Check(hl.Index() == hr.Index(), "G10 两个表的首个槽位索引相同（否则本用例失去判据）");
        Check(hl.Generation() == hr.Generation(), "G10 两个表的首个代际相同（否则本用例失去判据）");
        Check(hl != hr, "G10 槽位与代际都相同也必须因域不同而判为不同句柄");

        Check(right.PeekForDiagnostics(hl) == nullptr, "G10 跨表句柄必须解析失败（不得命中别人的对象）");
        Check(left.PeekForDiagnostics(hr) == nullptr, "G10 反向跨表同样必须解析失败");
    }

    // ── 附加：非法参数与容量上限不得静默 ─────────────────────────────────
    void TestRejectionsAreVisible()
    {
        GeoMap map; InitMap(map);

        Check(!map.Acquire(nullptr).IsValid(), "空载荷必须被拒（返回无效句柄）");
        Check(1ull == map.GetStats().reject_count, "空载荷必须计入拒绝计数");

        Payload a;
        Check(map.Acquire(&a).IsValid(), "正常分配必须成功");
    }

    // ── 附加：IsAlive 是探测，不污染失配统计 ─────────────────────────────
    void TestIsAliveDoesNotPolluteStats()
    {
        GeoMap map; InitMap(map);
        Payload a;

        const GeometryHandle h = map.Acquire(&a);
        map.Release(h);

        const uint64 before = map.GetStats().stale_resolve_count;

        for (int i = 0; i < 8; ++i)
            Check(!map.IsAlive(h), "IsAlive 对已释放句柄必须为假");

        Check(map.GetStats().stale_resolve_count == before,
              "IsAlive 不得改变失配统计（它是探测，不是安全解引用）");
    }

    // ── 附加：关闭期交出全部存活载荷 ─────────────────────────────────────
    void TestTakeAllAlive()
    {
        GeoMap map; InitMap(map);
        Payload a, b, c;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);
        map.Acquire(&c);
        map.Release(hb);

        ValueArray<Payload *> alive;
        map.TakeAllAlive(alive);

        Check(2 == alive.GetCount(), "TakeAllAlive 必须只交出仍存活的载荷");
        Check(alive[0] == &a, "TakeAllAlive 必须按槽位序交出（第 1 个）");
        Check(alive[1] == &c, "TakeAllAlive 必须跳过已释放槽位（第 3 个）");
        Check(map.IsAlive(ha), "TakeAllAlive 不得改变槽位存活状态（只读）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceHandleCore"));

    TestLayout();
    TestAcquireAndResolve();
    TestReleaseInvalidatesImmediately();
    TestSlotReuseIsNotAba();
    TestGenerationExhaustionSealsSlot();
    TestDeviceGenerationInvalidatesAll();
    TestCrossTypeIsRejected();
    TestRawRoundtrip();
    TestHashSensitivity();
    TestDomainBinding();
    TestRejectionsAreVisible();
    TestIsAliveDoesNotPolluteStats();
    TestTakeAllAlive();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceHandleCore: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceHandleCore: %d 项全部通过 ===", g_passed);
    return 0;
}
