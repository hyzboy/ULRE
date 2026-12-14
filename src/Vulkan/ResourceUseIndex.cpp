#include<hgl/vk/ResourceUseIndex.h>
#include<hgl/vk/VKResourceUseSet.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk
{
    ResourceUseIndex::ResourceUseIndex(const int capacity, const int closed_capacity)
        : capacity_limit(capacity > 0 ? capacity : kDefaultCapacity),
          closed_limit(closed_capacity > 0 ? closed_capacity : kClosedLimit)
    {
    }

    int ResourceUseIndex::FindEntry(const ResourceUseSet *set, const ResourceIdentity &key) const noexcept
    {
        for (int i = 0; i < entries.GetCount(); ++i)
        {
            if (entries[i].set == set && entries[i].key == key)
                return i;
        }

        return -1;
    }

    int ResourceUseIndex::FindCoverage(const ResourceIdentity &key) const noexcept
    {
        for (int i = 0; i < coverage.GetCount(); ++i)
        {
            if (coverage[i].key == key)
                return i;
        }

        return -1;
    }

    int ResourceUseIndex::FindUnproven(const ResourceIdentity &key) const noexcept
    {
        for (int i = 0; i < unproven.GetCount(); ++i)
        {
            if (unproven[i].key == key)
                return i;
        }

        return -1;
    }

    int ResourceUseIndex::FindClosed(const ResourceIdentity &key) const noexcept
    {
        for (int i = 0; i < closed.GetCount(); ++i)
        {
            if (closed[i].key == key)
                return i;
        }

        return -1;
    }

    bool ResourceUseIndex::CloseIdentity(const ResourceIdentity &key)
    {
        if (!IsUsableResourceIdentity(key))
            return false;

        hgl::MutexLock guard(&lock);

        if (FindClosed(key) >= 0)
            return true;

        if (closed.GetCount() >= closed_limit)
        {
            // 记不住「哪个身份已闭入」⇒ 只能拒绝这次关闭。绝不能置全局位：
            // 那会让无关身份的新用途也被判已关闭，一次容量不足即停摆整条管线。
            ++stats.closed_overflow;
            return false;
        }

        try
        {
            closed.Reserve(closed.GetCount() + 1);

            Closed entry;
            entry.key = key;
            closed.Add(entry);
        }
        catch (...)
        {
            ++stats.closed_overflow;
            return false;
        }

        stats.closed_identities = static_cast<uint64>(closed.GetCount());
        return true;
    }

    bool ResourceUseIndex::ReopenIdentity(const ResourceIdentity &key)
    {
        hgl::MutexLock guard(&lock);

        const int index = FindClosed(key);

        if (index < 0)
            return true;    // 未关闭：目标状态已满足

        // 已有人登记了该身份的用途 ⇒ 这份关闭已经产生了可观察后果，撤销会让
        // 「已登记但被要求放弃」的用途失去唯一解释，保持关闭（保守）。
        for (int i = 0; i < entries.GetCount(); ++i)
            if (entries[i].key == key)
                return false;

        closed.Delete(index, 1);
        stats.closed_identities = static_cast<uint64>(closed.GetCount());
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

    void ResourceUseIndex::DropSetRef(const ResourceUseSet *set) const noexcept
    {
        hgl::MutexLock guard(&lock);
        RemoveSetRefLocked(set);

        // refs 归零的条目不再有用。保留它会让 `set_refs` 随进程寿命无界增长
        // （每见过一个集合就留一项）。删除后下一次查询按需重新登记。
        const int index = FindSetRef(set);

        if (index >= 0 && set_refs[index].refs == 0)
            set_refs.Delete(index, 1);
    }

    void ResourceUseIndex::MarkUnprovenLocked(const ResourceIdentity &key) noexcept
    {
        if (FindUnproven(key) >= 0)
            return;

        if (static_cast<int>(unproven.GetCount()) >= kUnprovenLimit)
        {
            // 连漏账键都记不住 ⇒ 无法判断哪个身份不完整，只能对所有身份保守。
            coverage_incomplete = true;
            return;
        }

        try
        {
            unproven.Reserve(unproven.GetCount() + 1);

            Unproven entry;
            entry.key = key;
            unproven.Add(entry);
        }
        catch (...)
        {
            coverage_incomplete = true;
        }
    }

    bool ResourceUseIndex::Register(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                                    bool *out_closed, const bool mark_unproven)
    {
        if (out_closed)
            *out_closed = false;

        if (!set || !IsUsableResourceIdentity(key))
        {
            ++stats.rejected_capacity;
            return false;
        }

        hgl::MutexLock guard(&lock);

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

        if (static_cast<int>(entries.GetCount()) >= capacity_limit)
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

            entries.Reserve(entries.GetCount() + 1);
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
            entries.Add(entry);
        }
        catch (...)
        {
            if (mark_unproven)
                MarkUnprovenLocked(key);
            ++stats.rejected_capacity;
            return false;
        }

        ++stats.registered;
        stats.live_entries = static_cast<uint32>(entries.GetCount());

        if (is_closed)
            ++stats.closed_registrations;

        return true;
    }

    void ResourceUseIndex::UnregisterSet(const ResourceUseSet *set)
    {
        if (!set)
            return;

        hgl::MutexLock guard(&lock);

        for (int i = entries.GetCount() - 1; i >= 0; --i)
        {
            if (entries[i].set != set)
                continue;

            entries.Delete(i, 1);
            ++stats.unregistered;
        }

        stats.live_entries = static_cast<uint32>(entries.GetCount());
    }

    void ResourceUseIndex::Unregister(const ResourceUseSet *set, const ResourceIdentity &key)
    {
        if (!set)
            return;

        hgl::MutexLock guard(&lock);

        const int index = FindEntry(set, key);

        if (index < 0)
            return;

        entries.Delete(index, 1);
        ++stats.unregistered;
        stats.live_entries = static_cast<uint32>(entries.GetCount());
    }

    void ResourceUseIndex::DetachSetAndWait(const ResourceUseSet *set)
    {
        if (!set)
            return;

        hgl::MutexLock guard(&lock);

        for (int i = entries.GetCount() - 1; i >= 0; --i)
        {
            if (entries[i].set != set)
                continue;

            entries.Delete(i, 1);
            ++stats.unregistered;
        }

        stats.live_entries = static_cast<uint32>(entries.GetCount());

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
        if (!IsUsableResourceIdentity(key))
            return false;

        hgl::MutexLock guard(&lock);

        if (FindCoverage(key) >= 0)
            return true;

        // 该身份已经漏账，再声明「全部用途都登记」自相矛盾：拒绝，保持保守。
        if (FindUnproven(key) >= 0)
            return false;

        if (static_cast<int>(coverage.GetCount()) >= kCoverageLimit)
            return false;

        try
        {
            coverage.Reserve(coverage.GetCount() + 1);

            Coverage entry;
            entry.key = key;
            coverage.Add(entry);
        }
        catch (...)
        {
            return false;
        }

        stats.coverage_entries = static_cast<uint32>(coverage.GetCount());
        return true;
    }

    bool ResourceUseIndex::IsFullCoverage(const ResourceIdentity &key) const noexcept
    {
        hgl::MutexLock guard(&lock);
        return FindCoverage(key) >= 0;
    }

    void ResourceUseIndex::Forget(const ResourceIdentity &key)
    {
        hgl::MutexLock guard(&lock);

        // 身份「已死」的前提是没有任何集合仍登记该用途。若还有登记项，说明
        // 某个命令单元仍持有它：此时抹掉登记 + 覆盖会让退休侧看到 Unindexed，
        // 从而在静默下放行一个仍被引用的资源。这里直接放弃回收（保守）。
        for (int i = 0; i < entries.GetCount(); ++i)
        {
            if (entries[i].key == key)
                return;
        }

        const int cov = FindCoverage(key);

        if (cov >= 0)
            coverage.Delete(cov, 1);

        for (int i = unproven.GetCount() - 1; i >= 0; --i)
        {
            if (unproven[i].key == key)
                unproven.Delete(i, 1);
        }

        // 身份已死：闭入标记一并回收。否则闭入表只增不减，累计到上限会置
        // `closed_overflow`，届时所有身份的新用途都被判「已关闭」，整条管线停摆。
        const int cls = FindClosed(key);

        if (cls >= 0)
            closed.Delete(cls, 1);

        stats.live_entries   = static_cast<uint32>(entries.GetCount());
        stats.coverage_entries = static_cast<uint32>(coverage.GetCount());
        stats.unproven_entries = static_cast<uint32>(unproven.GetCount());
        stats.closed_identities = static_cast<uint64>(closed.GetCount());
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

        ResourceUseSet *snapshot[kSnapshotLimit];
        int snapshot_count = 0;
        int total_matched   = 0;

        {
            hgl::MutexLock guard(&lock);

            ++stats.queries;

            out.fully_covered = FindCoverage(key) >= 0;

            // 漏账（登记失败）或漏账键表本身溢出 ⇒ 该身份的覆盖不完整。
            // 声明过完整覆盖也不能把「没记上」当成「没有用途」。
            if (coverage_incomplete || FindUnproven(key) >= 0)
            {
                out.coverage_lost = true;
                ++stats.coverage_lost_queries;
                ++stats.unknown_queries;
                out.verdict = UseIndexVerdict::Unknown;
                return out.verdict;
            }

            bool ref_failed = false;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (!(entries[i].key == key))
                    continue;

                ++total_matched;

                if (snapshot_count < kSnapshotLimit)
                {
                    // 引用在锁内取得：集合析构会先摘登记、再等这些引用归零，
                    // 因此释放索引锁后解引用快照是安全的。
                    if (!AddSetRefLocked(entries[i].set))
                    {
                        ref_failed = true;
                        break;
                    }

                    snapshot[snapshot_count++] = entries[i].set;
                }
            }

            if (ref_failed || total_matched > kSnapshotLimit)
            {
                for (int i = 0; i < snapshot_count; ++i)
                    RemoveSetRefLocked(snapshot[i]);

                ++stats.overflow_queries;
                ++stats.unknown_queries;
                out.indexed_sets      = static_cast<uint32>(total_matched);
                out.snapshot_overflow = static_cast<uint32>(total_matched - snapshot_count);
                out.verdict           = UseIndexVerdict::Unknown;
                return out.verdict;
            }
        }

        out.indexed_sets = static_cast<uint32>(total_matched);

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

        ResourceUseSet *snapshot[kSnapshotLimit];
        int snapshot_count = 0;
        int total_matched  = 0;

        {
            hgl::MutexLock guard(&lock);

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (!(entries[i].key == key))
                    continue;

                ++total_matched;

                if (snapshot_count >= kSnapshotLimit)
                    continue;

                if (!AddSetRefLocked(entries[i].set))
                    continue;

                snapshot[snapshot_count++] = entries[i].set;
            }
        }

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

        if (total_matched > snapshot_count)
        {
            out += " (+";
            out += AnsiString::numberOf(total_matched - snapshot_count);
            out += " truncated)";
        }
    }

    ResourceUseIndex::Stats ResourceUseIndex::GetStats() const
    {
        hgl::MutexLock guard(&lock);
        Stats snapshot = stats;
        snapshot.live_entries     = static_cast<uint32>(entries.GetCount());
        snapshot.capacity         = static_cast<uint32>(capacity_limit);
        snapshot.coverage_entries = static_cast<uint32>(coverage.GetCount());
        snapshot.unproven_entries = static_cast<uint32>(unproven.GetCount());
        return snapshot;
    }

    uint32 ResourceUseIndex::EntryCount() const
    {
        hgl::MutexLock guard(&lock);
        return static_cast<uint32>(entries.GetCount());
    }

    uint32 ResourceUseIndex::ClosedCount() const
    {
        hgl::MutexLock guard(&lock);
        return static_cast<uint32>(closed.GetCount());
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
}//namespace hgl::vk
