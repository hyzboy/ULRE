// TestResourceDomain.cpp —— R1-1：资源注册域身份（128 位句柄的身份作用域）
//
// 背景：只靠 (kind, index, generation, device_generation) 无法区分两个同类型的
// 注册表实例，也无法区分「注册表销毁后重建」。两者的分配序列可以相同，跨表持有的
// 旧句柄就会静默命中别人的对象。
//
// 本测试钉住域身份的契约：
//   D1 有效 id 非 0，且每次分配都不同；
//   D2 元数据（kind/state）随分配一起就绪；
//   D3 设备代际是完整 64 位，不做 16 位截断；
//   D4 Alive 之外的域不可改设备代际；
//   D5 Closing/Closed 域不再 Alive，且关闭幂等；
//   D6 id **永不复用**：关闭后的 id 不会被后续分配拿走；
//   D7 容量耗尽返回 0，不推进序号（不消耗已承诺身份），并计入 exhausted；
//   D8 分配前才可收缩容量；
//   D9 非法 kind / 非法 id 被拒且不消耗序号；
//   D10 域不可复制；
//   D11 ActiveCount 随关闭下降。
//
// 纯 CPU：不依赖设备、不依赖 Engine。
// 运行：`TestResourceDomain`，退出码 0 = 全部通过。

#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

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

    // D10：域目录不可复制（复制会让两个目录各自分配同一个 id 空间）。
    static_assert(!std::is_copy_constructible_v<ResourceDomainRegistry>,
                  "D10 ResourceDomainRegistry 不得可复制构造");
    static_assert(!std::is_copy_assignable_v<ResourceDomainRegistry>,
                  "D10 ResourceDomainRegistry 不得可复制赋值");

    void TestAllocateAndMetadata()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId a = registry.Allocate(ResourceKind::Geometry);
        const ResourceDomainId b = registry.Allocate(ResourceKind::Texture);

        Check(a != kInvalidResourceDomain, "D1 首次分配必须得到有效 id");
        Check(b != kInvalidResourceDomain, "D1 第二次分配必须得到有效 id");
        Check(a != b, "D1 两次分配必须不同");
        Check(registry.AllocatedCount() == 2, "D1 已分配计数必须为 2");

        ResourceDomainInfo info;

        Check(registry.Query(a, info), "D2 已分配域必须可查询");
        Check(info.id == a, "D2 查询返回的 id 必须一致");
        Check(info.kind == ResourceKind::Geometry, "D2 kind 必须随分配写入");
        Check(info.state == ResourceDomainState::Alive, "D2 新域必须是 Alive");
        Check(info.device_generation == 0, "D2 新域设备代际必须初始为 0");

        Check(registry.Query(b, info) && info.kind == ResourceKind::Texture,
              "D2 第二个域的 kind 必须独立");
    }

    void TestDeviceGenerationIsFull64()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId id = registry.Allocate(ResourceKind::Pipeline);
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
    }

    void TestCloseLifecycle()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId id = registry.Allocate(ResourceKind::ModelTemplate);
        Check(id != kInvalidResourceDomain, "D5 分配必须成功");

        Check(registry.BeginClose(id), "D5 Alive 域必须可进入 Closing");
        Check(registry.BeginClose(id), "D5 Closing 状态下的重复请求必须幂等成功");
        Check(!registry.IsAlive(id), "D5 Closing 域不再视为 Alive");

        ResourceDomainInfo info;
        Check(registry.Query(id, info)
                  && info.state == ResourceDomainState::Closing,
              "D5 快照状态必须是 Closing");

        // D4：非 Alive 域不可改设备代际。
        Check(!registry.SetDeviceGeneration(id, 123), "D4 Closing 域不得改设备代际");

        Check(registry.MarkClosed(id), "D5 必须可标记 Closed");
        Check(!registry.BeginClose(id), "D5 已 Closed 的域不得被重新打开为 Closing");
        Check(!registry.SetDeviceGeneration(id, 123), "D4 Closed 域不得改设备代际");
        Check(!registry.IsAlive(id), "D5 Closed 域不得 Alive");

        Check(registry.Query(id, info) && info.state == ResourceDomainState::Closed,
              "D5 快照状态必须是 Closed");

        uint64 generation = 0;
        // Closed 仍可读元数据（旧句柄需要可判定地失败，而不是"查不到"）。
        Check(registry.GetDeviceGeneration(id, generation),
              "D5 Closed 域的设备代际仍可读（供旧句柄判定）");
    }

    void TestIdNeverReused()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId first = registry.Allocate(ResourceKind::Geometry);
        Check(first != kInvalidResourceDomain, "D6 首次分配必须成功");

        Check(registry.BeginClose(first) && registry.MarkClosed(first),
              "D6 关闭首个域必须成功");

        const ResourceDomainId second = registry.Allocate(ResourceKind::Geometry);
        Check(second != kInvalidResourceDomain, "D6 关闭后仍可分配新域");
        Check(second != first, "D6 已关闭的 id 绝不能被下一个请求复用");
        Check(registry.AllocatedCount() == 2,
              "D6 关闭不回收已分配序号");
    }

    void TestInvalidInputsDoNotConsume()
    {
        ResourceDomainRegistry registry;

        Check(registry.Allocate(ResourceKind::Invalid) == kInvalidResourceDomain,
              "D9 Invalid kind 必须被拒");
        Check(registry.Allocate(ResourceKind::Count) == kInvalidResourceDomain,
              "D9 Count（哨兵）kind 必须被拒");
        Check(registry.AllocatedCount() == 0,
              "D9 被拒的分配不得消耗序号");

        Check(!registry.IsAlive(kInvalidResourceDomain), "D9 域 0 必须无效");
        Check(!registry.BeginClose(kInvalidResourceDomain), "D9 域 0 不得关闭");
        Check(!registry.MarkClosed(kInvalidResourceDomain), "D9 域 0 不得标记关闭");

        ResourceDomainInfo info;
        Check(!registry.Query(kInvalidResourceDomain, info), "D9 域 0 不得查询");

        // 未分配过的 id 同样必须被拒（不能越界读表）。
        Check(!registry.Query(9999, info), "D9 未分配的 id 不得查询");
        Check(!registry.IsAlive(9999), "D9 未分配的 id 不得 Alive");

        uint64 generation = 0;
        Check(!registry.GetDeviceGeneration(kInvalidResourceDomain, generation),
              "D9 域 0 不得读设备代际");
    }

    void TestCapacityExhaustion()
    {
        ResourceDomainRegistry registry;

        Check(registry.SetCapacityBeforeUse(2), "D8 分配前必须可收缩容量");

        const ResourceDomainId a = registry.Allocate(ResourceKind::Geometry);
        const ResourceDomainId b = registry.Allocate(ResourceKind::Geometry);
        Check(a != kInvalidResourceDomain && b != kInvalidResourceDomain, "D7 容量内必须全部分配成功");
        Check(a != b, "D7 容量内的 id 必须互不相同");

        // 关闭一个也不能腾出 id 空间：id 永不复用。
        Check(registry.BeginClose(a) && registry.MarkClosed(a),
              "D7 关闭首个域必须成功");

        const ResourceDomainId overflow = registry.Allocate(ResourceKind::Texture);
        Check(overflow == kInvalidResourceDomain, "D7 容量耗尽必须返回无效 id");
        Check(registry.AllocatedCount() == 2,
              "D7 耗尽不得消耗（也不得推进）已承诺序号");
        Check(registry.ExhaustedCount() == 1,
              "D7 耗尽必须计入安全指标");

        // 再次请求依然被拒，且计数累加。
        Check(registry.Allocate(ResourceKind::Texture) == kInvalidResourceDomain,
              "D7 持续请求仍必须被拒");
        Check(registry.ExhaustedCount() == 2, "D7 每次耗尽都必须计数");
    }

    void TestCapacityLockedAfterAllocation()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId id = registry.Allocate(ResourceKind::Texture);
        Check(id != kInvalidResourceDomain, "D8 分配必须成功");

        Check(!registry.SetCapacityBeforeUse(1),
              "D8 已分配后不得收缩容量（否则既有 id 会失效）");
        Check(registry.Capacity() == ResourceDomainRegistry::kMaxDomains,
              "D8 容量必须保持不变");

        Check(!registry.SetCapacityBeforeUse(0), "D8 容量不得设为 0");
        Check(!registry.SetCapacityBeforeUse(ResourceDomainRegistry::kMaxDomains + 1),
              "D8 容量不得超过硬上限");
    }

    void TestActiveCount()
    {
        ResourceDomainRegistry registry;

        const ResourceDomainId a = registry.Allocate(ResourceKind::Geometry);
        const ResourceDomainId b = registry.Allocate(ResourceKind::Texture);
        const ResourceDomainId c = registry.Allocate(ResourceKind::Font);
        Check(a != kInvalidResourceDomain && b != kInvalidResourceDomain && c != kInvalidResourceDomain, "D11 分配必须成功");
        Check(registry.ActiveCount() == 3, "D11 全部 Alive 时计数必须为 3");

        Check(registry.BeginClose(b), "D11 关闭必须成功");
        Check(registry.ActiveCount() == 2, "D11 Closing 后活跃数必须下降");
    }

    void TestHandlesFromDifferentDomainsDiffer()
    {
        // 关键动机用例：两个同类型域即使走同样的分配序列，身份也必须可区分。
        ResourceDomainRegistry registry;

        const ResourceDomainId left  = registry.Allocate(ResourceKind::Geometry);
        const ResourceDomainId right = registry.Allocate(ResourceKind::Geometry);

        Check(left != right,
              "D1 同 kind 的两个域必须得到不同 id（跨表串用旧句柄的根本防线）");
        Check(registry.AllocatedCount() == 2,
              "D1 同 kind 不共享序号");
    }
}//namespace

int main()
{
    logger::InitLogger(OS_TEXT("TestResourceDomain"));

    TestAllocateAndMetadata();
    TestDeviceGenerationIsFull64();
    TestCloseLifecycle();
    TestIdNeverReused();
    TestInvalidInputsDoNotConsume();
    TestCapacityExhaustion();
    TestCapacityLockedAfterAllocation();
    TestActiveCount();
    TestHandlesFromDifferentDomainsDiffer();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceDomain: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceDomain: %d 项全部通过 ===", g_passed);
    return 0;
}
