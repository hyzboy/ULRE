#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/scene/font/TextLayout.h>
#include<hgl/scene/font/FontSourceRegistry.h>
#include<hgl/mtl/RenderLayer.h>
#include<hgl/type/RectScope.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<cstdint>
#include<utility>

namespace hgl::scene
{
    class FontSource;
    class FontSourceRegistry;
}

namespace hgl
{
}

namespace hgl::ecs
{
    /**
     * TextComponent
     *
     * Stores text content and layout/style data for ECS-driven text rendering.
    * Runtime rendering resources are managed separately by TextRenderPipeline.
     */
    class TextComponent : public ComponentRow
    {
    public:

        enum class TextChange : uint32_t
        {
            Content = 1u << 0,
            Style   = 1u << 1,
            Layout  = 1u << 2,
            Font    = 1u << 3,
        };

    private:

        U16String text;

        scene::layout::ParagraphStyle paragraph_style;
        scene::layout::CharStyle char_style;
        scene::layout::TEXT_COORD_VEC start_position{0, 0};

        ValueArray<scene::layout::TextDecorationSpan> decoration_spans;

        /// 字体聚合体**身份**（b4b）。所有权在 `scene::FontSourceRegistry`：
        /// 组件只存句柄，不存裸指针 —— 同址重建的聚合体不会命中旧句柄，
        /// 也不会因为所有者先销毁而留下悬垂指针。
        hgl::FontAggregateHandle font_handle;

        // 渲染分段：决定该文本由哪个 phase 的系统提交（UI2D → TextRenderSystem，
        // Overlay → TextOverlayRenderSystem）。层级只影响提交时机，不影响排版；
        // 修改后下一帧 BuildInputs 按 (font, layer) 重新分桶，无需 TouchChange。
        ::hgl::mtl::RenderLayer render_layer = ::hgl::mtl::RenderLayer::UI2D;

    public:

        TextComponent() = default;

        /// 非虚（T2-c：组件行里没有 vptr）；对象住**类型化对象池**，析构由池显式调用
        ~TextComponent() = default;

        // 系统组（`Text`）由**类型表**声明（`kComponentTypeTable[ComponentType::Text].group`）：
        // T2-c 起组归属是类型属性，不再由组件对象上的虚函数声明（虚表已随基类删除）。

        // ── 变更计数 / 变更位 ──
        // T2-c：原 `Component` 基类的 `version` / `change_mask` 当时只有线条与文本在用
        // ⇒ 搬进真正用它的类型；**线条侧已于 2026-10-11 审计删除（只写不读，收集判据是 lines.empty()）**，
        // 文本是唯一活消费者；文本是 2D 专用（未来 2D 单开一套管理），这里保持最小耦合。
        uint64_t version = 0;
        uint32_t change_mask = 0;

        void TouchChange(uint32_t mask) { ++version; change_mask |= mask; }

    public:

        uint32_t GetChangeMask() const { return change_mask; }
        void ClearAllChanges() { change_mask = 0; }

    public:

    public:

        const U16String& GetText() const { return text; }

        void SetText(const U16String& value)
        {
            text = value;
            TouchChange(static_cast<uint32_t>(TextChange::Content));
        }

        void SetText(U16String&& value)
        {
            text = std::move(value);
            TouchChange(static_cast<uint32_t>(TextChange::Content));
        }

        const scene::layout::ParagraphStyle& GetParagraphStyle() const { return paragraph_style; }

        void SetParagraphStyle(const scene::layout::ParagraphStyle& value)
        {
            paragraph_style = value;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        const scene::layout::CharStyle& GetCharStyle() const { return char_style; }

        void SetCharStyle(const scene::layout::CharStyle& value)
        {
            char_style = value;
            TouchChange(static_cast<uint32_t>(TextChange::Style));
        }

        const scene::layout::TEXT_COORD_VEC& GetStartPosition() const { return start_position; }

        void SetStartPosition(const scene::layout::TEXT_COORD_VEC& value)
        {
            start_position = value;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        hgl::FontAggregateHandle GetFontHandle() const { return font_handle; }

        void SetFontHandle(hgl::FontAggregateHandle handle)
        {
            font_handle = handle;
            TouchChange(static_cast<uint32_t>(TextChange::Font));
        }

        /**
         * 兼容入口：按裸指针登记字体。
         *
         * 内部把指针解析成注册表身份（`FontSourceRegistry::HandleOf`）后只存句柄。
         * 指针不属于任何注册表 ⇒ 句柄无效（等价于「没有字体」，该文本不会被提交），
         * 这条路径如实记录，绝不把裸指针留进组件。
         */
        void SetFontSource(scene::FontSource *fs)
        {
            font_handle = fs ? scene::GetDefaultFontSourceRegistry()->HandleOf(fs)
                             : hgl::FontAggregateHandle();

            TouchChange(static_cast<uint32_t>(TextChange::Font));
        }

        /// 诊断用解析（不得跨帧持有返回值）。生产路径请用 `GetFontHandle()` + 借用。
        scene::FontSource *GetFontSource() const
        {
            scene::FontSourceRegistry *registry = scene::PeekDefaultFontSourceRegistry();

            if (!registry || !font_handle.IsValid())
                return nullptr;

            return registry->PeekForDiagnostics(font_handle);
        }

        ::hgl::mtl::RenderLayer GetRenderLayer() const { return render_layer; }

        void SetRenderLayer(::hgl::mtl::RenderLayer layer) { render_layer = layer; }

    public: // ── 矩形(RECT)排版 ──────────────────────────────────────────

        /**
        * 设置排版矩形
        *
        * 左/上边写入起始位置，宽/高作为内容区约束交给排版引擎。
        * 宽或高为 0 表示该方向不限制(与旧版自由排版完全等价)。
        * 内边距由控件层处理：传入的应当已经是内容区矩形。
        */
        void SetLayoutRect(const hgl::math::RectScope2i& rect)
        {
            start_position = {rect.GetLeft(), rect.GetTop()};
            paragraph_style.rect_width  = rect.GetWidth();
            paragraph_style.rect_height = rect.GetHeight();
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        hgl::math::RectScope2i GetLayoutRect() const
        {
            return hgl::math::RectScope2i(start_position.x, start_position.y,
                                          paragraph_style.rect_width, paragraph_style.rect_height);
        }

        /// 自动折行模式(需要先设置矩形宽度)
        void SetTextWrap(scene::layout::TextWrapMode mode)
        {
            paragraph_style.wrap_mode = mode;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        scene::layout::TextWrapMode GetTextWrap() const { return paragraph_style.wrap_mode; }

        /// 溢出处理(Clip/Ellipsis 才会按矩形高度与最大行数截断)
        void SetTextOverflow(scene::layout::TextOverflowMode mode)
        {
            paragraph_style.overflow_mode = mode;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        scene::layout::TextOverflowMode GetTextOverflow() const { return paragraph_style.overflow_mode; }

        /// 最大行数(0=不限制)
        void SetMaxLines(uint32_t lines)
        {
            paragraph_style.max_lines = lines;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        uint32_t GetMaxLines() const { return paragraph_style.max_lines; }

        /// 水平对齐(Left/Center/Right；Fill 按 Left 处理)
        void SetHorizontalAlign(scene::layout::TextAlign align)
        {
            paragraph_style.align = align;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        scene::layout::TextAlign GetHorizontalAlign() const { return paragraph_style.align; }

        /// 垂直对齐(需要先设置矩形高度)
        void SetVerticalAlign(scene::layout::TextVerticalAlign align)
        {
            paragraph_style.v_align = align;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        scene::layout::TextVerticalAlign GetVerticalAlign() const { return paragraph_style.v_align; }

    public: // ── 装饰线(纯色 TILE：下划线/删除线) ────────────────────────
        //
        // 由排版引擎把图集纯色 tile 作为"虚拟字符"实例发射，走同一套 mesh shader，
        // 颜色复用本组件的 CharStyle(即跟随文本主色)。

        /// 启用/关闭整段下划线（未指定字符区间时默认全段下划线）
        void SetUnderline(bool on)
        {
            paragraph_style.underline = on;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        bool GetUnderline() const { return paragraph_style.underline; }

        /// 启用/关闭整段删除线（未指定字符区间时默认全段删除线）
        void SetStrikethrough(bool on)
        {
            paragraph_style.strikethrough = on;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        bool GetStrikethrough() const { return paragraph_style.strikethrough; }

        /// 为指定字符区间 [start, start + count) 添加下划线
        void AddUnderline(uint32_t start, uint32_t count)
        {
            if(count>0)
            {
                decoration_spans.Add({start, count, scene::layout::TextDecorationType::Underline});
                TouchChange(static_cast<uint32_t>(TextChange::Layout));
            }
        }

        /// 为指定字符区间 [start, start + count) 添加删除线
        void AddStrikethrough(uint32_t start, uint32_t count)
        {
            if(count>0)
            {
                decoration_spans.Add({start, count, scene::layout::TextDecorationType::Strikethrough});
                TouchChange(static_cast<uint32_t>(TextChange::Layout));
            }
        }

        /// 清除所有字符级装饰区间
        void ClearDecorations()
        {
            decoration_spans.Clear();
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        /// 设置所有字符级装饰区间
        void SetDecorationSpans(const ValueArray<scene::layout::TextDecorationSpan>& spans)
        {
            decoration_spans = spans;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        const ValueArray<scene::layout::TextDecorationSpan>& GetDecorationSpans() const { return decoration_spans; }

        /// 下划线粗细/位置(相对字高的比例；<=0 表示用引擎默认值)
        void SetUnderlineStyle(float thickness_ratio, float position_ratio)
        {
            paragraph_style.underline_thickness = thickness_ratio;
            paragraph_style.underline_position  = position_ratio;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        float GetUnderlineThickness() const { return paragraph_style.underline_thickness; }
        float GetUnderlinePosition()  const { return paragraph_style.underline_position; }

        /// 删除线粗细/位置(相对字高的比例；<=0 表示用引擎默认值)
        void SetStrikethroughStyle(float thickness_ratio, float position_ratio)
        {
            paragraph_style.strikethrough_thickness = thickness_ratio;
            paragraph_style.strikethrough_position  = position_ratio;
            TouchChange(static_cast<uint32_t>(TextChange::Layout));
        }

        float GetStrikethroughThickness() const { return paragraph_style.strikethrough_thickness; }
        float GetStrikethroughPosition()    const { return paragraph_style.strikethrough_position; }
    };//class TextComponent

    /// T2-c：登记类型号（**CPU-only**：无 GPU 行、不写 `EntityGPU.row[]`）。
    template<> struct ComponentTypeOf<TextComponent> { static constexpr ComponentType value = ComponentType::Text; };
}//namespace hgl::ecs

