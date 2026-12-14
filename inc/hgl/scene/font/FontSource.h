#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/type/StrChar.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/OrderedSet.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/core/ResourceRetireBook.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/core/ResourceLifecycleSnapshot.h>
#include<hgl/scene/font/Font.h>
#include<hgl/type/UnicodeBlocks.h>

using namespace hgl;

namespace hgl::scene
{
    constexpr int TEXT_SDF_SPREAD=8;      ///<SDF距离场传播半径(象素)，同时作为勾边宽度的上限

    struct CharMetricsInfo
    {
        int x,y;        //图像显示偏移
        int w,h;        //图像尺寸

        int adv_x,adv_y;//字符尺寸
    };//struct CharMetricsInfo

    /**
    * 字体位图数据
    */
    struct FontBitmap
    {
        int count;      //使用次数

        CharMetricsInfo metrics_info;

        uint8 *data;
    };//struct FontBitmap

    struct CharAttributes
    {
        u32char ch;             ///<字符

        bool space;             ///<是否属于空格

        bool is_cjk;            ///<是否是中日韩文字
        bool is_emoji;          ///<是否是表情符号
        bool is_currency;       ///<是否货币符号

        bool is_punctuation;    ///<是否是标点符号

        bool begin_disable;     ///<是否行首禁用符号
        bool end_disable;       ///<是否行尾禁用符号
        bool vrotate;           ///<竖排时是否需要旋转
    };//

    /**
    * 字符排版属性
    */
    struct CharLayoutAttributes
    {
        CharAttributes *attr;       ///<字符基本信息

        bool visible;               ///<在当前字体下是否需要绘制

        CharMetricsInfo metrics;    ///<字符绘制信息
    };//struct CharLayoutAttributes

    using CLA=CharLayoutAttributes;

    /**
    * 字体数据源
    */
    class FontDataSource
    {
    protected:

        OrderedSet<void *> ref_object;

        UnorderedMap<u32char,CLA *> cla_cache;

    public:

        virtual ~FontDataSource()=default;

    public:

        virtual         FontBitmap *GetCharBitmap   (const u32char &)=0;                        ///<取得字符位图数据
        virtual const   bool        GetCharMetrics  (CharMetricsInfo &,const u32char &)=0;      ///<取得字符绘制信息
                const   CLA *       GetCLA          (const u32char &);                          ///<取得字符排版信息
        virtual         int         GetCharHeight   ()const=0;                                  ///<取得字符高度
        virtual         void        SetSDFEnabled   (bool){}                                    ///<SDF距离场开关(仅位图数据源实现)
        virtual         bool        IsSDFEnabled    ()const{return false;}                      ///<SDF距离场是否启用

        void RefAcquire(void *);                                                                ///<引用请求
        void RefRelease(void *);                                                                ///<引用释放
        int  RefCount()const{return ref_object.GetCount();}                                     ///<获取引用对象数量
    };//class FontDataSource

    /**
    * 位图字体数据源
    */
    class FontBitmapDataSource:public FontDataSource
    {
    protected:

        Font fnt;

        UnorderedMap<u32char,FontBitmap *> chars_bitmap;                                             ///<字符位图

        bool sdf_enabled{false};                                                                      ///<SDF距离场开关

    protected:

        virtual bool MakeCharBitmap(FontBitmap *,u32char)=0;                                    ///<产生字符位图数据

    public:

        FontBitmapDataSource(const Font &f){fnt=f;}

        void SetSDFEnabled(bool enabled)override;                                               ///<切换SDF距离场(同时清空并释放位图缓存)
        bool IsSDFEnabled()const override{return sdf_enabled;}                                  ///<SDF距离场是否启用

    protected:

        virtual ~FontBitmapDataSource()=default;

    public:

                        FontBitmap *GetCharBitmap   (const u32char &ch) override;               ///<取得字符位图数据
                const   bool        GetCharMetrics  (CharMetricsInfo &,const u32char &)override;///<取得字符绘制信息
        virtual         int         GetCharHeight   ()const override{return fnt.height;}        ///<取得字符高度
    };//class FontBitmapDataSource:public FontDataSource

    FontDataSource *AcquireFontDataSource(const Font &f);

    // ── 字体数据源身份表 / 借用（rh4-font-owner）──────────────────────────
    // 定义必须早于 `FontSource`：聚合体只持句柄，并缓存一个借用。

    /// 字体数据源身份表：载荷是缓存里的数据源本体（`ResourceKind::Font`）。
    using FontSourceSlotMap = GenerationalSlotMap<FontSourceTag,FontDataSource>;

    /// 字体数据源借用：借用期内即使关闭缓存也不会提前析构已借出的数据源。
    using FontSourceBorrow = ResourceBorrow<FontSourceTag,FontDataSource>;

    /**
     * 全局退休的份额准入：仍有在世共享份额 ⇒ 不得整体退休。
     *
     * 份额回答「谁还在用」（缓存保留、聚合体持有），借用回答「此刻谁在访问」，
     * 二者都不是完成证明或销毁授权。未挂注册表（旧行为）不阻塞。
     */
    inline bool FontSourceRetirementBlockedByShares(
        const ResourceHolderRegistry<FontSourceTag> *holders,const FontHandle handle) noexcept
    {
        return holders && handle.IsValid() && holders->Count(handle) != 0;
    }

    class FontSource;
    class FontSourceRegistry;

    /// 「本对象独占一个**非缓存**数据源」的标记（示例直接构造 MonoBitmapFont 时使用）。
    struct AdoptDirectSourceTag {};

    /**
    * 统一字体数据源
    *
    * 所有权模型（rh-text-font）：
    * - 缓存来源：只持 `FontHandle`（跨帧身份），**不缓存裸指针**；使用时经
    *   `BorrowFontSource` 取借用。构造时即借用 default 源并保持到析构 ⇒
    *   聚合体存活期间该数据源不可被缓存回收（关闭返回 BlockedByUses）。
    * - 非缓存来源（`AdoptDirectSourceTag`）：仅用于示例/测试直接构造的数据源，
    *   由本对象独占并在析构时销毁。
    *
    * 为什么只缓存**一个**借用：`ResourceBorrow` 可移动不可拷贝，放不进
    * `ValueArray`（要求平凡拷贝）；而逐字符借用会进入排版热路径。
    * 因此按「当前使用源」缓存一个借用，源切换时才重新借用。
    */
    class FontSource
    {
        using FontSourcePointer=FontDataSource *;

        FontHandle default_handle;                                  ///<缺省源身份（无效 ⇒ 见 adopted_direct）
        FontDataSource *adopted_direct = nullptr;                    ///<非缓存、本对象独占的源
        UnorderedMap<UnicodeBlock,FontHandle> source_map;            ///<块 → 身份

        /**
         * 使用权益：默认源一份、每个已映射源一份。与借用分工明确 ——
         * 份额表达「本聚合体还在用，不得整体退休」，借用只保护实际访问期间。
         *
         * 份额不可拷贝，故由 `ManagedArray` 持有每条 (句柄, 份额) 记录：
         * 容量随实际映射源数量增长，不再有固定上限；`DeleteAt`/`Clear` 负责
         * 回收记录本身，兜底析构仍会归还记录里的份额。
         */
        struct MappedShare
        {
            FontHandle                          handle;
            ResourceHolderShare<FontSourceTag>  share;
        };

        ResourceHolderShare<FontSourceTag> default_share;
        ManagedArray<MappedShare>          mapped_shares;

        /// 按句柄在份额表里查重（找不到返回 nullptr）。必须在整张表上查，不能见空即用。
        MappedShare *FindMappedShare(FontHandle handle);

        /// 该句柄是否仍被任意 Unicode 块引用（映射表视角）。
        bool IsMapped(FontHandle handle) const;

        bool AcquireMappedShare(FontHandle handle);
        void ReleaseMappedShare(FontHandle handle);

        /// 当前缓存的借用（源切换时替换）；借用失败 ⇒ 不指向任何对象
        mutable FontHandle        active_handle;
        mutable FontSourceBorrow  active_borrow;

        ValueArray<UnicodeBlock> key_array_cache;    ///<source_map 键数组缓存：GetFontDataSource 逐字符调用，避免每次现取键数组堆分配
        bool keys_cache_dirty = true;                 ///<键集合增删后置脏，下次查询时重建缓存

        int max_char_height;

        void RefreshMaxCharHeight();

        /**
         * 释放当前缓存的借用并立即推进物理回收。
         *
         * 借用归还只让载荷进入槽表推迟表，本身没有回调入口；聚合体切换源时
         * 主动收割一次，使「最后一份借用归还后自动收敛」不依赖后续帧或显式泵。
         */
        void DropActiveBorrow() const;

        /// 切换到指定身份：归还旧借用并收割，再取新借用。
        void SwitchActiveBorrow(FontHandle handle) const;

    protected:

        FontDataSource *GetFontDataSource(const u32char &ch);

    public:

        /// 缓存来源：从数据源身份构造（借用 default 源并保持到析构）
        explicit FontSource(FontHandle dfs);

        /// 非缓存来源：接管一个直接构造的数据源（示例/测试专用），析构时销毁
        FontSource(FontDataSource *adopted, AdoptDirectSourceTag);

    protected:

        /**
         * b4a：字体聚合体的物理销毁权收归 `FontSourceRegistry`。
         *
         * 在此之前聚合体靠 `FontSourceLease` 的裸指针包装保活、由 `delete` 直接销毁，
         * 于是「谁真正拥有这个聚合体」有两个答案（租约 / 裸指针引用方）。
         * 收口后只有一个：注册表发代际身份，`RequestRelease` 决定何时回收。
         */
        virtual ~FontSource();

        friend class FontSourceRegistry;

    public:

        void Add(UnicodeBlock,FontHandle);

        void AddCJK(FontHandle chs_fs)
        {
            Add(UnicodeBlock::cjk_radicals_supplement,chs_fs);
            Add(UnicodeBlock::cjk_symbols_and_punctuation,chs_fs);
            Add(UnicodeBlock::cjk_strokes,chs_fs);
            Add(UnicodeBlock::enclosed_cjk_letters_and_months,chs_fs);
            Add(UnicodeBlock::cjk_compatibility,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_a,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs,chs_fs);
            Add(UnicodeBlock::cjk_compatibility_ideographs,chs_fs);
            Add(UnicodeBlock::cjk_compatibility_forms,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_b,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_c,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_d,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_e,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_f,chs_fs);
            Add(UnicodeBlock::cjk_compatibility_ideographs_supplement,chs_fs);
            Add(UnicodeBlock::cjk_unified_ideographs_extension_g,chs_fs);
        }

        void Remove(UnicodeBlock);
        void Remove(FontHandle);

        void SetSDFEnabled(bool enabled);                                                       ///<切换所有数据源的SDF距离场开关
        bool IsSDFEnabled()const;                                                               ///<缺省数据源的SDF距离场是否启用

    public:

                FontBitmap *GetCharBitmap   (const u32char &ch);
        const   bool        GetCharMetrics  (CharMetricsInfo &,const u32char &);        ///<取得字符绘制信息
        const   CLA *       GetCLA          (const u32char &);                          ///<取得字符排版信息
                int         GetCharHeight   ()const{return max_char_height;}            ///<取得字符高度
    };//class FontSource

    /// 聚合体借用别名（注册表与租约共用）。
    using FontAggregateBorrow = ResourceBorrow<FontAggregateTag, FontSource>;

    /**
     * 字体聚合体所有权租约（b4a：从「裸指针 + delete」改为「注册表身份 + 借用」）。
     *
     * 历史实现持有 `FontSource*` 并在析构里 `delete` —— 那让聚合体的所有权出现两个
     * 答案（租约 / 任何持裸指针的消费者），也无法回答「这个聚合体还是同一个吗」。
     * 现在租约只持 `(注册表, 代际身份, 借用)`：
     *
     * - **唯一所有权在 `FontSourceRegistry`**：租约析构只提交一次释放请求；
     * - 借用保证租约存活期间载荷不会被物理回收（`RequestRelease` 因此推迟）；
     * - `Get()/operator->` 交给调用方**非拥有**指针，与 `TextComponent` 只读引用对齐；
     * - 代际身份可判定：同址重建的聚合体不会命中旧句柄。
     *
     * 语义：不可拷贝、可移动；`Release()` 交出身份（调用方须自行 `RequestRelease`）。
     */
    class FontSourceLease
    {
        FontSourceRegistry *    registry = nullptr;
        FontAggregateHandle     handle;
        FontAggregateBorrow     borrow;

    public:

        FontSourceLease() = default;
        FontSourceLease(FontSourceRegistry *reg, const FontAggregateHandle h);
        ~FontSourceLease();

        FontSourceLease(const FontSourceLease &) = delete;
        FontSourceLease &operator=(const FontSourceLease &) = delete;

        FontSourceLease(FontSourceLease &&other) noexcept;
        FontSourceLease &operator=(FontSourceLease &&other) noexcept;

        FontSource *Get() const { return borrow ? borrow.Get() : nullptr; }
        FontSource *operator->() const { return Get(); }
        operator FontSource *() const { return Get(); }

        explicit operator bool() const { return handle.IsValid(); }

        /// 本租约的聚合体身份（交给只需要句柄的调用方）。
        FontAggregateHandle Handle() const { return handle; }

        /// 交出身份所有权（调用方负责 `RequestRelease`）。
        FontAggregateHandle Release()
        {
            const FontAggregateHandle h = handle;

            borrow   = FontAggregateBorrow();
            handle   = FontAggregateHandle();
            registry = nullptr;

            return h;
        }
    };

    /**
    * 请求一个字体源
    * @param name 字体名称
    * @param size 字体象素高度
    */
    FontDataSource *AcquireFontDataSource(const os_char *name,const uint32_t size);

    // ── 字体数据源身份（preflight 前置：rh4-font-owner）────────────────────
    //
    // 缓存键仍是 `Font` 值结构，但缓存**值**改为代际句柄：数据源被关闭/重建后
    // 旧句柄必然解析失败，不会与同址新建的数据源混淆；借用期间物理销毁推迟。
    // 类型别名（`FontSourceSlotMap` / `FontSourceBorrow`）定义在 `FontSource` 之前。

    /**
     * 取一个字体数据源的**身份**（缓存命中或新建）。
     *
     * 新建失败或身份分配失败都会回滚：不缓存空值、不留「有对象无身份」的半登记。
     */
    FontHandle AcquireFontSourceHandle(const Font &f);

    /// 只查身份，不创建（未缓存返回无效句柄）。
    FontHandle FindFontSourceHandle(const Font &f);

    bool IsFontSourceHandleAlive(const FontHandle handle);

    /// 诊断用无租约解析（计入 unleased_peek 统计）：不得跨帧持有返回值。
    FontDataSource *ResolveFontSourceForDiagnostics(const FontHandle handle);

    /// 生产解析入口：带租约借用，借用期内物理回收被推迟。
    FontSourceBorrow BorrowFontSource(const FontHandle handle);

    /// 发行一份共享使用权益（缓存 keeper / 聚合体持有）。未挂注册表或身份待交接 ⇒ false。
    bool AcquireFontSourceShare(const FontHandle handle,ResourceHolderShare<FontSourceTag> &out_share);

    /// 关闭单条缓存项：身份立即失效；无借用当场销毁，有借用推迟到归还。
    bool ReleaseFontSource(const FontHandle handle);

    /**
     * 请求释放（阶段 B08）：受理后该身份进入 Closing。
     *
     * 与 `ReleaseFontSource` 的区别：仍在被聚合体引用（`RefCount()>0`）时也**受理**，
     * 请求保留在可靠待退休簿中；引用归零后由泵自动完成，不需要业务方重试。
     * Closing 期间：`AcquireFontSourceHandle` 不再返回旧身份（按未命中重建），
     * `FindFontSourceHandle` 也不返回它；已有聚合体与借用者仍可完成工作。
     *
     * @return `Accepted/AlreadyPending/RejectedInvalid/RejectedCapacity`；
     *         受理不等于已销毁，身份在泵执行成功前仍可被既有使用者解析。
     */
    RetireAcceptStatus RequestReleaseFontSource(const FontHandle handle);

    /// 该身份是否已受理释放（新缓存命中必须被拒绝）。
    bool IsFontSourceClosing(const FontHandle handle);

    /// 泵一次待退休请求，返回本次完成数；由聚合体归还路径自动触发。
    uint32 PumpFontSourceRetirement();

    /// 尚未完成的待退休请求数（关闭报告用）。
    uint32 PendingFontSourceRetirementCount();

    /**
     * 追加字体缓存的诊断快照（只读）。
     *
     * 覆盖度按真实观测设置：生命周期/驻留/借用/依赖/退休为 Complete，持有份额、
     * GPU 证据与字节为 Absent（未接线）。因此 `IsComplete()` 为假是预期结果。
     * @return 实际追加的行数；容量不足时返回 0 并由构建器记录截断。
     */
    uint32 AppendFontSourceLifecycleSnapshot(ResourceLifecycleSnapshotBuilder &builder);

    /// 取走借用已全部归还的推迟载荷并销毁。
    void DrainFontSourceDestroy();

    /// 推迟表中尚未被收割的数据源数量（只读；关闭前应收割到 0）。
    uint32 PendingFontSourceDestroyCount();

    /// 关闭整个缓存域（引擎/上下文收尾）：身份全部失效，载荷在借用退出后销毁。
    FontSourceSlotMap::CloseResult CloseFontSourceCache(FontSourceSlotMap::CloseBlockers *out_blockers = nullptr);

    /// 缓存中仍在世的数据源数量。
    uint32 GetFontSourceCount();


    /**
    * 创建一个字体源
    * @param fontname 字体名称
    * @param size 字体象素高度
    *
    * 所有权（rh4-text-font / B0.3 D4）：返回租约，**删除**了返回裸指针的旧签名。
    * 聚合体只持数据源句柄并通过借用保活；不再有「无人 delete 的进程级泄漏」。
    */
    FontSourceLease CreateFontSource(const os_char *fontname,const uint32_t size);

    /**
    * 创建一个CJK字体源
    * @param latin_font Latin字体名称
    * @param cjk_font CJK字体名称
    * @param size 字体象素高度
    */
    FontSourceLease CreateCJKFontSource(const os_char *latin_font,const os_char *cjk_font,const uint32_t size);
}//namespace hgl::scene
