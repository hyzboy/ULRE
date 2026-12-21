// TestSyncResourceCloseOrder.cpp —— c17-sync：同步登记表的身份、代际与关闭顺序
//
// 同步规划表（`SyncResourceRegistry`）**不持有任何 GPU 对象**，只保存描述，因此它
// 没有「在飞用途」可查——它的职责是「这是哪一次分配」而不是「谁在用」。这一点常被
// 误解成「同步资源漏了证据门」，本用例把它钉死：**该表不参与用途账本**，参与的是
// 生产者给出的本体身份（`authority_identity`）。
//
// 覆盖（纯 CPU，无设备）：
//   SO-1 身份域一次性绑定：重复绑定同一域幂等、不同域拒绝；未绑定域时登记不带身份。
//   SO-2 关域即失效且不可复活：`ReleaseIdentityDomain()` 后旧身份不再被本表铸造，
//        重新绑定必得**新域**，旧身份与新身份不相等。
//   SO-3 设备代际：`SetDeviceGeneration` 让既有句柄立即失效，`id` 继续单调不复用。
//   SO-4 销毁幂等且不复用身份：第二次 `Destroy` 返回 false；同槽重注册得到新身份。
//   SO-5 本体身份不得伪造：只带原生句柄的登记 `authority_identity` 必须为空，
//        且**不得**等于规划身份（拿规划身份顶替会让同一资源在账本里出现两种身份）。

#include <hgl/render/vulkan/SyncResourceRegistry.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;

namespace
{
    using namespace hgl;
    using namespace hgl::scene;
using namespace hgl::render::vulkan;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (ok)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"TestSyncResourceCloseOrder 失败: %s", what);
        return false;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSyncResourceCloseOrder"));

    ResourceDomainRegistry &domains = GetResourceDomainRegistry();

    // ── SO-1：身份域一次性绑定 ─────────────────────────────────────────
    {
        SyncResourceRegistry registry;

        const uint64 domain = domains.Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource));

        if (!Check(domain != 0, "SO-1 必须能分配同步资源域"))
            return 1;

        const SyncResourceHandle before = registry.RegisterBuffer(0x1000u, 256u);
        if (!Check(before.IsValid(), "SO-1 未绑定域时仍必须能登记（只是没有身份）"))
            return 1;

        const SyncResourceDesc *desc_before = registry.Get(before);
        Check(desc_before != nullptr && !IsUsableResourceIdentity(desc_before->identity),
              "SO-1 未绑定身份域时登记不得带统一身份（占位不得冒充身份）");

        Check(registry.BindIdentityDomain(domain), "SO-1 首次绑定必须成功");
        Check(registry.BindIdentityDomain(domain), "SO-1 重复绑定同一域必须幂等");
        Check(!registry.BindIdentityDomain(domain + 1u),
              "SO-1 重复绑定不同域必须拒绝（两个域会造成第二权威）");
        Check(registry.GetIdentityDomain() == domain, "SO-1 绑定后域名必须稳定");

        const SyncResourceHandle bound = registry.RegisterImage(
            0x2000u, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 1u, 1u);
        if (!Check(bound.IsValid(), "SO-1 绑定域后登记必须成功"))
            return 1;

        const SyncResourceDesc *desc_bound = registry.Get(bound);
        Check(desc_bound != nullptr && IsUsableResourceIdentity(desc_bound->identity),
              "SO-1 绑定域后登记必须带统一身份");

        Check(registry.Destroy(bound), "SO-1 收尾销毁必须成功");
        registry.ReleaseIdentityDomain();
    }

    // ── SO-2：关域即失效且不可复活 ─────────────────────────────────────
    {
        SyncResourceRegistry registry;

        const uint64 domain_a = domains.Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource));

        if (!Check(registry.BindIdentityDomain(domain_a), "SO-2 前置：绑定必须成功"))
            return 1;

        const SyncResourceHandle first = registry.RegisterBuffer(0x3000u, 128u);
        const SyncResourceDesc *desc_first = registry.Get(first);

        if (!Check(desc_first != nullptr && IsUsableResourceIdentity(desc_first->identity),
                   "SO-2 前置：首个身份必须可用"))
            return 1;

        const ResourceIdentity identity_a = desc_first->identity;

        registry.ReleaseIdentityDomain();
        Check(registry.GetIdentityDomain() == 0, "SO-2 关域后必须恢复成未绑定");

        const SyncResourceHandle orphan = registry.RegisterBuffer(0x3000u, 128u);
        const SyncResourceDesc *desc_orphan = registry.Get(orphan);
        Check(desc_orphan != nullptr && !IsUsableResourceIdentity(desc_orphan->identity),
              "SO-2 关域后登记不得再铸造身份（旧域已关闭）");

        const uint64 domain_b = domains.Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource));

        if (!Check(registry.BindIdentityDomain(domain_b), "SO-2 允许绑定新域"))
            return 1;

        const SyncResourceHandle second = registry.RegisterBuffer(0x3000u, 128u);
        const SyncResourceDesc *desc_second = registry.Get(second);

        if (!Check(desc_second != nullptr && IsUsableResourceIdentity(desc_second->identity),
                   "SO-2 重新绑定后必须重新铸造身份"))
            return 1;

        Check(!SameResourceIdentity(identity_a, desc_second->identity),
              "SO-2 重绑后的身份不得与旧域身份相等（旧身份不得复活）");

        registry.Destroy(second);
        registry.ReleaseIdentityDomain();
    }

    // ── SO-3：设备代际 ─────────────────────────────────────────────────
    {
        SyncResourceRegistry registry;
        registry.BindIdentityDomain(domains.Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)));

        const SyncResourceHandle first = registry.RegisterBuffer(0x4000u, 64u);
        const uint64 first_id = registry.Get(first)->id;

        registry.SetDeviceGeneration(registry.GetDeviceGeneration() + 1u);

        Check(!registry.IsValid(first), "SO-3 设备代际变化后既有句柄必须立即失效");
        Check(registry.Get(first) == nullptr, "SO-3 失效后描述必须不可读");

        const SyncResourceHandle second = registry.RegisterBuffer(0x4000u, 64u);
        if (!Check(second.IsValid(), "SO-3 设备代际变化后仍必须能继续登记"))
            return 1;

        Check(registry.Get(second)->id > first_id,
              "SO-3 id 必须继续单调递增（不得复用已失效的 id）");

        registry.Destroy(second);
        registry.ReleaseIdentityDomain();
    }

    // ── SO-4：销毁幂等且不复用身份 ─────────────────────────────────────
    {
        SyncResourceRegistry registry;
        registry.BindIdentityDomain(domains.Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)));

        const SyncResourceHandle first = registry.RegisterBuffer(0x5000u, 32u);
        const ResourceIdentity first_identity = registry.Get(first)->identity;

        Check(registry.Destroy(first), "SO-4 首次销毁必须成功");
        Check(!registry.Destroy(first), "SO-4 重复销毁必须返回 false（幂等，不改变状态）");
        Check(!registry.IsValid(first), "SO-4 销毁后句柄必须失效");

        const SyncResourceHandle second = registry.RegisterBuffer(0x5000u, 32u);

        if (!Check(second.IsValid(), "SO-4 同槽重注册必须成功"))
            return 1;

        Check(!SameResourceIdentity(first_identity, registry.Get(second)->identity),
              "SO-4 同槽重注册必须得到新身份（不得复用旧身份）");

        registry.Destroy(second);
        registry.ReleaseIdentityDomain();
    }

    // ── SO-5：本体身份不得伪造 ─────────────────────────────────────────
    {
        SyncResourceRegistry registry;
        registry.BindIdentityDomain(domains.Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)));

        const SyncResourceHandle no_authority = registry.RegisterBuffer(0x6000u, 48u);
        const SyncResourceDesc *desc = registry.Get(no_authority);

        if (!Check(desc != nullptr, "SO-5 前置：登记必须成功"))
            return 1;

        Check(!IsUsableResourceIdentity(desc->authority_identity),
              "SO-5 只有原生句柄时本体身份必须为空（不得自动生成）");
        Check(!SameResourceIdentity(desc->identity, desc->authority_identity),
              "SO-5 规划身份不得被当成/复制成本体身份");

        BufferObjectHandle producer_handle = BufferObjectHandle::Make(
            domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Buffer)),
            BufferObjectHandle::SlotRef{3u, 1u});

        const ResourceIdentity producer = MakeResourceIdentity(producer_handle);
        if (!Check(IsUsableResourceIdentity(producer), "SO-5 前置：生产者身份必须可用"))
            return 1;

        const SyncResourceHandle with_authority = registry.RegisterBuffer(0x7000u, 48u, producer);
        const SyncResourceDesc *desc2 = registry.Get(with_authority);

        Check(desc2 != nullptr && SameResourceIdentity(desc2->authority_identity, producer),
              "SO-5 生产者给出的本体身份必须原样保存（不改写、不派生）");
        Check(!SameResourceIdentity(desc2->identity, desc2->authority_identity),
              "SO-5 规划身份与本体身份必须始终是两份不同身份");

        registry.Destroy(no_authority);
        registry.Destroy(with_authority);
        registry.ReleaseIdentityDomain();
    }

    if (g_failed == 0)
    {
        GLogInfo(u8"TestSyncResourceCloseOrder 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestSyncResourceCloseOrder 失败 %d 项（通过 %d 项）", g_failed, g_passed);
    return 2;
}
