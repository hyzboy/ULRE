#include<hgl/graph/font/FontSource.h>
#include<vector>

namespace hgl::graph
{
    FontSourceLease::~FontSourceLease()
    {
        delete source;
    }

    FontSourceLease &FontSourceLease::operator=(FontSourceLease &&other) noexcept
    {
        if (this == &other)
            return *this;

        delete source;

        source = other.source;
        other.source = nullptr;

        return *this;
    }

    // ── FontSource：只持身份，借用按需缓存 ─────────────────────────────────

    FontSource::FontSource(FontHandle dfs)
        : default_handle(dfs)
    {
        // 构造即借用缺省源并保持到析构：这条借用让「聚合体存活 ⇒ 数据源不可回收」
        // 成为槽表的**客观事实**（CloseFontSourceCache 因此返回 BlockedByUses），
        // 而不是靠调用方自觉。
        active_handle = default_handle;
        active_borrow = BorrowFontSource(active_handle);

        max_char_height = active_borrow ? active_borrow->GetCharHeight() : 0;
    }

    FontSource::FontSource(FontDataSource *adopted, AdoptDirectSourceTag)
        : adopted_direct(adopted)
    {
        max_char_height = adopted ? adopted->GetCharHeight() : 0;
    }

    FontSource::~FontSource()
    {
        // 借用在成员析构时自动归还；非缓存源由本对象独占，需显式销毁。
        delete adopted_direct;
        adopted_direct = nullptr;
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

        if (source_map.Get(ub, old))
        {
            if (old == fs)
                return;     // 已注册于本块，幂等返回

            source_map.DeleteByKey(ub);

            // 被替换的源若是当前借用对象，必须让出借用（否则它会一直被扣住）
            if (old == active_handle)
                DropActiveBorrow();
        }

        // 高度要读一次实际数据源：借用是临时的，不改变当前缓存借用
        if (FontSourceBorrow probe = BorrowFontSource(fs))
            get_max(max_char_height, probe->GetCharHeight());

        source_map[ub] = fs;
        keys_cache_dirty = true;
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

        if (!source_map.Get(ub, fh))
            return;

        source_map.DeleteByKey(ub);
        keys_cache_dirty = true;

        if (fh == active_handle)
            DropActiveBorrow();

        RefreshMaxCharHeight();
    }

    void FontSource::Remove(FontHandle fs)
    {
        if (!fs.IsValid() || fs == default_handle)
            return;

        bool found = false;

        for (const auto &kv : source_map)
            if (kv.second == fs)
            {
                found = true;
                break;
            }

        if (!found)
            return;

        // 同一数据源可注册到多个 Unicode 块（AddCJK 十余块），必须全部摘除
        std::vector<UnicodeBlock> keys;
        source_map.GetKeyArray(keys);

        for (const auto &key : keys)
        {
            FontHandle val;
            if (source_map.Get(key, val) && val == fs)
                source_map.DeleteByKey(key);
        }

        keys_cache_dirty = true;

        if (fs == active_handle)
            DropActiveBorrow();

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
                key_array_cache.clear();
                source_map.GetKeyArray(key_array_cache);
                keys_cache_dirty = false;
            }

            for (const auto &key : key_array_cache)
            {
                if (!IsInUnicodeBlock(key, ch))
                    continue;

                FontHandle val;
                if (source_map.Get(key, val) && val.IsValid() &&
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
}//namespace hgl::graph
