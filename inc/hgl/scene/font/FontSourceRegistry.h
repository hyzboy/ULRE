#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * FontSourceRegistry —— 字体**聚合体**（`scene::FontSource`）的引擎级所有者。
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

#include <hgl/scene/font/FontSource.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::scene
{
    using FontAggregateSlotMap = GenerationalSlotMap<FontAggregateTag, FontSource>;

    class TileFont;
    class MonoBitmapFontSource;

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

            /**
             * b4b：该聚合体的图集壳体（`TileFont`）。
             *
             * 由注册表托管：`TileFont` 里的 `FontSource*` 是**裸观察指针**，因此
             * 只要壳体存在，这里就同时持有一份聚合体借用 —— 「壳体活着 ⇒ 聚合体
             * 一定活着」由槽表计数保证，而不是靠调用方顺序自觉。
             */
            TileFont            *tile_font = nullptr;
            FontAggregateBorrow  tile_borrow;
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

        bool fail_next_entry_registration_for_testing = false;

        /// 统一入表点：两阶段登记；失败时已创建槽位被回滚，聚合体所有权仍在调用方。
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

    public: // 图集壳体（TileFont）托管

        /**
         * 接管一个已构造好的图集壳体（`TileFont`）。
         *
         * 注册表成为壳体的唯一所有者：`ReleaseTileFont` / `Clear()` 时销毁它，
         * 并在壳体存活期间持有一份聚合体借用（`FontSource*` 因此恒有效）。
         *
         * @return false = 聚合体身份无效，或该聚合体已挂有壳体（调用方须自行销毁）。
         */
        bool AdoptTileFont(const FontAggregateHandle handle, TileFont *tile_font);

        /// 诊断用观察（不得据此推断生命周期）。
        TileFont *PeekTileFont(const FontAggregateHandle handle);

        /**
         * 注销并销毁该聚合体的图集壳体。
         *
         * **调用方必须先注销 bindless 贴图槽**（c50-font 顺序）：本表只负责壳体
         * 与聚合体借用，不认识 `BindlessTextureManager`。
         *
         * @return true = 已注销并销毁；false = 该聚合体没有壳体。
         */
        bool ReleaseTileFont(const FontAggregateHandle handle);

        /**
         * 回滚入口：销毁一个**尚未被接管**的图集壳体（构建失败的清理）。
         *
         * 正常路径只有两条：`AdoptTileFont` 接管后由本表销毁，或构建失败时
         * 调用方立刻回滚。除此之外任何地方都不得销毁壳体。
         */
        void DestroyUnadoptedTileFont(TileFont *tile_font);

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

    /**
     * 按点阵字体文件创建并接管一个聚合体（创建 + 加载 + 登记一步完成）。
     *
     * 这是点阵字体的唯一授权入口：调用方拿不到「自己 new 一个数据源再 delete」
     * 的中间形态（`MonoBitmapFontSource` 的析构已收为 protected）。
     *
     * @param out_source 可选出参：回填**非拥有**的点阵数据源观察指针，供调用方读取
     *                   `GetCharWidth()` 等位图专有度量（点阵字体的字格推进量）。
     *                   该指针的有效期 = 返回租约的有效期，调用方不得销毁它。
     * @return 成功返回持有身份的租约；加载失败返回空租约（内部已完成回滚）。
     */
    FontSourceLease AdoptMonoBitmapFont(const OSString &filename,
                                        const int width, const int height,
                                        const char *tag,
                                        MonoBitmapFontSource **out_source = nullptr);

    /**
     * 回滚入口：销毁一个**尚未被任何聚合体接管**的数据源。
     *
     * 只服务「构造成功但登记失败」这一条路径；正常流程里数据源的所有权随聚合体
     * 走，业务层不得调用。
     */
    void DestroyUnadoptedDataSource(FontDataSource *data_source);
}//namespace hgl::scene
