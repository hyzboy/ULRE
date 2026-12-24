#include<hgl/scene/font/FontSourceRegistry.h>
#include<hgl/scene/font/TileFont.h>
#include<hgl/scene/font/MonoBitmapFontSource.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::scene
{
    // ── 进程级默认注册表 ────────────────────────────────────────────────────
    //
    // 用函数内静态指针：聚合体归还（`FontSource` 析构里归还数据源份额）可能在
    // 静态析构阶段触发泵动，而栈上静态的析构顺序不可控。这里保留一个进程级对象，
    // 避免「注册表先死、聚合体后泵」的悬空。
    namespace
    {
        FontSourceRegistry *&DefaultRegistrySlot()
        {
            static FontSourceRegistry *registry = new FontSourceRegistry();
            return registry;
        }

        /// `char` 标签 → `os_char` 键（平台无关的稳定转换）。
        OSString TagToKey(const char *tag)
        {
            if (!tag || !tag[0])
                return OS_TEXT("@direct");

            os_char buffer[128];
            int n = 0;

            for (; tag[n] && n < 127; ++n)
                buffer[n] = static_cast<os_char>(static_cast<unsigned char>(tag[n]));

            buffer[n] = 0;

            return OSString(buffer);
        }
    }//namespace

    FontSourceRegistry *GetDefaultFontSourceRegistry()
    {
        return DefaultRegistrySlot();
    }

    void SetDefaultFontSourceRegistry(FontSourceRegistry *registry)
    {
        DefaultRegistrySlot() = registry;
    }

    FontSourceRegistry *PeekDefaultFontSourceRegistry()
    {
        return DefaultRegistrySlot();
    }

    FontSourceLease AdoptFontSource(FontDataSource *adopted, const char *tag)
    {
        FontSourceRegistry *registry = DefaultRegistrySlot();

        if (!registry || !adopted)
            return FontSourceLease();

        const FontAggregateHandle handle = registry->AdoptDirectSource(adopted, tag);

        if (!handle.IsValid())
            return FontSourceLease();   // 失败：所有权仍在调用方

        return FontSourceLease(registry, handle);
    }

    FontSourceLease AdoptMonoBitmapFont(const OSString &filename,
                                       const int width, const int height,
                                       const char *tag,
                                       MonoBitmapFontSource **out_source)
    {
        MonoBitmapFontSource *mono = new MonoBitmapFontSource(width, height);

        if (!mono->Init(filename))
        {
            // 从未被接管：所有权仍在本地，必须在这里回滚（析构已收为 protected，
            // 只有注册表能销毁它）。
            DestroyUnadoptedDataSource(mono);
            return FontSourceLease();
        }

        FontSourceLease lease = AdoptFontSource(mono, tag);

        if (!lease)
        {
            // 接管失败：所有权仍在本地，必须回滚，不能泄漏。
            DestroyUnadoptedDataSource(mono);
            if (out_source)
                *out_source = nullptr;
            return FontSourceLease();
        }

        // 出参是**非拥有**观察指针：租约在，数据源就在（聚合体持有它的所有权）。
        if (out_source)
            *out_source = lease ? mono : nullptr;

        return lease;
    }

    void DestroyUnadoptedDataSource(FontDataSource *data_source)
    {
        // 经聚合体接管失败的回滚口：`delete` 通过基类虚析构完成，
        // 派生析构的访问级别不参与判定，因此这条路径对 protected 析构同样成立。
        delete data_source;
    }

    // ── 构造 / 析构 ────────────────────────────────────────────────────────

    FontSourceRegistry::FontSourceRegistry()
    {
        EnsureDomain();
    }

    FontSourceRegistry::~FontSourceRegistry()
    {
        // 析构兜底：先把能走的释放走完，再按关闭语义结清。
        Clear();
    }

    bool FontSourceRegistry::EnsureDomain()
    {
        if (domain_bound)
        {
            // 域在关闭后不会被复用：重建底层存储并绑定新域，
            // 否则关闭一次之后本进程再也无法请求字体聚合体。
            ResourceDomainInfo info;

            const uint64 domain = slots.GetDomain();

            if (domain != 0 && GetResourceDomainRegistry().Query(domain, info) &&
                info.state != ResourceDomainState::Closed)
                return true;

            if (!slots.ResetStore())
            {
                MLogErrorF(SceneFont,"[FontSourceRegistry] 重建身份域失败，字体聚合体不可用");
                return false;
            }

            entries.Clear();
            retire_requests.Clear();
            domain_bound = false;
        }

        slots.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Font)));

        domain_bound = true;
        return true;
    }

    // ── 键索引 ─────────────────────────────────────────────────────────────

    FontSourceRegistry::Entry *FontSourceRegistry::FindEntry(const os_char *latin,
                                                             const os_char *cjk,
                                                             const uint32 size)
    {
        const bool want_cjk = (cjk && cjk[0]);

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry *entry = entries[i];

            if (!entry || entry->size != size)
                continue;

            // cjk 空 ⇒ 单一源登记：只与同样没有 cjk 的条目比较，
            // 否则「Arial」与「Arial + 微软雅黑」会命中同一条。
            if (entry->cjk_name.IsEmpty() == want_cjk)
                continue;

            if (hgl::strcmp(entry->latin_name.c_str(), latin) != 0)
                continue;

            if (!want_cjk)
                return entry;

            if (hgl::strcmp(entry->cjk_name.c_str(), cjk) == 0)
                return entry;
        }

        return nullptr;
    }

    void FontSourceRegistry::EraseStaleEntries()
    {
        // 句柄失效即该聚合体已回收：键记录不再指代任何在世对象，必须摘除，
        // 否则下一次同键请求会命中一条死记录并被当成「已存在」。
        for (int i = entries.GetCount() - 1; i >= 0; --i)
            if (!entries[i] || !slots.IsAlive(entries[i]->handle))
                entries.DeleteOwnedElementAtPosition(i);
    }

    // ── 登记 ───────────────────────────────────────────────────────────────

    FontAggregateHandle FontSourceRegistry::Register(FontSource *source,
                                                    const os_char *latin, const os_char *cjk,
                                                    const uint32 size)
    {
        if (!source)
            return FontAggregateHandle();

        // 两阶段登记：先取身份，再入键表；入表失败就把身份还回去，
        // 绝不留「有身份但没有键」的半条目。
        const FontAggregateHandle handle = slots.Acquire(source);

        if (!handle.IsValid())
            return FontAggregateHandle();   // 失败：所有权仍在调用方

        Entry *entry = new Entry;

        entry->latin_name = latin ? OSString(latin) : OSString();
        entry->cjk_name   = cjk   ? OSString(cjk)   : OSString();
        entry->size       = size;
        entry->handle     = handle;

        const bool fail_entry = fail_next_entry_registration_for_testing;
        fail_next_entry_registration_for_testing = false;

        if (fail_entry || entries.Add(entry) < 0)
        {
            FontSource *handed = nullptr;
            const FontAggregateSlotMap::ReleaseResult released =
                slots.ReleaseSlotGuaranteed(handle, handed);

            delete entry;

            if (released != FontAggregateSlotMap::ReleaseResult::Released || handed != source)
            {
                MLogErrorF(SceneFont,"[FontSourceRegistry] 登记回滚未能归还新建聚合体，保留槽位所有权");
                return FontAggregateHandle();
            }

            return FontAggregateHandle();   // 已撤销槽位：所有权交还调用方
        }

        return handle;
    }

    // ── 请求入口 ───────────────────────────────────────────────────────────

    FontAggregateHandle FontSourceRegistry::RequestFontSource(const os_char *name, const uint32 size)
    {
        if (!name || 0 == name[0] || 0 == size)
            return FontAggregateHandle();

        if (!EnsureDomain())
            return FontAggregateHandle();

        if (Entry *entry = FindEntry(name, nullptr, size))
        {
            if (slots.IsAlive(entry->handle))
                return entry->handle;      // 同键复用：身份稳定，不新增借用

            entries.DeleteOwnedElementAtPosition(entries.FindPositionByPointer(entry));    // 死记录：摘掉后按未命中重建
        }

        const FontHandle dfs = AcquireFontSourceHandle(Font(name, 0, size));

        if (!dfs.IsValid())
        {
            MLogErrorF(SceneFont,"[FontSourceRegistry] 数据源身份取得失败（size={}）", size);
            return FontAggregateHandle();
        }

        FontSource *source = new FontSource(dfs);
        const FontAggregateHandle handle = Register(source, name, nullptr, size);

        if (!handle.IsValid())
            delete source;

        return handle;
    }

    FontAggregateHandle FontSourceRegistry::RequestCJKFontSource(const os_char *latin,
                                                                const os_char *cjk,
                                                                const uint32 size)
    {
        if (!latin || 0 == latin[0] || 0 == size)
            return FontAggregateHandle();

        if (!cjk || 0 == cjk[0])
            return RequestFontSource(latin, size);

        if (!EnsureDomain())
            return FontAggregateHandle();

        if (Entry *entry = FindEntry(latin, cjk, size))
        {
            if (slots.IsAlive(entry->handle))
                return entry->handle;

            entries.DeleteOwnedElementAtPosition(entries.FindPositionByPointer(entry));
        }

        const FontHandle latin_handle = AcquireFontSourceHandle(Font(latin, 0, size));
        const FontHandle cjk_handle   = AcquireFontSourceHandle(Font(cjk, 0, size));

        if (!latin_handle.IsValid() || !cjk_handle.IsValid())
        {
            MLogErrorF(SceneFont,"[FontSourceRegistry] CJK 数据源身份取得失败（size={}）", size);
            return FontAggregateHandle();
        }

        FontSource *source = new FontSource(latin_handle);

        source->AddCJK(cjk_handle);

        const FontAggregateHandle handle = Register(source, latin, cjk, size);

        if (!handle.IsValid())
            delete source;

        return handle;
    }

    FontAggregateHandle FontSourceRegistry::AdoptDirectSource(FontDataSource *adopted, const char *tag)
    {
        if (!adopted)
            return FontAggregateHandle();

        if (!EnsureDomain())
            return FontAggregateHandle();

        // 直连源的键：标签只用于去重与诊断，尺寸恒 0（数据源自带尺寸）。
        const OSString key = TagToKey(tag);

        if (Entry *entry = FindEntry(key.c_str(), nullptr, 0))
        {
            if (slots.IsAlive(entry->handle))
            {
                MLogErrorF(SceneFont,"[FontSourceRegistry] 直连源标签重复接管被拒（已有一个在世聚合体）");
                return FontAggregateHandle();
            }

            entries.DeleteOwnedElementAtPosition(entries.FindPositionByPointer(entry));
        }

        FontSource *source = new FontSource(adopted, AdoptDirectSourceTag());

        const FontAggregateHandle handle = Register(source, key.c_str(), nullptr, 0);

        if (!handle.IsValid())
        {
            // 聚合体包装尚未登记成功：撤销它对直连源的所有权，再销毁包装本身。
            // 数据源所有权随失败完整交回调用方，不能由包装析构顺带销毁。
            if (source->adopted_direct == adopted)
                source->adopted_direct = nullptr;

            delete source;
            MLogErrorF(SceneFont,"[FontSourceRegistry] 直连源登记失败，已回滚本次接管");
        }

        return handle;
    }

    // ── 图集壳体（TileFont）托管 ───────────────────────────────────────────

    bool FontSourceRegistry::AdoptTileFont(const FontAggregateHandle handle, TileFont *tile_font)
    {
        if (!tile_font)
            return false;

        if (!handle.IsValid() || !slots.IsAlive(handle))
        {
            MLogErrorF(SceneFont,"[FontSourceRegistry] 图集壳体接管被拒：聚合体身份无效");
            return false;
        }

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry *entry = entries[i];

            if (!entry || !(entry->handle == handle))
                continue;

            if (entry->tile_font)
            {
                MLogErrorF(SceneFont,"[FontSourceRegistry] 图集壳体接管被拒：该聚合体已挂有壳体");
                return false;
            }

            // 壳体里的 `FontSource*` 是裸观察指针：靠这把借用保证聚合体在壳体
            // 存活期间不可回收，而不是靠调用方顺序自觉。
            entry->tile_borrow = Borrow(handle);

            if (!entry->tile_borrow)
            {
                entry->tile_borrow = FontAggregateBorrow();
                MLogErrorF(SceneFont,"[FontSourceRegistry] 图集壳体接管被拒：聚合体借用失败");
                return false;
            }

            entry->tile_font = tile_font;
            return true;
        }

        MLogErrorF(SceneFont,"[FontSourceRegistry] 图集壳体接管被拒：找不到聚合体的键记录");
        return false;
    }

    TileFont *FontSourceRegistry::PeekTileFont(const FontAggregateHandle handle)
    {
        if (!handle.IsValid())
            return nullptr;

        for (int i = 0; i < entries.GetCount(); ++i)
            if (entries[i] && entries[i]->handle == handle)
                return entries[i]->tile_font;

        return nullptr;
    }

    bool FontSourceRegistry::ReleaseTileFont(const FontAggregateHandle handle)
    {
        if (!handle.IsValid())
            return false;

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry *entry = entries[i];

            if (!entry || !(entry->handle == handle) || !entry->tile_font)
                continue;

            // 顺序固定：先把壳体归还给借用，再销毁壳体，最后归还聚合体借用。
            TileFont *const tile_font = entry->tile_font;

            entry->tile_font = nullptr;

            delete tile_font;

            entry->tile_borrow = FontAggregateBorrow();
            return true;
        }

        return false;
    }

    void FontSourceRegistry::DestroyUnadoptedTileFont(TileFont *tile_font)
    {
        delete tile_font;
    }

    // ── 释放与推进 ─────────────────────────────────────────────────────────

    void FontSourceRegistry::DestroyPayload(const FontAggregateHandle handle)
    {
        // 壳体里持有聚合体借用与裸观察指针：先销毁壳体，聚合体才可能被回收。
        ReleaseTileFont(handle);

        FontSource *payload = nullptr;

        const FontAggregateSlotMap::ReleaseResult result = slots.ReleaseSlot(handle, payload);

        if (result == FontAggregateSlotMap::ReleaseResult::Released)
        {
            delete payload;
        }
        else if (result == FontAggregateSlotMap::ReleaseResult::DeferredUses)
        {
            // 判定与释放之间被抢到借用（拥有者线程之外的误用）：身份已失效，
            // 载荷由借用最终归还后的 `PumpRetirement` 收割。
            MLogWarningF(SceneFont,"[FontSourceRegistry] 释放过程中出现新借用，载荷推迟到归还后销毁");
        }

        EraseStaleEntries();
    }

    bool FontSourceRegistry::RequestRelease(const FontAggregateHandle handle)
    {
        if (!handle.IsValid() || !slots.IsAlive(handle))
            return false;

        if (slots.BorrowCountOf(handle) != 0)
        {
            // 受理并登记：借用归还后由泵推进。幂等去重，避免同一身份排两次。
            for (int i = 0; i < retire_requests.GetCount(); ++i)
                if (retire_requests[i] == handle)
                    return true;

            retire_requests.Add(handle);
            return true;
        }

        DestroyPayload(handle);
        return true;
    }

    uint32 FontSourceRegistry::PumpRetirement()
    {
        uint32 released = 0;

        // ① 借用归还后被交出的载荷（`ReleaseSlot` 当时的 DeferredUses）。
        ValueArray<FontSource *> pending;
        slots.TakePendingReleased(pending);

        for (int i = 0; i < pending.GetCount(); ++i)
        {
            if (pending[i])
            {
                delete pending[i];
                ++released;
            }
        }

        if (released != 0)
            EraseStaleEntries();

        // ② 已受理但当时仍有借用的释放请求：借用归零即推进。
        for (int i = retire_requests.GetCount() - 1; i >= 0; --i)
        {
            const FontAggregateHandle handle = retire_requests[i];

            if (!handle.IsValid() || !slots.IsAlive(handle))
            {
                retire_requests.Delete(i, 1);
                continue;
            }

            if (slots.BorrowCountOf(handle) != 0)
                continue;       // 仍有借用：保持受理状态，下一轮再试

            retire_requests.Delete(i, 1);
            DestroyPayload(handle);
            ++released;
        }

        return released;
    }

    // ── 整表关闭 ───────────────────────────────────────────────────────────

    bool FontSourceRegistry::Clear()
    {
        retained_on_close = 0;

        if (!domain_bound)
        {
            entries.Clear();
            retire_requests.Clear();
            return true;
        }

        // 先兑现能兑现的释放，减少关闭期残留。
        PumpRetirement();

        // 图集壳体是关闭期必须由本表回收的载荷（它们持有聚合体借用）：
        // 不先销毁，下面的借用普查必然被自己的壳体阻塞。
        for (int i = 0; i < entries.GetCount(); ++i)
            if (entries[i] && entries[i]->tile_font)
                ReleaseTileFont(entries[i]->handle);

        // 关闭前普查：仍有借用的身份不得失效（使用方还在读它）。
        const FontAggregateSlotMap::CloseBlockers census = slots.PeekCloseBlockers(nullptr);

        if (census.borrow_slots != 0)
        {
            retained_on_close = census.borrow_slots;

            MLogWarningF(SceneFont,"[FontSourceRegistry] 关闭被 {} 个仍被借用的聚合体阻塞，载荷按 fail-closed 保留（可重试）", census.borrow_slots);
            return false;
        }

        ValueArray<FontSource *> handed;

        const FontAggregateSlotMap::CloseResult result =
            slots.TryCloseAndTakeAlive(handed, nullptr, nullptr);

        if (result == FontAggregateSlotMap::CloseResult::BlockedByUses)
        {
            MLogWarningF(SceneFont,"[FontSourceRegistry] 关闭未完成：仍有借用或依赖未归还");
            return false;
        }

        for (int i = 0; i < handed.GetCount(); ++i)
            if (handed[i])
                delete handed[i];

        // 身份已随域关闭：键记录与残留请求都不再指代任何在世对象。
        entries.Clear();
        retire_requests.Clear();

        // `domain_bound` 保持 true：下次 `EnsureDomain` 会识别到已关闭域并重建存储。
        return true;
    }
}//namespace hgl::scene
