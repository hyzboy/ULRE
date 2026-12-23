// TestSharedRangeProof.cpp —— 共享子区间提交证明台账（sc-proof）纯 CPU 验证。
// 不依赖 Vulkan 设备：验证注册/发布/回滚/关闭的状态机、预算与准入 fail-closed、
// 世界侧强句柄语义（多副本独立归还）、以及「无设备 ⇒ 用途不可证明 ⇒ 一律保留」。

#include <hgl/render/vulkan/buffer/SharedRangeProofRegistry.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/log/Log.h>

#include <cstdint>

using namespace hgl;
using namespace hgl::render::vulkan;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestSharedRangeProof 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }
        return ok;
    }

    // 物理 Buffer 身份由拥有者注册；CPU 用例里用受控铸造的句柄模拟（结构有效即可，
    // 台账只做结构校验，不解析存活）。
    ResourceIdentity MakePhysicalIdentity(const uint32 index, const uint64 generation)
    {
        return MakeResourceIdentity(
            ResourceHandle<BufferTag>::Make(0x5C0001ull,
                                            ResourceHandle<BufferTag>::SlotRef{index, generation}));
    }

    VkBuffer FakeBuffer(const uint64 value)
    {
        return reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(value));
    }
}

int main()
{
    SharedRangeProofConfig cfg;
    cfg.max_ranges = 4;

    SharedRangeProofRegistry registry;
    Check(registry.Init(nullptr, cfg, "TestSharedRangeProof"), "无设备 Init 成功（CPU-only 台账）");
    Check(registry.IsReady() && registry.GetAlignment() >= 16, "台账就绪且对齐 >= 16");
    Check(!registry.Init(nullptr, cfg, "again"), "重复 Init 被拒");

    const ResourceIdentity phys = MakePhysicalIdentity(1, 1);

    // ── 注册校验：空 Buffer / 不可用物理身份 / 零尺寸一律拒绝 ───────────────
    Check(!registry.Register(VK_NULL_HANDLE, phys, 0, 0, 64, "NullBuffer").IsValid(),
          "空 VkBuffer 注册被拒");
    Check(!registry.Register(FakeBuffer(1), ResourceIdentity(), 0, 0, 64, "BadIdentity").IsValid(),
          "不可用物理身份注册被拒");
    Check(!registry.Register(FakeBuffer(1), phys, 0, 0, 0, "ZeroSize").IsValid(),
          "零尺寸注册被拒");
    Check(registry.GetStats().registration_failures == 3u, "注册失败计数为 3");

    // ── 构建期：未发布不可绑定；Abort 直接整条移除 ─────────────────────────
    SharedRangeHandle building = registry.Register(FakeBuffer(1), phys, 0, 0, 256, "Building");
    Check(building.IsValid() && building.GetOffset() == 0 && building.GetSize() == 256,
          "构建期句柄有效且几何可读");
    Check(!IsUsableResourceIdentity(building.GetResourceIdentity()),
          "构建期不发放逻辑身份");
    Check(registry.GetStats().building_ranges == 1u, "构建期计数为 1");
    Check(registry.Abort(building), "Abort 移除构建期条目");
    Check(building.IsRetiring(), "Abort 后句柄不再指向活条目");
    Check(registry.GetStats().active_ranges == 0u, "Abort 后无活跃条目");

    // 构建期句柄直接释放（从未暴露给命令）⇒ 即时移除，无需任何用途证据。
    {
        SharedRangeHandle dropped = registry.Register(FakeBuffer(1), phys, 0, 0, 64, "Dropped");
        Check(dropped.IsValid(), "构建期句柄创建成功");
    }
    Check(registry.GetStats().active_ranges == 0u, "构建期句柄释放后条目即时移除");

    // ── 无设备发布：逻辑身份可以发放，但覆盖声明失败 ⇒ 保持未发布 ──────────
    SharedRangeHandle no_device = registry.Register(FakeBuffer(1), phys, 0, 0, 64, "NoDevice");
    Check(!registry.Publish(no_device), "无设备时 Publish 失败（覆盖声明不可达）");
    Check(registry.GetStats().publish_failures >= 1u, "发布失败计数累加");
    Check(!IsUsableResourceIdentity(no_device.GetResourceIdentity()),
          "发布失败保持未发布（不发放逻辑身份）");
    Check(registry.Abort(no_device), "发布失败后可回滚");

    // ── max_ranges 预算 fail-closed ────────────────────────────────────────
    SharedRangeHandle budget[4];
    for (int i = 0; i < 4; ++i)
    {
        budget[i] = registry.Register(FakeBuffer(2), phys, 0,
                                      static_cast<VkDeviceSize>(i) * 256, 256, "Budget");
        Check(budget[i].IsValid(), "预算内注册成功");
    }
    Check(!registry.Register(FakeBuffer(2), phys, 0, 4 * 256, 256, "OverBudget").IsValid(),
          "超过 max_ranges 的注册被拒");

    // ── BeginClose 拒绝新注册；Shutdown(false) 保留未发布条目 ──────────────
    registry.BeginClose();
    Check(!registry.Register(FakeBuffer(2), phys, 0, 0, 64, "AfterClose").IsValid(),
          "关闭开始后注册被拒");
    Check(!registry.Shutdown(false), "无设备且条目在世时 Shutdown(false) 必须失败（保留）");
    Check(!registry.IsDrained(), "未收敛条目不得宣称排空");

    // 世界侧归还全部句柄（模拟世界销毁只还句柄）后，终局关闭才允许移除构建期条目。
    for (int i = 0; i < 4; ++i)
        budget[i] = SharedRangeHandle();
    Check(registry.Shutdown(true), "句柄全部归还后 Shutdown(true) 成功");
    Check(registry.IsDrained() && !registry.IsReady(), "终局关闭后排空且不再就绪");

    // ── 多副本强句柄：任一副本在世，条目不得回收 ───────────────────────────
    {
        SharedRangeProofRegistry multi;
        Check(multi.Init(nullptr, cfg, "MultiShare"), "第二台账 Init 成功");
        SharedRangeHandle a = multi.Register(FakeBuffer(3), phys, 0, 0, 128, "Shared");
        SharedRangeHandle b = a;
        a = SharedRangeHandle();
        Check(b.IsValid(), "归还一份后另一份仍有效");
        Check(!multi.Shutdown(true), "仍有世界侧强句柄时终局关闭必须阻塞");
        b = SharedRangeHandle();
        Check(multi.Shutdown(true), "最后一份归还后终局关闭成功");
    }

    if (g_failed)
    {
        GLogError(u8"TestSharedRangeProof: %d failed, %d passed", g_failed, g_passed);
        return 1;
    }
    GLogInfo(u8"=== TestSharedRangeProof: %d 项全部通过 ===", g_passed);
    return 0;
}