#pragma once

/**
 * FontSourceRegistry —— 字体**聚合体**（`graph::FontSource`）的引擎级所有者。
 *
 * 为什么要它（b4a / 清单 FT-1）：
 *
 *   在此之前，聚合体由 `FontSourceLease` 的裸指针包装保活、`delete` 直接销毁；
 *   而 `TextComponent` 里存的是 `FontSource*`（不拥有）。于是「谁拥有这个聚合体」
 *   有两个答案，且「我手里的指针还指向同一个聚合体吗」无法回答 —— 同址重建会静默
 *   把旧文本画成新字体。
 *
 *   本注册表把所有权与身份收成一处：
 *     · `GenerationalSlotMap<FontAggregateTag, FontSource>` 是**唯一物理所有者**；
 *     · 键 `(latin_name, cjk_name, size)` → 代际身份，同键复用、异键隔离；
 *     · 借用（`FontAggregateBorrow`）保护访问期间，释放因此可推迟到归还之后。
 *
 * 两层身份不要混用：
 *   · `FontHandle`（`FontSourceTag`）—— **数据源** `FontDataSource`，由进程级
 *     字体缓存（`AcquireFontSourceHandle` / `CloseFontSourceCache`）管理；
 *   · `FontAggregateHandle`（`FontAggregateTag`）—— **聚合体** `FontSource`，由本表管理。
 *
 * 关闭：`Clear()` 是 `private`（宿主关闭仲裁 `GraphicsContext` 的职责）。关闭时先
 * 归还借用、再整表关闭并移交载荷；仍被借用/仍被 `TextComponent` 持有的聚合体按
 * fail-closed 保留并在关闭报告中计数，绝不 UAF。
 *
 * 关闭后可复用：`Clear()` 之后的下一次 `RequestFontSource` 会重建底层存储并绑定
 * 新域（与 `CloseFontSourceCache` 同款语义），因此测试可以反复关闭/重建。
 */

#include <hgl/graph/font/FontSource.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::graph
{
    using FontAggregateSlotMap = GenerationalSlotMap<FontAggregateTag, FontSource>;

    class FontSourceRegistry
    {
    public:

        /// 一条键记录。同一 (latin, cjk, size) 恒对应同一个聚合体身份。
        struct Entry
        {
            OSString            latin_name;
            OSString            cjk_name;      ///< 空 ⇒ 单一源（无 CJK 映射）
            uint32              size = 0;
            FontAggregateHandle handle;
        };

    private:

        /// 聚合体身份表：**唯一物理所有者**。
        FontAggregateSlotMap slots;

        /// 键索引（条目数很小：字体的 (名称,尺寸) 组合通常 < 20），线性查找即可，
        /// 不必为它引入哈希表与相应的哈希一致性负担。
        ManagedArray<Entry> entries;

        /// 已受理但仍在等待借用归还的释放请求（幂等去重，保序重试）。
        ValueArray<FontAggregateHandle> retire_requests;

        /// 当前域是否已绑定（关闭后下次请求会重建存储并重新绑定）。
        bool domain_bound = false;

        /// 上一次关闭时因借用/持有未归还而保留下来的条数（关闭报告用）。
        uint32 retained_on_close = 0;

        /// 必要时重建底层存储并绑定新域（关闭后可复用）。
        bool EnsureDomain();

        Entry *FindEntry(const os_char *latin, const os_char *cjk, const uint32 size);

        /// 统一入表点：两阶段登记，失败时聚合体所有权仍在调用方。
        FontAggregateHandle Register(FontSource *source,
                                     const os_char *latin, const os_char *cjk, const uint32 size);

        /// 摘除所有句柄已失效的键记录（聚合体回收后键不得继续指代它）。
        void EraseStaleEntries();

        /// 物理销毁：把聚合体从槽表交出并 delete（注册表是唯一所有者，可访问其析构）。
        void DestroyPayload(const FontAggregateHandle handle);

    public:

        FontSourceRegistry();
        ~FontSourceRegistry();

        FontSourceRegistry(const FontSourceRegistry &) = delete;
        FontSourceRegistry &operator=(const FontSourceRegistry &) = delete;

    public: // 请求（幂等：同键返回同一身份）

        /**
         * 请求一个聚合体（单一源）。
         *
         * 同键命中直接返回同一身份并**不加借用**（借用由调用方 `Borrow` 获取）；
         * 未命中则创建、登记并返回新身份。失败返回无效句柄。
         */
        FontAggregateHandle RequestFontSource(const os_char *name, const uint32 size);

        /// 请求一个聚合体（Latin + CJK 双源）。
        FontAggregateHandle RequestCJKFontSource(const os_char *latin, const os_char *cjk,
                                                 const uint32 size);

        /**
         * 接管一个**已构造、未被任何表持有**的数据源（点阵字体等直连场景）。
         *
         * 注册表接管其所有权：`RequestRelease` / `Clear()` 时随之销毁。
         * 失败返回无效句柄，所有权仍在调用方（必须自行销毁）。
         *
         * @param tag 诊断用标签（键的一部分，便于区分不同直连源）。
         */
        FontAggregateHandle AdoptDirectSource(FontDataSource *adopted, const char *tag);

    public: // 解析与生命周期

        FontAggregateHandle HandleOf(const FontSource *source) const
        {
            return slots.FindHandle(source);
        }

        bool IsAlive(const FontAggregateHandle handle) const { return slots.IsAlive(handle); }

        /// 诊断用无租约解析（不得跨帧持有返回值）。
        FontSource *PeekForDiagnostics(const FontAggregateHandle handle)
        {
            return handle.IsValid() ? slots.PeekForDiagnostics(handle) : nullptr;
        }

        /// 生产解析入口：借用期内即便 `RequestRelease` 被受理，载荷也不会提前回收。
        FontAggregateBorrow Borrow(const FontAggregateHandle handle)
        {
            return FontAggregateBorrow::Borrow(slots, handle);
        }

        /**
         * 提交一次释放意图。
         *
         * - 无借用 ⇒ 身份当场失效并销毁聚合体（返回 true）；
         * - 仍有借用 ⇒ 受理并登记，由 `PumpRetirement` 在归还后推进（返回 true）；
         * - 身份无效 ⇒ 拒绝（返回 false，不改任何状态）。
         *
         * 受理 ≠ 已销毁：调用方不得据此复用同址内存或继续访问指针。
         */
        bool RequestRelease(const FontAggregateHandle handle);

        /// 推进已受理的释放请求（帧边界/关闭期调用）。@return 本次销毁数。
        uint32 PumpRetirement();

        uint32 PendingCount() const { return static_cast<uint32>(retire_requests.GetCount()); }

        uint32 LiveCount() const
        {
            return static_cast<uint32>(slots.GetStats().live_count);
        }

        uint32 GetRetainedOnCloseCount() const { return retained_on_close; }

        uint32 GetEntryCount() const { return static_cast<uint32>(entries.GetCount()); }

    private:

        /**
         * 整表关闭（引擎/上下文收尾）。宿主关闭仲裁的专属职责，不暴露给业务层。
         *
         * @return true = 已全部回收；false = 仍有借用/持有未归还，载荷按 fail-closed
         *         保留并计入 `GetRetainedOnCloseCount()`（可重试）。
         */
        bool Clear();

        friend class GraphicsContext;
        friend struct FontSourceRegistryTestAccess;
    };

    /// 进程级默认注册表（`CreateFontSource` 等历史自由函数与 `GraphicsContext` 共用）。
    FontSourceRegistry *GetDefaultFontSourceRegistry();

    /// 注销默认注册表（关闭流程末尾调用；下次请求会重新装回）。
    void SetDefaultFontSourceRegistry(FontSourceRegistry *registry);

    /// 进程级默认注册表的**非拥有**指针（可能为空）。
    FontSourceRegistry *PeekDefaultFontSourceRegistry();

    /**
     * 接管一个**直连**数据源并返回租约（点阵字体等非缓存来源的唯一授权入口）。
     *
     * 注册表成为聚合体的所有者，租约只持有身份与借用；`adopted` 的所有权在
     * 成功时转交注册表（失败时代调用方必须自行销毁 —— 本函数不接管）。
     */
    FontSourceLease AdoptFontSource(FontDataSource *adopted, const char *tag);
}//namespace hgl::graph
