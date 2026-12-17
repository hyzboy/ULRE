#pragma once

#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/FontSourceRegistry.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/core/ResourceDependencyGraph.h>

namespace hgl::scene
{
    FontDataSource *CreateFontSource(const Font &f);        //各平台独立提供

    /**
     * 进程级字体数据源缓存。
     *
     * 键仍是 `Font` 值结构（名称/尺寸/粗斜体/反锯齿），值是**代际句柄**：
     * - 缓存关闭后旧句柄必然解析失败，不会与同址新建的数据源混淆；
     * - 身份表是本模块的独立注册域，`CloseFontSourceCache` 可判定地关闭；
     * - 借用（`BorrowFontSource`）期间物理销毁推迟到归还。
     *
     * 历史缺口：原缓存值是裸指针、`RefAcquire` 被注释掉、整表无销毁点，
     * 等于进程级永久泄漏，也无法区分「同址重建」。
     */
    namespace
    {
        void OnFontBorrowReturned(void *);

        /// 缓存 keeper 份额的最后一份归还：只受理退休请求，不在这里泵动
        /// （泵动会在释放执行器内部重入，造成嵌套 Pump）。
        bool OnFontKeeperLastReturn(void *user, FontHandle handle);

        struct FontSourceCache
        {
            FontSourceSlotMap                    slots;
            UnorderedMap<Font,FontHandle>        index;
            bool                                 domain_bound = false;

            /// 共享使用权益：缓存保留 + 聚合体持有。份额不是完成证明、不拥有载荷。
            ResourceHolderRegistry<FontSourceTag> holders;

            static constexpr int kMaxKeeperShares = 256;
            ResourceHolderShare<FontSourceTag> keeper_shares[kMaxKeeperShares];
            FontHandle                         keeper_handles[kMaxKeeperShares];

            /// 缓存保留份额：eviction/释放时归还，最后一份归还即请求全局退休。
            bool AddKeeper(const FontHandle handle)
            {
                for (int i = 0; i < kMaxKeeperShares; ++i)
                {
                    if (keeper_shares[i].IsValid())
                        continue;

                    keeper_handles[i] = FontHandle();

                    if (holders.Acquire(handle, keeper_shares[i]) != HolderAcquireStatus::Ok)
                        return false;

                    keeper_handles[i] = handle;
                    return true;
                }

                return false;
            }

            void DropKeeper(const FontHandle handle)
            {
                for (int i = 0; i < kMaxKeeperShares; ++i)
                {
                    if (!keeper_shares[i].IsValid() || !(keeper_handles[i] == handle))
                        continue;

                    keeper_shares[i].Release();

                    // 归还被拒（交接容量/域名不符）⇒ 份额与槽位都保留，下一次重试。
                    if (!keeper_shares[i].IsValid())
                        keeper_handles[i] = FontHandle();

                    return;
                }
            }

            uint32 KeeperCount() const
            {
                uint32 count = 0;

                for (int i = 0; i < kMaxKeeperShares; ++i)
                    if (keeper_shares[i].IsValid())
                        ++count;

                return count;
            }

            /// 该身份是否仍被缓存保留（keeper 份额）。
            bool HasKeeper(const FontHandle handle) const
            {
                for (int i = 0; i < kMaxKeeperShares; ++i)
                    if (keeper_shares[i].IsValid() && keeper_handles[i] == handle)
                        return true;

                return false;
            }

            /// 缓存 keeper 之外仍被外部持有的份额数（消费者权益普查）。
            uint32 ConsumerShareCount() const
            {
                uint32 consumers = 0;

                slots.VisitAliveHandles(
                    [&](const FontHandle handle)
                    {
                        const uint32 total  = holders.Count(handle);
                        const uint32 keeper = HasKeeper(handle) ? 1u : 0u;

                        if (total > keeper)
                            consumers += total - keeper;
                    });

                return consumers;
            }

            /// 放弃全部缓存保留份额（域关闭/重建前）：此后缓存不再声称「还留着它们」。
            void ClearKeepers()
            {
                for (int i = 0; i < kMaxKeeperShares; ++i)
                {
                    if (keeper_shares[i].IsValid())
                        keeper_shares[i].Release();

                    if (!keeper_shares[i].IsValid())
                        keeper_handles[i] = FontHandle();
                }
            }

            void BindDomainOnce()
            {
                if (domain_bound)
                {
                    // 域在关闭后不会被复用：重建底层存储并绑定新域，
                    // 否则关闭一次之后本进程再也无法创建字体数据源。
                    ResourceDomainInfo info;

                    const uint64 domain = slots.GetDomain();

                    if (domain != 0 && GetResourceDomainRegistry().Query(domain, info) &&
                        info.state != ResourceDomainState::Closed)
                        return;

                    if (!slots.ResetStore())
                    {
                        MLogError(SceneFont, u8"[FontSourceCache] 重建身份域失败，字体缓存不可用");
                        return;
                    }

                    // 旧域已销毁：旧 keeper 份额不能再代表「缓存还留着它们」。
                    ClearKeepers();
                    index.Clear();
                    domain_bound = false;
                }

                slots.BindDomain(GetResourceDomainRegistry().Allocate(
                    ResourceDomainDesc::CpuOnly(ResourceKind::Font)));

                // 借用归还即触发收割，使推迟载荷无需等待后续帧。
                slots.SetBorrowReturnHook(OnFontBorrowReturned, nullptr);

                // 缓存 keeper 的最后一份归还 ⇒ 受理全局退休（不在此处泵动）。
                holders.SetLastReturnHook(&OnFontKeeperLastReturn, nullptr);

                // 与 Buffer 注册表同口径：份额的线程边界必须是可执行约束。
                // 启用后异线程析构走交接邮箱（由拥有者 DrainOrphans 收割），
                // 异线程显式归还返回 WrongThread 并保留责任 —— 两个方向都 fail-closed。
                if (!holders.EnableOwnerThreadGuard())
                    MLogWarning(SceneFont, u8"[FontSourceCache] 字体份额注册表拥有者线程守卫未能启用"
                                  u8"（重复绑定或线程不符），跨线程归还将无法区分");

                domain_bound = true;
            }

            void EraseIndexByPayload(const FontDataSource *ds)
            {
                if (!ds)
                    return;

                for (auto &kv : index)
                {
                    if (!kv.second.IsValid())
                        continue;

                    if (slots.PeekForDiagnostics(kv.second) == ds)
                    {
                        index.DeleteByKey(kv.first);
                        return;
                    }
                }
            }

            void DrainDeferred()
            {
                // 借用归还热路径只跑固定轮数；关闭/泵动入口必须继续把钩子内新增的
                // 可结算工作推进到收敛，否则“没有下一次借用”就会永久滞留。
                slots.DrainSettleableWork();

                // 入表失败的责任不会自己回来：每个收割入口先重试一次。
                slots.RetryPendingReleases();

                ValueArray<FontDataSource *> pending;
                slots.TakePendingReleased(pending);

                for (int i = 0; i < pending.GetCount(); ++i)
                {
                    EraseIndexByPayload(pending[i]);
                    delete pending[i];
                }
            }
        };

        FontSourceCache &GetFontSourceCache()
        {
            static FontSourceCache cache;
            return cache;
        }

        /**
         * 字体退休状态（阶段 B08）。
         *
         * 依赖图只用于 `ResourceRetireBook` 的身份级准入；字体当前没有跨资源依赖边，
         * 因此图内边数为 0，快照结论是“已观测且无依赖者”。
         *
         * 故意用函数内静态指针分配：缓存本身是进程级静态对象，聚合体归还
         * （`RefRelease`）可能在静态析构阶段触发泵动；栈上静态的析构顺序不可控，
         * 这里保留一个进程级对象以避免“图先死、簿后泵”的悬空。
         */
        struct FontRetireState
        {
            ResourceDependencyGraph graph;
            ResourceRetireBook<FontSourceTag> book;
            bool bound = false;

            FontRetireState()
            {
                // 绑定失败必须**传播出去**：没有寿命信标就没有准入权威，
                // 此时继续受理退休等于在没有准入关闭的情况下摘身份。
                bound = book.Bind(graph);

                if (!bound)
                    MLogError(SceneFont, u8"[FontRetire] 依赖图寿命信标绑定失败：退休受理将 fail-closed");
            }
        };

        FontRetireState &GetFontRetireState()
        {
            static FontRetireState *state = new FontRetireState();
            return *state;
        }

        /// 借用归还钩子：在**归还借用的线程**上同步执行，因此不得假设跨线程安全。
        /// 字体借用全部在 FontSource 的成员函数（所有者线程）内创建与归还；若将来
        /// 出现跨线程归还，必须改成投递请求，而不是在这里直接收割。
        void OnFontBorrowReturned(void *)
        {
            DrainFontSourceDestroy();
        }

        /**
         * 缓存 keeper 份额的最后一份归还。
         *
         * 只**受理**退休请求，不调用 `PumpFontSourceRetirement`：后者会执行
         * `ReleaseFontSource`，而该函数本身可能正处在份额归还调用栈内 —— 嵌套泵动
         * 会让执行器重入自己。真正推进仍由既有归还/帧边界/关闭路径触发。
         */
        bool OnFontKeeperLastReturn(void *, FontHandle handle)
        {
            FontRetireState &state = GetFontRetireState();

            if (!state.bound)
                return false;   // 没有准入权威 ⇒ 责任留在注册表，等泵动重试

            // 已受理（含正在执行中的那次）⇒ 本次归还只需清账，不能重复申请，
            // 否则归还会被判 HandoffDeferred，份额反而迟迟交不出去。
            if (IsFontSourceClosing(handle))
                return true;

            const RetireAcceptStatus status = state.book.Request(handle);

            return status == RetireAcceptStatus::Accepted
                || status == RetireAcceptStatus::AlreadyPending;
        }
    }//namespace

    FontHandle AcquireFontSourceHandle(const Font &f)
    {
        FontSourceCache &cache = GetFontSourceCache();

        cache.BindDomainOnce();

        FontHandle cached;

        if (cache.index.Get(f, cached))
        {
            // Closing 的身份不再作为缓存命中：新持有者必须拿到新代际，
            // 旧请求由待退休簿负责，不能靠“再命中一次”复活。
            if (cache.slots.IsAlive(cached) && !IsFontSourceClosing(cached))
                return cached;

            // 已失效的身份（被释放/域已关/正在退休）：摘掉后按 miss 重建。
            cache.index.DeleteByKey(f);
        }

        FontDataSource *source = CreateFontSource(f);

        if (!source)
        {
            // 失败绝不入缓存：缓存空值会把一次瞬时失败固化成「该字体永久不可用」。
            MLogError(SceneFont, u8"[FontSourceCache] CreateFontSource failed: size=%u", f.height);
            return FontHandle();
        }

        const FontHandle handle = cache.slots.Acquire(source);

        if (!handle.IsValid())
        {
            MLogError(SceneFont, u8"[FontSourceCache] 身份分配失败，数据源未入缓存: size=%u", f.height);
            delete source;
            return FontHandle();
        }

        if (!cache.index.Add(f, handle))
        {
            // 并发/重复登记：保留既有条目，丢弃本次新建，槽位必须交回。
            FontHandle existing;
            FontDataSource *existing_source = nullptr;

            if (cache.index.Get(f, existing))
                existing_source = cache.slots.PeekForDiagnostics(existing);

            FontDataSource *handed = nullptr;
            cache.slots.ReleaseSlot(handle, handed);

            if (handed)
                delete handed;

            return existing_source ? existing : FontHandle();
        }

        // 缓存保留份额：没有它，「缓存还留着这一项」就只是 index 里的一条记录，
        // 谁也无法据此阻止全局退休。取不到份额 ⇒ 回滚本次登记，不留半个缓存项。
        if (!cache.AddKeeper(handle))
        {
            MLogError(SceneFont, u8"[FontSourceCache] 缓存保留份额发行失败，撤销本次登记: size=%u", f.height);

            cache.index.DeleteByKey(f);

            FontDataSource *handed = nullptr;
            cache.slots.ReleaseSlot(handle, handed);

            if (handed)
                delete handed;

            return FontHandle();
        }

        return handle;
    }

    FontHandle FindFontSourceHandle(const Font &f)
    {
        FontSourceCache &cache = GetFontSourceCache();

        FontHandle handle;

        if (!cache.index.Get(f, handle))
            return FontHandle();

        if (!cache.slots.IsAlive(handle) || IsFontSourceClosing(handle))
            return FontHandle();

        return handle;
    }

    bool IsFontSourceHandleAlive(const FontHandle handle)
    {
        return handle.IsValid() && GetFontSourceCache().slots.IsAlive(handle);
    }

    FontDataSource *ResolveFontSourceForDiagnostics(const FontHandle handle)
    {
        if (!handle.IsValid())
            return nullptr;

        return GetFontSourceCache().slots.PeekForDiagnostics(handle);
    }

    FontSourceBorrow BorrowFontSource(const FontHandle handle)
    {
        return FontSourceBorrow::Borrow(GetFontSourceCache().slots, handle);
    }

    bool AcquireFontSourceShare(const FontHandle handle, ResourceHolderShare<FontSourceTag> &out_share)
    {
        if (!handle.IsValid())
            return false;

        FontSourceCache &cache = GetFontSourceCache();

        // 结构有效不等于可发行：必须是本缓存权威域、仍然存活、且未进入退休。
        // 只查 holders 会把外域/旧代/待退休的身份也当成「还有人在用」。
        if (cache.slots.GetDomain() == 0 || handle.Domain() != cache.slots.GetDomain())
            return false;

        if (!cache.slots.IsAlive(handle))
            return false;

        if (IsFontSourceClosing(handle))
            return false;

        return cache.holders.Acquire(handle, out_share) == HolderAcquireStatus::Ok;
    }

    bool ReleaseFontSource(const FontHandle handle)
    {
        if (!handle.IsValid())
            return false;

        FontSourceCache &cache = GetFontSourceCache();

        // 缓存保留份额先归还：显式释放/eviction 首先要放弃「缓存还留着它」。
        // 归还最后一份会触发 keeper 钩子受理退休；执行器随后会再次进入本函数。
        cache.DropKeeper(handle);

        // `FontSource` 聚合体只持裸 `FontDataSource*`，用 RefAcquire/RefRelease 登记引用，
        // 并不计入槽表借用。释放前必须单独核对：仍有聚合体在用时物理销毁就是悬垂指针。
        // 消费者份额与引用是同一事实的两个来源（份额是新路径，引用保留兼容）。
        FontDataSource *current = cache.slots.PeekForDiagnostics(handle);

        if (current && (current->RefCount() > 0 ||
                        FontSourceRetirementBlockedByShares(&cache.holders, handle)))
        {
            MLogWarning(SceneFont, u8"[FontSourceCache] 拒绝释放仍被 FontSource 持有的数据源（ref=%d）",
                        current->RefCount());
            return false;
        }

        FontDataSource *payload = nullptr;

        switch (cache.slots.ReleaseSlot(handle, payload))
        {
            case FontSourceSlotMap::ReleaseResult::Released:
                cache.EraseIndexByPayload(payload);
                delete payload;
                return true;

            case FontSourceSlotMap::ReleaseResult::DeferredUses:
                return true;    // 身份已失效，载荷等借用归还后收割

            default:
                return false;
        }
    }

    void DrainFontSourceDestroy()
    {
        GetFontSourceCache().DrainDeferred();
    }

    // ── 阶段 B08：可靠退休 + 关闭准入 ────────────────────────────────────

    bool IsFontSourceClosing(const FontHandle handle)
    {
        return handle.IsValid() && GetFontRetireState().book.IsClosing(handle);
    }

    namespace
    {
        /**
         * 待退休执行器。
         *
         * - 身份已消亡 ⇒ `RejectedStale`（不误记完成）；
         * - 仍被聚合体引用 ⇒ `Waiting`，记录保留，归还路径会再次触发；
         * - 引用已归零 ⇒ 走既有 `ReleaseFontSource`：它是唯一的物理销毁权威，
         *   借用阻塞时由其推迟表接管。
         */
        RetireExecuteStatus ExecuteFontSourceRetirement(void *, FontHandle handle, void *)
        {
            FontDataSource *current = ResolveFontSourceForDiagnostics(handle);

            if (!current)
                return RetireExecuteStatus::RejectedStale;

            // 谁仍在用由 `ReleaseFontSource` 一处裁决：它先归还缓存保留份额，
            // 再核对聚合体引用与消费者份额。执行器自己再判一次会把 keeper 份额
            // 误当成外部使用者，使显式退休永远等不到自己放弃保留。
            if (!ReleaseFontSource(handle))
                return RetireExecuteStatus::Waiting;

            return RetireExecuteStatus::Retired;
        }
    }//namespace

    uint32 PumpFontSourceRetirement()
    {
        // 借用归还由槽表记录，但没有回调入口：每次泵动先收割已归还借用的载荷。
        DrainFontSourceDestroy();

        FontRetireState &state = GetFontRetireState();

        if (state.book.PendingCount() == 0)
            return 0;   // 聚合体归还热路径的零开销退出

        const uint32 retired = state.book.Pump(nullptr, ExecuteFontSourceRetirement);

        // 本次执行可能又产生推迟载荷（借用仍未归还则保留）。
        DrainFontSourceDestroy();

        return retired;
    }

    RetireAcceptStatus RequestReleaseFontSource(const FontHandle handle)
    {
        // 已消亡身份不是“待退休请求”：受理它只会留下一条永远无法执行的记录。
        if (!IsFontSourceHandleAlive(handle))
            return RetireAcceptStatus::RejectedInvalid;

        FontRetireState &state = GetFontRetireState();

        // 绑定失败的退休簿没有准入权威：受理等于在「不关准入」的情况下摘身份。
        if (!state.bound)
            return RetireAcceptStatus::RejectedUnavailable;

        const RetireAcceptStatus status = state.book.Request(handle);

        if (status == RetireAcceptStatus::Accepted ||
            status == RetireAcceptStatus::AlreadyPending)
            PumpFontSourceRetirement();

        return status;
    }

    uint32 PendingFontSourceRetirementCount()
    {
        return GetFontRetireState().book.PendingCount();
    }

    uint32 AppendFontSourceLifecycleSnapshot(ResourceLifecycleSnapshotBuilder &builder)
    {
        FontSourceCache &cache = GetFontSourceCache();

        // 身份已失效但载荷仍在推迟表里的源同样属于快照范围：它们是「已经被
        // 请求释放、但借用尚未归还」的行。漏掉它们会把覆盖度降成 Sampled。
        const SnapshotCoverage coverage = SnapshotCoverage::Complete;

        // 只声明真的观测到的源；持有份额/GPU 证据/字节未接线 ⇒ 保持 Absent。
        builder.SetCoverage(SnapshotSource::Lifecycle,    coverage);
        builder.SetCoverage(SnapshotSource::Residency,    coverage);
        builder.SetCoverage(SnapshotSource::Borrows,      coverage);
        builder.SetCoverage(SnapshotSource::Dependencies, coverage);
        builder.SetCoverage(SnapshotSource::Retirement,   coverage);

        const uint32 truncated_before = builder.TruncatedCount();

        uint32 added = 0;

        cache.slots.VisitAliveHandles([&](const FontHandle handle)
        {
            ResourceLifecycleRow row;
            row.ref      = ResourceRef::Of(handle);
            row.fields   = SnapshotField_Lifecycle | SnapshotField_Residency |
                           SnapshotField_Borrows | SnapshotField_Dependents |
                           SnapshotField_Retirement;
            row.retiring = IsFontSourceClosing(handle);
            row.lifecycle = row.retiring ? ResourceState::Closing : ResourceState::Alive;
            row.cpu      = CpuResidency::Resident;
            row.gpu      = GpuResidency::Absent;
            row.borrows  = cache.slots.BorrowCountOf(handle);
            row.dependents = 0;   // 字体当前没有登记跨资源依赖边

            if (row.retiring)
            {
                const FontDataSource *current = cache.slots.PeekForDiagnostics(handle);
                row.blocked_reason = (current && current->RefCount() > 0)
                                   ? "font-refs" : "font-retire-pending";
            }
            else if (row.borrows != 0)
                row.blocked_reason = "font-borrows";

            if (!builder.AddRow(row))
                return;

            ++added;
        });

        // 已失效但载荷仍挂在槽位上：既包括「还有借用没归还」，也包括「借用已全部
        // 归还、但载荷没能进入推迟表（入表失败，等重试）」。后者不是空想状态，
        // 只遍历有借用的槽位会把它从快照里漏掉。
        cache.slots.VisitPendingReleaseSlots(
            [&](const FontHandle handle, const FontDataSource *, const uint32 borrows)
            {
                ResourceLifecycleRow row;
                row.ref      = ResourceRef::Of(handle);
                row.fields   = SnapshotField_Lifecycle | SnapshotField_Borrows |
                               SnapshotField_Dependents |
                               SnapshotField_Residency | SnapshotField_Retirement;
                row.retiring  = true;
                // 仍有借用 ⇒ 在等借用归还；借用已归零却未结算 ⇒ 是入表失败的
                // 滞留责任，不能伪装成“还在等借用”。
                row.lifecycle = borrows != 0 ? ResourceState::WaitingUses
                                             : ResourceState::Closing;
                row.cpu       = CpuResidency::Resident;
                row.gpu       = GpuResidency::Absent;
                row.borrows   = borrows;
                row.dependents = 0;
                row.blocked_reason = borrows != 0 ? "font-deferred-borrow"
                                                  : "font-settle-stalled";

                if (builder.AddRow(row))
                    ++added;
            });

        // 已进入推迟表、但所有者尚未取走的载荷：身份已失效、借用已归零，
        // 责任现在挂在推迟表上。不同来源的键用记录里的槽位与代际还原。
        const uint64 domain = cache.slots.GetDomain();

        if (domain != 0)
        {
            const ValueArray<FontSourceSlotMap::PendingRelease> &pending =
                cache.slots.PeekPendingReleases();

            for (int i = 0; i < pending.GetCount(); ++i)
            {
                const FontSourceSlotMap::PendingRelease &record = pending[i];

                if (!record.payload)
                    continue;

                const FontHandle handle = FontHandle::Make(domain,
                    typename FontHandle::SlotRef{record.index, record.generation});

                ResourceLifecycleRow row;
                row.ref      = ResourceRef::Of(handle);
                row.fields   = SnapshotField_Lifecycle | SnapshotField_Residency |
                               SnapshotField_Borrows |
                               SnapshotField_Dependents | SnapshotField_Retirement;
                row.retiring  = true;
                row.lifecycle = ResourceState::ReadyToDestroy;
                row.cpu       = CpuResidency::Resident;
                row.gpu       = GpuResidency::Absent;
                // 能进入推迟表的前提就是「借用已全部归还」⇒ 借用数是观测到的事实 0，
                // 必须连同字段一起声明；漏掉字段会让本采集器声明的 Borrows=Complete
                // 被自己的行推翻（快照静默降级成 Sampled）。
                row.borrows   = 0;
                row.dependents = 0;
                row.blocked_reason = "font-pending-destroy";

                if (builder.AddRow(row))
                    ++added;
            }
        }

        // 行被截断意味着有载荷没有被看见：本采集器声明为 Complete 的每个来源
        // 都必须一起降级，不能只降一部分而让 Residency/Dependencies 继续声称完整。
        if (builder.TruncatedCount() != truncated_before)
        {
            builder.SetCoverage(SnapshotSource::Lifecycle,    SnapshotCoverage::Sampled);
            builder.SetCoverage(SnapshotSource::Residency,    SnapshotCoverage::Sampled);
            builder.SetCoverage(SnapshotSource::Borrows,      SnapshotCoverage::Sampled);
            builder.SetCoverage(SnapshotSource::Dependencies, SnapshotCoverage::Sampled);
            builder.SetCoverage(SnapshotSource::Retirement,   SnapshotCoverage::Sampled);
        }

        return added;
    }

    uint32 PendingFontSourceDestroyCount()
    {
        // 只读统计：不得用 TakePendingReleased 采集，否则会把未归还的载荷提前取走。
        return GetFontSourceCache().slots.PendingReleaseCount();
    }

    FontSourceSlotMap::CloseResult CloseFontSourceCache(FontSourceSlotMap::CloseBlockers *out_blockers)
    {
        FontSourceCache &cache = GetFontSourceCache();

        // 先推进已受理的退休请求：引用已归零的项在此完成，仍在用的保持等待。
        PumpFontSourceRetirement();

        // 关闭前普查聚合体引用：`FontSource` 用 RefAcquire/RefRelease 登记，不进入
        // 槽表借用计数。若跳过这一步，关闭会删掉仍在被使用的数据源（悬垂），而
        // 且那是**不可回退**的：聚合体只有裸指针，没有句柄可重解析。
        {
            ValueArray<FontDataSource *> live;
            cache.slots.TakeAllAlive(live);

            uint32 referenced = 0;

            for (int i = 0; i < live.GetCount(); ++i)
                if (live[i] && live[i]->RefCount() > 0)
                    ++referenced;

            if (referenced != 0)
            {
                // 身份必须保持有效（不进入 Closing）：引用方只持裸指针。
                if (out_blockers)
                {
                    *out_blockers = FontSourceSlotMap::CloseBlockers();
                    out_blockers->borrow_slots = referenced;
                }

                MLogWarning(SceneFont, u8"[FontSourceCache] 关闭被 %u 个仍在使用的数据源阻塞", referenced);
                return FontSourceSlotMap::CloseResult::BlockedByUses;
            }
        }

        // 只读普查：仍有借用、推迟载荷、未结算责任、依赖边或**消费者份额**时，
        // 关闭不得进入破坏性阶段 —— `TryCloseAndTakeAlive` 会立刻让全部身份失效，
        // 一旦执行，被阻塞后的「可重试」就是空话（使用方只持裸指针/句柄）。
        {
            const FontSourceSlotMap::CloseBlockers census = cache.slots.PeekCloseBlockers(nullptr);

            const uint32 consumers = cache.ConsumerShareCount();

            if (census.borrow_slots != 0 || census.pending_release_tasks != 0 ||
                census.unsettled_releases != 0 || consumers != 0)
            {
                if (out_blockers)
                {
                    *out_blockers = census;
                    out_blockers->borrow_slots += consumers;
                }

                MLogWarning(SceneFont, u8"[FontSourceCache] 关闭被阻塞：借用 %u、推迟 %u、未结算 %u、消费者份额 %u",
                            census.borrow_slots, census.pending_release_tasks,
                            census.unsettled_releases, consumers);
                return FontSourceSlotMap::CloseResult::BlockedByUses;
            }

            if (census.dependency_leases != 0 || census.dependency_edges != 0)
            {
                if (out_blockers)
                    *out_blockers = census;

                MLogWarning(SceneFont, u8"[FontSourceCache] 关闭被依赖阻塞：租约 %u、入边 %u",
                            census.dependency_leases, census.dependency_edges);
                return FontSourceSlotMap::CloseResult::BlockedByLeases;
            }
        }

        // 关闭与移交必须一次完成：先 TryClose 再 TakeAllAlive 恒为空（载荷已清），
        // 等于把所有数据源漏掉。
        cache.ClearKeepers();

        ValueArray<FontDataSource *> handed;

        const FontSourceSlotMap::CloseResult result =
            cache.slots.TryCloseAndTakeAlive(handed, nullptr, out_blockers);

        if (result != FontSourceSlotMap::CloseResult::Failed)
            cache.index.Clear();

        for (int i = 0; i < handed.GetCount(); ++i)
            delete handed[i];

        cache.DrainDeferred();

        // 身份已随域关闭：清掉只为它们保留的待交接记录，避免跨重建占容量。
        if (result == FontSourceSlotMap::CloseResult::Closed ||
            result == FontSourceSlotMap::CloseResult::AlreadyClosed)
            cache.holders.ReapStalePendingReturns();

        // 仅清除权威证明已失效的身份；关闭被阻塞时其余请求仍由簿负责。
        FontRetireState &retire_state = GetFontRetireState();
        const uint32 cleared = retire_state.book.Clear();
        const uint32 leftover = retire_state.book.PendingCount();

        if (cleared != 0)
            MLogWarning(SceneFont, u8"[FontSourceCache] 关闭时清掉 %u 条未完成的退休请求（身份已随域关闭）",
                        cleared);
        if (leftover != 0)
            MLogWarning(SceneFont, u8"[FontSourceCache] 关闭后仍有 %u 条未完成的退休请求", leftover);

        return result;
    }

    uint32 GetFontSourceCount()
    {
        return static_cast<uint32>(GetFontSourceCache().slots.GetStats().live_count);
    }

    FontDataSource *AcquireFontDataSource(const Font &f)
    {
        const FontHandle handle = AcquireFontSourceHandle(f);

        if (!handle.IsValid())
            return nullptr;

        // 兼容入口：向历史调用方返回裸指针（迁移归 rh4-text-font）。
        return ResolveFontSourceForDiagnostics(handle);
    }

    FontDataSource *AcquireFontDataSource(const os_char *name,const uint32_t size)
    {
        Font fnt(name,0,size);

        return AcquireFontDataSource(fnt);
    }

    FontSourceLease CreateFontSource(const os_char *fontname,const uint32_t size)
    {
        // b4a：聚合体所有权归 `FontSourceRegistry`（进程级默认表），
        // 租约只持身份 + 借用；不再有「谁 delete 这个聚合体」的第二个答案。
        FontSourceRegistry *registry = GetDefaultFontSourceRegistry();

        if(!registry)
            return FontSourceLease();

        const FontAggregateHandle handle = registry->RequestFontSource(fontname,size);

        if(!handle.IsValid())
            return FontSourceLease();

        return FontSourceLease(registry,handle);
    }

    FontSourceLease CreateCJKFontSource(const os_char *latin_fontname,const os_char *cjk_fontname,const uint32_t size)
    {
        FontSourceRegistry *registry = GetDefaultFontSourceRegistry();

        if(!registry)
            return FontSourceLease();

        const FontAggregateHandle handle =
            registry->RequestCJKFontSource(latin_fontname,cjk_fontname,size);

        if(!handle.IsValid())
            return FontSourceLease();

        return FontSourceLease(registry,handle);
    }
}//namespace hgl::scene
