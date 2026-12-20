#pragma once

/**
 * ResourceVersionAuthority —— R6-F 管理侧真实版本身份与权限核心。
 *
 * 旧 ResourceVersionGroup::Hold/AddGroupUse 已封堵；本类只允许管理器签发的
 * 版本凭据驱动已发布不可变版本的读取登记，并提供唯一所有权、成员封存、
 * 版本代际与失效校验。它不折叠成员的实际 Vulkan 对象或地址。
 */

#include <hgl/vk/ResourceIdentity.h>
#include <hgl/vk/VKResourceUseSet.h>
#include <hgl/vk/ResourceUseIndex.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/sync/Mutex.h>

namespace hgl::vk
{
    namespace detail
    {
        struct VersionSealEntry
        {
            uint64_t owner_token = 0u;
            uint32_t kind = 0u; // 1 = member identity, 2 = version key
        };

        struct VersionSealRegistry
        {
            mutable hgl::Mutex lock;
            hgl::UnorderedMap<ResourceIdentity, VersionSealEntry, ResourceUseIndexIdentityHash> seals;

            uint32_t KindOf(const ResourceIdentity &key) const
            {
                hgl::MutexLock guard(&lock);
                const VersionSealEntry *entry = seals.GetValuePointer(key);
                return entry ? entry->kind : 0u;
            }

            bool TryAdd(const ResourceIdentity &key, const VersionSealEntry &entry)
            {
                hgl::MutexLock guard(&lock);
                if (seals.GetValuePointer(key))
                    return false;
                return seals.Add(key, entry);
            }

            void RemoveOwned(const ResourceIdentity &key, uint64_t owner_token)
            {
                hgl::MutexLock guard(&lock);
                const VersionSealEntry *entry = seals.GetValuePointer(key);
                if (entry && entry->owner_token == owner_token)
                    seals.DeleteByKey(key);
            }
        };

        inline VersionSealRegistry &GetVersionSealRegistry()
        {
            static VersionSealRegistry registry;
            return registry;
        }
    }

    /// 不可由普通调用方构造/修改的管理凭据；只能经 Authority 签发或复制。
    class ResourceVersionCredential
    {
        uint64_t token_ = 0u;
        uint32_t generation_ = 0u;
        uint32_t reserved_ = 0u;

        ResourceVersionCredential(uint64_t token, uint32_t generation)
            : token_(token), generation_(generation) {}

        friend class ResourceVersionAuthority;

    public:
        ResourceVersionCredential() = default;
        bool IsValid() const noexcept { return token_ != 0u && generation_ != 0u; }
    };

    class ResourceVersionAuthority
    {
    public:
        static constexpr uint32_t kMaxMembers = 8u;

    private:
        enum class State : uint8_t { Free, Building, Published, Closing, Reclaimed };

        struct Record
        {
            State state = State::Free;
            uint64_t token = 0u;
            uint32_t generation = 0u;
            ResourceIdentity version_key;
            ResourceIdentity members[kMaxMembers];
            uint32_t member_count = 0u;
            bool closed_recorded = false;
        };

        mutable hgl::Mutex lock_;
        hgl::ValueArray<Record> slots_;
        hgl::ValueArray<uint64_t> next_generations_;
        hgl::ValueArray<uint32_t> member_marks_;
        uint64_t version_domain_ = 0u;
        uint64_t next_token_ = 1u;
        bool fail_publish_coverage_ = false;
        bool fail_close_ = false;

        static FrameDiag MakeDiag(const FrameSubmitStatus status, const char *reason,
                                  const ResourceIdentity &identity = ResourceIdentity())
        {
            FrameDiag diag;
            diag.status = status;
            diag.reason = reason;
            diag.identity = identity.LowWord();
            return diag;
        }

        static bool IsValidCredential(const Record &record,
                                      const ResourceVersionCredential &credential) noexcept
        {
            return credential.token_ != 0u && credential.generation_ != 0u
                && record.token == credential.token_
                && record.generation == credential.generation_;
        }

        static bool MemberHasLiveUse(const ResourceUseIndex &index, const ResourceIdentity &member)
        {
            UseIndexReport report;
            const UseIndexVerdict verdict = index.Query(member, report);
            if (report.held != 0u || report.recording != 0u || report.resubmittable != 0u
             || report.live_submits != 0u || report.unproven != 0u
             || report.snapshot_ref_failed != 0u || report.coverage_lost)
                return true;
            return verdict == UseIndexVerdict::Pending || verdict == UseIndexVerdict::Unknown;
        }

        void UnsealLocked(Record &record)
        {
            detail::VersionSealRegistry &registry = detail::GetVersionSealRegistry();
            registry.RemoveOwned(record.version_key, record.token);
            for (uint32_t i = 0u; i < record.member_count; ++i)
                registry.RemoveOwned(record.members[i], record.token);
            record.member_count = 0u;
        }

    public:
        ResourceVersionAuthority()
        {
            version_domain_ = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
        }

        ~ResourceVersionAuthority()
        {
            hgl::MutexLock guard(&lock_);
            detail::VersionSealRegistry &registry = detail::GetVersionSealRegistry();
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.state != State::Free && record.token != 0u)
                    UnsealLocked(record);
            }
        }

        bool IsReady() const noexcept { return version_domain_ != 0u; }

        /// 阶段一：验证成员完整/唯一/无独立用途并封存；签发构建期凭据。
        FrameDiag BeginBuild(const ResourceIdentity *members, const uint32_t member_count,
                             ResourceUseIndex &index, ResourceVersionCredential &out_credential)
        {
            out_credential = ResourceVersionCredential();
            if (!IsReady())
                return MakeDiag(FrameSubmitStatus::Blocked, "version-domain-unavailable");
            if (!members || member_count == 0u)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-members-empty");
            if (member_count > kMaxMembers)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-members-too-many");

            for (uint32_t i = 0u; i < member_count; ++i)
            {
                const ResourceIdentityStatus status = ValidateResourceIdentity(members[i]);
                if (status != ResourceIdentityStatus::Ok)
                    return MakeDiag(FrameSubmitStatus::Invalid,
                                    GetResourceIdentityStatusName(status), members[i]);
                for (uint32_t j = 0u; j < i; ++j)
                    if (SameResourceIdentity(members[i], members[j]))
                        return MakeDiag(FrameSubmitStatus::Rejected, "version-member-duplicate", members[i]);
                if (MemberHasLiveUse(index, members[i]))
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-in-use", members[i]);
            }

            hgl::MutexLock guard(&lock_);
            detail::VersionSealRegistry &registry = detail::GetVersionSealRegistry();

            int slot = -1;
            uint32_t generation = 0u;
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.state != State::Free && record.state != State::Reclaimed)
                    continue;
                const uint64_t next = next_generations_[i];
                if (next == 0u || next > 0xffffffffull)
                    continue;
                slot = i;
                generation = static_cast<uint32_t>(next);
                break;
            }
            if (slot < 0)
            {
                try
                {
                    Record fresh;
                    slot = slots_.Add(fresh);
                    if (slot < 0)
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    next_generations_.Add(1u);
                    member_marks_.Add(0u);
                    generation = 1u;
                }
                catch (...)
                {
                    return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                }
            }

            const uint64_t token = next_token_++;
            if (token == 0u)
                return MakeDiag(FrameSubmitStatus::Blocked, "version-token-exhausted");

            const BufferObjectHandle handle = BufferObjectHandle::Make(
                version_domain_, BufferObjectHandle::SlotRef{ static_cast<uint32_t>(slot), generation });
            ResourceIdentity version_key = MakeResourceIdentity(handle);
            if (!IsUsableResourceIdentity(version_key))
                return MakeDiag(FrameSubmitStatus::Invalid, "version-identity-invalid");

            // 预检全部成员封存项；任何一个冲突都不得留下部分封存。
            for (uint32_t i = 0u; i < member_count; ++i)
            {
                if (registry.KindOf(members[i]) != 0u)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-owned", members[i]);
                if (SameResourceIdentity(members[i], version_key))
                    return MakeDiag(FrameSubmitStatus::Invalid, "version-member-self", members[i]);
            }

            bool sealed_ok = false;
            try
            {
                detail::VersionSealEntry version_entry{ token, 2u };
                if (!registry.TryAdd(version_key, version_entry))
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-key-conflict", version_key);
                sealed_ok = true;
                for (uint32_t i = 0u; i < member_count; ++i)
                {
                    detail::VersionSealEntry member_entry{ token, 1u };
                    if (!registry.TryAdd(members[i], member_entry))
                    {
                        sealed_ok = false;
                        break;
                    }
                }
            }
            catch (...)
            {
                sealed_ok = false;
            }
            if (!sealed_ok)
            {
                Record partial;
                partial.token = token;
                partial.version_key = version_key;
                partial.member_count = member_count;
                for (uint32_t i = 0u; i < member_count; ++i)
                    partial.members[i] = members[i];
                UnsealLocked(partial);
                return MakeDiag(FrameSubmitStatus::Blocked, "version-seal-alloc-failed");
            }

            Record &record = slots_[slot];
            record.state = State::Building;
            record.token = token;
            record.generation = generation;
            record.version_key = version_key;
            record.member_count = member_count;
            record.closed_recorded = false;
            for (uint32_t i = 0u; i < member_count; ++i)
                record.members[i] = members[i];
            next_generations_[slot] = static_cast<uint64_t>(generation) + 1ull;

            out_credential = ResourceVersionCredential(token, generation);
            return MakeDiag(FrameSubmitStatus::Ok, "version-building", version_key);
        }

        /// 阶段二：所有准备成功后才发布；失败不改变发布状态。
        FrameDiag Publish(const ResourceVersionCredential &credential, ResourceUseIndex &index)
        {
            hgl::MutexLock guard(&lock_);
            int slot = -1;
            for (int i = 0; i < slots_.GetCount(); ++i)
                if (slots_[i].token == credential.token_ && slots_[i].generation == credential.generation_)
                {
                    slot = i;
                    break;
                }
            if (slot < 0)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            Record &record = slots_[slot];
            if (!IsValidCredential(record, credential))
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            if (record.state != State::Building)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-building", record.version_key);

            for (uint32_t i = 0u; i < record.member_count; ++i)
                if (MemberHasLiveUse(index, record.members[i]))
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-in-use", record.members[i]);

            if (fail_publish_coverage_)
                return MakeDiag(FrameSubmitStatus::Blocked, "version-coverage-declare-failed", record.version_key);

            if (!index.DeclareFullCoverage(record.version_key))
                return MakeDiag(FrameSubmitStatus::Blocked, "version-coverage-declare-failed", record.version_key);

            record.state = State::Published;
            record.closed_recorded = false;
            return MakeDiag(FrameSubmitStatus::Ok, "version-published", record.version_key);
        }

        /// 构建失败：仅撤回临时责任与封存，不发布也不留下凭据。
        FrameDiag AbortBuild(const ResourceVersionCredential &credential)
        {
            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.token != credential.token_ || record.generation != credential.generation_)
                    continue;
                if (record.state == State::Reclaimed)
                    return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record.version_key);
                if (record.state != State::Building)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-not-building", record.version_key);
                UnsealLocked(record);
                record.state = State::Free;
                record.token = 0u;
                return MakeDiag(FrameSubmitStatus::Ok, "version-build-aborted");
            }
            return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
        }

        /// 已发布不可变版本只允许读取；写入在任何登记副作用前拒绝。
        FrameDiag AcquireRead(const ResourceVersionCredential &credential,
                              ResourceUseSet &set, ResourceLease &out_lease)
        {
            out_lease.Clear();
            if (credential.token_ == 0u || credential.generation_ == 0u)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-forged");

            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.token != credential.token_ || record.generation != credential.generation_)
                    continue;
                if (record.state == State::Reclaimed)
                    return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-expired", record.version_key);
                if (record.state != State::Published)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-not-published", record.version_key);
                return set.AddAuthorizedVersionUse(record.version_key, ResourceUsage::Read, out_lease);
            }
            return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-expired");
        }

        FrameDiag AcquireUse(const ResourceVersionCredential &credential, ResourceUseSet &set,
                             const ResourceUsage usage, ResourceLease &out_lease)
        {
            if (usage != ResourceUsage::Read)
            {
                out_lease.Clear();
                return MakeDiag(FrameSubmitStatus::Rejected, "version-write-forbidden");
            }
            return AcquireRead(credential, set, out_lease);
        }

        /// 关闭新访问：闭入失败保留 Closing 状态并可重试；已关闭后新用途一律拒绝。
        FrameDiag BeginRetire(const ResourceVersionCredential &credential, ResourceUseIndex &index)
        {
            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.token != credential.token_ || record.generation != credential.generation_)
                    continue;
                if (record.state == State::Reclaimed)
                    return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record.version_key);
                if (record.state == State::Closing && record.closed_recorded)
                    return MakeDiag(FrameSubmitStatus::Already, "version-already-closing", record.version_key);
                if (record.state != State::Published && record.state != State::Closing)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-not-published", record.version_key);
                record.state = State::Closing;
                record.closed_recorded = !fail_close_ && index.CloseIdentity(record.version_key);
                if (!record.closed_recorded)
                    return MakeDiag(FrameSubmitStatus::Blocked, "version-close-not-recorded", record.version_key);
                return MakeDiag(FrameSubmitStatus::Ok, "version-closing", record.version_key);
            }
            return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
        }

        /// 证据收敛才 Forget/解封/回收；重复调用幂等；未收敛保守保留。
        FrameDiag TryReclaim(const ResourceVersionCredential &credential, ResourceUseIndex &index)
        {
            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.token != credential.token_ || record.generation != credential.generation_)
                    continue;
                if (record.state == State::Reclaimed)
                    return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record.version_key);
                if (record.state != State::Closing)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-not-closing", record.version_key);
                if (!record.closed_recorded)
                {
                    record.closed_recorded = !fail_close_ && index.CloseIdentity(record.version_key);
                    if (!record.closed_recorded)
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-close-not-recorded", record.version_key);
                }

                UseIndexReport report;
                const UseIndexVerdict verdict = index.Query(record.version_key, report);
                const bool converged = (verdict == UseIndexVerdict::Empty || verdict == UseIndexVerdict::Complete)
                    && report.fully_covered && !report.coverage_lost
                    && report.held == 0u && report.recording == 0u && report.resubmittable == 0u
                    && report.live_submits == 0u && report.unproven == 0u
                    && report.snapshot_ref_failed == 0u;
                if (!converged)
                    return MakeDiag(FrameSubmitStatus::Blocked, "version-use-not-converged", record.version_key);

                index.Forget(record.version_key);
                UnsealLocked(record);
                record.state = State::Reclaimed;
                record.closed_recorded = false;
                return MakeDiag(FrameSubmitStatus::Ok, "version-reclaimed", record.version_key);
            }
            return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
        }

        bool IsMemberSealed(const ResourceIdentity &member) const
        {
            return detail::GetVersionSealRegistry().KindOf(member) != 0u;
        }

        uint32_t GetLiveVersionCount() const
        {
            hgl::MutexLock guard(&lock_);
            uint32_t count = 0u;
            for (int i = 0; i < slots_.GetCount(); ++i)
                if (slots_[i].state != State::Free && slots_[i].state != State::Reclaimed)
                    ++count;
            return count;
        }

        /// 测试钩子：读取签发槽位/代际，或让某槽下一次代际到达耗尽边界。
        bool GetSlotForTesting(const ResourceVersionCredential &credential, uint32_t &out_slot,
                               uint32_t &out_generation) const
        {
            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
                if (slots_[i].token == credential.token_ && slots_[i].generation == credential.generation_)
                {
                    out_slot = static_cast<uint32_t>(i);
                    out_generation = slots_[i].generation;
                    return true;
                }
            return false;
        }

        bool SetNextGenerationForTesting(const uint32_t slot, const uint64_t next_generation)
        {
            hgl::MutexLock guard(&lock_);
            if (slot >= static_cast<uint32_t>(slots_.GetCount()))
                return false;
            if (slots_[slot].state != State::Free && slots_[slot].state != State::Reclaimed)
                return false;
            next_generations_[slot] = next_generation;
            return true;
        }

        void SetPublishCoverageFailureForTesting(const bool on) { hgl::MutexLock guard(&lock_); fail_publish_coverage_ = on; }
        void SetCloseFailureForTesting(const bool on) { hgl::MutexLock guard(&lock_); fail_close_ = on; }

        /// 仅用于设备终态仲裁（quiesce/device-lost 已证明）下的整体回收；
        /// 普通关闭不得调用，必须走 TryReclaim 的证据收敛检查。
        FrameDiag ForceReclaimForTerminalClose(const ResourceVersionCredential &credential,
                                               ResourceUseIndex &index)
        {
            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
            {
                Record &record = slots_[i];
                if (record.token != credential.token_ || record.generation != credential.generation_)
                    continue;
                if (record.state == State::Reclaimed)
                    return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record.version_key);
                if (record.state == State::Free || record.state == State::Building)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-not-published", record.version_key);
                index.CloseIdentity(record.version_key);
                index.Forget(record.version_key);
                UnsealLocked(record);
                record.state = State::Reclaimed;
                record.closed_recorded = false;
                return MakeDiag(FrameSubmitStatus::Ok, "version-terminal-reclaimed", record.version_key);
            }
            return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
        }

        /// 仅用于测试核对版本键是否按槽位代际生成；拿到键本身不等于授权。
        bool GetVersionIdentityForTesting(const ResourceVersionCredential &credential,
                                          ResourceIdentity &out_key) const
        {
            hgl::MutexLock guard(&lock_);
            for (int i = 0; i < slots_.GetCount(); ++i)
                if (slots_[i].token == credential.token_ && slots_[i].generation == credential.generation_)
                {
                    out_key = slots_[i].version_key;
                    return true;
                }
            return false;
        }
    };
}//namespace hgl::vk