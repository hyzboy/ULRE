// TestResourceVersionGroup.cpp —— R6 版本组合组持有契约与收益证据（纯 CPU）
//
// 钉住：
//   R6-C1 可分组资源的契约、清单密封与成员不可独立释放/换绑；
//   R6-H1 活动组持有阻止成员 ReleaseUse（group-held）与换绑；
//   R6-H2 组键成员清单一致、冲突/重复/自引用/空清单拒绝；
//   R6-H3 reset/discard 清除组保护，释放后成员恢复可释放/可换绑；
//   R6-B1 与逐项登记对比用途槽、索引登记与 CPU 成本收益（数据输出）；
//   R6-S1 生产锚点（CullOutput / ImmutableGeometry / FrameInstanceMaterialPage）
//          可读，契约描述不脱离实际代码。
//
// 仅链接 ULRE.Render.Vulkan.UseEvidenceCore + CMCore：不建设备、不链 ECS/Vulkan 全链。

#include <hgl/render/vulkan/ResourceVersionGroup.h>
#include <hgl/render/vulkan/ResourceVersionAuthority.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/time/Time.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>
#include <hgl/sync/Atomic.h>
#include "TestThreadTeardown.h"

using namespace hgl;
using namespace hgl::render;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    int g_passed = 0;
    int g_failed = 0;
    uint64 g_domain = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceVersionGroup 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }
        return ok;
    }

    bool SameText(const char *a, const char *b)
    {
        if (!a || !b)
            return false;
        while (*a && *b)
        {
            if (*a != *b)
                return false;
            ++a;
            ++b;
        }
        return *a == *b;
    }

    ResourceIdentity MakeKey(const uint32 slot, const uint32 generation = 1u)
    {
        const BufferObjectHandle handle = BufferObjectHandle::Make(
            g_domain, BufferObjectHandle::SlotRef{slot, generation});
        return MakeResourceIdentity(handle);
    }

    bool ReadSourceFile(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream in(path);
        if (!in || in->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = in->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));
        return true;
    }

    struct UseSetFixture
    {
        ResourceUseSet set;
        CommandOwner owner{};

        bool Open(ResourceUseIndex *index, const uint64 owner_id, const char *label)
        {
            owner.id = owner_id;
            owner.generation = 1u;
            ResourceUseSetOptions options;
            options.initial_reserve = 16u;
            options.hard_budget = 0u;
            if (!set.Open(owner, options, true, label))
                return false;
            if (index)
                set.BindUseIndex(index);
            return set.BeginRecording().Ok();
        }

        bool Discard()
        {
            if (!set.RequestDiscard("r6-test-discard").Ok())
                return false;
            return set.ConfirmDiscard(owner, "r6-test-discard").Ok();
        }
    };

    struct GroupFixture
    {
        ResourceIdentity group_key;
        ResourceIdentity members[16];
        VersionGroupMemberDesc descs[16];
        ResourceVersionGroup group;
        uint32 count = 0u;

        GroupFixture(const VersionGroupKind kind, const uint32 group_slot, const uint32 first_member_slot,
                     const uint32 member_count, const uint32 generation = 1u)
            : group(kind), count(member_count > 16u ? 16u : member_count)
        {
            group_key = MakeKey(group_slot, generation);
            for (uint32 i = 0u; i < count; ++i)
            {
                members[i] = MakeKey(first_member_slot + i, generation);
                descs[i].identity = members[i];
                descs[i].role = "member";
            }
        }
    };
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceVersionGroup"));

    g_domain = GetResourceDomainRegistry().Allocate(
        ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
    if (!Check(g_domain != 0u, "R6 必须能分配 CPU 资源域"))
        return 1;

    // ── R6-C1 契约定义：三类可分组资源均同生共退，成员不可独立释放/换绑/覆写 ──
    {
        const VersionGroupKind kinds[] = {
            VersionGroupKind::CullOutput,
            VersionGroupKind::ImmutableGeometry,
            VersionGroupKind::FrameInstanceMaterialPage,
        };
        for (const VersionGroupKind kind : kinds)
        {
            const VersionGroupContract &contract = GetVersionGroupContract(kind);
            Check(contract.kind == kind, "R6-C1 契约索引必须与种类一致");
            Check(contract.name && contract.name[0], "R6-C1 契约必须有名称");
            Check(contract.proof && contract.proof[0], "R6-C1 契约必须附生产证明锚点");
            Check(contract.same_lifetime, "R6-C1 可分组资源必须同生共退");
            Check(!contract.members_independently_releasable,
                  "R6-C1 可分组资源成员不得独立释放");
            Check(!contract.members_independently_rebindable,
                  "R6-C1 可分组资源成员不得独立换绑");
            Check(!contract.members_overwritable_while_held,
                  "R6-C1 可分组资源成员在持有期间不得被覆写");
            Check(SameText(GetVersionGroupKindName(kind), contract.name),
                  "R6-C1 种类名称必须来自同一契约表");
        }
    }

    // ── R6-C1 清单密封：无效/重复/自引用/已密封均拒绝（只证明局部清单，不代表准入）──
    {
        GroupFixture fx(VersionGroupKind::ImmutableGeometry, 9000u, 9100u, 5u);
        UseSetFixture use;
        Check(use.Open(nullptr, 9001u, "r6-seal-check"), "R6-C1 密封检查集合必须打开");

        ResourceVersionGroup group(VersionGroupKind::ImmutableGeometry);
        ResourceLease lease;
        const FrameDiag unsealed = group.Hold(use.set, ResourceUsage::Read, lease);
        Check(unsealed.status == FrameSubmitStatus::Invalid
              && SameText(unsealed.reason, "version-group-not-sealed")
              && !lease.IsValid() && use.set.GetActiveUseCount() == 0u,
              "R6-C1 未密封组必须拒绝持有且不留状态");

        Check(!group.Seal(ResourceIdentity(), "bad", fx.descs, fx.count),
              "R6-C1 空组身份必须拒绝密封");
        Check(!group.Seal(fx.group_key, "bad", nullptr, fx.count),
              "R6-C1 空成员指针必须拒绝密封");
        Check(!group.Seal(fx.group_key, "bad", fx.descs, 0u),
              "R6-C1 空成员清单必须拒绝密封");

        VersionGroupMemberDesc bad[5];
        for (uint32 i = 0u; i < 5u; ++i)
            bad[i] = fx.descs[i];
        bad[2].identity = ResourceIdentity();
        Check(!group.Seal(fx.group_key, "bad", bad, 5u),
              "R6-C1 无效成员身份必须拒绝密封");

        for (uint32 i = 0u; i < 5u; ++i)
            bad[i] = fx.descs[i];
        bad[4].identity = bad[1].identity;
        Check(!group.Seal(fx.group_key, "bad", bad, 5u),
              "R6-C1 重复成员必须拒绝密封");

        for (uint32 i = 0u; i < 5u; ++i)
            bad[i] = fx.descs[i];
        bad[0].identity = fx.group_key;
        Check(!group.Seal(fx.group_key, "bad", bad, 5u),
              "R6-C1 成员等于组身份必须拒绝密封");

        Check(group.Seal(fx.group_key, "immutable-geometry", fx.descs, fx.count),
              "R6-C1 合法清单必须密封成功");
        Check(group.IsSealed() && group.GetMemberCount() == fx.count,
              "R6-C1 密封后成员数必须一致");
        Check(SameResourceIdentity(group.GetGroupIdentity(), fx.group_key),
              "R6-C1 密封后组身份必须保持");
        for (uint32 i = 0u; i < fx.count; ++i)
        {
            ResourceIdentity got;
            AnsiString role;
            Check(group.GetMember(i, got, role)
                  && SameResourceIdentity(got, fx.members[i])
                  && SameText(role.c_str(), "member"),
                  "R6-C1 成员身份与角色必须按清单可读取");
            Check(group.ContainsMember(fx.members[i]), "R6-C1 成员必须可识别");
        }
        ResourceIdentity extra;
        AnsiString extra_role;
        Check(!group.GetMember(fx.count, extra, extra_role),
              "R6-C1 越界成员查询必须返回 false");
        Check(!group.ContainsMember(fx.group_key) && !group.ContainsMember(ResourceIdentity()),
              "R6-C1 组身份/空身份不得被当作成员");

        GroupFixture other(VersionGroupKind::ImmutableGeometry, 9000u, 9500u, 3u);
        Check(!group.Seal(other.group_key, "re-seal", other.descs, other.count),
              "R6-C1 已密封清单不可再次修改/换绑");
        Check(SameResourceIdentity(group.GetGroupIdentity(), fx.group_key)
              && group.GetMemberCount() == fx.count,
              "R6-C1 被拒的再密封不得改变清单");

        use.Discard();
    }

    // ── F1-GATE：未认证合组入口拒绝且无任何副作用，无索引/已密封不得豁免 ──
    {
        UseSetFixture use;
        Check(use.Open(nullptr, 10000u, "f1-gate-no-index"), "F1-GATE 无索引集合必须打开");
        GroupFixture fx(VersionGroupKind::ImmutableGeometry, 10001u, 10010u, 5u);
        Check(fx.group.Seal(fx.group_key, "f1-gate", fx.descs, fx.count),
              "F1-GATE 组清单可密封（密封只证明局部清单）");

        ResourceLease lease;
        const FrameDiag no_index = fx.group.Hold(use.set, ResourceUsage::Read, lease);
        Check(no_index.status == FrameSubmitStatus::Rejected
              && SameText(no_index.reason, "version-group-unauthenticated")
              && !lease.IsValid(),
              "F1-GATE 无索引不是豁免：Hold 必须明确拒绝并清空租约");
        Check(use.set.GetActiveUseCount() == 0u
              && use.set.GetActiveGroupHoldCount() == 0u
              && !use.set.IsGroupHeldMember(fx.members[0])
              && use.set.GetLastDiag().status == FrameSubmitStatus::Rejected,
              "F1-GATE 被拒 Hold 不得残留用途/组保护/成员保护");

        ResourceLease direct;
        const FrameDiag direct_diag = use.set.AddGroupUse(
            fx.group_key, ResourceUsage::Write, fx.members, fx.count, direct);
        Check(direct_diag.status == FrameSubmitStatus::Rejected
              && SameText(direct_diag.reason, "version-group-unauthenticated")
              && !direct.IsValid() && use.set.GetActiveUseCount() == 0u,
              "F1-GATE 直接 AddGroupUse 必须拒绝且不申请槽位");

        ResourceLease empty_members;
        const FrameDiag empty_diag = use.set.AddGroupUse(
            fx.group_key, ResourceUsage::Read, nullptr, 0u, empty_members);
        Check(empty_diag.status == FrameSubmitStatus::Rejected
              && SameText(empty_diag.reason, "version-group-unauthenticated")
              && !empty_members.IsValid() && use.set.GetActiveUseCount() == 0u,
              "F1-GATE 即使参数不完整也先按未认证拒绝，不留状态");

        Check(use.Discard(), "F1-GATE 集合收口必须成功");
    }

    // ── F1-GATE：共享事务与索引存在时同样零登记，普通 AddUse 不受影响 ──
    {
        ResourceUseIndex index;
        UseSetFixture use;
        Check(use.Open(&index, 10100u, "f1-gate-index"), "F1-GATE 索引集合必须打开");

        FrameSubmission tx;
        Check(tx.Open(10101u, 10102u, 0u, "f1-gate-tx"), "F1-GATE 事务必须打开");
        use.set.BindTransaction(&tx);

        GroupFixture fx(VersionGroupKind::CullOutput, 10110u, 10120u, 3u);
        Check(fx.group.Seal(fx.group_key, "f1-gate-indexed", fx.descs, fx.count),
              "F1-GATE 索引组清单必须密封");

        ResourceLease rejected;
        const FrameDiag diag = fx.group.Hold(use.set, ResourceUsage::Write, rejected);
        Check(diag.status == FrameSubmitStatus::Rejected
              && SameText(diag.reason, "version-group-unauthenticated")
              && !rejected.IsValid()
              && index.EntryCount() == 0u && index.ClosedCount() == 0u
              && tx.GetActiveRefCount() == 0u
              && use.set.GetActiveUseCount() == 0u,
              "F1-GATE 认证失败前不得写索引/事务或占用槽位");

        // 普通逐项登记、闭入拒绝、释放与覆盖回收保持原有语义。
        ResourceLease member;
        Check(use.set.AddUse(fx.members[0], ResourceUsage::Read, member).Ok(),
              "F1-GATE 普通 AddUse 必须仍可登记成员");
        UseIndexReport report;
        Check(index.Query(fx.members[0], report) == UseIndexVerdict::Pending,
              "F1-GATE 普通成员用途在索引中必须可见");
        Check(index.DeclareFullCoverage(fx.members[0]),
              "F1-GATE 普通成员覆盖声明必须成功");
        Check(index.CloseIdentity(fx.members[0]),
              "F1-GATE 普通成员闭入必须成功");

        ResourceLease closed_new;
        const FrameDiag closed_diag = use.set.AddUse(fx.members[0], ResourceUsage::Read, closed_new);
        Check(closed_diag.status == FrameSubmitStatus::Rejected
              && SameText(closed_diag.reason, "identity-closing-no-new-use")
              && !closed_new.IsValid(),
              "F1-GATE 闭入后的新用途仍必须拒绝");
        Check(use.set.ReleaseUse(member).Ok(), "F1-GATE 普通成员用途必须可独立释放");

        Check(use.Discard(), "F1-GATE 索引集合收口必须成功");
        Check(index.Query(fx.members[0], report) == UseIndexVerdict::Empty
              && report.fully_covered,
              "F1-GATE 用途收敛且覆盖完整时普通成员查询为 Empty");
        index.Forget(fx.members[0]);
        Check(index.EntryCount() == 0u && index.ClosedCount() == 0u,
              "F1-GATE Forget 后普通成员索引项必须归零");
        tx.Close();
    }

    // ── F1-GATE：同组键不同清单跨集合都不得被接受；成员独立用途可正常释放 ──
    {
        ResourceUseIndex index;
        UseSetFixture first, second;
        Check(first.Open(&index, 10200u, "f1-race-first")
              && second.Open(&index, 10201u, "f1-race-second"),
              "F1-GATE 两集合同索引必须打开");

        GroupFixture a(VersionGroupKind::ImmutableGeometry, 10210u, 10220u, 2u);
        GroupFixture b(VersionGroupKind::ImmutableGeometry, 10210u, 10230u, 2u);
        Check(a.group.Seal(a.group_key, "f1-race-a", a.descs, a.count)
              && b.group.Seal(b.group_key, "f1-race-b", b.descs, b.count),
              "F1-GATE 两份同组键清单必须密封");

        ResourceLease la, lb;
        const FrameDiag da = a.group.Hold(first.set, ResourceUsage::Read, la);
        const FrameDiag db = b.group.Hold(second.set, ResourceUsage::Read, lb);
        Check(da.status == FrameSubmitStatus::Rejected
              && SameText(da.reason, "version-group-unauthenticated") && !la.IsValid()
              && db.status == FrameSubmitStatus::Rejected
              && SameText(db.reason, "version-group-unauthenticated") && !lb.IsValid(),
              "F1-GATE 同组键异清单跨集合均拒绝且不产生租约");
        Check(index.EntryCount() == 0u
              && first.set.GetActiveUseCount() == 0u && second.set.GetActiveUseCount() == 0u,
              "F1-GATE 跨集合拒绝不得留下任何索引或用途记录");

        ResourceLease member;
        Check(first.set.AddUse(a.members[0], ResourceUsage::Read, member).Ok(),
              "F1-GATE 成员独立用途必须允许");
        Check(first.set.ReleaseUse(member).Ok() && first.set.GetActiveUseCount() == 0u,
              "F1-GATE 成员独立用途必须可释放（不再被伪造组保护阻止）");
        first.Discard();
        second.Discard();
    }

    // ── F1-GATE：普通 secondary 合并仍保持原子与幂等 ──
    {
        UseSetFixture primary, secondary;
        Check(primary.Open(nullptr, 10300u, "f1-secondary-primary")
              && secondary.Open(nullptr, 10301u, "f1-secondary-secondary"),
              "F1-GATE secondary 集合必须打开");
        ResourceLease lease;
        Check(secondary.set.AddUse(MakeKey(10310u, 1u), ResourceUsage::Read, lease).Ok(),
              "F1-GATE secondary 普通用途必须登记成功");
        Check(secondary.set.EndRecording().Ok(), "F1-GATE secondary 必须收口");
        const FrameDiag merged = primary.set.ExecuteSecondary(secondary.set);
        Check(merged.Ok() && primary.set.GetActiveUseCount() == 1u
              && primary.set.GetSecondaryCount() == 1u,
              "F1-GATE 普通 secondary 合并必须成功并保留用途");
        Check(primary.set.ExecuteSecondary(secondary.set).status == FrameSubmitStatus::Already
              && primary.set.GetActiveUseCount() == 1u,
              "F1-GATE 重复 secondary 合并必须幂等");
        primary.Discard();
        secondary.Discard();
    }
    // ── F3-IDENTITY/AUTHORITY：真实版本身份、凭据与成员封存 ──
    {
        ResourceVersionAuthority authority;
        Check(authority.IsReady(), "F3 权威版本域必须可分配");
        ResourceUseIndex index;
        UseSetFixture use;
        Check(use.Open(&index, 13000u, "f3-authority"), "F3 集合必须打开");

        ResourceIdentity members[2] = { MakeKey(13010u, 1u), MakeKey(13011u, 1u) };
        Check(index.DeclareFullCoverage(members[0]) && index.DeclareFullCoverage(members[1]),
              "F3 成员覆盖声明必须成功");
        const uint32_t entries_before_forged = index.EntryCount();

        // 伪造/默认凭据均在产生任何副作用前失败。
        ResourceVersionCredential forged;
        ResourceLease lease;
        Check(authority.Publish(forged, index).status == FrameSubmitStatus::Invalid
              && authority.BeginRetire(forged, index).status == FrameSubmitStatus::Invalid
              && authority.TryReclaim(forged, index).status == FrameSubmitStatus::Invalid
              && authority.AcquireUse(forged, use.set, ResourceUsage::Read, lease).status == FrameSubmitStatus::Invalid
              && !lease.IsValid() && use.set.GetActiveUseCount() == 0u
              && index.EntryCount() == entries_before_forged,
              "F3 伪造/默认凭据不得发布、使用、关闭或回收");

        ResourceVersionCredential build;
        Check(authority.BeginBuild(nullptr, 0u, index, build).status == FrameSubmitStatus::Invalid
              && !build.IsValid(),
              "F3 空成员清单必须拒绝签发");
        ResourceIdentity dup[2] = { members[0], members[0] };
        Check(authority.BeginBuild(dup, 2u, index, build).status == FrameSubmitStatus::Rejected
              && !build.IsValid(),
              "F3 重复成员必须拒绝签发");
        const ResourceIdentity bad_members[2] = { members[0], ResourceIdentity() };
        Check(authority.BeginBuild(bad_members, 2u, index, build).status == FrameSubmitStatus::Invalid
              && !build.IsValid(),
              "F3 无效成员身份必须拒绝签发");

        Check(authority.BeginBuild(members, 2u, index, build).Ok() && build.IsValid(),
              "F3 合法成员必须签发构建期凭据");
        Check(authority.IsMemberSealed(members[0]) && authority.IsMemberSealed(members[1]),
              "F3 构建期即封存成员身份");
        ResourceIdentity version_key;
        Check(authority.GetVersionIdentityForTesting(build, version_key)
              && IsUsableResourceIdentity(version_key)
              && !SameResourceIdentity(version_key, members[0])
              && !SameResourceIdentity(version_key, members[1]),
              "F3 版本键必须为真实有效且与成员不同的身份");

        ResourceLease direct_member, direct_version;
        Check(use.set.AddUse(members[0], ResourceUsage::Read, direct_member).status == FrameSubmitStatus::Rejected
              && AnsiString(use.set.GetLastDiag().reason) == AnsiString("version-member-owned")
              && !direct_member.IsValid() && use.set.GetActiveUseCount() == 0u,
              "F3 封存成员不得被裸 AddUse 独立访问");
        Check(use.set.AddUse(version_key, ResourceUsage::Read, direct_version).status == FrameSubmitStatus::Rejected
              && AnsiString(use.set.GetLastDiag().reason) == AnsiString("version-key-requires-authority")
              && !direct_version.IsValid() && use.set.GetActiveUseCount() == 0u,
              "F3 裸版本键不得冒充管理侧授权");

        // 双所有者：另一版本不得再次封存同一成员。
        ResourceVersionCredential other_build;
        Check(authority.BeginBuild(members, 2u, index, other_build).status == FrameSubmitStatus::Rejected
              && !other_build.IsValid(),
              "F3 同一成员不得被两个版本同时封存");

        // 构建期凭据不可用、不可发布两次。
        Check(authority.AcquireUse(build, use.set, ResourceUsage::Read, lease).status == FrameSubmitStatus::Rejected
              && !lease.IsValid() && use.set.GetActiveUseCount() == 0u,
              "F3 未发布版本不得取得用途");
        Check(authority.Publish(build, index).Ok(), "F3 合法版本必须可发布");
        Check(authority.Publish(build, index).status == FrameSubmitStatus::Rejected
              && AnsiString(authority.Publish(build, index).reason) == AnsiString("version-not-building"),
              "F3 重复发布必须拒绝");
        Check(authority.AcquireUse(build, use.set, ResourceUsage::Write, lease).status == FrameSubmitStatus::Rejected
              && AnsiString(authority.AcquireUse(build, use.set, ResourceUsage::Write, lease).reason)
                     == AnsiString("version-write-forbidden")
              && !lease.IsValid() && use.set.GetActiveUseCount() == 0u,
              "F3 已发布不可变版本禁止写入");
        Check(authority.AcquireUse(build, use.set, ResourceUsage::Read, lease).Ok() && lease.IsValid(),
              "F3 已发布版本经认证读取必须登记成功");
        Check(use.set.GetActiveUseCount() == 1u, "F3 认证读取只占一个版本用途槽");
        Check(use.set.AddUse(members[1], ResourceUsage::Read, direct_member).status == FrameSubmitStatus::Rejected
              && AnsiString(use.set.GetLastDiag().reason) == AnsiString("version-member-owned"),
              "F3 发布后被封存成员仍不得独立访问");
        UseIndexReport report;
        Check(index.Query(version_key, report) == UseIndexVerdict::Pending,
              "F3 版本键必须对索引可见且在用途持有期间为 Pending");

        // 关闭与证据收敛：未收敛前不得 Forget/解封/回收。
        Check(authority.BeginRetire(build, index).Ok(), "F3 版本关闭准入必须成功");
        Check(authority.AcquireUse(build, use.set, ResourceUsage::Read, lease).status == FrameSubmitStatus::Rejected
              && AnsiString(authority.AcquireUse(build, use.set, ResourceUsage::Read, lease).reason)
                     == AnsiString("version-not-published")
              && use.set.GetActiveUseCount() == 1u,
              "F3 关闭后新用途必须被拒且不改变既有用途");
        Check(authority.TryReclaim(build, index).status == FrameSubmitStatus::Blocked
              && AnsiString(authority.TryReclaim(build, index).reason) == AnsiString("version-use-not-converged")
              && authority.IsMemberSealed(members[0]) && index.IsIdentityClosed(version_key),
              "F3 用途未没收前不得回收/解封");
        Check(use.Discard(), "F3 用途集合必须可丢弃收敛");
        Check(authority.TryReclaim(build, index).Ok(), "F3 证据收敛后必须可回收");
        Check(!authority.IsMemberSealed(members[0]) && !authority.IsMemberSealed(members[1]),
              "F3 回收后成员封存必须解除");
        Check(authority.TryReclaim(build, index).status == FrameSubmitStatus::Already
              && AnsiString(authority.TryReclaim(build, index).reason) == AnsiString("version-already-reclaimed"),
              "F3 重复回收必须幂等返回 Already");
        ResourceVersionCredential old_credential = build;
        Check(!old_credential.IsValid() || authority.AcquireUse(old_credential, use.set, ResourceUsage::Read, lease).status
                  == FrameSubmitStatus::Invalid,
              "F3 旧凭据在回收后必须失效");
        Check(authority.IsMemberSealed(members[0]) == false
              && index.Query(version_key, report) == UseIndexVerdict::Unindexed,
              "F3 回收必须 Forget 版本键并允许成员重新归属");

        // 同槽复用新代际：旧凭据不能命中新版本。
        uint32_t old_slot = 0u, old_gen = 0u, new_slot = 0u, new_gen = 0u;
        Check(authority.GetSlotForTesting(old_credential, old_slot, old_gen),
              "F3 回收后旧凭据槽位可诊断读取");
        ResourceVersionCredential next_build;
        Check(authority.BeginBuild(members, 2u, index, next_build).Ok() && next_build.IsValid(),
              "F3 回收后成员可再次签发新版本");
        Check(authority.GetSlotForTesting(next_build, new_slot, new_gen)
              && new_slot == old_slot && new_gen > old_gen,
              "F3 回池复用必须取得同槽新代际");
        ResourceLease stale_fake;
        Check(authority.AcquireUse(old_credential, use.set, ResourceUsage::Read, stale_fake).status
                  == FrameSubmitStatus::Invalid
              && !stale_fake.IsValid(),
              "F3 同槽复用后旧代际凭据必须被拒");

        // 代际耗尽：槽位封存不回绕，下一次使用新槽。
        Check(authority.AbortBuild(next_build).Ok(), "F3 新版本构建可中止并解除封存");
        Check(authority.SetNextGenerationForTesting(new_slot, 0xffffffffull),
              "F3 测试钩子必须可设代际到达耗尽边界");
        ResourceVersionCredential max_build;
        Check(authority.BeginBuild(members, 2u, index, max_build).Ok(), "F3 边界代际必须可签发");
        uint32_t max_slot = 0u, max_gen = 0u;
        Check(authority.GetSlotForTesting(max_build, max_slot, max_gen)
              && max_slot == new_slot && max_gen == 0xffffffffu,
              "F3 最大合法代际必须按槽位签发");
        Check(authority.AbortBuild(max_build).Ok(), "F3 边界版本构建可中止");
        ResourceVersionCredential fresh_build;
        Check(authority.BeginBuild(members, 2u, index, fresh_build).Ok(), "F3 耗尽槽后新版本必须仍可签发");
        uint32_t fresh_slot = 0u, fresh_gen = 0u;
        Check(authority.GetSlotForTesting(fresh_build, fresh_slot, fresh_gen)
              && fresh_slot != new_slot && fresh_gen == 1u,
              "F3 耗尽槽位不得回绕，必须改用新槽代际 1");
        Check(authority.AcquireUse(old_credential, use.set, ResourceUsage::Read, stale_fake).status
                  == FrameSubmitStatus::Invalid
              && authority.AbortBuild(fresh_build).Ok(),
              "F3 代际耗尽后旧凭据仍失效且测试版本可清理");

        use.Discard();
    }

    // ── F4：原子发布/失败撤回/事务绑定/二级合并/重试回收 ──
    {
        ResourceVersionAuthority authority;
        ResourceUseIndex index;
        UseSetFixture use;
        Check(use.Open(&index, 14000u, "f4-lifecycle"), "F4 集合必须打开");

        ResourceIdentity members_a[2] = { MakeKey(14010u, 1u), MakeKey(14011u, 1u) };
        ResourceIdentity members_b[2] = { MakeKey(14020u, 1u), MakeKey(14021u, 1u) };
        for (uint32 i = 0u; i < 2u; ++i)
            Check(index.DeclareFullCoverage(members_a[i]) && index.DeclareFullCoverage(members_b[i]),
                  "F4 成员覆盖声明必须成功");

        // 失败构建只撤回临时封存与槽位，不产生覆盖或凭据。
        ResourceVersionCredential aborted;
        Check(authority.BeginBuild(members_a, 2u, index, aborted).Ok()
              && authority.AbortBuild(aborted).Ok(),
              "F4 构建失败必须可撤回临时责任");
        Check(!authority.IsMemberSealed(members_a[0]) && !authority.IsMemberSealed(members_a[1])
              && authority.GetLiveVersionCount() == 0u,
              "F4 撤回后成员解封且无存活版本");
        ResourceLease aborted_lease;
        Check(authority.AcquireUse(aborted, use.set, ResourceUsage::Read, aborted_lease).status
                  == FrameSubmitStatus::Invalid
              && !aborted_lease.IsValid() && use.set.GetActiveUseCount() == 0u
              && authority.GetLiveVersionCount() == 0u,
              "F4 撤回后凭据不得可用且无状态残留");

        // 新版本构建/发布失败不得破坏已发布旧版本的读取。
        ResourceVersionCredential va, vb;
        Check(authority.BeginBuild(members_a, 2u, index, va).Ok() && authority.Publish(va, index).Ok(),
              "F4 旧版本必须可发布");
        Check(authority.BeginBuild(members_b, 2u, index, vb).Ok() && authority.AbortBuild(vb).Ok(),
              "F4 新版本构建失败可独立撤回");
        Check(!authority.IsMemberSealed(members_b[0]) && authority.IsMemberSealed(members_a[0]),
              "F4 新版本撤回只解除自身成员封存");
        ResourceLease old_lease;
        Check(authority.AcquireUse(va, use.set, ResourceUsage::Read, old_lease).Ok() && old_lease.IsValid(),
              "F4 新版本失败后旧版本仍可读取");
        Check(use.set.ReleaseUse(old_lease).Ok() && use.set.GetActiveUseCount() == 0u,
              "F4 旧版本读取租约必须可释放");

        // 未处于录制态时登记失败不得留下用途或破坏版本已发布状态。
        ResourceUseSet unopened;
        ResourceLease failed_lease;
        Check(authority.AcquireUse(va, unopened, ResourceUsage::Read, failed_lease).status
                  == FrameSubmitStatus::Rejected
              && !failed_lease.IsValid() && unopened.GetActiveUseCount() == 0u,
              "F4 用途登记失败必须回滚且版本仍可用");

        // 绑定事务：认证版本读只占一个事务引用，成员仍不可独立登记。
        FrameSubmission tx;
        Check(tx.Open(14001u, 14002u, 0u, "f4-tx"), "F4 事务必须打开");
        use.set.BindTransaction(&tx);
        ResourceLease tx_lease;
        Check(authority.AcquireUse(va, use.set, ResourceUsage::Read, tx_lease).Ok()
              && tx_lease.IsValid() && tx.GetActiveRefCount() == 1u,
              "F4 认证版本读必须同步绑定事务引用");
        ResourceLease member_after_tx;
        Check(use.set.AddUse(members_a[0], ResourceUsage::Read, member_after_tx).status
                  == FrameSubmitStatus::Rejected
              && !member_after_tx.IsValid() && tx.GetActiveRefCount() == 1u,
              "F4 事务绑定后成员独立用途仍拒绝且事务无残留");
        Check(use.set.ReleaseUse(tx_lease).Ok() && tx.GetActiveRefCount() == 0u,
              "F4 事务内版本用途释放必须归还引用");
        tx.Close();
        Check(use.Discard(), "F4 主集合必须可收敛");

        // Secondary 合并普通携带认证版本用途。
        UseSetFixture primary, secondary;
        Check(primary.Open(&index, 14003u, "f4-secondary-primary")
              && secondary.Open(&index, 14004u, "f4-secondary-secondary"),
              "F4 Secondary 两集合必须打开");
        ResourceLease sec_lease;
        Check(authority.AcquireUse(va, secondary.set, ResourceUsage::Read, sec_lease).Ok()
              && secondary.set.EndRecording().Ok(),
              "F4 Secondary 版本读必须登记成功");
        Check(primary.set.ExecuteSecondary(secondary.set).Ok()
              && primary.set.GetActiveUseCount() == 1u,
              "F4 Secondary 合并必须保留版本用途");
        Check(primary.Discard() && secondary.Discard(),
              "F4 Secondary 集合必须可收敛");

        // 关闭重试与回收：关闭后新用途拒绝，证据收敛后才可回收。
        Check(authority.BeginRetire(va, index).Ok()
              && authority.BeginRetire(va, index).status == FrameSubmitStatus::Already,
              "F4 重复关闭必须幂等 Already");
        ResourceLease closing_lease;
        Check(authority.AcquireUse(va, primary.set, ResourceUsage::Read, closing_lease).status
                  == FrameSubmitStatus::Rejected
              && !closing_lease.IsValid(),
              "F4 关闭后重试前新用途仍必须拒绝");
        Check(authority.TryReclaim(va, index).Ok()
              && authority.TryReclaim(va, index).status == FrameSubmitStatus::Already,
              "F4 证据收敛后可回收且重复回收幂等");
    }

    // ── F5：状态机、故障注入与并发登记/关闭线性化 ──
    {
        ResourceVersionAuthority authority;
        ResourceUseIndex index;
        ResourceIdentity members[2] = { MakeKey(15010u, 1u), MakeKey(15011u, 1u) };
        Check(index.DeclareFullCoverage(members[0]) && index.DeclareFullCoverage(members[1]),
              "F5 成员覆盖声明必须成功");

        // 多集合共享读取；非法写与成员独立访问拒绝。
        ResourceVersionCredential build;
        Check(authority.BeginBuild(members, 2u, index, build).Ok()
              && authority.Publish(build, index).Ok(),
              "F5 版本必须发布");
        UseSetFixture share_a, share_b;
        Check(share_a.Open(&index, 15000u, "f5-share-a")
              && share_b.Open(&index, 15001u, "f5-share-b"),
              "F5 两个共享读取集合必须打开");
        ResourceLease la, lb;
        Check(authority.AcquireUse(build, share_a.set, ResourceUsage::Read, la).Ok()
              && authority.AcquireUse(build, share_b.set, ResourceUsage::Read, lb).Ok(),
              "F5 多集合读取共享必须成功");
        ResourceIdentity version_key;
        Check(authority.GetVersionIdentityForTesting(build, version_key), "F5 版本键诊断可读取");
        UseIndexReport shared_report;
        Check(index.Query(version_key, shared_report) == UseIndexVerdict::Pending
              && shared_report.recording == 2u,
              "F5 两个录制中集合持有必须被索引汇总并判 Pending");
        ResourceLease write_lease, member_lease;
        Check(authority.AcquireUse(build, share_a.set, ResourceUsage::Write, write_lease).status
                  == FrameSubmitStatus::Rejected
              && !write_lease.IsValid()
              && share_a.set.AddUse(members[0], ResourceUsage::Read, member_lease).status
                  == FrameSubmitStatus::Rejected
              && !member_lease.IsValid(),
              "F5 非法写与成员独立访问均拒绝且无租约");
        Check(share_a.set.GetActiveUseCount() == 1u && share_b.set.GetActiveUseCount() == 1u,
              "F5 非法请求不得改变既有读取用途");

        // 录制未提交/仍在持有：关闭后不可回收；丢弃收敛后才可回收。
        Check(authority.BeginRetire(build, index).Ok(), "F5 关闭准入必须成功");
        Check(authority.TryReclaim(build, index).status == FrameSubmitStatus::Blocked
              && index.IsIdentityClosed(version_key),
              "F5 录制/持有未收敛前不得回收版本");
        Check(share_a.Discard() && share_b.Discard(), "F5 共享集合必须收敛");
        Check(authority.TryReclaim(build, index).Ok(), "F5 全部集合收敛后必须可回收");

        // 故障注入：发布覆盖失败保持 Building，重试成功且不泄漏覆盖。
        UseSetFixture fault_set, closed_set;
        Check(fault_set.Open(&index, 15003u, "f5-fault-set")
              && closed_set.Open(&index, 15004u, "f5-closed-set"),
              "F5 故障/关闭测试集合必须打开");
        ResourceVersionCredential fault_build;
        Check(authority.BeginBuild(members, 2u, index, fault_build).Ok(),
              "F5 故障版本构建必须成功");
        authority.SetPublishCoverageFailureForTesting(true);
        Check(authority.Publish(fault_build, index).status == FrameSubmitStatus::Blocked
              && authority.Publish(fault_build, index).reason
                     && AnsiString(authority.Publish(fault_build, index).reason)
                         == AnsiString("version-coverage-declare-failed")
              && authority.AcquireUse(fault_build, fault_set.set, ResourceUsage::Read, write_lease).status
                  == FrameSubmitStatus::Rejected,
              "F5 发布覆盖失败必须保持未发布且不可使用");
        authority.SetPublishCoverageFailureForTesting(false);
        Check(authority.Publish(fault_build, index).Ok()
              && authority.AcquireUse(fault_build, fault_set.set, ResourceUsage::Read, la).Ok(),
              "F5 发布故障清除后必须可重试成功");
        Check(fault_set.set.ReleaseUse(la).Ok(), "F5 故障重试后用途可释放");

        // 关闭故障保留责任可重试，不丢失凭据也不放开新用途。
        authority.SetCloseFailureForTesting(true);
        Check(authority.BeginRetire(fault_build, index).status == FrameSubmitStatus::Blocked
              && authority.AcquireUse(fault_build, closed_set.set, ResourceUsage::Read, write_lease).status
                  == FrameSubmitStatus::Rejected
              && authority.TryReclaim(fault_build, index).status == FrameSubmitStatus::Blocked,
              "F5 关闭失败保留关闭责任且拒绝新用途");
        authority.SetCloseFailureForTesting(false);
        Check(authority.BeginRetire(fault_build, index).Ok()
              && authority.TryReclaim(fault_build, index).Ok(),
              "F5 关闭故障清除后必须可重试并回收");
        fault_set.Discard();
        closed_set.Discard();

        // 索引登记失败必须回滚用途且不破坏版本可重试性。
        ResourceVersionCredential index_fault_build;
        Check(authority.BeginBuild(members, 2u, index, index_fault_build).Ok()
              && authority.Publish(index_fault_build, index).Ok(),
              "F5 索引故障版本必须发布");
        UseSetFixture index_fault_set;
        Check(index_fault_set.Open(&index, 15002u, "f5-index-fault"),
              "F5 索引故障集合必须打开");
        index.SetAllocationFailureForTesting(true);
        const FrameDiag index_failed = authority.AcquireUse(
            index_fault_build, index_fault_set.set, ResourceUsage::Read, la);
        index.SetAllocationFailureForTesting(false);
        Check(!index_failed.Ok() && !la.IsValid()
              && index_fault_set.set.GetActiveUseCount() == 0u,
              "F5 索引登记失败必须回滚用途并保持零残留");
        index_fault_set.Discard();
        Check(authority.BeginRetire(index_fault_build, index).Ok()
              && authority.TryReclaim(index_fault_build, index).Ok(),
              "F5 索引故障后版本仍可正常关闭回收");

        // 并发：工作线程已取得的读取必须阻止回收，释放后回收成功，关闭后新线程被拒。
        struct AcquireWorker : hgl::Thread
        {
            ResourceVersionAuthority *authority = nullptr;
            ResourceVersionCredential credential;
            ResourceUseIndex *index = nullptr;
            hgl::atom_int acquired{0};
            hgl::atom_int rejected{0};
            hgl::atom_int errors{0};

            bool Execute() override
            {
                ResourceUseSet set;
                CommandOwner owner{};
                owner.id = 15100u;
                owner.generation = 1u;
                ResourceUseSetOptions opts;
                opts.initial_reserve = 4u;
                opts.hard_budget = 0u;
                if (!set.Open(owner, opts, true, "f5-race-worker")
                 || !set.BeginRecording().Ok())
                {
                    errors.fetch_add(1);
                    return false;
                }
                set.BindUseIndex(index);
                for (int i = 0; i < 5000; ++i)
                {
                    ResourceLease lease;
                    const FrameDiag diag = authority->AcquireUse(credential, set, ResourceUsage::Read, lease);
                    if (diag.Ok() && lease.IsValid())
                    {
                        acquired.fetch_add(1);
                        if (!set.ReleaseUse(lease).Ok())
                            errors.fetch_add(1);
                        hgl::SleepSecond(0.0002);
                    }
                    else if (!lease.IsValid()
                          && (diag.status == FrameSubmitStatus::Rejected
                           || diag.status == FrameSubmitStatus::Invalid))
                    {
                        rejected.fetch_add(1);
                        break;
                    }
                    else
                    {
                        errors.fetch_add(1);
                        break;
                    }
                }
                set.RequestDiscard("f5-race-cleanup");
                set.ConfirmDiscard(owner, "f5-race-cleanup");
                return false;
            }
        };

        ResourceVersionCredential race_build;
        Check(authority.BeginBuild(members, 2u, index, race_build).Ok()
              && authority.Publish(race_build, index).Ok(),
              "F5 并发版本必须发布");
        AcquireWorker worker;
        worker.authority = &authority;
        worker.credential = race_build;
        worker.index = &index;
        Check(worker.Start(), "F5 并发登记线程必须启动");
        for (int wait = 0; wait < 2000 && worker.acquired.load() == 0; ++wait)
            hgl::SleepSecond(0.001);
        Check(worker.acquired.load() > 0, "F5 并发线程必须已取得读取用途");
        Check(authority.BeginRetire(race_build, index).Ok(),
              "F5 并发登记期间必须可关闭准入");
        UseSetFixture race_closed_set;
        Check(race_closed_set.Open(&index, 15005u, "f5-race-closed"),
              "F5 关闭后测试集合必须打开");
        Check(authority.AcquireUse(race_build, race_closed_set.set, ResourceUsage::Read, la).status
                  == FrameSubmitStatus::Rejected
              && !la.IsValid() && race_closed_set.set.GetActiveUseCount() == 0u,
              "F5 关闭后并发新用途必须拒绝");
        hgl::test::WaitThreadOrExit(worker, "F5 并发登记线程必须退出");
        Check(worker.errors.load() == 0 && worker.rejected.load() > 0,
              "F5 并发线程不得出现租约/状态错误且关闭后必须观察到拒绝");
        Check(authority.TryReclaim(race_build, index).Ok(),
              "F5 并发线程退出后版本必须可回收");
        race_closed_set.Discard();
    }

    // ── R6-F 返工：Authority 隔离、索引绑定、旁路封堵、析构与终态门禁 ──
    {
        // 不同 Authority 的凭据互不接受；错误索引在发布/使用/关闭/回收前拒绝。
        ResourceVersionAuthority authority_a;
        ResourceVersionAuthority authority_b;
        ResourceUseIndex index_a;
        ResourceUseIndex index_b;
        UseSetFixture set_a;
        UseSetFixture set_b;
        Check(set_a.Open(&index_a, 16000u, "f6-isolation-a")
              && set_b.Open(&index_b, 16001u, "f6-isolation-b"),
              "F6 隔离测试集合必须打开");

        ResourceIdentity members_a[2] = { MakeKey(16010u, 1u), MakeKey(16011u, 1u) };
        ResourceIdentity members_b[2] = { MakeKey(16020u, 1u), MakeKey(16021u, 1u) };
        Check(index_a.DeclareFullCoverage(members_a[0]) && index_a.DeclareFullCoverage(members_a[1])
              && index_b.DeclareFullCoverage(members_b[0]) && index_b.DeclareFullCoverage(members_b[1]),
              "F6 隔离测试成员覆盖声明必须成功");

        ResourceVersionCredential build_a, build_b;
        Check(authority_a.BeginBuild(members_a, 2u, index_a, build_a).Ok()
              && authority_b.BeginBuild(members_b, 2u, index_b, build_b).Ok(),
              "F6 两个 Authority 必须可独立构建");
        ResourceLease cross_lease;
        Check(authority_a.AcquireUse(build_b, set_a.set, ResourceUsage::Read, cross_lease).status
                  == FrameSubmitStatus::Invalid
              && !cross_lease.IsValid() && set_a.set.GetActiveUseCount() == 0u,
              "F6 跨 Authority 使用凭据必须在登记前拒绝");
        Check(authority_b.Publish(build_a, index_b).status == FrameSubmitStatus::Invalid
              && authority_a.Publish(build_a, index_a).Ok()
              && authority_b.Publish(build_b, index_b).Ok(),
              "F6 跨 Authority 发布必须拒绝且不影响各自发布");

        ResourceLease wrong_index_lease;
        Check(authority_a.AcquireUse(build_a, set_b.set, ResourceUsage::Read, wrong_index_lease).status
                  == FrameSubmitStatus::Rejected
              && !wrong_index_lease.IsValid() && set_b.set.GetActiveUseCount() == 0u,
              "F6 绑定错误索引的集合必须拒绝版本读取且无副作用");
        Check(authority_a.BeginRetire(build_a, index_b).status == FrameSubmitStatus::Rejected
              && authority_a.AcquireUse(build_a, set_a.set, ResourceUsage::Read, cross_lease).Ok()
              && set_a.set.ReleaseUse(cross_lease).Ok(),
              "F6 错误索引关闭必须拒绝且版本仍可正常读取");
        Check(authority_a.BeginRetire(build_a, index_a).Ok()
              && authority_a.TryReclaim(build_a, index_b).status == FrameSubmitStatus::Rejected
              && authority_a.IsMemberSealed(members_a[0]),
              "F6 错误索引回收必须拒绝且不得解封");
        Check(authority_a.TryReclaim(build_a, index_a).Ok()
              && authority_b.BeginRetire(build_b, index_b).Ok()
              && authority_b.TryReclaim(build_b, index_b).Ok(),
              "F6 两个版本必须在正确索引上分别回收");
        set_a.Discard();
        set_b.Discard();

        // 依赖、直接索引入口和 Secondary 不得绕过封存或跨索引搬运版本用途。
        ResourceUseIndex index;
        ResourceUseIndex other_index;
        UseSetFixture owner_set, foreign_set, secondary_set;
        Check(owner_set.Open(&index, 16100u, "f6-owner")
              && foreign_set.Open(&other_index, 16101u, "f6-foreign")
              && secondary_set.Open(&index, 16102u, "f6-secondary"),
              "F6 旁路测试集合必须打开");
        ResourceIdentity members[2] = { MakeKey(16110u, 1u), MakeKey(16111u, 1u) };
        Check(index.DeclareFullCoverage(members[0]), "F6 成员可预先声明覆盖");
        ResourceVersionCredential build;
        Check(authority_a.BeginBuild(members, 2u, index, build).Ok()
              && authority_a.Publish(build, index).Ok(),
              "F6 旁路测试版本必须发布");
        Check(!index.DeclareFullCoverage(members[0]) && !index.CloseIdentity(members[0]),
              "F6 封存成员的公开覆盖/闭入入口必须拒绝");
        index.Forget(members[0]);
        Check(index.IsFullCoverage(members[0]), "F6 公开 Forget 不得移除封存成员证据");
        Check(!index.Register(&owner_set.set, members[0], 1u, nullptr, false),
              "F6 直接索引 Register 不得登记封存成员");
        ResourceLease dep_lease;
        Check(owner_set.set.AddUseWithDeps(MakeKey(16120u, 1u), ResourceUsage::Read,
                                           &members[0], 1u, dep_lease).status
                  == FrameSubmitStatus::Rejected
              && !dep_lease.IsValid() && owner_set.set.GetActiveUseCount() == 0u,
              "F6 封存成员不得作为依赖引入");
        Check(owner_set.set.AddUse(members[0], ResourceUsage::Read, dep_lease).status
                  == FrameSubmitStatus::Rejected
              && AnsiString(owner_set.set.GetLastDiag().reason) == AnsiString("version-member-owned"),
              "F6 封存成员普通主键访问仍拒绝");

        ResourceLease version_lease;
        Check(authority_a.AcquireUse(build, owner_set.set, ResourceUsage::Read, version_lease).Ok(),
              "F6 正确索引的版本读取必须成功");
        owner_set.set.BindUseIndex(&other_index);
        Check(owner_set.set.GetUseIndex() == &index,
              "F6 持有认证版本用途时不得重绑定到其他索引");
        ResourceLease sec_lease;
        Check(authority_a.AcquireUse(build, secondary_set.set, ResourceUsage::Read, sec_lease).Ok()
              && secondary_set.set.EndRecording().Ok(),
              "F6 正确索引的 secondary 必须可取得版本用途");
        ResourceLease foreign_wrong_index_lease;
        Check(authority_a.AcquireUse(build, foreign_set.set, ResourceUsage::Read, foreign_wrong_index_lease).status
                  == FrameSubmitStatus::Rejected
              && !foreign_wrong_index_lease.IsValid() && foreign_set.set.GetActiveUseCount() == 0u,
              "F6 其他索引集合不能取得版本用途");
        Check(foreign_set.set.ExecuteSecondary(secondary_set.set).status == FrameSubmitStatus::Rejected
              && foreign_set.set.GetActiveUseCount() == 0u
              && foreign_set.set.GetSecondaryCount() == 0u,
              "F6 跨索引 Secondary 合并版本用途必须拒绝且无残留");
        Check(secondary_set.Discard() && owner_set.set.ReleaseUse(version_lease).Ok()
              && authority_a.BeginRetire(build, index).Ok()
              && authority_a.TryReclaim(build, index).Ok(),
              "F6 旁路测试版本必须可正常回收");
        owner_set.Discard();
        foreign_set.Discard();
        index.Forget(members[0]);
        index.Forget(members[1]);
    }

    // 并发共享成员的两个 Authority 构建：只能一个成功，失败者的清理不得解封成功者。
    {
        ResourceVersionAuthority authority_a;
        ResourceVersionAuthority authority_b;
        ResourceUseIndex index;
        const ResourceIdentity shared = MakeKey(16210u, 1u);
        const ResourceIdentity only_a = MakeKey(16211u, 1u);
        const ResourceIdentity only_b = MakeKey(16212u, 1u);

        struct SharedBuild
        {
            ResourceVersionAuthority *authority = nullptr;
            ResourceUseIndex *index = nullptr;
            ResourceIdentity members[2];
            hgl::atom_bool go{false};
            bool ok = false;
            ResourceVersionCredential credential;
        };

        SharedBuild builds[2];
        builds[0].authority = &authority_a;
        builds[0].index = &index;
        builds[0].members[0] = shared;
        builds[0].members[1] = only_a;
        builds[1].authority = &authority_b;
        builds[1].index = &index;
        builds[1].members[0] = shared;
        builds[1].members[1] = only_b;
        SharedBuild *context[2] = { &builds[0], &builds[1] };

        struct BuilderThread : public hgl::Thread
        {
            SharedBuild *ctx = nullptr;
            bool Execute() override
            {
                while (!ctx->go.load())
                    hgl::SleepSecond(0.001);
                const FrameDiag diag = ctx->authority->BeginBuild(
                    ctx->members, 2u, *ctx->index, ctx->credential);
                ctx->ok = diag.Ok();
                return false;
            }
        };

        BuilderThread threads[2];
        threads[0].ctx = context[0];
        threads[1].ctx = context[1];
        Check(threads[0].Start() && threads[1].Start(),
              "F6 双 Authority 构建线程必须启动");
        builds[0].go = true;
        builds[1].go = true;
        hgl::test::WaitThreadOrExit(threads[0], "F6 Authority A 构建线程收尾");
        hgl::test::WaitThreadOrExit(threads[1], "F6 Authority B 构建线程收尾");
        Check(builds[0].ok != builds[1].ok,
              "F6 共享成员只能由一个 Authority 封存");
        const bool winner_is_a = builds[0].ok;
        SharedBuild *winner = winner_is_a ? &builds[0] : &builds[1];
        ResourceIdentity winner_only = winner_is_a ? only_a : only_b;
        ResourceIdentity loser_only = winner_is_a ? only_b : only_a;
        Check(winner->ok && winner->authority->IsMemberSealed(shared)
              && winner->authority->IsMemberSealed(winner_only)
              && !winner->authority->IsMemberSealed(loser_only)
              && winner->authority->Publish(winner->credential, index).Ok()
              && winner->authority->BeginRetire(winner->credential, index).Ok()
              && winner->authority->TryReclaim(winner->credential, index).Ok(),
              "F6 失败构建清理不得误删成功者的成员封存");
    }

    // 成员封存与普通登记必须线性化：先登记则阻止构建，先构建则拒绝登记。
    {
        ResourceVersionAuthority authority;
        ResourceUseIndex index;
        UseSetFixture use;
        Check(use.Open(&index, 16300u, "f6-linearize-set"), "F6 线性化集合必须打开");
        const ResourceIdentity contested = MakeKey(16310u, 1u);
        const ResourceIdentity other_member = MakeKey(16311u, 1u);

        struct Park
        {
            hgl::atom_bool inside{false};
            hgl::atom_bool release{false};
        };
        Park park;
        use.set.SetPreRegisterBarrierForTesting(
            [](void *user)
            {
                Park *const p = static_cast<Park *>(user);
                p->inside = true;
                for (int i = 0; i < 40000 && !p->release.load(); ++i)
                    hgl::SleepSecond(0.0005);
            }, &park);

        struct AddWorker : public hgl::Thread
        {
            ResourceUseSet *set = nullptr;
            ResourceIdentity key;
            hgl::atom_bool added{false};
            bool Execute() override
            {
                ResourceLease lease;
                const FrameDiag diag = set->AddUse(key, ResourceUsage::Read, lease);
                added = diag.Ok() && lease.IsValid();
                return false;
            }
        };

        struct BuildWorker : public hgl::Thread
        {
            ResourceVersionAuthority *authority = nullptr;
            ResourceUseIndex *index = nullptr;
            ResourceIdentity members[2];
            hgl::atom_bool built{false};
            hgl::atom_bool cleanup_ok{true};
            bool Execute() override
            {
                ResourceVersionCredential credential;
                const FrameDiag diag = authority->BeginBuild(members, 2u, *index, credential);
                built = diag.Ok();
                if (built && !authority->AbortBuild(credential).Ok())
                    cleanup_ok = false;
                return false;
            }
        };

        AddWorker adder;
        adder.set = &use.set;
        adder.key = contested;
        BuildWorker builder;
        builder.authority = &authority;
        builder.index = &index;
        builder.members[0] = contested;
        builder.members[1] = other_member;
        Check(adder.Start(), "F6 线性化登记线程必须启动");
        for (int i = 0; i < 40000 && !park.inside.load(); ++i)
            hgl::SleepSecond(0.0005);
        const bool parked = Check(park.inside.load(), "F6 登记必须停在索引登记前");
        if (parked)
        {
            Check(builder.Start(), "F6 线性化构建线程必须启动");
            hgl::SleepSecond(0.02);
            park.release = true;
            hgl::test::WaitThreadOrExit(adder, "F6 线性化登记线程收尾");
            hgl::test::WaitThreadOrExit(builder, "F6 线性化构建线程收尾");
            Check(adder.added.load() != builder.built.load(),
                  "F6 普通登记与成员封存不得同时成功");
            Check(builder.cleanup_ok.load(), "F6 构建线程清理必须成功");
        }
        else
        {
            park.release = true;
            hgl::test::WaitThreadOrExit(adder, "F6 线性化登记线程异常收尾");
        }
        use.set.SetPreRegisterBarrierForTesting(nullptr, nullptr);
        use.Discard();
    }

    // F5 补充：已闭入成员不得被 BeginBuild 封存；失败无封存/槽位残留。
    {
        ResourceVersionAuthority authority;
        ResourceUseIndex index;
        ResourceIdentity members[2] = { MakeKey(16710u, 1u), MakeKey(16711u, 1u) };
        Check(index.CloseIdentity(members[1]), "F6 前置闭入成员必须可记录");
        ResourceVersionCredential credential;
        const FrameDiag diag = authority.BeginBuild(members, 2u, index, credential);
        Check(diag.status == FrameSubmitStatus::Rejected
              && AnsiString(diag.reason) == AnsiString("version-member-closed")
              && !credential.IsValid() && authority.GetLiveVersionCount() == 0u
              && !authority.IsMemberSealed(members[0])
              && !authority.IsMemberSealed(members[1]),
              "F6 已闭入成员必须拒绝构建且无残留封存");
    }

    // F5 故障注入补充：槽位数组分配与成员封存失败必须完整回撤，不泄漏槽位或封存。
    {
        ResourceVersionAuthority authority;
        ResourceUseIndex index;
        ResourceIdentity members[3] = { MakeKey(16610u, 1u), MakeKey(16611u, 1u), MakeKey(16612u, 1u) };
        for (uint32_t stage = 1u; stage <= 3u; ++stage)
        {
            authority.SetSlotAllocationFailureForTesting(stage);
            ResourceVersionCredential failed;
            const FrameDiag diag = authority.BeginBuild(members, 3u, index, failed);
            Check(diag.status == FrameSubmitStatus::Blocked
                  && AnsiString(diag.reason) == AnsiString("version-slot-alloc-failed")
                  && !failed.IsValid() && authority.GetLiveVersionCount() == 0u
                  && !authority.IsMemberSealed(members[0])
                  && !authority.IsMemberSealed(members[1])
                  && !authority.IsMemberSealed(members[2]),
                  "F6 槽位数组分配失败必须回撤且不留封存");
        }
        ResourceVersionCredential valid;
        Check(authority.BeginBuild(members, 3u, index, valid).Ok()
              && authority.AbortBuild(valid).Ok(),
              "F6 槽位分配失败后新构建必须仍可成功");

        ResourceIdentity seal_members[3] = { MakeKey(16620u, 1u), MakeKey(16621u, 1u), MakeKey(16622u, 1u) };
        authority.SetMemberSealFailureForTesting(1u);
        ResourceVersionCredential seal_failed;
        const FrameDiag seal_diag = authority.BeginBuild(seal_members, 3u, index, seal_failed);
        Check(seal_diag.status == FrameSubmitStatus::Blocked
              && AnsiString(seal_diag.reason) == AnsiString("version-seal-alloc-failed")
              && !seal_failed.IsValid() && authority.GetLiveVersionCount() == 0u
              && !authority.IsMemberSealed(seal_members[0])
              && !authority.IsMemberSealed(seal_members[1])
              && !authority.IsMemberSealed(seal_members[2]),
              "F6 成员封存中途失败必须回收版本键和已封存成员");
        Check(authority.BeginBuild(seal_members, 3u, index, seal_failed).Ok()
              && authority.Publish(seal_failed, index).Ok()
              && authority.BeginRetire(seal_failed, index).Ok()
              && authority.TryReclaim(seal_failed, index).Ok(),
              "F6 封存失败后重试必须可发布并正常回收");
    }

    // 析构不得解封活跃版本；强制终态回收必须有证明并检查闭入/Forget 结果。
    {
        ResourceVersionAuthority probe;
        ResourceUseIndex dormant_index;
        ResourceIdentity dormant_members[2] = { MakeKey(16410u, 1u), MakeKey(16411u, 1u) };
        ResourceVersionCredential dormant_credential;
        {
            ResourceVersionAuthority temporary;
            Check(temporary.BeginBuild(dormant_members, 2u, dormant_index, dormant_credential).Ok()
                  && temporary.Publish(dormant_credential, dormant_index).Ok(),
                  "F6 析构测试版本必须发布");
        }
        Check(probe.IsMemberSealed(dormant_members[0])
              && probe.IsMemberSealed(dormant_members[1]),
              "F6 Authority 析构后活跃成员必须保持封存");
        UseSetFixture dormant_set;
        ResourceLease dormant_lease;
        Check(dormant_set.Open(&dormant_index, 16400u, "f6-dormant")
              && dormant_set.set.AddUse(dormant_members[0], ResourceUsage::Read, dormant_lease).status
                  == FrameSubmitStatus::Rejected
              && !dormant_lease.IsValid() && dormant_set.set.GetActiveUseCount() == 0u,
              "F6 析构后旧成员不得被普通登记重新准入");
        dormant_set.Discard();

        ResourceVersionAuthority authority;
        ResourceUseIndex index;
        ResourceUseIndex wrong_index;
        UseSetFixture use;
        Check(use.Open(&index, 16500u, "f6-terminal"), "F6 终态测试集合必须打开");
        ResourceIdentity terminal_members[2] = { MakeKey(16510u, 1u), MakeKey(16511u, 1u) };
        ResourceVersionCredential terminal_build;
        Check(authority.BeginBuild(terminal_members, 2u, index, terminal_build).Ok()
              && authority.Publish(terminal_build, index).Ok(),
              "F6 终态测试版本必须发布");
        ResourceLease held;
        Check(authority.AcquireUse(terminal_build, use.set, ResourceUsage::Read, held).Ok(),
              "F6 终态测试持有必须成功");
        Check(authority.ForceReclaimForTerminalClose(terminal_build, index).status
                  == FrameSubmitStatus::Blocked
              && authority.ForceReclaimForTerminalClose(terminal_build, wrong_index, true).status
                  == FrameSubmitStatus::Rejected
              && authority.IsMemberSealed(terminal_members[0]),
              "F6 无终态证明或错误索引的强制回收必须拒绝且不解封");
        ResourceLease rejected_after_terminal_attempt;
        Check(authority.ForceReclaimForTerminalClose(terminal_build, index, true).status
                  == FrameSubmitStatus::Blocked
              && authority.IsMemberSealed(terminal_members[0])
              && authority.GetLiveVersionCount() == 1u
              && authority.AcquireUse(terminal_build, use.set, ResourceUsage::Read,
                                      rejected_after_terminal_attempt).status == FrameSubmitStatus::Rejected
              && !rejected_after_terminal_attempt.IsValid()
              && use.set.GetActiveUseCount() == 1u,
              "F6 强收失败必须保留责任、封存并拒绝新用途");
        Check(use.Discard() && authority.TryReclaim(terminal_build, index).Ok()
              && !authority.IsMemberSealed(terminal_members[0]),
              "F6 证据收敛后必须可完成正常回收并解封");
    }

    // ── R6-S1 生产锚点：契约描述必须能在实际代码中找到承载点 ──
    {
        AnsiString source;
        if (Check(ReadSourceFile(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), source),
                  "R6-S1 GPUCullSystem.cpp 必须可读"))
        {
            Check(source.Contains("GPUCullSystem::CreateOutputBuffers()"),
                  "R6-S1 CullOutput 必须存在统一创建入口");
            Check(source.Contains("GPUCullSystem::Shutdown()")
                  && source.Contains("auto retire_buffer")
                  && source.Contains("retire_buffer(visible_indices_buffer_")
                  && source.Contains("retire_buffer(model_batch_decision_buffer_"),
                  "R6-S1 CullOutput 必须在统一关闭路径整体退休（无逐成员入口）");
        }

        source.Clear();
        if (Check(ReadSourceFile(OS_TEXT("src/ecs/support/dynamic/DynamicMeshRenderPipeline.cpp"), source),
                  "R6-S1 DynamicMeshRenderPipeline.cpp 必须可读"))
        {
            Check(source.Contains("DynamicMeshRenderPipeline::CloseVersionUseAdmission")
                  && source.Contains("DynamicMeshRenderPipeline::ForgetVersionIdentities")
                  && source.Contains("DynamicMeshRenderPipeline::DestroyVersionResources"),
                  "R6-S1 ImmutableGeometry 版本必须整体闭入/遗忘/销毁");
            Check(source.Contains("version.position_vab")
                  && source.Contains("version.color_vab")
                  && source.Contains("version.ibo")
                  && source.Contains("version.command_buffer")
                  && source.Contains("version.task_buffer"),
                  "R6-S1 ImmutableGeometry 成员必须由版本对象共同持有");
            Check(source.Contains("DynamicMeshRenderPipeline::DeclareSharedBufferCoverage")
                  && source.Contains("DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission")
                  && source.Contains("DynamicMeshRenderPipeline::SharedBuffersUseIsRetired")
                  && source.Contains("DynamicMeshRenderPipeline::ForgetSharedBufferIdentities")
                  && source.Contains("DeclareFullCoverage(identity_l2w_->GetResourceIdentity())")
                  && source.Contains("DeclareFullCoverage(identity_l2w_index_->GetResourceIdentity())")
                  && source.Contains("DeclareFullCoverage(draw_count_buffer_->GetResourceIdentity())"),
                  "R6-S1 动态网格共享缓冲必须独立成组声明/闭入/确认/遗忘用途");
            Check(source.Contains("CloseIdentity(identity_l2w_->GetResourceIdentity())")
                  && source.Contains("CloseIdentity(identity_l2w_index_->GetResourceIdentity())")
                  && source.Contains("CloseIdentity(draw_count_buffer_->GetResourceIdentity())")
                  && source.Contains("is_empty(identity_l2w_)")
                  && source.Contains("is_empty(identity_l2w_index_)")
                  && source.Contains("is_empty(draw_count_buffer_)")
                  && source.Contains("transform_index_pool_.Shutdown(terminal_close_proof)")
                  && source.Contains("transform_index_pool_.Release()"),
                  "R6-S1 动态网格共享缓冲与变换索引范围必须按用途证据关闭并释放");
            Check(source.Contains("record_shared_use(draw_count_buffer_->GetResourceIdentity()")
                  && source.Contains("record_shared_use(identity_l2w_->GetResourceIdentity()")
                  && source.Contains("record_shared_use(identity_l2w_index_->GetResourceIdentity()")
                  && source.Contains("record->transform_binding.BindForRecord(*context_, cmd, matrix_addr, index_addr)")
                  && source.Contains("PushRootAddressesWithRawTransform"),
                  "R6-S1 动态网格每记录录制必须登记共享用途并绑定挂载矩阵范围");
            Check(source.Contains("VersionUseMode::Composite")
                  && source.Contains("version.composite = true")
                  && source.Contains("version.composite = false")
                  && source.Contains("version->composite")
                  && source.Contains("if(version_use_mode_ == VersionUseMode::Composite)"),
                  "R6-S1 逐项与复合版本用途分支必须在发布前隔离");
        }

        source.Clear();
        if (Check(ReadSourceFile(OS_TEXT("inc/hgl/ecs/support/instance/InstanceRenderPipeline.h"), source),
                  "R6-S1 InstanceRenderPipeline.h 必须可读"))
        {
            Check(source.Contains("PassRequiresMaterialRows"),
                  "R6-S1 FrameInstanceMaterialPage 材质行必须由 R5 需求门决定");
            Check(source.Contains("material_rows_slots"),
                  "R6-S1 FrameInstanceMaterialPage 必须持有帧级材质行槽");
        }

        source.Clear();
        if (Check(ReadSourceFile(OS_TEXT("src/Render/Vulkan/buffer/BufferRangePool.cpp"), source),
                  "R6-S1 BufferRangePool.cpp 必须可读"))
        {
            Check(source.Contains("range_identity = entry.identity")
                  && source.Contains("physical_identity = block->physical_identity")
                  && source.Contains("RecordResourceUse(range_identity")
                  && source.Contains("RecordResourceUse(physical_identity"),
                  "R6-S1 BufferRangePool 必须同时登记 Range 逻辑身份与 Block 物理身份");
            Check(source.Contains("CloseIdentityIfPossible(device, entry.identity)")
                  && source.Contains("CloseIdentityIfPossible(device, block->physical_identity)"),
                  "R6-S1 BufferRangePool 必须分别闭入子范围与底层 Block");
            Check(source.Contains("void BufferRangePool::Release()")
                  && source.Contains("if (Shutdown(false))")
                  && source.Contains("core_ = nullptr;"),
                  "R6-S1 BufferRangePool 关闭收敛后必须释放核心以支持重新初始化");
        }

        source.Clear();
        if (Check(ReadSourceFile(OS_TEXT("inc/hgl/render/vulkan/buffer/BufferOwner.h"), source),
                  "R6-S1 BufferOwner.h 必须可读"))
        {
            Check(source.Contains("bool BindHandle(")
                  && source.Contains("bool BindObjectHandle(")
                  && source.Contains("handle_ == handle")
                  && source.Contains("object_handle_ == handle"),
                  "R6-S1 载荷句柄/本体身份绑定必须是一次性（拒绝换绑）");
        }
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceVersionGroup: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceVersionGroup: %d 项全部通过 ===", g_passed);
    return 0;
}
