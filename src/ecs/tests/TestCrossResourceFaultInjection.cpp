// TestCrossResourceFaultInjection.cpp —— c06-fault-injection：跨资源的确定性故障门禁
//
// 已有 `TestUseEvidenceCore` 覆盖了用途索引自身的 U1–U4（闭入拒绝、登记失败回滚、
// 容量无法掩盖闭入）。本用例补的是**跨资源**（Buffer / Texture / Pipeline 三类身份
// 共用同一张索引与同一套槽表语义）层面的确定性故障：
//
//   FI-1 槽表分配失败：`Acquire` 必须返回无效身份、**不收走载荷所有权**，恢复后可正常发放。
//   FI-2 槽表释放失败：`ReleaseSlot` 必须返回 `Failed` 且**什么都没变**（身份仍存活、
//        载荷不被交出），恢复后同一身份可正常释放 —— 这是「退休失败可重试」的地基。
//   FI-3 闭入容量耗尽：`CloseIdentity` 返回 false 时**不得**被当成已闭入（
//        `IsIdentityClosed` 为假），退休侧必须继续等待；释放无关身份腾出槽位后可重试。
//   FI-4 多消费者份额：同一身份被两个命令单元同时使用 ⇒ 判 Pending；
//        只丢弃一方仍是 Pending；两方都丢弃且覆盖完整才落回 Empty。
//   FI-5 类间隔离：不同 `ResourceKind` 的同槽号身份互不影响（一个的用途/闭入
//        不得改变另一个的裁决）。
//
// 设备无关（纯 CPU + UseEvidenceCore），秒级可跑。

#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>

#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;



using namespace hgl;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    uint64 g_buffer_domain  = 0;
    uint64 g_texture_domain = 0;
    uint64 g_pipeline_domain = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestCrossResourceFaultInjection 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 三类资源各自的假载荷：只要地址身份稳定即可，本用例不涉及物理资源。
    struct FakePayload
    {
        int tag = 0;
    };

    using BufferSlotMap    = GenerationalSlotMap<BufferObjectTag, FakePayload>;
    using TextureSlotMap   = GenerationalSlotMap<TextureObjectTag, FakePayload>;
    using PipelineSlotMap  = GenerationalSlotMap<PipelineTag, FakePayload>;

    ResourceIdentity MakeBufferKey(const uint32 slot, const uint32 generation = 1)
    {
        return MakeResourceIdentity(BufferObjectHandle::Make(
            g_buffer_domain, BufferObjectHandle::SlotRef{slot, generation}));
    }

    ResourceIdentity MakeTextureKey(const uint32 slot, const uint32 generation = 1)
    {
        return MakeResourceIdentity(TextureObjectHandle::Make(
            g_texture_domain, TextureObjectHandle::SlotRef{slot, generation}));
    }

    ResourceIdentity MakePipelineKey(const uint32 slot, const uint32 generation = 1)
    {
        return MakeResourceIdentity(PipelineHandle::Make(
            g_pipeline_domain, PipelineHandle::SlotRef{slot, generation}));
    }

    /// 一个独立命令所有者的用途集合（录制中，已绑索引）。
    struct UseOwner
    {
        ResourceUseSet set;
        CommandOwner   owner{};

        bool Open(ResourceUseIndex *index, const uint64 owner_id)
        {
            owner.id         = owner_id;
            owner.generation = 1;

            if (!set.Open(owner, 8u, true, "cross-resource-fault"))
                return false;

            set.BindUseIndex(index);

            return set.BeginRecording().Ok();
        }
    };

    // ── FI-1：分配失败不改变所有权 ────────────────────────────────────────
    void TestAcquireFailureKeepsOwnership()
    {
        PipelineSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakePayload alpha;

        map.SetFaultInjectionForTesting(true, false, false);

        const PipelineHandle denied = map.Acquire(&alpha);
        Check(!denied.IsValid(), "FI-1 注入分配失败时必须返回无效身份");

        map.SetFaultInjectionForTesting(false, false, false);

        const PipelineHandle granted = map.Acquire(&alpha);
        Check(granted.IsValid(), "FI-1 故障解除后必须能正常发放身份");
        Check(map.PeekForDiagnostics(granted) == &alpha,
              "FI-1 分配失败不得收走载荷所有权（恢复后仍登记同一载荷）");
        Check(map.GetStats().live_count == 1u, "FI-1 只应有一条存活登记");
    }

    // ── FI-2：释放失败不改变任何状态 ──────────────────────────────────────
    void TestReleaseFailureChangesNothing()
    {
        TextureSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        FakePayload beta;
        const TextureObjectHandle handle = map.Acquire(&beta);

        if (!Check(handle.IsValid(), "FI-2 前置：身份发放必须成功"))
            return;

        map.SetFaultInjectionForTesting(false, true, false);

        FakePayload *handed = nullptr;
        const auto failed = map.ReleaseSlot(handle, handed);

        Check(failed == TextureSlotMap::ReleaseResult::Failed,
              "FI-2 空闲表预留失败时释放必须报 Failed（不得假装已释放）");
        Check(handed == nullptr, "FI-2 释放失败不得交出载荷");
        Check(map.IsAlive(handle), "FI-2 释放失败后身份必须仍然存活");
        Check(map.PeekForDiagnostics(handle) == &beta,
              "FI-2 释放失败后载荷归属不得变化");

        map.SetFaultInjectionForTesting(false, false, false);

        handed = nullptr;
        const auto retried = map.ReleaseSlot(handle, handed);

        Check(retried == TextureSlotMap::ReleaseResult::Released,
              "FI-2 故障解除后同一身份必须可正常释放（可重试）");
        Check(handed == &beta, "FI-2 释放成功必须恰好交出一次载荷");
        Check(!map.IsAlive(handle), "FI-2 释放成功后身份必须失效");
    }

    // ── FI-3：闭入容量耗尽不得被当成已闭入 ────────────────────────────────
    void TestCloseCapacityExhaustion()
    {
        // 索引容量 8、闭入表容量 1：足以构造「闭入表满」而登记仍可进行。
        ResourceUseIndex index(8, 1);

        const ResourceIdentity first  = MakeBufferKey(1);
        const ResourceIdentity second = MakeBufferKey(2);

        if (!Check(index.CloseIdentity(first), "FI-3 前置：首个身份闭入必须成功"))
            return;

        Check(index.IsIdentityClosed(first), "FI-3 已闭入身份必须可查询");

        Check(!index.CloseIdentity(second),
              "FI-3 闭入表满时必须如实返回失败（不得静默记为已闭入）");
        Check(!index.IsIdentityClosed(second),
              "FI-3 闭入失败的身份不得被当成已闭入（退休必须继续等待）");

        // 释放已闭入身份腾出槽位后必须可重试。
        index.Forget(first);

        Check(index.CloseIdentity(second),
              "FI-3 槽位释放后闭入必须可重试成功");
        Check(index.IsIdentityClosed(second), "FI-3 重试成功后必须可查询");
    }

    // ── FI-4：多消费者份额 ───────────────────────────────────────────────
    void TestMultiConsumerShare()
    {
        ResourceUseIndex index(16);

        const ResourceIdentity identity = MakePipelineKey(7);

        if (!Check(index.DeclareFullCoverage(identity), "FI-4 前置：覆盖声明必须成功"))
            return;

        UseOwner first;
        UseOwner second;

        if (!Check(first.Open(&index, 4101u) && second.Open(&index, 4102u),
                   "FI-4 前置：两个命令单元必须可打开"))
            return;

        ResourceLease first_lease;
        ResourceLease second_lease;

        Check(first.set.AddUse(identity, ResourceUsage::Read, first_lease).Ok(),
              "FI-4 首个消费者登记必须成功");
        Check(second.set.AddUse(identity, ResourceUsage::Write, second_lease).Ok(),
              "FI-4 第二个消费者登记必须成功");

        UseIndexReport report;
        Check(UseIndexVerdict::Pending == index.Query(identity, report),
              "FI-4 两方在飞时必须判 Pending");
        Check(report.indexed_sets == 2u, "FI-4 必须看到两个集合来源");

        Check(first.set.RequestDiscard("fi-4-first").Ok()
                  && first.set.ConfirmDiscard(first.owner, "fi-4-first").Ok(),
              "FI-4 首个消费者丢弃必须被受理");

        Check(UseIndexVerdict::Pending == index.Query(identity, report),
              "FI-4 只丢弃一方仍必须是 Pending（不得提前放行）");

        Check(second.set.RequestDiscard("fi-4-second").Ok()
                  && second.set.ConfirmDiscard(second.owner, "fi-4-second").Ok(),
              "FI-4 第二个消费者丢弃必须被受理");

        const UseIndexVerdict after = index.Query(identity, report);
        Check(UseIndexVerdict::Empty == after || UseIndexVerdict::Complete == after,
              "FI-4 两方都丢弃且覆盖完整时必须落回 Empty/Complete");
    }

    // ── FI-5：类间隔离 ───────────────────────────────────────────────────
    void TestKindIsolation()
    {
        ResourceUseIndex index(16);

        // 同一槽号、同一代际，只有所属类不同。
        const ResourceIdentity buffer_key   = MakeBufferKey(3);
        const ResourceIdentity texture_key  = MakeTextureKey(3);
        const ResourceIdentity pipeline_key = MakePipelineKey(3);

        Check(!(buffer_key == texture_key) && !(texture_key == pipeline_key)
                  && !(buffer_key == pipeline_key),
              "FI-5 不同类的同槽号身份必须互不相等");

        index.DeclareFullCoverage(buffer_key);
        index.DeclareFullCoverage(texture_key);
        index.DeclareFullCoverage(pipeline_key);

        UseOwner owner;
        if (!Check(owner.Open(&index, 5101u), "FI-5 前置：命令单元必须可打开"))
            return;

        ResourceLease lease;
        Check(owner.set.AddUse(texture_key, ResourceUsage::Read, lease).Ok(),
              "FI-5 纹理用途登记必须成功");

        UseIndexReport buffer_report;
        UseIndexReport pipeline_report;

        Check(UseIndexVerdict::Empty == index.Query(buffer_key, buffer_report),
              "FI-5 纹理的在飞用途不得影响 Buffer 同类号身份的裁决");
        Check(UseIndexVerdict::Empty == index.Query(pipeline_key, pipeline_report),
              "FI-5 纹理的在飞用途不得影响 Pipeline 同类号身份的裁决");

        Check(index.CloseIdentity(buffer_key),
              "FI-5 单独闭入 Buffer 身份必须成功");
        Check(!index.IsIdentityClosed(texture_key),
              "FI-5 Buffer 闭入不得连带闭入纹理身份");

        UseIndexReport texture_report;
        Check(UseIndexVerdict::Pending == index.Query(texture_key, texture_report),
              "FI-5 纹理自身仍必须如实判 Pending");

        // 收口：不留下仍在录制态的集合（析构期「未收敛」日志会把真实缺陷淹掉）。
        Check(owner.set.RequestDiscard("fi-5-discard").Ok()
                  && owner.set.ConfirmDiscard(owner.owner, "fi-5-discard").Ok(),
              "FI-5 收尾丢弃必须被受理");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCrossResourceFaultInjection"));

    g_buffer_domain   = GetResourceDomainRegistry().Allocate(
        ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
    g_texture_domain  = GetResourceDomainRegistry().Allocate(
        ResourceDomainDesc::CpuOnly(ResourceKind::Texture));
    g_pipeline_domain = GetResourceDomainRegistry().Allocate(
        ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline));

    if (!Check(g_buffer_domain != 0 && g_texture_domain != 0 && g_pipeline_domain != 0,
               "FI-0 三类资源域必须都能分配"))
    {
        GLogError(u8"=== TestCrossResourceFaultInjection: 域分配失败 ===");
        return 1;
    }

    TestAcquireFailureKeepsOwnership();
    TestReleaseFailureChangesNothing();
    TestCloseCapacityExhaustion();
    TestMultiConsumerShare();
    TestKindIsolation();

    if (g_failed == 0)
    {
        GLogInfo(u8"TestCrossResourceFaultInjection 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestCrossResourceFaultInjection 失败 %d 项（通过 %d 项）", g_failed, g_passed);
    return 2;
}
