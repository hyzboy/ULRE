#pragma once

/**
 * ResourceVersionGroup —— 同生共退资源版本组的登记契约（R6）。
 *
 * 适用范围仅限已被证明「同生共退」的资源组：
 *   · CullOutput                 GPUCullSystem::CreateOutputBuffers 一次性创建、
 *                                DestroyOutputBuffers/关闭路径整体退休；
 *   · ImmutableGeometry          DynamicMeshRenderPipeline::Version 持有顶点/索引/
 *                                命令/任务缓冲，整个版本一次性关闭与销毁；
 *   · FrameInstanceMaterialPage  InstanceRenderPipeline 帧级实例/材质行页按帧绑定
 *                                代际共同发布与退休（R5 仅按需生成/登记材质行）。
 *
 * 成员不可独立释放/换绑的证明由两条生产机制共同承担：
 *   1. `ResourceUseSet::AddGroupUse`：组持有只登记组键，成员进入组保护表；
 *      活动持有期间成员独立 `ReleaseUse` 被 `group-held` 拒绝；
 *   2. 载荷一次性绑定：`BufferOwner::BindHandle` / `BindObjectHandle` 对换值
 *      重绑直接拒绝（BO-17 / BO-22），成员不会在组持有期间指向另一份分配。
 *
 * 不满足这两条的资源必须继续逐项 `AddUse`，不得合组。
 */

#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>

namespace hgl::render::vulkan
{
    enum class VersionGroupKind : uint8
    {
        CullOutput = 0,
        ImmutableGeometry,
        FrameInstanceMaterialPage,
    };

    struct VersionGroupContract
    {
        VersionGroupKind kind;
        const char *name;
        bool same_lifetime;
        bool members_independently_releasable;
        bool members_independently_rebindable;
        bool members_overwritable_while_held;
        const char *proof;
    };

    inline const VersionGroupContract &GetVersionGroupContract(const VersionGroupKind kind) noexcept
    {
        static const VersionGroupContract contracts[] =
        {
            {
                VersionGroupKind::CullOutput,
                "CullOutput",
                true, false, false, false,
                "GPUCullSystem::CreateOutputBuffers registers every cull output together; "
                "Shutdown() retires the whole set via one retire_buffer loop (no per-member release/rebind API).",
            },
            {
                VersionGroupKind::ImmutableGeometry,
                "ImmutableGeometry",
                true, false, false, false,
                "DynamicMeshRenderPipeline::Version owns position/color/ibo/command/task buffers; "
                "CloseVersionUseAdmission/ForgetVersionIdentities/DestroyVersionResources iterate all members.",
            },
            {
                VersionGroupKind::FrameInstanceMaterialPage,
                "FrameInstanceMaterialPage",
                true, false, false, false,
                "InstanceRenderPipeline publishes per-pass instance/material row pages under one "
                "frame binding generation; R5 PassRequiresMaterialRows gates generation/registration, "
                "and page buffers are replaced/retired as a frame source unit.",
            },
        };

        static const VersionGroupContract fallback =
        {
            VersionGroupKind::CullOutput, "Unknown", false, true, true, true,
            "unknown version group kind",
        };

        const uint32 index = static_cast<uint32>(kind);
        if (index < sizeof(contracts) / sizeof(contracts[0]))
            return contracts[index];
        return fallback;
    }

    inline const char *GetVersionGroupKindName(const VersionGroupKind kind) noexcept
    {
        return GetVersionGroupContract(kind).name;
    }

    struct VersionGroupMemberDesc
    {
        ResourceIdentity identity;
        const char *role = "";
    };

    struct VersionGroupRole
    {
        char text[48] = {};
    };

    /**
     * 密封后的版本组清单与持有入口。
     *
     * 清单一旦 `Seal` 即不可变：成员集合与身份不能修改/换绑。合并持有只登记组键，
     * 成员身份仅用于阻止独立释放，因此 N 个成员只占 1 个用途槽和 1 条索引登记。
     */
    class ResourceVersionGroup
    {
        VersionGroupKind kind_ = VersionGroupKind::CullOutput;
        ResourceIdentity group_identity_;
        AnsiString label_;
        hgl::ValueArray<ResourceIdentity> member_identities_;
        hgl::ValueArray<VersionGroupRole> member_roles_;
        bool sealed_ = false;

    public:
        explicit ResourceVersionGroup(const VersionGroupKind kind = VersionGroupKind::CullOutput)
            : kind_(kind) {}

        bool Seal(const ResourceIdentity &group_identity,
                  const char *label,
                  const VersionGroupMemberDesc *members,
                  const uint32_t member_count)
        {
            if (sealed_)
                return false;
            if (!IsUsableResourceIdentity(group_identity)
             || !members || member_count == 0u)
                return false;

            for (uint32_t i = 0u; i < member_count; ++i)
            {
                const ResourceIdentity &identity = members[i].identity;
                if (!IsUsableResourceIdentity(identity)
                 || SameResourceIdentity(identity, group_identity))
                    return false;
                for (uint32_t j = 0u; j < i; ++j)
                    if (SameResourceIdentity(members[j].identity, identity))
                        return false;
            }

            try
            {
                member_identities_.Clear();
                member_roles_.Clear();
                member_identities_.Reserve(static_cast<int>(member_count));
                member_roles_.Reserve(static_cast<int>(member_count));

                for (uint32_t i = 0u; i < member_count; ++i)
                {
                    VersionGroupRole role;
                    const char *src = members[i].role ? members[i].role : "";
                    size_t n = 0u;
                    while (src[n] && n + 1u < sizeof(role.text))
                    {
                        role.text[n] = src[n];
                        ++n;
                    }
                    role.text[n] = 0;

                    if (member_identities_.Add(members[i].identity) < 0
                     || member_roles_.Add(role) < 0)
                    {
                        member_identities_.Clear();
                        member_roles_.Clear();
                        return false;
                    }
                }
            }
            catch (...)
            {
                member_identities_.Clear();
                member_roles_.Clear();
                return false;
            }

            group_identity_ = group_identity;
            label_ = label ? label : "";
            sealed_ = true;
            return true;
        }

        bool IsSealed() const noexcept { return sealed_; }
        VersionGroupKind GetKind() const noexcept { return kind_; }
        const VersionGroupContract &GetContract() const noexcept { return GetVersionGroupContract(kind_); }
        const ResourceIdentity &GetGroupIdentity() const noexcept { return group_identity_; }
        const AnsiString &GetLabel() const noexcept { return label_; }
        uint32_t GetMemberCount() const noexcept { return static_cast<uint32>(member_identities_.GetCount()); }

        bool GetMember(const uint32_t index, ResourceIdentity &out_identity, AnsiString &out_role) const
        {
            if (index >= static_cast<uint32>(member_identities_.GetCount()))
                return false;
            out_identity = member_identities_[static_cast<int>(index)];
            out_role = member_roles_[static_cast<int>(index)].text;
            return true;
        }

        bool ContainsMember(const ResourceIdentity &identity) const noexcept
        {
            if (!IsUsableResourceIdentity(identity))
                return false;
            for (int i = 0; i < member_identities_.GetCount(); ++i)
                if (SameResourceIdentity(member_identities_[i], identity))
                    return true;
            return false;
        }

        /// 合组持有：只登记组键，成员进入用途集合的组保护表。
        ///
        /// R6-F1 起此旧入口仅保留用于兼容调用编译：未经认证器签发凭据的
        /// 组清单一律由 AddGroupUse 在任何副作用前拒绝（version-group-unauthenticated）。
        FrameDiag Hold(ResourceUseSet &set, const ResourceUsage usage, ResourceLease &out_lease) const
        {
            if (!sealed_)
            {
                out_lease.Clear();
                FrameDiag diag;
                diag.status = FrameSubmitStatus::Invalid;
                diag.reason = "version-group-not-sealed";
                return diag;
            }

            return set.AddGroupUse(group_identity_, usage,
                                   member_identities_.GetData(),
                                   static_cast<uint32>(member_identities_.GetCount()),
                                   out_lease);
        }

        /// 成员独立释放是否被活动组持有阻止（成员身份与当前组保护表双条件）。
        bool IsMemberReleaseBlocked(const ResourceUseSet &set,
                                    const ResourceIdentity &member) const
        {
            return sealed_ && ContainsMember(member) && set.IsGroupHeldMember(member);
        }

        /// 成员是否允许换绑：组持有期间一律拒绝。
        bool CanRebindMember(const ResourceUseSet &set,
                             const ResourceIdentity &member) const
        {
            return sealed_ && ContainsMember(member) && !set.IsGroupHeldMember(member);
        }
    };
}//namespace hgl::render::vulkan
