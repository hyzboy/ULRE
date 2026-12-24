#pragma once

/**
 * ResourceVersionAuthority —— R6-F 管理侧真实版本身份与权限核心。
 *
 * 旧 ResourceVersionGroup::Hold/AddGroupUse 已封堵；本类只允许管理器签发的
 * 版本凭据驱动已发布不可变版本的读取登记，并提供唯一所有权、成员封存、
 * 版本代际与失效校验。它不折叠成员的实际 Vulkan 对象或地址。
 */

#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/sync/Mutex.h>
#include <hgl/sync/Atomic.h>

namespace hgl::vulkan
{
    namespace detail
    {
        struct VersionSealEntry
        {
            uint64_t authority_id = 0u;
            uint64_t owner_token = 0u;
            uint32_t kind = 0u; // 1 = member identity, 2 = version key
        };

        struct VersionSealRegistry
        {
            /// 所有会改变成员封存、普通用途登记及 Authority 生命周期的操作共享此门，
            /// 用于把“检查无用途 → 封存”和“检查封存 → 登记”合并为同一线性化顺序。
            mutable hgl::Mutex linearization;
            mutable hgl::Mutex lock;
            hgl::UnorderedMap<ResourceIdentity, VersionSealEntry, ResourceUseIndexIdentityHash> seals;
            hgl::UnorderedMap<ResourceIdentity, uint32_t, ResourceUseIndexIdentityHash> active_uses;

            uint32_t KindOf(const ResourceIdentity &key) const
            {
                hgl::MutexLock guard(&lock);
                const VersionSealEntry *entry = seals.GetValuePointerByKey(key);
                return entry ? entry->kind : 0u;
            }

            bool TryAdd(const ResourceIdentity &key, const VersionSealEntry &entry)
            {
                hgl::MutexLock guard(&lock);
                if (seals.GetValuePointerByKey(key))
                    return false;
                return seals.Add(key, entry);
            }

            void RemoveOwned(const ResourceIdentity &key, uint64_t authority_id, uint64_t owner_token)
            {
                hgl::MutexLock guard(&lock);
                const VersionSealEntry *entry = seals.GetValuePointerByKey(key);
                if (entry && entry->authority_id == authority_id && entry->owner_token == owner_token)
                    seals.DeleteByKey(key);
            }

            bool HasActiveUse(const ResourceIdentity &key) const
            {
                hgl::MutexLock guard(&lock);
                const uint32_t *count = active_uses.GetValuePointerByKey(key);
                return count && *count != 0u;
            }

            bool TryAddActiveUse(const ResourceIdentity &key)
            {
                hgl::MutexLock guard(&lock);
                uint32_t *count = active_uses.GetValuePointerByKey(key);
                if (count)
                {
                    ++(*count);
                    return true;
                }
                try
                {
                    return active_uses.Add(key, 1u);
                }
                catch (...)
                {
                    return false;
                }
            }

            void RemoveActiveUse(const ResourceIdentity &key)
            {
                hgl::MutexLock guard(&lock);
                uint32_t *count = active_uses.GetValuePointerByKey(key);
                if (!count)
                    return;
                if (*count > 1u)
                    --(*count);
                else
                    active_uses.DeleteByKey(key);
            }
        };

        inline VersionSealRegistry &GetVersionSealRegistry()
        {
            static VersionSealRegistry registry;
            return registry;
        }

        inline hgl::atom<uint64_t> &GetVersionAuthorityIdSequence()
        {
            static hgl::atom<uint64_t> sequence{1u};
            return sequence;
        }
    }

    /// 不可由普通调用方构造/修改的管理凭据；只能经 Authority 签发或复制。
    class ResourceVersionCredential
    {
        uint64_t authority_id_ = 0u;
        uint64_t token_ = 0u;
        uint32_t generation_ = 0u;
        uint32_t reserved_ = 0u;

        ResourceVersionCredential(uint64_t authority_id, uint64_t token, uint32_t generation)
            : authority_id_(authority_id), token_(token), generation_(generation) {}

        friend class ResourceVersionAuthority;

    public:
        ResourceVersionCredential() = default;
        bool IsValid() const noexcept
        {
            return authority_id_ != 0u && token_ != 0u && generation_ != 0u;
        }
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
            ResourceUseIndex *bound_index = nullptr;
        };

        mutable hgl::Mutex lock_;
        hgl::ValueArray<Record> slots_;
        hgl::ValueArray<uint64_t> next_generations_;
        hgl::ValueArray<uint32_t> member_marks_;
        uint64_t authority_id_ = 0u;
        uint64_t version_domain_ = 0u;
        uint64_t next_token_ = 1u;
        bool fail_publish_coverage_ = false;
        bool fail_close_ = false;
        uint32_t fail_slot_alloc_stage_ = 0u;
        uint32_t fail_member_seal_index_ = 0xffffffffu;

        static FrameDiag MakeDiag(const FrameSubmitStatus status, const char *reason,
                                  const ResourceIdentity &identity = ResourceIdentity())
        {
            FrameDiag diag;
            diag.status = status;
            diag.reason = reason;
            diag.identity = identity.LowWord();
            return diag;
        }

        bool IsThisAuthorityCredential(const ResourceVersionCredential &credential) const noexcept
        {
            return credential.authority_id_ != 0u && credential.authority_id_ == authority_id_
                && credential.token_ != 0u && credential.generation_ != 0u;
        }

        static bool IsValidCredential(const Record &record,
                                      const ResourceVersionCredential &credential) noexcept
        {
            return credential.token_ != 0u && credential.generation_ != 0u
                && record.token == credential.token_
                && record.generation == credential.generation_;
        }

        bool MemberHasLiveUse(const ResourceUseIndex &index, const ResourceIdentity &member) const
        {
            if (detail::GetVersionSealRegistry().HasActiveUse(member))
                return true;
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
            registry.RemoveOwned(record.version_key, authority_id_, record.token);
            for (uint32_t i = 0u; i < record.member_count; ++i)
                registry.RemoveOwned(record.members[i], authority_id_, record.token);
            record.member_count = 0u;
        }

        Record *FindRecordLocked(const ResourceVersionCredential &credential)
        {
            if (!IsThisAuthorityCredential(credential))
                return nullptr;
            for (int i = 0; i < slots_.GetCount(); ++i)
                if (slots_[i].token == credential.token_ && slots_[i].generation == credential.generation_)
                    return &slots_[i];
            return nullptr;
        }

        const Record *FindRecordLocked(const ResourceVersionCredential &credential) const
        {
            if (!IsThisAuthorityCredential(credential))
                return nullptr;
            for (int i = 0; i < slots_.GetCount(); ++i)
                if (slots_[i].token == credential.token_ && slots_[i].generation == credential.generation_)
                    return &slots_[i];
            return nullptr;
        }

    public:
        ResourceVersionAuthority()
        {
            authority_id_ = detail::GetVersionAuthorityIdSequence().fetch_add(1u);
            if (authority_id_ == 0u)
                authority_id_ = detail::GetVersionAuthorityIdSequence().fetch_add(1u);
            version_domain_ = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
        }

        ~ResourceVersionAuthority()
        {
            // 析构不得替活跃版本解封：未收敛的成员/版本键保持封存（fail-closed），
            // 即使 Authority 对象已经离开作用域也不能让旧身份重新准入。
        }

        bool IsReady() const noexcept { return authority_id_ != 0u && version_domain_ != 0u; }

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
            }

            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            detail::VersionSealRegistry &registry = detail::GetVersionSealRegistry();

            if (slots_.GetCount() != next_generations_.GetCount()
             || slots_.GetCount() != member_marks_.GetCount())
                return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-state-corrupt");

            for (uint32_t i = 0u; i < member_count; ++i)
            {
                if (registry.KindOf(members[i]) != 0u)
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-owned", members[i]);
                if (index.IsIdentityClosed(members[i]))
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-closed", members[i]);
                if (MemberHasLiveUse(index, members[i]))
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-in-use", members[i]);
            }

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
            bool allocated_new_slot = false;
            if (slot < 0)
            {
                const int old_count = slots_.GetCount();
                try
                {
                    if (fail_slot_alloc_stage_ == 1u)
                    {
                        fail_slot_alloc_stage_ = 0u;
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    }
                    slots_.Reserve(old_count + 1);
                    next_generations_.Reserve(old_count + 1);
                    member_marks_.Reserve(old_count + 1);

                    Record fresh;
                    slot = slots_.Add(fresh);
                    if (slot < 0)
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    if (fail_slot_alloc_stage_ == 2u)
                    {
                        fail_slot_alloc_stage_ = 0u;
                        slots_.Delete(slot);
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    }
                    if (next_generations_.Add(1u) < 0)
                    {
                        slots_.Delete(slot);
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    }
                    if (fail_slot_alloc_stage_ == 3u)
                    {
                        fail_slot_alloc_stage_ = 0u;
                        next_generations_.Delete(old_count);
                        slots_.Delete(slot);
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    }
                    if (member_marks_.Add(0u) < 0)
                    {
                        next_generations_.Delete(old_count);
                        slots_.Delete(slot);
                        return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                    }
                    generation = 1u;
                    allocated_new_slot = true;
                }
                catch (...)
                {
                    if (slots_.GetCount() > old_count)
                        slots_.Delete(old_count);
                    if (next_generations_.GetCount() > old_count)
                        next_generations_.Delete(old_count);
                    if (member_marks_.GetCount() > old_count)
                        member_marks_.Delete(old_count);
                    return MakeDiag(FrameSubmitStatus::Blocked, "version-slot-alloc-failed");
                }
            }

            const auto discard_new_slot = [&]()
            {
                if (!allocated_new_slot || slot < 0)
                    return;
                if (member_marks_.GetCount() > slot)
                    member_marks_.Delete(slot);
                if (next_generations_.GetCount() > slot)
                    next_generations_.Delete(slot);
                if (slots_.GetCount() > slot)
                    slots_.Delete(slot);
                allocated_new_slot = false;
            };

            if (next_token_ == 0u)
            {
                discard_new_slot();
                return MakeDiag(FrameSubmitStatus::Blocked, "version-token-exhausted");
            }
            const uint64_t token = next_token_++;

            const BufferObjectHandle handle = BufferObjectHandle::Make(
                version_domain_, BufferObjectHandle::SlotRef{ static_cast<uint32_t>(slot), generation });
            ResourceIdentity version_key = MakeResourceIdentity(handle);
            if (!IsUsableResourceIdentity(version_key))
            {
                discard_new_slot();
                return MakeDiag(FrameSubmitStatus::Invalid, "version-identity-invalid");
            }

            // 预检全部成员封存项；任何一个冲突都不得留下部分封存。
            for (uint32_t i = 0u; i < member_count; ++i)
            {
                if (registry.KindOf(members[i]) != 0u)
                {
                    discard_new_slot();
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-owned", members[i]);
                }
                if (SameResourceIdentity(members[i], version_key))
                {
                    discard_new_slot();
                    return MakeDiag(FrameSubmitStatus::Invalid, "version-member-self", members[i]);
                }
            }
            if (registry.KindOf(version_key) != 0u)
            {
                discard_new_slot();
                return MakeDiag(FrameSubmitStatus::Rejected, "version-key-conflict", version_key);
            }

            bool sealed_ok = false;
            uint32_t sealed_members = 0u;
            bool version_sealed = false;
            try
            {
                detail::VersionSealEntry version_entry{ authority_id_, token, 2u };
                if (registry.TryAdd(version_key, version_entry))
                {
                    version_sealed = true;
                    sealed_ok = true;
                    for (uint32_t i = 0u; i < member_count; ++i)
                    {
                        if (fail_member_seal_index_ == i)
                        {
                            fail_member_seal_index_ = 0xffffffffu;
                            sealed_ok = false;
                            break;
                        }
                        detail::VersionSealEntry member_entry{ authority_id_, token, 1u };
                        if (!registry.TryAdd(members[i], member_entry))
                        {
                            sealed_ok = false;
                            break;
                        }
                        ++sealed_members;
                    }
                }
            }
            catch (...)
            {
                sealed_ok = false;
            }
            if (!sealed_ok)
            {
                if (version_sealed)
                    registry.RemoveOwned(version_key, authority_id_, token);
                for (uint32_t i = 0u; i < sealed_members; ++i)
                    registry.RemoveOwned(members[i], authority_id_, token);
                discard_new_slot();
                return MakeDiag(FrameSubmitStatus::Blocked, "version-seal-alloc-failed");
            }

            // 与公共 CloseIdentity 竞争复核：CloseIdentity 在 index.lock 内检查封存表，
            // 此处封存后在同一 index.lock 内检查 closed 位，二者互斥，必有一个失败。
            for (uint32_t i = 0u; i < member_count; ++i)
            {
                if (index.IsIdentityClosed(members[i]))
                {
                    registry.RemoveOwned(version_key, authority_id_, token);
                    for (uint32_t j = 0u; j < member_count; ++j)
                        registry.RemoveOwned(members[j], authority_id_, token);
                    discard_new_slot();
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-closed", members[i]);
                }
            }

            Record &record = slots_[slot];
            record.state = State::Building;
            record.token = token;
            record.generation = generation;
            record.version_key = version_key;
            record.member_count = member_count;
            record.closed_recorded = false;
            record.bound_index = &index;
            for (uint32_t i = 0u; i < member_count; ++i)
                record.members[i] = members[i];
            member_marks_[slot] = 0u;
            next_generations_[slot] = static_cast<uint64_t>(generation) + 1ull;

            out_credential = ResourceVersionCredential(authority_id_, token, generation);
            return MakeDiag(FrameSubmitStatus::Ok, "version-building", version_key);
        }

        /// 阶段二：所有准备成功后才发布；失败不改变发布状态。
        FrameDiag Publish(const ResourceVersionCredential &credential, ResourceUseIndex &index)
        {
            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            Record *record = FindRecordLocked(credential);
            if (!record)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            if (record->state == State::Reclaimed)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-expired", record->version_key);
            if (record->state != State::Building)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-building", record->version_key);
            if (record->bound_index != &index)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-index-mismatch", record->version_key);

            for (uint32_t i = 0u; i < record->member_count; ++i)
                if (MemberHasLiveUse(index, record->members[i]))
                    return MakeDiag(FrameSubmitStatus::Rejected, "version-member-in-use", record->members[i]);

            if (fail_publish_coverage_)
                return MakeDiag(FrameSubmitStatus::Blocked, "version-coverage-declare-failed", record->version_key);

            if (!index.DeclareFullCoverageAuthorized(record->version_key))
                return MakeDiag(FrameSubmitStatus::Blocked, "version-coverage-declare-failed", record->version_key);

            record->state = State::Published;
            record->closed_recorded = false;
            return MakeDiag(FrameSubmitStatus::Ok, "version-published", record->version_key);
        }

        /// 构建失败：仅撤回临时责任与封存，不发布也不留下凭据。
        FrameDiag AbortBuild(const ResourceVersionCredential &credential)
        {
            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            Record *record = FindRecordLocked(credential);
            if (!record)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            if (record->state == State::Reclaimed)
                return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record->version_key);
            if (record->state != State::Building)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-building", record->version_key);
            UnsealLocked(*record);
            record->state = State::Free;
            record->token = 0u;
            record->generation = 0u;
            record->version_key = ResourceIdentity();
            record->closed_recorded = false;
            record->bound_index = nullptr;
            return MakeDiag(FrameSubmitStatus::Ok, "version-build-aborted");
        }

        /// 已发布不可变版本只允许读取；写入在任何登记副作用前拒绝。
        FrameDiag AcquireRead(const ResourceVersionCredential &credential,
                              ResourceUseSet &set, ResourceLease &out_lease)
        {
            out_lease.Clear();
            if (credential.authority_id_ == 0u || credential.token_ == 0u || credential.generation_ == 0u)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-forged");

            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            if (credential.authority_id_ != authority_id_)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-wrong-authority");

            Record *record = FindRecordLocked(credential);
            if (!record)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-expired");
            if (record->state == State::Reclaimed)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-expired", record->version_key);
            if (record->state != State::Published)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-published", record->version_key);
            if (!record->bound_index || set.GetUseIndex() != record->bound_index)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-index-not-bound", record->version_key);
            return set.AddAuthorizedVersionUse(record->version_key, ResourceUsage::Read, out_lease);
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
            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            Record *record = FindRecordLocked(credential);
            if (!record)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            if (record->state == State::Reclaimed)
                return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record->version_key);
            if (record->state == State::Closing && record->closed_recorded)
                return MakeDiag(FrameSubmitStatus::Already, "version-already-closing", record->version_key);
            if (record->state != State::Published && record->state != State::Closing)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-published", record->version_key);
            if (record->bound_index != &index)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-index-mismatch", record->version_key);

            record->state = State::Closing;
            if (!record->closed_recorded && !fail_close_)
                record->closed_recorded = index.CloseIdentityAuthorized(record->version_key);
            if (!record->closed_recorded)
                return MakeDiag(FrameSubmitStatus::Blocked, "version-close-not-recorded", record->version_key);
            return MakeDiag(FrameSubmitStatus::Ok, "version-closing", record->version_key);
        }

        /// 证据收敛才 Forget/解封/回收；重复调用幂等；未收敛保守保留。
        FrameDiag TryReclaim(const ResourceVersionCredential &credential, ResourceUseIndex &index)
        {
            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            Record *record = FindRecordLocked(credential);
            if (!record)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            if (record->state == State::Reclaimed)
                return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record->version_key);
            if (record->state != State::Closing)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-closing", record->version_key);
            if (record->bound_index != &index)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-index-mismatch", record->version_key);

            if (!record->closed_recorded)
            {
                if (!fail_close_)
                    record->closed_recorded = index.CloseIdentityAuthorized(record->version_key);
                if (!record->closed_recorded)
                    return MakeDiag(FrameSubmitStatus::Blocked, "version-close-not-recorded", record->version_key);
            }

            UseIndexReport report;
            const UseIndexVerdict verdict = index.Query(record->version_key, report);
            const bool converged = (verdict == UseIndexVerdict::Empty || verdict == UseIndexVerdict::Complete)
                && report.fully_covered && !report.coverage_lost
                && report.held == 0u && report.recording == 0u && report.resubmittable == 0u
                && report.live_submits == 0u && report.unproven == 0u
                && report.snapshot_ref_failed == 0u;
            if (!converged)
                return MakeDiag(FrameSubmitStatus::Blocked, "version-use-not-converged", record->version_key);
            if (!index.ForgetAuthorized(record->version_key))
                return MakeDiag(FrameSubmitStatus::Blocked, "version-forget-not-completed", record->version_key);

            UnsealLocked(*record);
            record->state = State::Reclaimed;
            record->closed_recorded = false;
            record->bound_index = nullptr;
            return MakeDiag(FrameSubmitStatus::Ok, "version-reclaimed", record->version_key);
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
            if (!IsThisAuthorityCredential(credential))
                return false;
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
        void SetSlotAllocationFailureForTesting(const uint32_t stage) { hgl::MutexLock guard(&lock_); fail_slot_alloc_stage_ = stage; }
        void SetMemberSealFailureForTesting(const uint32_t member_index) { hgl::MutexLock guard(&lock_); fail_member_seal_index_ = member_index; }

        /// 仅用于设备终态仲裁（quiesce/device-lost 已证明）下的整体回收；
        /// 普通关闭不得调用，必须走 TryReclaim 的证据收敛检查。
        FrameDiag ForceReclaimForTerminalClose(const ResourceVersionCredential &credential,
                                               ResourceUseIndex &index)
        {
            return ForceReclaimForTerminalClose(credential, index, false);
        }

        FrameDiag ForceReclaimForTerminalClose(const ResourceVersionCredential &credential,
                                               ResourceUseIndex &index, const bool terminal_proof)
        {
            hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
            hgl::MutexLock guard(&lock_);
            if (!terminal_proof)
                return MakeDiag(FrameSubmitStatus::Blocked, "version-terminal-proof-required");
            Record *record = FindRecordLocked(credential);
            if (!record)
                return MakeDiag(FrameSubmitStatus::Invalid, "version-credential-invalid");
            if (record->state == State::Reclaimed)
                return MakeDiag(FrameSubmitStatus::Already, "version-already-reclaimed", record->version_key);
            if (record->state == State::Free || record->state == State::Building)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-not-published", record->version_key);
            if (record->bound_index != &index)
                return MakeDiag(FrameSubmitStatus::Rejected, "version-index-mismatch", record->version_key);

            if (!record->closed_recorded)
            {
                if (!fail_close_)
                    record->closed_recorded = index.CloseIdentityAuthorized(record->version_key);
                if (!record->closed_recorded)
                    return MakeDiag(FrameSubmitStatus::Blocked, "version-close-not-recorded", record->version_key);
                record->state = State::Closing;
            }
            if (!index.ForgetAuthorized(record->version_key))
                return MakeDiag(FrameSubmitStatus::Blocked, "version-forget-not-completed", record->version_key);
            UnsealLocked(*record);
            record->state = State::Reclaimed;
            record->closed_recorded = false;
            record->bound_index = nullptr;
            return MakeDiag(FrameSubmitStatus::Ok, "version-terminal-reclaimed", record->version_key);
        }

        /// 仅用于测试核对版本键是否按槽位代际生成；拿到键本身不等于授权。
        bool GetVersionIdentityForTesting(const ResourceVersionCredential &credential,
                                          ResourceIdentity &out_key) const
        {
            hgl::MutexLock guard(&lock_);
            const Record *record = FindRecordLocked(credential);
            if (!record)
                return false;
            out_key = record->version_key;
            return true;
        }
    };
}//namespace hgl::vulkan
