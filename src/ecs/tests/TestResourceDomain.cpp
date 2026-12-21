// TestResourceDomain.cpp —— rh1-domain：资源注册域身份、来源元数据与条目回收
//
// 背景：只靠 (kind, index, generation, device_generation) 无法区分两个同类型的
// 注册表实例，也无法区分「注册表销毁后重建」。两者的分配序列可以相同，跨表持有的
// 旧句柄就会静默命中别人的对象。
//
// 本测试钉住域身份的契约：
//   D1 有效 id 非 0，每次分配都不同；元数据（kind/policy/state）随分配就绪；
//   D2 同 kind 的两个域不共享身份；
//   D3 设备代际完整 64 位；CpuOnly 域不得携带设备代际；
//   D4 非 Alive 域不可改设备代际；
//   D5 关闭生命周期幂等且单向；
//   D6 id **永不复用**：关闭后的 id 不会被后续分配拿走；
//   D7 容量只在「全部条目 Alive/Closing」时耗尽；已关闭条目可被回收；
//   D8 分配前才可收缩容量；
//   D9 非法 kind / 不自洽 policy / 未分配伪 id 全部被拒，且不消耗序号；
//   D10 域目录不可复制（由删除的拷贝构造/赋值保证）；
//   D11 ActiveCount 随关闭下降；
//   D12 显式 ReclaimClosed 的计数与效果；
//   D13 长期创建/关闭循环（5000 次）不会耗尽固定条目；
//   D14 DeviceBound/WorldBound 的 context/world 身份往返；
//   D15 回收后旧 id 仍然被拒绝（不会复活）；
//   D16 分配失败不推进序号。
//
// 纯 CPU：不依赖设备、不依赖 Engine。
// 运行：`TestResourceDomain`，退出码 0 = 全部通过。

#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



using namespace hgl;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceDomain 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    ResourceDomainId CpuOnly(ResourceDomainRegistry &registry, const ResourceKind kind)
    {
        return registry.Allocate(ResourceDomainDesc::CpuOnly(kind));
    }

    void CloseDomain(ResourceDomainRegistry &registry, const ResourceDomainId id)
    {
        registry.BeginClose(id);
        registry.MarkClosed(id);
    }

    // ── D1/D2：身份与元数据 ─────────────────────────────────────────────
    void TestAllocateAndMetadata()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId a = CpuOnly(registry, ResourceKind::Geometry);
        const ResourceDomainId b = CpuOnly(registry, ResourceKind::Texture);

        Check(a != kInvalidResourceDomain, "D1 首次分配必须得到有效 id");
        Check(b != kInvalidResourceDomain, "D1 第二次分配必须得到有效 id");
        Check(a != b, "D1 两次分配必须不同");
        Check(registry.AllocatedCount() == 2, "D1 已分配计数必须为 2");

        ResourceDomainInfo info;

        Check(registry.Query(a, info), "D1 已分配域必须可查询");
        Check(info.id == a, "D1 查询返回的 id 必须一致");
        Check(info.kind == ResourceKind::Geometry, "D1 kind 必须随分配写入");
        Check(info.policy == ResourceDomainPolicy::CpuOnly, "D1 policy 必须随分配写入");
        Check(info.state == ResourceDomainState::Alive, "D1 新域必须是 Alive");
        Check(info.context_id == 0 && info.world_id == 0, "D1 CpuOnly 域不得带 context/world");
        Check(info.device_generation == 0, "D1 CpuOnly 域设备代际必须为 0");

        Check(registry.Query(b, info) && info.kind == ResourceKind::Texture,
              "D2 第二个域的 kind 必须独立");
        Check(a != b, "D2 同 kind 序列不同实例也不得共享身份");
    }

    // ── D14：DeviceBound / WorldBound 来源身份 ──────────────────────────
    void TestBindingPolicyMetadata()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId dev = registry.Allocate(
            ResourceDomainDesc::Device(ResourceKind::Texture, 0x11ull, 0x22ull));
        Check(dev != kInvalidResourceDomain, "D14 DeviceBound 分配必须成功");

        ResourceDomainInfo info;
        Check(registry.Query(dev, info), "D14 DeviceBound 必须可查询");
        Check(info.policy == ResourceDomainPolicy::DeviceBound, "D14 policy 必须是 DeviceBound");
        Check(info.context_id == 0x11ull, "D14 context 必须往返");
        Check(info.world_id == 0, "D14 DeviceBound 允许 world=0（设备级共享）");
        Check(info.device_generation == 0x22ull, "D14 设备代际必须往返");

        const ResourceDomainId world = registry.Allocate(
            ResourceDomainDesc::World(ResourceKind::Primitive, 0x33ull, 0x44ull, 0x55ull));
        Check(world != kInvalidResourceDomain, "D14 WorldBound 分配必须成功");

        Check(registry.Query(world, info), "D14 WorldBound 必须可查询");
        Check(info.policy == ResourceDomainPolicy::WorldBound, "D14 policy 必须是 WorldBound");
        Check(info.context_id == 0x33ull, "D14 WorldBound context 必须往返");
        Check(info.world_id == 0x44ull, "D14 WorldBound world 必须往返");
        Check(info.device_generation == 0x55ull, "D14 WorldBound 设备代际必须往返");

        Check(dev != world, "D14 两个域身份必须不同");
    }

    // ── D3/D4：设备代际 ─────────────────────────────────────────────────
    void TestDeviceGenerationIsFull64()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId id = registry.Allocate(
            ResourceDomainDesc::Device(ResourceKind::Pipeline, 7, 1));
        Check(id != kInvalidResourceDomain, "D3 分配必须成功");

        // 高位 > 16 位：旧布局会把它截断成 0x1。
        const uint64 generation = 0xFFFF0000FFFFFFFFull;
        Check(registry.SetDeviceGeneration(id, generation),
              "D3 Alive 域必须可绑定设备代际");

        uint64 read_back = 0;
        Check(registry.GetDeviceGeneration(id, read_back),
              "D3 必须可读回设备代际");
        Check(read_back == generation,
              "D3 设备代际必须完整 64 位往返（不得 16 位截断）");

        ResourceDomainInfo info;
        Check(registry.Query(id, info) && info.device_generation == generation,
              "D3 快照中的设备代际同样必须是完整值");

        // CpuOnly 域不携带设备语义：给它写代际会把 policy 变成谎言。
        const ResourceDomainId cpu = CpuOnly(registry, ResourceKind::Geometry);
        Check(!registry.SetDeviceGeneration(cpu, 99),
              "D3 CpuOnly 域不得绑定设备代际");

        uint64 cpu_generation = 123;
        Check(registry.GetDeviceGeneration(cpu, cpu_generation) && cpu_generation == 0,
              "D3 CpuOnly 域设备代际必须保持 0");

        // D4：非 Alive 域不可改。
        Check(registry.BeginClose(id), "D4 前置：可进入 Closing");
        Check(!registry.SetDeviceGeneration(id, 456), "D4 Closing 域不得改设备代际");
    }

    // ── D5：关闭生命周期 ────────────────────────────────────────────────
    void TestCloseLifecycle()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId id = CpuOnly(registry, ResourceKind::ModelTemplate);
        Check(id != kInvalidResourceDomain, "D5 分配必须成功");

        Check(registry.BeginClose(id), "D5 Alive 域必须可进入 Closing");
        Check(registry.BeginClose(id), "D5 Closing 状态下的重复请求必须幂等成功");
        Check(!registry.IsAlive(id), "D5 Closing 域不再视为 Alive");

        ResourceDomainInfo info;
        Check(registry.Query(id, info) && info.state == ResourceDomainState::Closing,
              "D5 快照状态必须是 Closing");

        Check(registry.MarkClosed(id), "D5 必须可标记 Closed");
        Check(!registry.MarkClosed(id), "D5 重复 MarkClosed 必须返回 false");
        Check(!registry.BeginClose(id), "D5 已 Closed 的域不得被重新打开为 Closing");
        Check(!registry.IsAlive(id), "D5 Closed 域不得 Alive");

        Check(registry.Query(id, info) && info.state == ResourceDomainState::Closed,
              "D5 快照状态必须是 Closed");

        Check(!registry.SetDeviceGeneration(id, 123), "D5 Closed 域不得改设备代际");
    }

    // ── D6：id 永不复用 ─────────────────────────────────────────────────
    void TestIdNeverReused()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId first = CpuOnly(registry, ResourceKind::Geometry);
        Check(first != kInvalidResourceDomain, "D6 首次分配必须成功");

        CloseDomain(registry, first);

        const ResourceDomainId second = CpuOnly(registry, ResourceKind::Geometry);
        Check(second != kInvalidResourceDomain, "D6 关闭后仍可分配新域");
        Check(second != first, "D6 已关闭的 id 绝不能被下一个请求复用");
        Check(registry.AllocatedCount() == 2, "D6 关闭不回收已发出序号");
        Check(!registry.IsAlive(first), "D6 旧 id 仍不是 Alive");
    }

    // ── D7/D15：容量耗尽与条目回收 ──────────────────────────────────────
    void TestCapacityAndReclaim()
    {
        ResourceDomainRegistry registry;

        Check(registry.SetCapacityBeforeUse(2), "D7 分配前必须可收缩容量");

        const ResourceDomainId a = CpuOnly(registry, ResourceKind::Geometry);
        const ResourceDomainId b = CpuOnly(registry, ResourceKind::Geometry);
        Check(a != kInvalidResourceDomain && b != kInvalidResourceDomain, "D7 容量内必须全部分配成功");

        // 两条都 Alive ⇒ 无法回收，真正的耗尽。
        Check(CpuOnly(registry, ResourceKind::Texture) == kInvalidResourceDomain,
              "D7 全部条目存活时必须拒绝新域");
        Check(registry.ExhaustedCount() == 1, "D7 耗尽必须计入安全指标");
        Check(registry.AllocatedCount() == 2, "D7 耗尽不得推进序号");

        // 关闭一条后回收，允许新分配 —— 但 id 必须是全新的。
        CloseDomain(registry, a);

        const ResourceDomainId c = CpuOnly(registry, ResourceKind::Texture);
        Check(c != kInvalidResourceDomain, "D7 关闭条目必须可被回收用于新域");
        Check(c != a && c != b, "D7 回收后发出的 id 仍是新身份");
        Check(registry.ReclaimedCount() >= 1, "D7 必须记录回收次数");
        Check(registry.AllocatedCount() == 3, "D7 回收不影响历史计数");

        // D15：回收不复活旧身份。
        Check(!registry.IsAlive(a), "D15 回收后旧 id 不得 Alive");

        ResourceDomainInfo info;
        Check(!registry.Query(a, info), "D15 回收后旧 id 不得被查询为现存域");
        Check(!registry.BeginClose(a), "D15 回收后旧 id 不得关闭");
        Check(!registry.MarkClosed(a), "D15 回收后旧 id 不得被伪造成 Closed");

        // 显式回收同样不会复活旧 id。
        CloseDomain(registry, b);
        const uint32 reclaimed = registry.ReclaimClosed();
        Check(reclaimed >= 1, "D12 显式回收必须回收已关闭条目");
        Check(!registry.IsAlive(b), "D12 显式回收后旧 id 仍无效");
        Check(CpuOnly(registry, ResourceKind::Font) != kInvalidResourceDomain,
              "D12 显式回收后可继续分配");
    }

    // ── D8：容量锁定 ────────────────────────────────────────────────────
    void TestCapacityLockedAfterAllocation()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId id = CpuOnly(registry, ResourceKind::Texture);
        Check(id != kInvalidResourceDomain, "D8 分配必须成功");

        Check(!registry.SetCapacityBeforeUse(1),
              "D8 已分配后不得收缩容量（否则既有 id 会失效）");
        Check(registry.Capacity() == ResourceDomainRegistry::kMaxDomains,
              "D8 容量必须保持不变");

        Check(!registry.SetCapacityBeforeUse(0), "D8 容量不得设为 0");
        Check(!registry.SetCapacityBeforeUse(ResourceDomainRegistry::kMaxDomains + 1),
              "D8 容量不得超过硬上限");
    }

    // ── D9/D16：非法输入 ────────────────────────────────────────────────
    void TestInvalidInputsDoNotConsume()
    {
        ResourceDomainRegistry registry;

        Check(registry.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Invalid))
                  == kInvalidResourceDomain,
              "D9 Invalid kind 必须被拒");
        Check(registry.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Count))
                  == kInvalidResourceDomain,
              "D9 Count（哨兵）kind 必须被拒");
        Check(registry.Allocate(ResourceDomainDesc::CpuOnly(static_cast<ResourceKind>(200)))
                  == kInvalidResourceDomain,
              "D9 未定义的 kind 值必须被拒（不能绕过登记校验）");

        // policy 与参数必须自洽。
        ResourceDomainDesc bad_cpu = ResourceDomainDesc::CpuOnly(ResourceKind::Geometry);
        bad_cpu.context_id = 1;
        Check(registry.Allocate(bad_cpu) == kInvalidResourceDomain,
              "D9 CpuOnly 带 context 必须被拒");

        Check(registry.Allocate(ResourceDomainDesc::Device(ResourceKind::Texture, 0, 5))
                  == kInvalidResourceDomain,
              "D9 DeviceBound 缺 context 必须被拒");
        Check(registry.Allocate(ResourceDomainDesc::Device(ResourceKind::Texture, 1, 0))
                  == kInvalidResourceDomain,
              "D9 DeviceBound 缺设备代际必须被拒");
        Check(registry.Allocate(ResourceDomainDesc::World(ResourceKind::Primitive, 1, 0, 5))
                  == kInvalidResourceDomain,
              "D9 WorldBound 缺 world 必须被拒");

        Check(registry.AllocatedCount() == 0, "D9/D16 被拒的分配不得消耗序号");
        Check(registry.ExhaustedCount() == 0, "D9 参数错误不算容量耗尽");

        Check(!registry.IsAlive(kInvalidResourceDomain), "D9 域 0 必须无效");
        Check(!registry.BeginClose(kInvalidResourceDomain), "D9 域 0 不得关闭");
        Check(!registry.MarkClosed(kInvalidResourceDomain), "D9 域 0 不得标记关闭");

        ResourceDomainInfo info;
        Check(!registry.Query(kInvalidResourceDomain, info), "D9 域 0 不得查询");

        // 未分配过的 id：不得伪装成已存在。
        const ResourceDomainId unallocated = 9999;
        Check(!registry.Query(unallocated, info), "D9 未分配的 id 不得查询");
        Check(!registry.IsAlive(unallocated), "D9 未分配的 id 不得 Alive");
        Check(!registry.BeginClose(unallocated), "D9 未分配的 id 不得关闭");
        Check(!registry.MarkClosed(unallocated), "D9 未分配的 id 不得改名成 Closed");

        uint64 generation = 0;
        Check(!registry.GetDeviceGeneration(kInvalidResourceDomain, generation),
              "D9 域 0 不得读设备代际");
        Check(!registry.GetDeviceGeneration(unallocated, generation),
              "D9 未分配的 id 不得读设备代际");
    }

    // ── D11：ActiveCount ────────────────────────────────────────────────
    void TestActiveCount()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId a = CpuOnly(registry, ResourceKind::Geometry);
        const ResourceDomainId b = CpuOnly(registry, ResourceKind::Texture);
        const ResourceDomainId c = CpuOnly(registry, ResourceKind::Font);
        Check(a != kInvalidResourceDomain && b != kInvalidResourceDomain && c != kInvalidResourceDomain,
              "D11 分配必须成功");
        Check(registry.ActiveCount() == 3, "D11 全部 Alive 时计数必须为 3");

        Check(registry.BeginClose(b), "D11 关闭必须成功");
        Check(registry.ActiveCount() == 2, "D11 Closing 后活跃数必须下降");
    }

    // ── D13：长期循环不耗尽 ─────────────────────────────────────────────
    void TestLongChurnDoesNotExhaust()
    {
        ResourceDomainRegistry registry;

        Check(registry.SetCapacityBeforeUse(4), "D13 容量必须可收缩到 4");

        uint64 previous = 0;
        int failures = 0;

        for (int i = 0; i < 5000; ++i)
        {
            const ResourceDomainId id = CpuOnly(registry, ResourceKind::RenderPass);

            if (id == kInvalidResourceDomain || id <= previous)
            {
                ++failures;
                break;
            }

            previous = id;

            if (!registry.BeginClose(id) || !registry.MarkClosed(id))
            {
                ++failures;
                break;
            }
        }

        Check(failures == 0, "D13 5000 次创建/关闭循环不得耗尽固定条目");
        Check(registry.ExhaustedCount() == 0, "D13 回收正常时不得产生耗尽计数");
        Check(registry.AllocatedCount() == 5000, "D13 历史计数必须完整");
        Check(registry.ReclaimedCount() >= 4990, "D13 必须持续回收已关闭条目");
        Check(!registry.IsAlive(previous), "D13 最后关闭的 id 必须无效");
    }
}//namespace

int main()
{
    logger::InitLogger(OS_TEXT("TestResourceDomain"));

    TestAllocateAndMetadata();
    TestBindingPolicyMetadata();
    TestDeviceGenerationIsFull64();
    TestCloseLifecycle();
    TestIdNeverReused();
    TestCapacityAndReclaim();
    TestCapacityLockedAfterAllocation();
    TestInvalidInputsDoNotConsume();
    TestActiveCount();
    TestLongChurnDoesNotExhaust();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceDomain: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceDomain: %d 项全部通过 ===", g_passed);
    return 0;
}
