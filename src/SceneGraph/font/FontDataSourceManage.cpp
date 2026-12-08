#pragma once

#include<hgl/graph/font/FontSource.h>
#include<hgl/log/Log.h>

namespace hgl::graph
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
        struct FontSourceCache
        {
            FontSourceSlotMap                    slots;
            UnorderedMap<Font,FontHandle>        index;
            bool                                 domain_bound = false;

            void BindDomainOnce()
            {
                if (domain_bound)
                    return;

                slots.BindDomain(GetResourceDomainRegistry().Allocate(
                    ResourceDomainDesc::CpuOnly(ResourceKind::Font)));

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
    }//namespace

    FontHandle AcquireFontSourceHandle(const Font &f)
    {
        FontSourceCache &cache = GetFontSourceCache();

        cache.BindDomainOnce();

        FontHandle cached;

        if (cache.index.Get(f, cached))
        {
            if (cache.slots.IsAlive(cached))
                return cached;

            // 已失效的身份（被释放/域已关）：摘掉后按 miss 重建。
            cache.index.DeleteByKey(f);
        }

        FontDataSource *source = CreateFontSource(f);

        if (!source)
        {
            // 失败绝不入缓存：缓存空值会把一次瞬时失败固化成「该字体永久不可用」。
            GLogError(u8"[FontSourceCache] CreateFontSource failed: size=%u", f.height);
            return FontHandle();
        }

        const FontHandle handle = cache.slots.Acquire(source);

        if (!handle.IsValid())
        {
            GLogError(u8"[FontSourceCache] 身份分配失败，数据源未入缓存: size=%u", f.height);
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

        return handle;
    }

    FontHandle FindFontSourceHandle(const Font &f)
    {
        FontSourceCache &cache = GetFontSourceCache();

        FontHandle handle;

        if (!cache.index.Get(f, handle))
            return FontHandle();

        return cache.slots.IsAlive(handle) ? handle : FontHandle();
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

    bool ReleaseFontSource(const FontHandle handle)
    {
        if (!handle.IsValid())
            return false;

        FontSourceCache &cache = GetFontSourceCache();

        // `FontSource` 聚合体只持裸 `FontDataSource*`，用 RefAcquire/RefRelease 登记引用，
        // 并不计入槽表借用。释放前必须单独核对：仍有聚合体在用时物理销毁就是悬垂指针。
        FontDataSource *current = cache.slots.PeekForDiagnostics(handle);

        if (current && current->RefCount() > 0)
        {
            GLogWarning(u8"[FontSourceCache] 拒绝释放仍被 FontSource 引用的数据源（ref=%d）",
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

    uint32 PendingFontSourceDestroyCount()
    {
        // 只读统计：不得用 TakePendingReleased 采集，否则会把未归还的载荷提前取走。
        return GetFontSourceCache().slots.PendingReleaseCount();
    }

    FontSourceSlotMap::CloseResult CloseFontSourceCache(FontSourceSlotMap::CloseBlockers *out_blockers)
    {
        FontSourceCache &cache = GetFontSourceCache();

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

                GLogWarning(u8"[FontSourceCache] 关闭被 %u 个仍在使用的数据源阻塞", referenced);
                return FontSourceSlotMap::CloseResult::BlockedByUses;
            }
        }

        // 关闭与移交必须一次完成：先 TryClose 再 TakeAllAlive 恒为空（载荷已清），
        // 等于把所有数据源漏掉。
        ValueArray<FontDataSource *> handed;

        const FontSourceSlotMap::CloseResult result =
            cache.slots.TryCloseAndTakeAlive(handed, nullptr, out_blockers);

        cache.index.Clear();

        for (int i = 0; i < handed.GetCount(); ++i)
            delete handed[i];

        cache.DrainDeferred();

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
        const Font fnt(fontname,0,size);

        // 走身份入口而不是裸指针：聚合体只持句柄，构造时借用 default 源保活。
        const FontHandle handle = AcquireFontSourceHandle(fnt);

        if(!handle.IsValid())
            return FontSourceLease();

        return FontSourceLease(new FontSource(handle));
    }

    FontSourceLease CreateCJKFontSource(const os_char *latin_fontname,const os_char *cjk_fontname,const uint32_t size)
    {
        const Font latin_fnt(latin_fontname,0,size);
        const Font cjk_fnt(cjk_fontname,0,size);

        const FontHandle latin_handle = AcquireFontSourceHandle(latin_fnt);
        const FontHandle cjk_handle   = AcquireFontSourceHandle(cjk_fnt);

        if(!latin_handle.IsValid() || !cjk_handle.IsValid())
            return FontSourceLease();

        FontSourceLease font_source(new FontSource(latin_handle));

        font_source->AddCJK(cjk_handle);

        return font_source;
    }
}//namespace hgl::graph
