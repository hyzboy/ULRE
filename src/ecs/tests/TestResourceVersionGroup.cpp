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
// 仅链接 ULRE.Vulkan.UseEvidenceCore + CMCore：不建设备、不链 ECS/Vulkan 全链。

#include <hgl/vk/ResourceVersionGroup.h>
#include <hgl/vk/ResourceUseIndex.h>
#include <hgl/vk/VKResourceUseSet.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/time/Time.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;
using namespace hgl::scene;
using namespace hgl::vk;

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

    // ── R6-C1 清单密封：无效/重复/自引用/已密封均拒绝 ──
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

    // ── R6-H1/H2 活动持有阻止成员释放与换绑，清单不一致/冲突拒绝 ──
    {
        ResourceUseIndex index;
        UseSetFixture use;
        Check(use.Open(&index, 9600u, "r6-holds"), "R6-H 集合必须打开");

        GroupFixture fx(VersionGroupKind::CullOutput, 9601u, 9610u, 4u);
        Check(fx.group.Seal(fx.group_key, "cull-output", fx.descs, fx.count),
              "R6-H 组清单必须密封");

        ResourceLease member_lease;
        Check(use.set.AddUse(fx.members[2], ResourceUsage::Read, member_lease).Ok(),
              "R6-H 独立成员用途必须先建立");
        Check(use.set.GetActiveUseCount() == 1u && index.EntryCount() == 1u,
              "R6-H 初始只有成员用途");

        ResourceLease group_lease;
        const FrameDiag hold = fx.group.Hold(use.set, ResourceUsage::Write, group_lease);
        Check(hold.Ok() && group_lease.IsValid(),
              "R6-H 版本组持有必须成功");
        Check(use.set.GetActiveUseCount() == 2u
              && use.set.GetActiveGroupHoldCount() == 1u
              && index.EntryCount() == 2u,
              "R6-H 组持有必须登记独立组槽位并保留既有成员槽位");

        for (uint32 i = 0u; i < fx.count; ++i)
        {
            Check(use.set.IsGroupHeldMember(fx.members[i]),
                  "R6-H 活动组持有必须覆盖全部成员身份");
            Check(fx.group.IsMemberReleaseBlocked(use.set, fx.members[i]),
                  "R6-H 成员释放必须被活动持有阻止");
            Check(!fx.group.CanRebindMember(use.set, fx.members[i]),
                  "R6-H 成员换绑必须被活动持有阻止");
        }

        const FrameDiag release_member = use.set.ReleaseUse(member_lease);
        Check(release_member.status == FrameSubmitStatus::Rejected
              && SameText(release_member.reason, "group-held"),
              "R6-H 成员独立释放必须返回 group-held");
        ResourceUsage usage_after = ResourceUsage::Read;
        uint32 closure_after = 0u;
        Check(use.set.QueryUse(fx.members[2], usage_after, closure_after),
              "R6-H 被拒释放不得移除成员用途");
        Check(use.set.GetActiveUseCount() == 2u,
              "R6-H 被拒释放不得改变活跃用途数");

        ResourceLease duplicate_lease;
        const FrameDiag duplicate = fx.group.Hold(use.set, ResourceUsage::Write, duplicate_lease);
        Check(duplicate.status == FrameSubmitStatus::Already
              && duplicate_lease.IsValid()
              && duplicate_lease.slot == group_lease.slot
              && duplicate_lease.epoch == group_lease.epoch
              && use.set.GetActiveGroupHoldCount() == 1u,
              "R6-H 同组同清单重复持有必须幂等 Already、返回同一租约且不新增保护");

        GroupFixture mismatched(VersionGroupKind::CullOutput, 9601u, 9640u, 4u);
        Check(mismatched.group.Seal(mismatched.group_key, "mismatch", mismatched.descs, mismatched.count),
              "R6-H 不同清单组必须可密封");
        ResourceLease mismatch_lease;
        const FrameDiag mismatch = mismatched.group.Hold(use.set, ResourceUsage::Write, mismatch_lease);
        Check(mismatch.status == FrameSubmitStatus::Rejected
              && SameText(mismatch.reason, "group-members-mismatch")
              && !mismatch_lease.IsValid()
              && use.set.GetActiveGroupHoldCount() == 1u,
              "R6-H 同组键不同成员清单必须拒绝且不改状态");

        Check(use.set.ReleaseUse(group_lease).Ok(),
              "R6-H 组持有释放必须成功");
        Check(use.set.GetActiveGroupHoldCount() == 0u
              && !use.set.IsGroupHeldMember(fx.members[2])
              && fx.group.CanRebindMember(use.set, fx.members[2]),
              "R6-H 组释放后成员保护与换绑阻止必须解除");
        Check(use.set.ReleaseUse(member_lease).Ok(),
              "R6-H 组释放后成员独立释放必须恢复允许");
        Check(use.set.GetActiveUseCount() == 0u && index.EntryCount() == 0u,
              "R6-H 全部释放后不得残留用途/索引项");

        use.Discard();
    }

    // ── R6-H2 非组持有冲突与非法参数 ──
    {
        ResourceUseIndex index;
        UseSetFixture use;
        Check(use.Open(&index, 9700u, "r6-conflict"), "R6-H2 集合必须打开");

        GroupFixture fx(VersionGroupKind::FrameInstanceMaterialPage, 9701u, 9710u, 3u);
        Check(fx.group.Seal(fx.group_key, "page", fx.descs, fx.count),
              "R6-H2 组清单必须密封");

        ResourceLease direct_lease;
        Check(use.set.AddUse(fx.group_key, ResourceUsage::Read, direct_lease).Ok(),
              "R6-H2 先以普通用途持有组键必须成功");
        ResourceLease group_lease;
        const FrameDiag conflict = fx.group.Hold(use.set, ResourceUsage::Write, group_lease);
        Check(conflict.status == FrameSubmitStatus::Rejected
              && SameText(conflict.reason, "group-key-conflict")
              && !group_lease.IsValid()
              && use.set.GetActiveGroupHoldCount() == 0u,
              "R6-H2 非组持有组键不得升级为组保护");
        Check(use.set.ReleaseUse(direct_lease).Ok(), "R6-H2 普通用途释放必须成功");

        ResourceLease bad_lease;
        Check(use.set.AddGroupUse(fx.group_key, ResourceUsage::Read, nullptr, 0u, bad_lease).status
                  == FrameSubmitStatus::Invalid
              && SameText(use.set.GetLastDiag().reason, "group-members-empty")
              && !bad_lease.IsValid(),
              "R6-H2 空成员清单必须 Invalid");

        ResourceIdentity self_members[2] = { fx.members[0], fx.members[1] };
        self_members[1] = fx.group_key;
        Check(use.set.AddGroupUse(fx.group_key, ResourceUsage::Read, self_members, 2u, bad_lease).status
                  == FrameSubmitStatus::Rejected
              && SameText(use.set.GetLastDiag().reason, "group-member-self")
              && use.set.GetActiveUseCount() == 0u,
              "R6-H2 自引用成员必须拒绝");

        ResourceIdentity dup_members[2] = { fx.members[0], fx.members[0] };
        Check(use.set.AddGroupUse(fx.group_key, ResourceUsage::Read, dup_members, 2u, bad_lease).status
                  == FrameSubmitStatus::Rejected
              && SameText(use.set.GetLastDiag().reason, "group-member-duplicate")
              && use.set.GetActiveUseCount() == 0u,
              "R6-H2 重复成员必须拒绝");

        ResourceIdentity invalid_members[2] = { fx.members[0], ResourceIdentity() };
        Check(use.set.AddGroupUse(fx.group_key, ResourceUsage::Read, invalid_members, 2u, bad_lease).status
                  == FrameSubmitStatus::Invalid
              && use.set.GetActiveUseCount() == 0u,
              "R6-H2 无效成员身份必须拒绝");

        use.Discard();
    }

    // ── R6-H3 discard 清除组保护 ──
    {
        UseSetFixture use;
        Check(use.Open(nullptr, 9800u, "r6-discard"), "R6-H3 集合必须打开");
        GroupFixture fx(VersionGroupKind::ImmutableGeometry, 9801u, 9810u, 3u);
        Check(fx.group.Seal(fx.group_key, "geometry", fx.descs, fx.count),
              "R6-H3 组清单必须密封");
        ResourceLease group_lease;
        Check(fx.group.Hold(use.set, ResourceUsage::Read, group_lease).Ok(),
              "R6-H3 组持有必须成功");
        Check(use.set.GetActiveGroupHoldCount() == 1u
              && use.set.IsGroupHeldMember(fx.members[0]),
              "R6-H3 持有期间保护必须生效");
        Check(use.Discard(), "R6-H3 discard 必须成功");
        Check(use.set.GetActiveGroupHoldCount() == 0u
              && use.set.GetActiveUseCount() == 0u
              && !use.set.IsGroupHeldMember(fx.members[0]),
              "R6-H3 discard 后组保护必须随用途槽一起清除");
    }

    // ── R6-H4 组持有回收与 Secondary 合并保护（fail-closed） ─────────────
    {
        UseSetFixture use;
        Check(use.Open(nullptr, 9850u, "r6-group-reclaim"), "R6-H4 集合必须打开");
        GroupFixture fx(VersionGroupKind::CullOutput, 9851u, 9860u, 4u);
        Check(fx.group.Seal(fx.group_key, "reclaim", fx.descs, fx.count),
              "R6-H4 组清单必须密封");
        bool cycles_ok = true;
        for (uint32 i = 0u; i < 64u; ++i)
        {
            ResourceLease lease;
            cycles_ok = fx.group.Hold(use.set, ResourceUsage::Read, lease).Ok()
                && use.set.GetActiveGroupHoldCount() == 1u
                && use.set.ReleaseUse(lease).Ok()
                && use.set.GetActiveGroupHoldCount() == 0u
                && cycles_ok;
        }
        Check(cycles_ok && use.set.GetActiveUseCount() == 0u,
              "R6-H4 重复 Hold/Release 必须回收保护记录且无残留");
        ResourceLease final_lease;
        Check(fx.group.Hold(use.set, ResourceUsage::Read, final_lease).Ok()
              && use.set.IsGroupHeldMember(fx.members[3]),
              "R6-H4 多轮回收后组保护仍必须正确");
        Check(use.set.ReleaseUse(final_lease).Ok(),
              "R6-H4 最终组持有必须可释放");
        use.Discard();
    }

    {
        UseSetFixture primary, secondary;
        Check(primary.Open(nullptr, 9870u, "r6-secondary-primary"), "R6-H4 主集合必须打开");
        Check(secondary.Open(nullptr, 9871u, "r6-secondary-held"), "R6-H4 Secondary 集合必须打开");
        GroupFixture fx(VersionGroupKind::ImmutableGeometry, 9872u, 9880u, 3u);
        Check(fx.group.Seal(fx.group_key, "secondary-held", fx.descs, fx.count),
              "R6-H4 Secondary 组清单必须密封");
        ResourceLease hold_lease;
        Check(fx.group.Hold(secondary.set, ResourceUsage::Read, hold_lease).Ok(),
              "R6-H4 Secondary 组持有必须成功");
        Check(secondary.set.EndRecording().Ok(), "R6-H4 Secondary 必须收口");
        const FrameDiag merged = primary.set.ExecuteSecondary(secondary.set);
        Check(merged.status == FrameSubmitStatus::Rejected
              && SameText(merged.reason, "secondary-group-held-unsupported")
              && primary.set.GetActiveUseCount() == 0u,
              "R6-H4 含组保护的 Secondary 必须 fail-closed 拒绝合并");
        Check(secondary.set.ReleaseUse(hold_lease).Ok()
              && secondary.set.GetActiveGroupHoldCount() == 0u,
              "R6-H4 Secondary 组持有仍必须可释放");
        primary.Discard();
        secondary.Discard();
    }

    // ── R6-B1 收益数据：逐项成员登记 vs 单组键登记 ──
    {
        const uint32 kMembers = 16u;
        GroupFixture fx(VersionGroupKind::CullOutput, 9900u, 9910u, kMembers);
        Check(fx.group.Seal(fx.group_key, "benefit", fx.descs, fx.count),
              "R6-B1 收益组清单必须密封");

        uint32 ind_slots = 0u, ind_entries = 0u, ind_register_calls = 0u, ind_retire_ops = 0u;
        {
            ResourceUseIndex index;
            UseSetFixture use;
            Check(use.Open(&index, 9901u, "r6-benefit-independent"),
                  "R6-B1 逐项集合必须打开");
            ResourceLease leases[16];
            bool all_ok = true;
            for (uint32 i = 0u; i < kMembers; ++i)
                all_ok = use.set.AddUse(fx.members[i], ResourceUsage::Read, leases[i]).Ok() && all_ok;
            Check(all_ok, "R6-B1 逐项成员用途必须全部成功");
            ind_slots = use.set.GetActiveUseCount();
            ind_entries = index.EntryCount();
            ResourceUseSetReport report;
            use.set.GetReport(report);
            ind_register_calls = report.index_register_calls;

            bool coverage_ok = true;
            for (uint32 i = 0u; i < kMembers; ++i)
                coverage_ok = index.DeclareFullCoverage(fx.members[i]) && coverage_ok;
            Check(coverage_ok, "R6-B1 逐项成员覆盖声明必须成功");

            ind_retire_ops = 0u;
            for (uint32 i = 0u; i < kMembers; ++i)
            {
                ++ind_retire_ops;
                if (!index.CloseIdentity(fx.members[i]))
                    all_ok = false;
            }
            for (uint32 i = 0u; i < kMembers; ++i)
            {
                UseIndexReport qr;
                ++ind_retire_ops;
                if (index.Query(fx.members[i], qr) != UseIndexVerdict::Pending)
                    all_ok = false;
            }
            Check(all_ok, "R6-B1 逐项闭入与查询必须成功且持有期间保持 Pending");
            Check(use.Discard(), "R6-B1 逐项集合 discard 必须成功");
            bool empty_ok = true;
            for (uint32 i = 0u; i < kMembers; ++i)
            {
                UseIndexReport qr;
                ++ind_retire_ops;
                if (index.Query(fx.members[i], qr) != UseIndexVerdict::Empty || !qr.fully_covered)
                    empty_ok = false;
                index.Forget(fx.members[i]);
            }
            Check(empty_ok, "R6-B1 逐项用途收敛后查询必须为 Empty 并清理");
        }

        uint32 grp_slots = 0u, grp_entries = 0u, grp_register_calls = 0u, grp_retire_ops = 0u;
        {
            ResourceUseIndex index;
            UseSetFixture use;
            Check(use.Open(&index, 9902u, "r6-benefit-grouped"),
                  "R6-B1 合组集合必须打开");
            ResourceLease group_lease;
            Check(fx.group.Hold(use.set, ResourceUsage::Read, group_lease).Ok(),
                  "R6-B1 合组持有必须成功");
            grp_slots = use.set.GetActiveUseCount();
            grp_entries = index.EntryCount();
            ResourceUseSetReport report;
            use.set.GetReport(report);
            grp_register_calls = report.index_register_calls;

            Check(fx.group.IsMemberReleaseBlocked(use.set, fx.members[0]),
                  "R6-B1 合组持有必须阻止成员独立释放");
            Check(index.DeclareFullCoverage(fx.group_key),
                  "R6-B1 合组覆盖声明必须成功");
            ++grp_retire_ops;
            Check(index.CloseIdentity(fx.group_key), "R6-B1 合组闭入必须成功");
            UseIndexReport qr;
            ++grp_retire_ops;
            Check(index.Query(fx.group_key, qr) == UseIndexVerdict::Pending
                  && qr.fully_covered && qr.recording == 1u,
                  "R6-B1 合组持有期间组键查询必须 Pending（录制中持有者可见）");
            Check(use.Discard(), "R6-B1 合组集合 discard 必须成功");
            ++grp_retire_ops;
            Check(index.Query(fx.group_key, qr) == UseIndexVerdict::Empty
                  && qr.fully_covered && qr.held == 0u,
                  "R6-B1 合组用途收敛后组键查询必须 Empty");
            index.Forget(fx.group_key);
            Check(index.EntryCount() == 0u && index.ClosedCount() == 0u,
                  "R6-B1 合组清理后索引必须归零");
        }

        Check(ind_slots == kMembers, "R6-B1 逐项登记槽数必须等于成员数");
        Check(ind_entries == kMembers, "R6-B1 逐项登记索引项必须等于成员数");
        Check(ind_register_calls == kMembers, "R6-B1 逐项登记必须逐成员发布索引关系");
        Check(grp_slots == 1u, "R6-B1 合组登记只占一个用途槽");
        Check(grp_entries == 1u, "R6-B1 合组登记只占一条索引项");
        Check(grp_register_calls == 1u, "R6-B1 合组登记只发布一条索引关系");
        Check(grp_slots < ind_slots && grp_entries < ind_entries
              && grp_register_calls < ind_register_calls && grp_retire_ops < ind_retire_ops,
              "R6-B1 合组登记必须在槽位/索引/闭入查询操作上严格减少");

        GLogInfo(u8"[R6-BENEFIT] members=%u independent{slots=%u,entries=%u,register_calls=%u,retire_query_ops=%u} grouped{slots=%u,entries=%u,register_calls=%u,retire_query_ops=%u} slot_reduction=%u",
                 kMembers,
                 ind_slots, ind_entries, ind_register_calls, ind_retire_ops,
                 grp_slots, grp_entries, grp_register_calls, grp_retire_ops,
                 ind_slots - grp_slots);

        // CPU 成本对比（仅记录数据，不对时间做脆弱断言）。
        const uint32 kIterations = 512u;
        UseSetFixture ind_timed;
        UseSetFixture grp_timed;
        Check(ind_timed.Open(nullptr, 9950u, "r6-benefit-time-independent")
              && grp_timed.Open(nullptr, 9951u, "r6-benefit-time-grouped"),
              "R6-B1 计时集合必须打开");

        const auto run_independent = [&]()
        {
            ResourceLease leases[16];
            bool ok = true;
            for (uint32 i = 0u; i < kMembers; ++i)
                ok = ind_timed.set.AddUse(fx.members[i], ResourceUsage::Read, leases[i]).Ok() && ok;
            for (uint32 i = 0u; i < kMembers; ++i)
                ok = ind_timed.set.ReleaseUse(leases[i]).Ok() && ok;
            return ok;
        };
        const auto run_grouped = [&]()
        {
            ResourceLease lease;
            return fx.group.Hold(grp_timed.set, ResourceUsage::Read, lease).Ok()
                && grp_timed.set.ReleaseUse(lease).Ok();
        };

        bool timing_ok = true;
        for (uint32 i = 0u; i < 32u; ++i)
            timing_ok = run_independent() && run_grouped() && timing_ok;

        uint64 t0 = GetMonotonicUs();
        for (uint32 i = 0u; i < kIterations && timing_ok; ++i)
            timing_ok = run_independent() && timing_ok;
        const uint64 independent_us = GetMonotonicUs() - t0;

        t0 = GetMonotonicUs();
        for (uint32 i = 0u; i < kIterations && timing_ok; ++i)
            timing_ok = run_grouped() && timing_ok;
        const uint64 grouped_us = GetMonotonicUs() - t0;

        Check(timing_ok, "R6-B1 计时路径必须全部成功");
        Check(ind_timed.set.GetActiveUseCount() == 0u && grp_timed.set.GetActiveUseCount() == 0u
              && grp_timed.set.GetActiveGroupHoldCount() == 0u,
              "R6-B1 计时后不得残留用途或组保护");

        GLogInfo(u8"[R6-BENEFIT] timing iterations=%u members=%u independent_us=%llu grouped_us=%llu saved_us=%llu",
                 kIterations, kMembers,
                 static_cast<unsigned long long>(independent_us),
                 static_cast<unsigned long long>(grouped_us),
                 static_cast<unsigned long long>(independent_us > grouped_us
                                                 ? independent_us - grouped_us : 0u));

        ind_timed.Discard();
        grp_timed.Discard();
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
        if (Check(ReadSourceFile(OS_TEXT("src/Vulkan/buffer/BufferRangePool.cpp"), source),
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
        }

        source.Clear();
        if (Check(ReadSourceFile(OS_TEXT("inc/hgl/vk/buffer/BufferOwner.h"), source),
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
