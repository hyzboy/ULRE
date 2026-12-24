#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/FontSourceRegistry.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<utility>

namespace hgl::scene
{
    FontSourceLease::FontSourceLease(FontSourceRegistry *reg, const FontAggregateHandle h)
        : registry(reg), handle(h)
    {
        // 借用把「租约存活 ⇒ 聚合体不可回收」变成槽表的客观事实；
        // 于是 `RequestRelease` 在租约还在时必然推迟，而不是靠调用方自觉。
        if (registry && handle.IsValid())
            borrow = registry->Borrow(handle);
    }

    FontSourceLease::~FontSourceLease()
    {
        // 借用必须先归还，`RequestRelease` 才可能当场回收聚合体。
        borrow = FontAggregateBorrow();

        if (registry && handle.IsValid())
            registry->RequestRelease(handle);
    }

    FontSourceLease::FontSourceLease(FontSourceLease &&other) noexcept
        : registry(other.registry), handle(other.handle), borrow(std::move(other.borrow))
    {
        other.registry = nullptr;
        other.handle   = FontAggregateHandle();
    }

    FontSourceLease &FontSourceLease::operator=(FontSourceLease &&other) noexcept
    {
        if (this == &other)
            return *this;

        borrow = FontAggregateBorrow();

        if (registry && handle.IsValid())
            registry->RequestRelease(handle);

        registry = other.registry;
        handle   = other.handle;
        borrow   = std::move(other.borrow);

        other.registry = nullptr;
        other.handle   = FontAggregateHandle();

        return *this;
    }

    // ── FontSource：只持身份，借用按需缓存 ─────────────────────────────────

    FontSource::FontSource(FontHandle dfs)
        : default_handle(dfs)
    {
        // 使用权益与借用分工：份额表达「本聚合体还在用」，借用只保护访问期间。
        // 份额取不到不是致命错误，但必须如实记录 —— 此时无法阻止该源被整体退休。
        if (default_handle.IsValid() && !AcquireFontSourceShare(default_handle, default_share))
            MLogWarningF(SceneFont,"[FontSource] 默认源的使用份额取得失败，退休准入不受本对象保护");

        // 构造即借用缺省源并保持到析构：这条借用让「聚合体存活 ⇒ 数据源不可回收」
        // 成为槽表的**客观事实**（CloseFontSourceCache 因此返回 BlockedByUses），
        // 而不是靠调用方自觉。
        active_handle = default_handle;
        active_borrow = BorrowFontSource(active_handle);

        max_char_height = active_borrow ? active_borrow->GetCharHeight() : 0;
    }

    FontSource::MappedShare *FontSource::FindMappedShare(const FontHandle handle)
    {
        for (int i = 0; i < mapped_shares.GetCount(); ++i)
        {
            MappedShare *slot = mapped_shares[i];

            if (slot && slot->share.IsValid() && slot->handle == handle)
                return slot;
        }

        return nullptr;
    }

    bool FontSource::IsMapped(const FontHandle handle) const
    {
        for (const auto &kv : source_map)
            if (kv.second == handle)
                return true;

        return false;
    }

    bool FontSource::AcquireMappedShare(FontHandle handle)
    {
        if (!handle.IsValid())
            return false;

        // 先查重：同一源可映射到多个 Unicode 块，只允许持有一份份额。
        if (FindMappedShare(handle))
            return true;

        AutoDelete<MappedShare> slot(new MappedShare);

        if (!AcquireFontSourceShare(handle, slot->share))
            return false;

        slot->handle = handle;

        if (mapped_shares.Add(slot) < 0)
            return false;      // 份额随 slot 析构归还

        slot.Detach();          // 所有权移交给 mapped_shares

        return true;
    }

    void FontSource::ReleaseMappedShare(FontHandle handle)
    {
        for (int i = 0; i < mapped_shares.GetCount(); ++i)
        {
            MappedShare *slot = mapped_shares[i];

            if (!slot || !(slot->handle == handle))
                continue;

            if (slot->share.IsValid())
                slot->share.Release();

            // 持有权在容器：删除记录（已归还的份额析构为无操作）。
            mapped_shares.DeleteOwnedElementAtPosition(i);
            return;
        }
    }

    FontSource::FontSource(FontDataSource *adopted, AdoptDirectSourceTag)
        : adopted_direct(adopted)
    {
        max_char_height = adopted ? adopted->GetCharHeight() : 0;
    }

    FontSource::~FontSource()
    {
        // 先归还借用与全部消费者份额，再由本聚合体主动推进退休。
        //
        // 最后一份份额归还只**登记**退休请求（钩子不得嵌套泵动）；本对象是消费者的
        // 最后持有者，如果这里不推进，就再也没有调用方会推进它了。
        DropActiveBorrow();

        if (default_share.IsValid())
            default_share.Release();

        for (int i = 0; i < mapped_shares.GetCount(); ++i)
        {
            MappedShare *slot = mapped_shares[i];

            if (slot && slot->share.IsValid())
                slot->share.Release();
        }

        // 非缓存源由本对象独占，需显式销毁。
        delete adopted_direct;
        adopted_direct = nullptr;

        PumpFontSourceRetirement();
    }

    void FontSource::DropActiveBorrow() const
    {
        if (!active_borrow)
        {
            active_handle = FontHandle();
            return;
        }

        active_borrow = FontSourceBorrow();
        active_handle = FontHandle();

        // 归还只入推迟表：此处立即收割，关闭/切换不需要后续帧。
        DrainFontSourceDestroy();
    }

    void FontSource::SwitchActiveBorrow(const FontHandle handle) const
    {
        DropActiveBorrow();

        if (!handle.IsValid())
            return;

        active_handle = handle;
        active_borrow = BorrowFontSource(handle);
    }

    void FontSource::Add(UnicodeBlock ub, FontHandle fs)
    {
        if (ub < UnicodeBlock::BEGIN_RANGE
            || ub > UnicodeBlock::END_RANGE
            || !fs.IsValid()
            || fs == default_handle)
            return;

        FontHandle old;

        const bool replacing = source_map.TryGetValueByKey(ub, old);

        if (replacing && old == fs)
            return;     // 已注册于本块，幂等返回

        // ① 先准备新份额：失败时旧映射、旧份额与键缓存全部保持原状。
        if (!AcquireMappedShare(fs))
        {
            MLogErrorF(SceneFont,"[FontSource] 映射源使用份额取得失败，保持原有块映射");
            return;
        }

        // ② 提交映射替换。
        source_map[ub] = fs;
        keys_cache_dirty = true;

        // ③ 结算旧源：仍被其它块引用就保留它的份额与借用。
        if (replacing && old != fs && !IsMapped(old))
        {
            if (old == active_handle)
                DropActiveBorrow();

            ReleaseMappedShare(old);
        }

        // 高度要读一次实际数据源：借用是临时的，不改变当前缓存借用
        if (FontSourceBorrow probe = BorrowFontSource(fs))
            get_max(max_char_height, probe->GetCharHeight());
    }

    void FontSource::RefreshMaxCharHeight()
    {
        max_char_height = 0;

        if (adopted_direct)
            get_max(max_char_height, adopted_direct->GetCharHeight());

        if (default_handle.IsValid())
            if (FontSourceBorrow probe = BorrowFontSource(default_handle))
                get_max(max_char_height, probe->GetCharHeight());

        for (const auto &kv : source_map)
            if (FontSourceBorrow probe = BorrowFontSource(kv.second))
                get_max(max_char_height, probe->GetCharHeight());
    }

    void FontSource::Remove(UnicodeBlock ub)
    {
        FontHandle fh;

        if (!source_map.TryGetValueByKey(ub, fh))
            return;

        source_map.DeleteByKey(ub);
        keys_cache_dirty = true;

        if (!IsMapped(fh))
        {
            if (fh == active_handle)
                DropActiveBorrow();

            ReleaseMappedShare(fh);
        }

        RefreshMaxCharHeight();
    }

    void FontSource::Remove(FontHandle fs)
    {
        if (!fs.IsValid() || fs == default_handle)
            return;

        if (!IsMapped(fs))
            return;

        // 同一数据源可注册到多个 Unicode 块（AddCJK 十余块），必须全部摘除
        ValueArray<UnicodeBlock> keys;
        source_map.GetKeyArray(keys);

        for (int i = 0; i < keys.GetCount(); ++i)
        {
            FontHandle val;
            if (source_map.TryGetValueByKey(keys[i], val) && val == fs)
                source_map.DeleteByKey(keys[i]);
        }

        keys_cache_dirty = true;

        if (fs == active_handle)
            DropActiveBorrow();

        ReleaseMappedShare(fs);

        RefreshMaxCharHeight();
    }

    void FontSource::SetSDFEnabled(bool enabled)
    {
        if (adopted_direct)
            adopted_direct->SetSDFEnabled(enabled);

        if (FontSourceBorrow probe = BorrowFontSource(default_handle))
            probe->SetSDFEnabled(enabled);

        for (const auto &kv : source_map)
            if (FontSourceBorrow probe = BorrowFontSource(kv.second))
                probe->SetSDFEnabled(enabled);
    }

    bool FontSource::IsSDFEnabled()const
    {
        if (adopted_direct)
            return adopted_direct->IsSDFEnabled();

        FontSourceBorrow probe = BorrowFontSource(default_handle);
        return probe ? probe->IsSDFEnabled() : false;
    }

    FontDataSource *FontSource::GetFontDataSource(const u32char &ch)
    {
        if (hgl::is_space(ch))
            return nullptr;             // 不能显示的数据或是空格

        if (adopted_direct)
            return adopted_direct;      // 非缓存源：只有它一个

        FontHandle target = default_handle;

        if (!source_map.IsEmpty())
        {
            if (keys_cache_dirty)
            {
                key_array_cache.Clear();
                source_map.GetKeyArray(key_array_cache);
                keys_cache_dirty = false;
            }

            for (const auto &key : key_array_cache)
            {
                if (!IsInUnicodeBlock(key, ch))
                    continue;

                FontHandle val;
                if (source_map.TryGetValueByKey(key, val) && val.IsValid() &&
                    IsFontSourceHandleAlive(val))
                {
                    target = val;
                    break;
                }
            }
        }

        if (!target.IsValid())
            return nullptr;

        // 当前借用命中 ⇒ 直接复用（典型文本只用 1~2 个源，切换次数与字符数无关）
        if (target == active_handle && active_borrow)
            return active_borrow.Get();

        SwitchActiveBorrow(target);

        return active_borrow ? active_borrow.Get() : nullptr;
    }

    FontBitmap *FontSource::GetCharBitmap(const u32char &ch)
    {
        FontDataSource *s=GetFontDataSource(ch);

        if(!s)
            return(nullptr);

        return s->GetCharBitmap(ch);
    }

    const bool FontSource::GetCharMetrics(CharMetricsInfo &cmi,const u32char &ch)
    {
        FontDataSource *s=GetFontDataSource(ch);

        if(!s)
            return(0);

        return s->GetCharMetrics(cmi,ch);
    }

    const   CLA *FontSource::GetCLA(const u32char &ch)
    {
        FontDataSource *s=GetFontDataSource(ch);

        if(!s)
        {
            //空格等无归属字符回落缺省源
            if (adopted_direct)
                s = adopted_direct;
            else if (default_handle.IsValid())
            {
                if (default_handle != active_handle)
                    SwitchActiveBorrow(default_handle);

                s = active_borrow ? active_borrow.Get() : nullptr;
            }
        }

        if(!s)
            return(nullptr);          //无任何数据源：防御性返回，原先直接解引用空 default_source 会崩溃

        return s->GetCLA(ch);
    }
}//namespace hgl::scene
