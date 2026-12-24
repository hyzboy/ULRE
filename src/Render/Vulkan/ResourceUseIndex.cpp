#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/ResourceVersionAuthority.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::vulkan
{
    ResourceUseIndex::ResourceUseIndex(const int capacity, const int closed_capacity)
        : capacity_limit(capacity > 0 ? capacity : kDefaultCapacity),
          closed_limit(closed_capacity > 0 ? closed_capacity : kClosedLimit)
    {
    }

    int ResourceUseIndex::FindEntry(const ResourceUseSet *set, const ResourceIdentity &key) const noexcept
    {
        const IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (!record)
            return -1;

        for (int i = 0; i < record->holders.GetCount(); ++i)
        {
            if (record->holders[i].set == set)
                return i;
        }
        return -1;
    }

    int ResourceUseIndex::FindCoverage(const ResourceIdentity &key) const noexcept
    {
        const IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (record && record->coverage)
            return 0;
        return -1;
    }

    int ResourceUseIndex::FindUnproven(const ResourceIdentity &key) const noexcept
    {
        const IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (record && record->unproven)
            return 0;
        return -1;
    }

    int ResourceUseIndex::FindClosed(const ResourceIdentity &key) const noexcept
    {
        const IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (record && record->closed)
            return 0;
        return -1;
    }

    bool ResourceUseIndex::CloseIdentity(const ResourceIdentity &key)
    {
        // 不拿全局 linearization 门（AddUse 的测试屏障期间会死锁）。在 index.lock
        // 内检查封存状态：BeginBuild 封存完成后会在此锁下复核 IsIdentityClosed，
        // 二者在 index.lock 上互斥，因此不存在“先查未闭入、后封存”的竞态。
        // 锁序：index.lock → seals.lock（VersionSealRegistry 不反向获取 index.lock）。
        return CloseIdentityInternal(key, true);
    }

    bool ResourceUseIndex::CloseIdentityAuthorized(const ResourceIdentity &key)
    {
        if (detail::GetVersionSealRegistry().KindOf(key) != 2u)
            return false;
        return CloseIdentityInternal(key, false);
    }

    bool ResourceUseIndex::CloseIdentityInternal(const ResourceIdentity &key, const bool reject_sealed)
    {
        if (!IsUsableResourceIdentity(key))
            return false;

        hgl::MutexLock guard(&lock);

        if (reject_sealed && detail::GetVersionSealRegistry().KindOf(key) != 0u)
            return false;

        if (FindClosed(key) >= 0)
            return true;

        if (closed_limit > 0 && closed_entries >= static_cast<uint32>(closed_limit))
        {
            // 记不住「哪个身份已闭入」⇒ 只能拒绝这次关闭。绝不能置全局位：
            // 那会让无关身份的新用途也被判已关闭，一次容量不足即停摆整条管线。
            ++stats.closed_overflow;
            return false;
        }

        try
        {
            // 交给容器自然几何增长；逐次 Reserve(count+1) 会在大规模登记时触发近二次重排。
            IdentityRecord &record = identities[key];
            if (!record.closed)
            {
                record.closed = true;
                ++closed_entries;
            }
        }
        catch (...)
        {
            ++stats.closed_overflow;
            return false;
        }

        stats.closed_identities = static_cast<uint64>(closed_entries);
        return true;
    }

    bool ResourceUseIndex::ReopenIdentity(const ResourceIdentity &key)
    {
        hgl::MutexLock guard(&lock);

        if (detail::GetVersionSealRegistry().KindOf(key) != 0u)
            return false;

        const int index = FindClosed(key);

        if (index < 0)
            return true;    // 未关闭：目标状态已满足

        IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (!record)
            return true;

        if (record->holders.GetCount() > 0)
            return false;

        record->closed = false;
        if (closed_entries > 0)
            --closed_entries;

        if (record->holders.GetCount() == 0 && !record->coverage && !record->unproven)
            identities.DeleteByKey(key);

        stats.closed_identities = static_cast<uint64>(closed_entries);
        return true;
    }

    bool ResourceUseIndex::IsIdentityClosed(const ResourceIdentity &key) const noexcept
    {
        hgl::MutexLock guard(&lock);

        return FindClosed(key) >= 0;
    }
    int ResourceUseIndex::FindSetRef(const ResourceUseSet *set) const noexcept
    {
        if (!set)
            return -1;

        for (int i = 0; i < set_refs.GetCount(); ++i)
        {
            if (set_refs[i].set == set)
                return i;
        }

        return -1;
    }

    bool ResourceUseIndex::AddSetRefLocked(const ResourceUseSet *set) const noexcept
    {
        if (!set)
            return false;

        const int index = FindSetRef(set);

        if (index >= 0)
        {
            ++set_refs[index].refs;
            return true;
        }

        if ((inject_query_snapshot_fault & kQuerySnapshotFaultSecondSetRef) &&
            set_refs.GetCount() > 0)
            return false;

        try
        {
            set_refs.Reserve(set_refs.GetCount() + 1);

            SetRef ref;
            ref.set  = set;
            ref.refs = 1;

            if (set_refs.Add(ref) < 0)
                return false;
        }
        catch (...)
        {
            return false;
        }

        return true;
    }

    void ResourceUseIndex::RemoveSetRefLocked(const ResourceUseSet *set) const noexcept
    {
        const int index = FindSetRef(set);

        if (index < 0)
            return;

        if (set_refs[index].refs > 0)
            --set_refs[index].refs;

        if (set_refs[index].refs == 0)
            ref_cond.Broadcast();
    }

    void ResourceUseIndex::DropSetRefLocked(const ResourceUseSet *set) const noexcept
    {
        RemoveSetRefLocked(set);

        // refs 归零的条目不再有用。保留它会让 `set_refs` 随进程寿命无界增长
        // （每见过一个集合就留一项）。删除后下一次查询按需重新登记。
        const int index = FindSetRef(set);

        if (index >= 0 && set_refs[index].refs == 0)
            set_refs.Delete(index, 1);
    }

    void ResourceUseIndex::DropSetRef(const ResourceUseSet *set) const noexcept
    {
        hgl::MutexLock guard(&lock);
        DropSetRefLocked(set);
    }

    void ResourceUseIndex::MarkUnprovenLocked(const ResourceIdentity &key) noexcept
    {
        if (FindUnproven(key) >= 0)
            return;

        try
        {
            IdentityRecord &record = identities[key];
            if (!record.unproven)
            {
                record.unproven = true;
                ++unproven_entries;
            }
        }
        catch (...)
        {
            coverage_incomplete = true;
        }
    }

    bool ResourceUseIndex::Register(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                                    bool *out_closed, const bool mark_unproven)
    {
        hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
        const bool sealed_rejection = detail::GetVersionSealRegistry().KindOf(key) != 0u;
        return RegisterInternal(set, key, slot_epoch, out_closed, mark_unproven, sealed_rejection);
    }

    bool ResourceUseIndex::RegisterAdmitted(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                                            bool *out_closed, bool mark_unproven)
    {
        const bool sealed_rejection = detail::GetVersionSealRegistry().KindOf(key) != 0u;
        return RegisterInternal(set, key, slot_epoch, out_closed, mark_unproven, sealed_rejection);
    }

    bool ResourceUseIndex::RegisterAuthorizedVersion(ResourceUseSet *set, const ResourceIdentity &key,
                                                     const uint32 slot_epoch, bool *out_closed, bool mark_unproven)
    {
        const bool sealed_rejection = detail::GetVersionSealRegistry().KindOf(key) != 2u;
        return RegisterInternal(set, key, slot_epoch, out_closed, mark_unproven, sealed_rejection);
    }

    bool ResourceUseIndex::RegisterInternal(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                                            bool *out_closed, const bool mark_unproven,
                                            const bool sealed_rejection)
    {
        if (out_closed)
            *out_closed = false;

        hgl::MutexLock guard(&lock);
        ++stats.register_calls;

        if (sealed_rejection)
        {
            ++stats.rejected_sealed;
            return false;
        }

        if (!set || !IsUsableResourceIdentity(key))
        {
            ++stats.rejected_invalid;
            return false;
        }

        // 闭入与登记共用这把锁 ⇒ 二者的先后唯一。闭入后**仍然登记**条目：丢弃会
        // 变成漏账（`unproven` ⇒ 永久 Unknown），而登记后由调用方放弃命令才是
        // 失败安全方向——即使调用方不理会返回值，这笔用途也还在账上。
        const bool is_closed = FindClosed(key) >= 0;

        if (out_closed && is_closed)
            *out_closed = true;

        if (FindEntry(set, key) >= 0)
        {
            ++stats.deduplicated;
            return true;
        }

        if (capacity_limit > 0 && live_entries >= static_cast<uint32>(capacity_limit))
        {
            // 登记失败 ≠ 没有用途：把这个身份永久标成「覆盖不完整」，
            // 否则已声明完整覆盖时会被误判成 Empty/Complete。
            if (mark_unproven)
                MarkUnprovenLocked(key);
            ++stats.rejected_capacity;
            return false;
        }

        try
        {
            // 测试注入：与真实分配失败走同一 catch 分支（容量耗尽不经过这里）。
            if (inject_allocation_failure)
                throw 0;

            // 只确保身份记录存在；map/ValueArray 自行几何扩容，避免每次登记全表重排。
            identities[key];
        }
        catch (...)
        {
            if (mark_unproven)
                MarkUnprovenLocked(key);
            ++stats.rejected_capacity;
            return false;
        }

        Entry entry;
        entry.key        = key;
        entry.set        = set;
        entry.slot_epoch = slot_epoch;

        try
        {
            IdentityRecord *const record = identities.GetValuePointerByKey(key);
            if (!record)
                throw 0;
            record->holders.Add(entry);
        }
        catch (...)
        {
            if (mark_unproven)
                MarkUnprovenLocked(key);

            IdentityRecord *const record = identities.GetValuePointerByKey(key);
            if (record && record->holders.GetCount() == 0 &&
                !record->closed && !record->coverage && !record->unproven)
                identities.DeleteByKey(key);

            ++stats.rejected_capacity;
            return false;
        }

        ++stats.registered;
        ++live_entries;
        stats.live_entries = live_entries;

        if (is_closed)
            ++stats.closed_registrations;

        return true;
    }

    void ResourceUseIndex::UnregisterSet(const ResourceUseSet *set)
    {
        if (!set)
            return;

        hgl::MutexLock guard(&lock);

        hgl::ValueArray<ResourceIdentity> keys;
        identities.GetKeyArray(keys);

        for (int k = 0; k < keys.GetCount(); ++k)
        {
            IdentityRecord *const record = identities.GetValuePointerByKey(keys[k]);
            if (!record)
                continue;

            for (int i = record->holders.GetCount() - 1; i >= 0; --i)
            {
                if (record->holders[i].set != set)
                    continue;

                record->holders.Delete(i, 1);
                if (live_entries > 0)
                    --live_entries;
                ++stats.unregistered;
            }

            if (record->holders.GetCount() == 0 && !record->closed && !record->coverage && !record->unproven)
                identities.DeleteByKey(keys[k]);
        }

        stats.live_entries = live_entries;
    }

    void ResourceUseIndex::Unregister(const ResourceUseSet *set, const ResourceIdentity &key)
    {
        if (!set)
            return;

        hgl::MutexLock guard(&lock);

        IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (!record)
            return;

        const int index = FindEntry(set, key);
        if (index < 0)
            return;

        record->holders.Delete(index, 1);
        if (live_entries > 0)
            --live_entries;
        ++stats.unregistered;

        if (record->holders.GetCount() == 0 && !record->closed && !record->coverage && !record->unproven)
            identities.DeleteByKey(key);

        stats.live_entries = live_entries;
    }

    void ResourceUseIndex::DetachSetAndWait(const ResourceUseSet *set)
    {
        if (!set)
            return;

        hgl::MutexLock guard(&lock);

        hgl::ValueArray<ResourceIdentity> keys;
        identities.GetKeyArray(keys);

        for (int k = 0; k < keys.GetCount(); ++k)
        {
            IdentityRecord *const record = identities.GetValuePointerByKey(keys[k]);
            if (!record)
                continue;

            for (int i = record->holders.GetCount() - 1; i >= 0; --i)
            {
                if (record->holders[i].set != set)
                    continue;

                record->holders.Delete(i, 1);
                if (live_entries > 0)
                    --live_entries;
                ++stats.unregistered;
            }

            if (record->holders.GetCount() == 0 && !record->closed && !record->coverage && !record->unproven)
                identities.DeleteByKey(keys[k]);
        }

        stats.live_entries = live_entries;

        // 等待所有在飞查询退出。查询释放引用时会通知；等待期间本锁被原子释放。
        for (;;)
        {
            const int index = FindSetRef(set);

            if (index < 0 || set_refs[index].refs == 0)
                break;

            ref_cond.Wait(&lock);
        }

        const int index = FindSetRef(set);

        if (index >= 0)
            set_refs.Delete(index, 1);
    }

    bool ResourceUseIndex::DeclareFullCoverage(const ResourceIdentity &key)
    {
        hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
        if (detail::GetVersionSealRegistry().KindOf(key) != 0u)
            return false;
        return DeclareFullCoverageInternal(key);
    }

    bool ResourceUseIndex::DeclareFullCoverageAuthorized(const ResourceIdentity &key)
    {
        if (detail::GetVersionSealRegistry().KindOf(key) != 2u)
            return false;
        return DeclareFullCoverageInternal(key);
    }

    bool ResourceUseIndex::DeclareFullCoverageInternal(const ResourceIdentity &key)
    {
        if (!IsUsableResourceIdentity(key))
            return false;

        hgl::MutexLock guard(&lock);

        if (FindCoverage(key) >= 0)
            return true;

        // 该身份已经漏账，再声明「全部用途都登记」自相矛盾：拒绝，保持保守。
        if (FindUnproven(key) >= 0)
            return false;

        try
        {
            IdentityRecord &record = identities[key];
            if (!record.coverage)
            {
                record.coverage = true;
                ++coverage_entries;
            }
        }
        catch (...)
        {
            return false;
        }

        stats.coverage_entries = coverage_entries;
        return true;
    }

    bool ResourceUseIndex::IsFullCoverage(const ResourceIdentity &key) const noexcept
    {
        hgl::MutexLock guard(&lock);
        return FindCoverage(key) >= 0;
    }

    void ResourceUseIndex::Forget(const ResourceIdentity &key)
    {
        hgl::MutexLock gate(&detail::GetVersionSealRegistry().linearization);
        const bool sealed_rejection = detail::GetVersionSealRegistry().KindOf(key) != 0u;
        ForgetInternal(key, sealed_rejection);
    }

    bool ResourceUseIndex::ForgetAuthorized(const ResourceIdentity &key)
    {
        const bool sealed_rejection = detail::GetVersionSealRegistry().KindOf(key) != 2u;
        return ForgetInternal(key, sealed_rejection);
    }

    bool ResourceUseIndex::ForgetInternal(const ResourceIdentity &key, const bool sealed_rejection)
    {
        hgl::MutexLock guard(&lock);
        ++stats.forget_calls;

        if (sealed_rejection)
        {
            ++stats.rejected_sealed;
            return false;
        }

        // 身份「已死」的前提是没有任何集合仍登记该用途。若还有登记项，说明
        // 某个命令单元仍持有它：此时抹掉登记 + 覆盖会让退休侧看到 Unindexed，
        // 从而在静默下放行一个仍被引用的资源。这里直接放弃回收（保守）。
        IdentityRecord *const record = identities.GetValuePointerByKey(key);
        if (!record)
            return true;

        if (record->holders.GetCount() > 0)
            return false;

        if (record->coverage && coverage_entries > 0)
            --coverage_entries;
        if (record->unproven && unproven_entries > 0)
            --unproven_entries;
        if (record->closed && closed_entries > 0)
            --closed_entries;

        identities.DeleteByKey(key);
        ++stats.forgotten;

        stats.live_entries       = live_entries;
        stats.coverage_entries   = coverage_entries;
        stats.unproven_entries   = unproven_entries;
        stats.closed_identities  = static_cast<uint64>(closed_entries);
        return true;
    }

    UseIndexVerdict ResourceUseIndex::Query(const ResourceIdentity &key, UseIndexReport &out) const
    {
        out = UseIndexReport();

        // 整个 Query 都算「在飞」：尾部统计段仍会访问索引自身，因此集合引用归零
        // 不代表索引可析构。准入关闭后新查询一律保守返回 Unknown。
        if (!BeginQueryFlight())
        {
            out.verdict = UseIndexVerdict::Unknown;
            return out.verdict;
        }

        struct QueryFlight
        {
            const ResourceUseIndex *self;

            ~QueryFlight()
            {
                self->EndQueryFlight();
            }
        } query_flight{this};

        if (!IsUsableResourceIdentity(key))
        {
            hgl::MutexLock guard(&lock);
            ++stats.queries;
            ++stats.unknown_queries;
            out.verdict = UseIndexVerdict::Unknown;
            return out.verdict;
        }

        hgl::ValueArray<ResourceUseSet *> snapshot;
        int total_holders   = 0;
        int total_matched   = 0;

        {
            hgl::MutexLock guard(&lock);

            ++stats.queries;

            out.fully_covered = FindCoverage(key) >= 0;

            // 漏账（登记失败）或漏账记录本身无法登记（分配失败）⇒ 该身份的覆盖不完整。
            // 声明过完整覆盖也不能把「没记上」当成「没有用途」。
            if (coverage_incomplete || FindUnproven(key) >= 0)
            {
                out.coverage_lost = true;
                ++stats.coverage_lost_queries;
                ++stats.unknown_queries;
                out.verdict = UseIndexVerdict::Unknown;
                return out.verdict;
            }

            bool snapshot_ref_failed = false;

            const IdentityRecord *const record = identities.GetValuePointerByKey(key);
            if (record)
            {
                total_holders = record->holders.GetCount();

                try
                {
                    if (inject_query_snapshot_fault & kQuerySnapshotFaultReserve)
                        throw 0;

                    snapshot.Reserve(total_holders);
                }
                catch (...)
                {
                    snapshot_ref_failed = true;
                }

                if (!snapshot_ref_failed)
                {
                    for (int i = 0; i < record->holders.GetCount(); ++i)
                    {
                        ++total_matched;

                        // 引用在锁内取得：集合析构会先摘登记、再等这些引用归零，
                        // 因此释放索引锁后解引用快照是安全的。
                        if (!AddSetRefLocked(record->holders[i].set))
                        {
                            snapshot_ref_failed = true;
                            break;
                        }

                        try
                        {
                            if ((inject_query_snapshot_fault & kQuerySnapshotFaultSecondAdd) &&
                                snapshot.GetCount() > 0)
                                throw 0;

                            snapshot.Add(record->holders[i].set);
                        }
                        catch (...)
                        {
                            DropSetRefLocked(record->holders[i].set);
                            snapshot_ref_failed = true;
                            break;
                        }
                    }
                }
            }

            if (snapshot_ref_failed)
            {
                for (int i = 0; i < snapshot.GetCount(); ++i)
                    DropSetRefLocked(snapshot[i]);

                ++stats.snapshot_ref_failed_queries;
                ++stats.unknown_queries;
                out.indexed_sets        = static_cast<uint32>(total_matched);
                out.snapshot_ref_failed = static_cast<uint32>(total_holders - snapshot.GetCount());
                out.verdict             = UseIndexVerdict::Unknown;
                return out.verdict;
            }
        }

        out.indexed_sets = static_cast<uint32>(total_matched);
        const int snapshot_count = snapshot.GetCount();

        if (snapshot_count == 0)
        {
            // 「索引里没有」不等于「没有被使用」：未声明覆盖完整时无法证明。
            out.verdict = out.fully_covered ? UseIndexVerdict::Empty : UseIndexVerdict::Unindexed;

            hgl::MutexLock guard(&lock);

            if (out.verdict == UseIndexVerdict::Empty)
                ++stats.empty_queries;
            else
                ++stats.unindexed_queries;

            return out.verdict;
        }

        bool any_pending = false;
        bool any_unknown = false;

        for (int i = 0; i < snapshot_count; ++i)
        {
            UseSetUseEvidence evidence;

            if (!snapshot[i]->QueryUseEvidence(key, evidence))
            {
                any_unknown = true;
                continue;
            }

            if (evidence.frozen)
            {
                any_unknown = true;
                continue;
            }

            out.live_submits += evidence.live_submits;

            if (evidence.unproven)
            {
                ++out.unproven;
                any_unknown = true;
                continue;
            }

            if (evidence.live_submits != 0)
            {
                any_pending = true;
                continue;
            }

            // 可重提交集合：提交完成不等于「以后不会再提交」。关闭提交入口
            // 也不释放用途，因此这里仍判 Pending。
            if (evidence.accepting_submits)
            {
                ++out.resubmittable;
                any_pending = true;
                continue;
            }

            if (!evidence.present)
                continue;   // 本集合已不持有该身份，无证据可加

            if (evidence.recording)
            {
                ++out.recording;
                any_pending = true;
                continue;
            }

            // 用途槽仍然活着 ⇒ 所有者尚未 reset/discard 没收这次使用。
            // 提交全部完成、关闭提交入口都不等于没收，故仍是待处理用途。
            ++out.held;
            any_pending = true;
        }

        if (any_unknown)
            out.verdict = UseIndexVerdict::Unknown;
        else if (any_pending)
            out.verdict = UseIndexVerdict::Pending;
        else
            out.verdict = UseIndexVerdict::Unindexed;   // 全部集合已不持有：无法证明覆盖

        // 证据已取完：释放快照引用（析构方据此继续）。
        //
        // 测试同步点放在这里：这是「查询仍持有引用、但已不再读集合」的唯一窗口，
        // 也是重绑定/析构真正与查询交错的时刻。
        void (*const barrier)(void *) = query_barrier;
        void *const barrier_user      = query_barrier_user;

        if (barrier)
            barrier(barrier_user);

        for (int i = 0; i < snapshot_count; ++i)
            DropSetRef(snapshot[i]);

        // 尾部窗口：集合引用已全部归还，但本函数仍要取索引锁写统计。
        if (void (*const tail)(void *) = query_tail_barrier)
            tail(query_tail_barrier_user);

        hgl::MutexLock guard(&lock);

        switch (out.verdict)
        {
            case UseIndexVerdict::Unindexed: ++stats.unindexed_queries; break;
            case UseIndexVerdict::Empty:     ++stats.empty_queries;     break;
            case UseIndexVerdict::Pending:   ++stats.pending_queries;   break;
            case UseIndexVerdict::Complete:  ++stats.complete_queries;  break;
            case UseIndexVerdict::Unknown:   ++stats.unknown_queries;   break;
        }

        return out.verdict;
    }

    void ResourceUseIndex::DescribeHolders(const ResourceIdentity &key, AnsiString &out) const
    {
        if (!BeginQueryFlight())
        {
            out += " admission-closed";
            return;
        }

        struct QueryFlight
        {
            const ResourceUseIndex *self;

            ~QueryFlight()
            {
                self->EndQueryFlight();
            }
        } query_flight{this};

        if (!IsUsableResourceIdentity(key))
        {
            out += " bad-identity";
            return;
        }

        hgl::ValueArray<ResourceUseSet *> snapshot;
        bool snapshot_ref_failed = false;

        {
            hgl::MutexLock guard(&lock);

            const IdentityRecord *const record = identities.GetValuePointerByKey(key);
            if (record)
            {
                try
                {
                    if (inject_query_snapshot_fault & kQuerySnapshotFaultReserve)
                        throw 0;

                    snapshot.Reserve(record->holders.GetCount());
                }
                catch (...)
                {
                    snapshot_ref_failed = true;
                }

                if (!snapshot_ref_failed)
                {
                    for (int i = 0; i < record->holders.GetCount(); ++i)
                    {
                        if (!AddSetRefLocked(record->holders[i].set))
                        {
                            snapshot_ref_failed = true;
                            break;
                        }

                        try
                        {
                            if ((inject_query_snapshot_fault & kQuerySnapshotFaultSecondAdd) &&
                                snapshot.GetCount() > 0)
                                throw 0;

                            snapshot.Add(record->holders[i].set);
                        }
                        catch (...)
                        {
                            DropSetRefLocked(record->holders[i].set);
                            snapshot_ref_failed = true;
                            break;
                        }
                    }
                }
            }
        }

        if (snapshot_ref_failed)
        {
            for (int i = 0; i < snapshot.GetCount(); ++i)
                DropSetRef(snapshot[i]);

            out += " snapshot-ref-failed";
            return;
        }

        const int snapshot_count = snapshot.GetCount();

        for (int i = 0; i < snapshot_count; ++i)
        {
            UseSetUseEvidence evidence;

            out += " [label=\"";
            out += snapshot[i]->GetLabel();
            out += "\" owner=";
            out += AnsiString::numberOf(snapshot[i]->GetOwner().id);
            out += "/";
            out += AnsiString::numberOf(snapshot[i]->GetOwner().generation);
            out += " state=";
            out += ResourceUseSetStateName(snapshot[i]->GetState());

            if (snapshot[i]->QueryUseEvidence(key, evidence))
            {
                out += " present=";
                out += evidence.present ? "1" : "0";
                out += " live=";
                out += AnsiString::numberOf(evidence.live_submits);
                out += " rec=";
                out += evidence.recording ? "1" : "0";
                out += " resub=";
                out += evidence.resubmittable ? "1" : "0";
                out += " acc=";
                out += evidence.accepting_submits ? "1" : "0";
                out += " frozen=";
                out += evidence.frozen ? "1" : "0";
                out += " unproven=";
                out += evidence.unproven ? "1" : "0";
            }
            else
            {
                out += " evidence-unavailable";
            }

            out += "]";
        }

        for (int i = 0; i < snapshot_count; ++i)
            DropSetRef(snapshot[i]);
    }

    ResourceUseIndex::Stats ResourceUseIndex::GetStats() const
    {
        hgl::MutexLock guard(&lock);
        Stats snapshot = stats;
        snapshot.live_entries     = live_entries;
        snapshot.capacity         = static_cast<uint32>(capacity_limit);
        snapshot.coverage_entries = coverage_entries;
        snapshot.unproven_entries = unproven_entries;
        snapshot.closed_identities = static_cast<uint64>(closed_entries);
        return snapshot;
    }

    uint32 ResourceUseIndex::EntryCount() const
    {
        hgl::MutexLock guard(&lock);
        return live_entries;
    }

    uint32 ResourceUseIndex::ClosedCount() const
    {
        hgl::MutexLock guard(&lock);
        return closed_entries;
    }

    uint32 ResourceUseIndex::SetRefCount() const
    {
        hgl::MutexLock guard(&lock);
        return static_cast<uint32>(set_refs.GetCount());
    }

    void ResourceUseIndex::SetQueryBarrierForTesting(void (*fn)(void *), void *user) const noexcept
    {
        hgl::MutexLock guard(&lock);
        query_barrier      = fn;
        query_barrier_user = user;
    }

    void ResourceUseIndex::SetQueryTailBarrierForTesting(void (*fn)(void *), void *user) const noexcept
    {
        hgl::MutexLock guard(&lock);
        query_tail_barrier      = fn;
        query_tail_barrier_user = user;
    }

    bool ResourceUseIndex::BeginQueryFlight() const noexcept
    {
        hgl::MutexLock guard(&lock);

        if (query_admission_closed)
            return false;

        ++in_flight_queries;
        return true;
    }

    void ResourceUseIndex::EndQueryFlight() const noexcept
    {
        hgl::MutexLock guard(&lock);

        if (in_flight_queries > 0)
            --in_flight_queries;

        query_drain_cond.Broadcast();
    }

    uint32 ResourceUseIndex::InFlightQueryCount() const noexcept
    {
        hgl::MutexLock guard(&lock);
        return in_flight_queries;
    }

    uint32 ResourceUseIndex::AccessCount() const noexcept
    {
        hgl::MutexLock guard(&lock);
        return access_refs;
    }

    bool ResourceUseIndex::BeginAccess() const noexcept
    {
        hgl::MutexLock guard(&lock);

        if (query_admission_closed)
            return false;

        ++access_refs;
        return true;
    }

    void ResourceUseIndex::EndAccess() const noexcept
    {
        hgl::MutexLock guard(&lock);

        if (access_refs > 0)
            --access_refs;

        if (access_refs == 0)
            query_drain_cond.Broadcast();
    }

    void ResourceUseIndex::SetBudgetClockForTesting(PreciseTime (*fn)(void *), void *user) const noexcept
    {
        budget_clock      = fn;
        budget_clock_user = user;
    }

    PreciseTime ResourceUseIndex::BudgetNow() const noexcept
    {
        // 有界等待必须用单调时钟：系统墙钟被回拨会把 deadline 推远，预算遂失去界。
        return budget_clock ? budget_clock(budget_clock_user) : GetMonotonicSec();
    }

    bool ResourceUseIndex::CloseQueryAdmissionAndWait(double timeout_sec) noexcept
    {
        hgl::MutexLock guard(&lock);

        query_admission_closed = true;

        return DrainAccessAndQueriesLocked(timeout_sec);
    }

    bool ResourceUseIndex::DrainAccessAndQueries(double timeout_sec) noexcept
    {
        hgl::MutexLock guard(&lock);

        return DrainAccessAndQueriesLocked(timeout_sec);
    }

    bool ResourceUseIndex::DrainAccessAndQueriesLocked(double timeout_sec) noexcept
    {
        // 总预算只计算一次：每次唤醒都用剩余时间，虚假唤醒不会重置预算。
        const bool bounded = timeout_sec > 0.0;
        const double deadline = bounded ? BudgetNow() + timeout_sec : 0.0;

        for (;;)
        {
            if (access_refs == 0 && in_flight_queries == 0)
                return true;

            if (!bounded)
                return false;   // 非正超时：只做一次非阻塞检查

            const double remaining = deadline - BudgetNow();

            if (remaining <= 0.0)
                return false;

            // 唤醒只表示状态可能变化；循环顶部重新检查两个计数。
            query_drain_cond.Wait(&lock, remaining);
        }
    }
}//namespace hgl::vulkan
