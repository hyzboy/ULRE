// TestResourceDomainResolve.cpp —— R1-3：解析必须以「域权威 + 完整设备代际」为前提
//
// 背景：句柄带域身份只解决了「身份可区分」；还必须保证**解析时所有者仍然存在**。
// 经典 UAF 形态是「owner 已销毁，但槽表内存仍可读」——此时如果只看槽位代际，
// 解析会成功，调用方拿到一块已经被别人接管的内存。
//
// 本测试钉住：
//   R1 Alive 域：正常解析；
//   R2 域进入 Closing/Closed：即便槽位仍存活、载荷仍非空，解析也必须失败；
//   R3 所有者销毁（析构即关闭域）后，旧句柄必须确定地解析失败；
//   R4 设备重建后旧域关闭，旧句柄不得在新域中命中；
//   R5 设备代际是完整 64 位，写入域记录后可按原值读回；
//   R6 CPU-only 域（从未绑定设备代际）语义明确：设备代际恒为 0，不伪装已绑定；
//   R7 域权威可隔离：不同权威目录下的域互不承认；
//   R8 域关闭后不得再分配新身份。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceDomainResolve`，退出码 0 = 全部通过。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceAuthority.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>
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

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceDomainResolve 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    uint64 NewDomain(const ResourceKind kind = ResourceKind::Geometry)
    {
        return GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(kind));
    }

    /// 绑定设备的域：R5 需要「代际 0 不代表未绑定」的显式来源。
    uint64 NewDeviceDomain(const uint64 generation = 1,
                           const ResourceKind kind = ResourceKind::Geometry)
    {
        return GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::Device(kind, 1, generation));
    }

    void InitMap(GeoMap &map)
    {
        map.BindDomain(NewDomain());
    }

    void InitDeviceMap(GeoMap &map, const uint64 generation = 1)
    {
        map.BindDomain(NewDeviceDomain(generation));
    }

    // ── R1：Alive 域正常解析 ─────────────────────────────────────────────
    void TestAliveDomainResolves()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle h = map.Acquire(&payload);

        Check(h.IsValid(), "R1 绑定域后必须可分配");
        Check(GetResourceDomainRegistry().IsAlive(map.GetDomain()), "R1 域必须是 Alive");
        Check(map.PeekForDiagnostics(h) == &payload, "R1 Alive 域必须正常解析");
    }

    // ── R2：Closing / Closed 域必须拒绝解析（即使槽位仍活）───────────────
    void TestClosingDomainRejectsResolve()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        const GeometryHandle h = map.Acquire(&payload);
        Check(map.PeekForDiagnostics(h) == &payload, "R2 前置：关闭前必须可解析");

        // 只 BeginClose，**不**调用 InvalidateAll —— 槽位与载荷都还在。
        Check(GetResourceDomainRegistry().BeginClose(map.GetDomain()),
              "R2 域必须可进入 Closing");

        Check(nullptr == map.PeekForDiagnostics(h),
              "R2 Closing 域必须拒绝解析（不得因为内存仍可读就放行）");
        Check(!map.IsAlive(h), "R2 Closing 域下 IsAlive 必须为假");

        Check(GetResourceDomainRegistry().MarkClosed(map.GetDomain()),
              "R2 域必须可标记 Closed");
        Check(nullptr == map.PeekForDiagnostics(h), "R2 Closed 域必须继续拒绝解析");

        // R8：关闭后不得再发新身份。
        Payload another;
        Check(!map.Acquire(&another).IsValid(),
              "R8 Closed 域不得再分配新身份");
    }

    // ── R3：所有者**真实析构**后旧句柄确定失败，且不得访问已死表 ────────────
    void TestOwnerDestructionClosesDomain()
    {
        static Payload payload;

        AutoDelete<GeoMap> owner(new GeoMap());
        InitMap(*owner);

        const uint64 domain = owner->GetDomain();
        const GeometryHandle handle = owner->Acquire(&payload);

        Check(handle.IsValid(), "R3 前置：必须已取得句柄");
        Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == &payload,
              "R3 前置：活目录必须可解析");

        // 真实析构（不是"关闭一个仍活着的表"）：目录条目必须随之注销。
        owner = nullptr;

        Check(!GetResourceAuthorityDirectory().Find(domain).valid(),
              "R3 owner 析构后活目录条目必须注销");
        Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == nullptr,
              "R3 owner 析构后旧句柄必须 fail-closed（不访问已死表）");
        Check(!GetResourceDomainRegistry().IsAlive(domain),
              "R3 owner 析构后域必须关闭（旧句柄不再属于任何活域）");

        // 同址重建：新表的域身份不同，旧句柄不得命中。
        AutoDelete<GeoMap> rebuilt(new GeoMap());
        InitMap(*rebuilt);

        static Payload other;
        const GeometryHandle fresh = rebuilt->Acquire(&other);

        Check(fresh.IsValid(), "R3 同址重建必须可分配");
        Check(fresh.Domain() != handle.Domain(),
              "R3 同址重建必须得到不同域身份");
        Check(ResolveLiveResource<GeometryAssetTag, Payload>(handle) == nullptr,
              "R3 同址重建后旧句柄不得串用新表");
        Check(ResolveLiveResource<GeometryAssetTag, Payload>(fresh) == &other,
              "R3 新域句柄必须解析到新载荷");
    }

    // ── R4：设备重建 —— 旧域关闭，旧句柄不得在新域命中 ────────────────────
    void TestDeviceRebuildRejectsOldHandles()
    {
        GeoMap old_map; InitMap(old_map);
        Payload old_payload;

        const GeometryHandle old_handle = old_map.Acquire(&old_payload);

        // 设备重建 = 旧域关闭 + 新域登记（真实路径由 owning context 关闭时触发）。
        Check(GetResourceDomainRegistry().BeginClose(old_map.GetDomain()),
              "R4 旧域必须可关闭");
        Check(GetResourceDomainRegistry().MarkClosed(old_map.GetDomain()),
              "R4 旧域必须可标记 Closed");

        GeoMap new_map; InitMap(new_map);
        Payload new_payload;

        const GeometryHandle new_handle = new_map.Acquire(&new_payload);

        Check(new_handle.IsValid(), "R4 新域必须可分配");
        Check(new_handle.Index() == old_handle.Index(),
              "R4 新旧域槽位索引相同（否则本用例失去判据）");
        Check(new_handle.Generation() == old_handle.Generation(),
              "R4 新旧域槽位代际相同（否则本用例失去判据）");
        Check(old_handle != new_handle, "R4 域不同则句柄必须不同");

        Check(nullptr == new_map.PeekForDiagnostics(old_handle),
              "R4 设备重建后的旧句柄不得在新域命中");

        // 旧表本身也已关闭域，必须拒绝。
        Check(nullptr == old_map.PeekForDiagnostics(old_handle),
              "R4 旧表的域已关闭，必须拒绝解析自己的旧句柄");
    }

    // ── R5：设备代际完整 64 位 ───────────────────────────────────────────
    void TestDeviceGenerationIsFull64()
    {
        GeoMap map; InitDeviceMap(map, 1);

        // 高位 > 16 位：旧的 16 位布局会把它截断。
        const uint64 generation = 0xFFFF0000FFFFFFFFull;

        Check(map.BindDeviceGeneration(generation),
              "R5 绑定设备代际必须成功（同时写入域记录）");
        Check(map.GetDeviceGeneration() == generation,
              "R5 表侧设备代际必须是完整 64 位");

        uint64 domain_generation = 0;
        Check(GetResourceDomainRegistry().GetDeviceGeneration(map.GetDomain(),
                                                             domain_generation),
              "R5 域记录必须可读设备代际");
        Check(domain_generation == generation,
              "R5 域记录的设备代际必须完整 64 位（不得截断）");

        // CpuOnly 域拒绝设备代际：本地与权威都不得留下半更新。
        GeoMap cpu_map; InitMap(cpu_map);
        Check(!cpu_map.BindDeviceGeneration(generation),
              "R5 CpuOnly 域不得绑定设备代际");
        Check(cpu_map.GetDeviceGeneration() == 0,
              "R5 绑定失败不得留下本地半更新");
    }

    // ── R6：CPU-only 域语义明确 ──────────────────────────────────────────
    void TestCpuOnlyDomainIsExplicit()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        // 从未绑定设备 ⇒ 代际恒为 0，不伪装成"某台设备的资源"。
        Check(map.GetDeviceGeneration() == 0, "R6 未绑定设备时表侧代际必须为 0");

        ResourceDomainInfo info;
        Check(GetResourceDomainRegistry().Query(map.GetDomain(), info),
              "R6 域必须可查询");
        Check(info.device_generation == 0,
              "R6 CPU-only 域的设备代际必须为 0（显式未绑定，而非猜测）");

        // CPU-only 不等于不可用：资源身份与解析仍然成立。
        const GeometryHandle h = map.Acquire(&payload);
        Check(h.IsValid() && map.PeekForDiagnostics(h) == &payload,
              "R6 CPU-only 域必须可用（设备代际只表达是否已绑定设备）");
    }

    // ── R8：已发身份后不得原地改设备代际（设备重建必须新域）──────────────
    void TestDeviceGenerationLockedAfterAcquire()
    {
        GeoMap map; InitDeviceMap(map, 7);
        Check(map.BindDeviceGeneration(7), "R8 前置：分配前必须可绑定代际");

        Payload payload;
        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "R8 代际一致时必须可分配");
        Check(map.PeekForDiagnostics(handle) == &payload, "R8 代际一致时必须可解析");

        Check(!map.BindDeviceGeneration(8),
              "R8 已发身份后原地改设备代际必须被拒");
        Check(map.GetDeviceGeneration() == 7,
              "R8 被拒后表侧代际必须保持原值（无半更新）");

        uint64 domain_generation = 0;
        Check(GetResourceDomainRegistry().GetDeviceGeneration(map.GetDomain(),
                                                             domain_generation) &&
              domain_generation == 7,
              "R8 被拒后域记录不得被改动");
        Check(map.PeekForDiagnostics(handle) == &payload, "R8 被拒后旧句柄必须仍然可解析");

        // 设备重建模拟：期望值推进 ⇒ 旧句柄与新的分配都必须被拒。
        map.AdvanceDeviceGeneration();
        Check(map.PeekForDiagnostics(handle) == nullptr,
              "R8 代际失配后旧句柄必须拒绝解析");
        Check(!map.Acquire(&payload).IsValid(),
              "R8 代际失配后旧表不得接受新分配（必须换新域）");
    }

    // ── R9：域权威可隔离 ─────────────────────────────────────────────────
    void TestAuthorityIsolation()
    {
        // 局部权威目录：与进程级目录互不承认。
        ResourceDomainRegistry local_authority;

        GeoMap map;
        Check(map.SetDomainAuthority(&local_authority),
              "R7 分配前必须可指定局部权威");
        Check(map.GetDomainAuthority() == &local_authority,
              "R7 权威必须已切换");

        const uint64 local_domain = local_authority.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        Check(local_domain != 0, "R7 局部权威必须可分配域");
        Check(map.BindDomain(local_domain), "R7 必须可绑定局部权威的域");

        Payload payload;
        const GeometryHandle h = map.Acquire(&payload);

        Check(h.IsValid(), "R7 局部权威下必须可分配");
        Check(map.PeekForDiagnostics(h) == &payload, "R7 局部权威下必须可解析");

        // 该域的句柄在**进程级权威**下不存在 ⇒ 任何使用全局权威的表必须拒绝。
        Check(!GetResourceDomainRegistry().IsAlive(local_domain),
              "R7 局部域不得出现在全局权威中");

        GeoMap global_map; InitMap(global_map);
        Check(nullptr == global_map.PeekForDiagnostics(h),
              "R7 全局权威的表不得解析局部权威发出的句柄");

        // 分配后不得再换权威。
        Check(!map.SetDomainAuthority(&local_authority),
              "R7 已绑定域后不得再换权威");
    }

    // ── R8：关闭域后不得分配（与 R2 重复断言，单独成例便于定位）──────────
    void TestNoAllocationAfterClose()
    {
        GeoMap map; InitMap(map);
        Payload payload;

        Check(map.CloseDomain(), "R8 关闭域必须成功");
        Check(!map.Acquire(&payload).IsValid(), "R8 关闭后不得分配");
        Check(map.GetStats().reject_count >= 1, "R8 关闭后的拒绝必须计数");
    }

    // ── R9：墓碑 —— 关闭后 id 永不复用，多轮重建身份持续变化 ─────────────
    void TestTombstoneNeverReused()
    {
        uint64 previous[3] = { 0, 0, 0 };

        for (uint32 round = 0; round < 3; ++round)
        {
            GeoMap map; InitMap(map);
            Payload payload;

            previous[round] = map.GetDomain();
            Check(previous[round] != 0, "R9 每轮必须得到有效域");

            Check(map.Acquire(&payload).IsValid(), "R9 每轮必须可分配");
            Check(map.CloseDomain(), "R9 每轮必须可关闭");

            Check(!GetResourceDomainRegistry().IsAlive(previous[round]),
                  "R9 关闭后必须是 tombstone（不再 Alive）");
        }

        Check(previous[0] != previous[1], "R9 重建后的域身份必须变化");
        Check(previous[1] != previous[2], "R9 第二次重建同样必须变化");
        Check(previous[0] != previous[2], "R9 三轮域身份必须互不相同");

        // 墓碑仍可查询（旧句柄需要"确定失败"而不是"查不到"）。
        ResourceDomainInfo info;
        Check(GetResourceDomainRegistry().Query(previous[0], info),
              "R9 已关闭的域必须仍可查询（墓碑保留）");
        Check(info.state == ResourceDomainState::Closed, "R9 墓碑状态必须是 Closed");
    }

    // ── R10：同地址新 owner 不得串用身份 ─────────────────────────────────
    void TestSameAddressDifferentOwner()
    {
        // 模拟"同一块内存被新资源复用"：两个域各自在**同一个载荷地址**上登记。
        Payload shared_storage;

        GeoMap first; InitMap(first);
        const GeometryHandle first_handle = first.Acquire(&shared_storage);
        Check(first_handle.IsValid(), "R10 首个 owner 必须可登记");

        Check(first.CloseDomain(), "R10 首个 owner 必须可关闭");

        GeoMap second; InitMap(second);
        const GeometryHandle second_handle = second.Acquire(&shared_storage);

        Check(second_handle.IsValid(), "R10 新 owner 必须可登记同一地址");
        Check(second.PeekForDiagnostics(second_handle) == &shared_storage,
              "R10 新 owner 必须解析到自己的登记");

        Check(first_handle != second_handle,
              "R10 同地址新 owner 的句柄必须不同（否则旧句柄会命中新对象）");
        Check(nullptr == second.PeekForDiagnostics(first_handle),
              "R10 新 owner 不得解析旧 owner 的句柄");
        Check(nullptr == first.PeekForDiagnostics(first_handle),
              "R10 旧 owner 的域已关闭，必须拒绝自己的旧句柄");
    }

    // ── R11：重复关闭必须可判定 ──────────────────────────────────────────
    void TestRepeatedCloseIsDeterministic()
    {
        GeoMap map; InitMap(map);

        Check(map.CloseDomain(), "R11 首次关闭必须成功");
        Check(!map.CloseDomain(), "R11 重复关闭必须返回 false（已 Closed）");
        Check(!map.CloseDomain(), "R11 继续重复关闭仍必须为 false");

        Check(!GetResourceDomainRegistry().IsAlive(map.GetDomain()),
              "R11 重复关闭不得让域重新变活");
    }

    // ── R12：关闭（含重复关闭）必须注销活目录条目 ─────────────────────────
    void TestCloseUnregistersAuthority()
    {
        ResourceAuthorityDirectory &directory = GetResourceAuthorityDirectory();

        const uint32 registered_before = directory.RegisteredCount();

        GeoMap map; InitMap(map);
        const uint64 domain = map.GetDomain();

        Check(domain != 0, "R12 前置：域必须已分配");
        Check(directory.Find(domain).valid(), "R12 前置：目录必须有本域条目");

        Check(map.CloseDomain(), "R12 首次关闭必须成功");
        Check(!directory.Find(domain).valid(), "R12 首次关闭后目录条目必须注销");

        // 重复关闭此前会提前返回而不注销；现在两种结论都必须让条目离开目录。
        Check(!map.CloseDomain(), "R12 重复关闭必须返回 false（已 Closed）");
        Check(!directory.Find(domain).valid(), "R12 重复关闭后目录仍不得有条目");

        Check(directory.RegisteredCount() == registered_before,
              "R12 关闭后登记数必须回到原值（不泄漏目录槽）");
    }

    // ── R13：活目录并发注册/查找/注销 —— 不假缺失、不泄漏 ─────────────────
    class AuthorityDirectoryChurn : public hgl::Thread
    {
        atom_uint *stop;
        atom_uint *failures;

    public:

        AuthorityDirectoryChurn(atom_uint &stop_flag, atom_uint &failure_count)
            : stop(&stop_flag), failures(&failure_count) {}

        bool Execute() override
        {
            while (stop->load() == 0)
            {
                GeoMap map;
                Payload payload;

                const uint64 domain = NewDomain();

                if (!map.BindDomain(domain) || !map.Acquire(&payload).IsValid())
                {
                    failures->fetch_add(1);
                    continue;
                }

                // 域在册期间：查找不得因为锁竞争被报告成「未登记」。
                // 旧实现的自旋超时会在这里返回空，悬垂审计随之误报。
                for (int i = 0; i < 8; ++i)
                    if (!GetResourceAuthorityDirectory().Find(domain).valid())
                    {
                        failures->fetch_add(1);
                        break;
                    }

                // map 析构：关闭域 + 注销目录条目（下一次循环重新登记）。
            }

            return false;
        }
    };

    void TestAuthorityDirectoryConcurrentChurn()
    {
        ResourceAuthorityDirectory &directory = GetResourceAuthorityDirectory();

        const uint32 registered_before = directory.RegisteredCount();
        const uint64 rejected_before   = directory.RejectCount();

        atom_uint stop {0};
        atom_uint failures {0};

        AuthorityDirectoryChurn a(stop, failures);
        AuthorityDirectoryChurn b(stop, failures);
        AuthorityDirectoryChurn c(stop, failures);

        Check(a.Start() && b.Start() && c.Start(), "R13 并发线程必须启动");

        SleepSecond(0.15);

        stop.store(1);

        Check(a.Join(30.0) && b.Join(30.0) && c.Join(30.0),
              "R13 并发线程必须在限定时间内结束");

        Check(failures.load() == 0, "R13 在册期间不得出现假缺失或登记失败");
        Check(directory.RegisteredCount() == registered_before,
              "R13 全部槽表析构后目录条目必须回到原值（不得泄漏）");
        Check(directory.RejectCount() == rejected_before,
              "R13 正常注册/注销不得产生拒绝");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceDomainResolve"));

    TestAliveDomainResolves();
    TestClosingDomainRejectsResolve();
    TestOwnerDestructionClosesDomain();
    TestDeviceRebuildRejectsOldHandles();
    TestDeviceGenerationIsFull64();
    TestCpuOnlyDomainIsExplicit();
    TestAuthorityIsolation();
    TestNoAllocationAfterClose();
    TestTombstoneNeverReused();
    TestSameAddressDifferentOwner();
    TestRepeatedCloseIsDeterministic();
    TestCloseUnregistersAuthority();
    TestAuthorityDirectoryConcurrentChurn();
    TestDeviceGenerationLockedAfterAcquire();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceDomainResolve: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceDomainResolve: %d 项全部通过 ===", g_passed);
    return 0;
}
