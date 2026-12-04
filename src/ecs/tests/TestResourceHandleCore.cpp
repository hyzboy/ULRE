// TestResourceHandleCore.cpp —— `ResourceHandle` / `GenerationalSlotMap` 的语义判据（纯 CPU）
//
// 这不是"跑通就行"的冒烟测试：句柄化的全部价值在于**失效是确定的**。
// 因此每条断言都在钉一个具体的失效条件，任何一条放宽都会让悬挂引用重新变成
// "读到别的对象"而不是"解析失败"。断言编号与
// `doc/resource-handle-migration-plan.md` §5 的 G1..G9 一一对应。
//
// 运行：`TestResourceHandleCore`，退出码 0 = 全部通过。

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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

    // ── G2：分配 → 可解析 ────────────────────────────────────────────────
    void TestAcquireAndResolve()
    {
        GeoMap map;
        Payload a;

        Check(!GeometryHandle().IsValid(), "G2 默认构造的句柄必须无效");

        const GeometryHandle h = map.Acquire(&a);

        Check(h.IsValid(), "G2 Acquire 必须给出有效句柄");
        Check(h.IsKindOfTag(), "G2 句柄的 kind 必须与本类型标签一致");
        Check(map.Resolve(h) == &a, "G2 有效句柄必须解析到同一载荷");
        Check(map.IsAlive(h), "G2 IsAlive 必须与 Resolve 一致");

        const GeoMap::Stats s = map.GetStats();
        Check(1u == s.live_count, "G2 存活计数必须随 Acquire 增加");
        Check(1ull == s.total_acquired, "G2 历史分配数必须累加");
        Check(0u == s.stale_resolve_count, "G2 正常解析不得计入失配");
    }

    // ── G3：释放 → 立即失效 ──────────────────────────────────────────────
    void TestReleaseInvalidatesImmediately()
    {
        GeoMap map;
        Payload a;

        const GeometryHandle h = map.Acquire(&a);
        Payload *returned = map.Release(h);

        Check(returned == &a, "G3 Release 必须把载荷交还调用方（不得在此析构）");
        Check(nullptr == map.Resolve(h), "G3 释放后同一句柄必须解析失败");
        Check(!map.IsAlive(h), "G3 释放后 IsAlive 必须为假");

        const GeoMap::Stats s = map.GetStats();
        Check(1u == s.stale_resolve_count, "G3 释放后的解析必须计入失配拦截");
        Check(0u == s.live_count, "G3 释放后存活计数必须归零");
        Check(1ull == s.total_released, "G3 释放计数必须累加");

        // 重复释放：不改变任何槽位，只计一次拒绝。
        Check(nullptr == map.Release(h), "G3 重复释放必须返回 nullptr");
        Check(1ull == map.GetStats().reject_count, "G3 重复释放必须计入拒绝计数");
    }

    // ── G4：ABA —— 槽位复用后旧句柄仍必须失效 ────────────────────────────
    void TestSlotReuseIsNotAba()
    {
        GeoMap map;
        Payload a, b;

        const GeometryHandle first = map.Acquire(&a);
        const uint32 first_index = first.Index();

        map.Release(first);

        const GeometryHandle second = map.Acquire(&b);

        Check(second.Index() == first_index, "G4 释放后必须复用同一槽位（否则本用例失去判据）");
        Check(second != first, "G4 复用同一槽位必须产生不同的句柄（代际已变）");
        Check(nullptr == map.Resolve(first), "G4 复用后**旧句柄**必须仍然解析失败");
        Check(map.Resolve(second) == &b, "G4 新句柄必须解析到新载荷");
        Check(map.Resolve(first) != map.Resolve(second), "G4 绝不允许旧句柄命中新对象");
    }

    // ── G5：20 位代际回绕必须被**观测**，不是假装不会发生 ─────────────────
    void TestGenerationWraparoundIsCounted()
    {
        GeoMap map;
        Payload a;

        const uint32 cycles = GeometryHandle::MaxSlotCount; // 2^20 次分配 ⇒ 代际回绕一次

        GeometryHandle last;

        for (uint32 i = 0; i < cycles; ++i)
        {
            last = map.Acquire(&a);
            if (!map.Release(last))
                break;
        }

        const GeoMap::Stats s = map.GetStats();

        Check(GeometryHandle::MaxSlotCount == cycles, "G5 单槽代际位宽必须是 2^20");
        Check(s.total_released == static_cast<uint64>(cycles), "G5 全部循环必须真正走完");
        Check(s.generation_wrap_count >= 1ull, "G5 代际回绕必须被计数（不得静默回绕）");
    }

    // ── G6：设备代际 —— 设备重建后旧句柄一律失效 ──────────────────────────
    void TestDeviceGenerationInvalidatesAll()
    {
        GeoMap map;
        Payload a, b;

        const GeometryHandle ha = map.Acquire(&a);
        const GeometryHandle hb = map.Acquire(&b);

        map.AdvanceDeviceGeneration();

        Check(nullptr == map.Resolve(ha), "G6 设备换代后旧句柄必须解析失败");
        Check(nullptr == map.Resolve(hb), "G6 设备换代后全部旧句柄必须解析失败");
        Check(2u == map.GetStats().stale_resolve_count, "G6 两次失效解析都必须计入拦截");

        const GeometryHandle hc = map.Acquire(&a);
        Check(hc.IsValid(), "G6 设备换代后新分配的句柄必须有效");
        Check(map.Resolve(hc) == &a, "G6 新句柄必须解析成功");
        Check(hc.DeviceGeneration() != ha.DeviceGeneration(), "G6 新句柄必须带新的设备代际");
    }

    // ── G7：类型防护 —— 跨类型误用必须解析失败 ───────────────────────────
    void TestCrossTypeIsRejected()
    {
        GeoMap map;
        Payload a;

        const GeometryHandle geo = map.Acquire(&a);

        // 绕过类型系统：把几何句柄的原始值塞进纹理句柄
        const TextureHandle forged = TextureHandle::FromUint64(geo.ToUint64());

        Check(!forged.IsKindOfTag(), "G7 跨类型句柄的 kind 必须与目标标签不符");

        // 纹理类型的槽位表不可能是几何的表；用同结构表验证 kind 拦截本身。
        GenerationalSlotMap<TextureAssetTag, Payload> texture_map;
        Check(nullptr == texture_map.Resolve(forged), "G7 纹理表必须拒绝携带几何 kind 的句柄");
        Check(1u == texture_map.GetStats().stale_resolve_count, "G7 跨类型解析必须计入拦截");
    }

    // ── G8：原始值往返 ───────────────────────────────────────────────────
    void TestUint64Roundtrip()
    {
        const GeometryHandle h = GeometryHandle::Make(0xABCDEu, 0x12345u, 0x6789u);

        Check(h.Index() == 0xABCDEu, "G8 index 必须按 20 位还原");
        Check(h.Generation() == 0x12345u, "G8 generation 必须按 20 位还原");
        Check(h.DeviceGeneration() == 0x6789u, "G8 device_generation 必须按 16 位还原");
        Check(GeometryHandle::FromUint64(h.ToUint64()) == h, "G8 有效句柄往返必须逐位一致");

        const GeometryHandle empty;
        Check(GeometryHandle::FromUint64(empty.ToUint64()) == empty, "G8 无效句柄往返必须逐位一致");
        Check(!GeometryHandle::FromUint64(0ull).IsValid(), "G8 全零必须解析为无效句柄");
    }

    // ── G9：哈希对 index / generation / device_generation 全部敏感 ────────
    void TestHashSensitivity()
    {
        const ResourceHandleHasher hasher;

        const GeometryHandle base = GeometryHandle::Make(1, 2, 3);
        const GeometryHandle other_index = GeometryHandle::Make(2, 2, 3);
        const GeometryHandle other_generation = GeometryHandle::Make(1, 3, 3);
        const GeometryHandle other_device = GeometryHandle::Make(1, 2, 4);

        Check(hasher(base) != hasher(other_index), "G9 哈希必须对 index 敏感");
        Check(hasher(base) != hasher(other_generation), "G9 哈希必须对 generation 敏感");
        Check(hasher(base) != hasher(other_device), "G9 哈希必须对 device_generation 敏感");
        Check(hasher(base) == hasher(GeometryHandle::Make(1, 2, 3)), "G9 同一句柄的哈希必须稳定");
    }

    // ── 附加：非法参数与容量上限不得静默 ─────────────────────────────────
    void TestRejectionsAreVisible()
    {
        GeoMap map;

        Check(!map.Acquire(nullptr).IsValid(), "空载荷必须被拒（返回无效句柄）");
        Check(1ull == map.GetStats().reject_count, "空载荷必须计入拒绝计数");

        // 槽位容量上限：填满后必须显式拒绝，不允许静默回绕索引。
        Payload a;
        for (uint32 i = 0; i < GeometryHandle::MaxSlotCount; ++i)
        {
            if (!map.Acquire(&a).IsValid())
            {
                Check(false, "容量内 Acquire 不得失败");
                return;
            }
        }

        Check(GeometryHandle::MaxSlotCount == map.GetStats().live_count, "填满后存活数必须等于容量上限");
        Check(!map.Acquire(&a).IsValid(), "超出容量上限必须拒绝");
        Check(2ull == map.GetStats().reject_count, "超限必须计入拒绝计数");
    }

    // ── 附加：IsAlive 是探测，不污染失配统计 ─────────────────────────────
    void TestIsAliveDoesNotPolluteStats()
    {
        GeoMap map;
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
        GeoMap map;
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

    // G1：零开销句柄。改布局会让全引擎的句柄宽度与序列化格式一起变，必须钉死。
    static_assert(sizeof(GeometryHandle) == 8, "G1 ResourceHandle 必须恰为 8 字节");
    static_assert(sizeof(GeometryHandle) == sizeof(uint64), "G1 句柄必须与 uint64 同宽");
    Check(8u == sizeof(GeometryHandle), "G1 sizeof(GeometryHandle) 必须为 8");
    Check(ResourceKind::Geometry == GeometryHandle::Kind, "G1 GeometryHandle 的 kind 必须是 Geometry");
    Check(ResourceKind::Texture == TextureHandle::Kind, "G1 TextureHandle 的 kind 必须是 Texture");

    TestAcquireAndResolve();
    TestReleaseInvalidatesImmediately();
    TestSlotReuseIsNotAba();
    TestGenerationWraparoundIsCounted();
    TestDeviceGenerationInvalidatesAll();
    TestCrossTypeIsRejected();
    TestUint64Roundtrip();
    TestHashSensitivity();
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
