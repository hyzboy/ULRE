// TextLiveEditShowcase —— 文字域不可变代际发布演示（经世界观测查询诊断）。
//
// 覆盖点：
//   1) 同长度内容每帧轮换：三表容量不变也必须发布完整新代际，绝不原地覆盖旧命令数据；
//   2) 长短多行文本自动切换：三表与参数行一起增长/缩小，旧代际按用途证据退休；
//   3) 仅修改 CharStyle：颜色/描边/加粗变化同样产生新代际；
//   4) HUD 持续显示 published_generation、RangePool Block/占用/退休阻塞统计与表计数，观察旧代际收敛。
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/ecs/render/WorldDomainQuery.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/TextCharSSBO.h>
#include<hgl/color/Color4ub.h>
#include<hgl/log/Log.h>
#include<hgl/type/String.h>
#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl::ecs;
using namespace hgl::scene;

namespace
{
    uint32_t PackColor(const uint8_t r, const uint8_t g, const uint8_t b, const uint8_t a = 255u)
    {
        return Color4ub(r, g, b, a).packUnorm4x8();
    }

    bool KeyPressed(const bool down, bool &previous)
    {
        const bool pressed = down && !previous;
        previous = down;
        return pressed;
    }
}

class TextLiveEditShowcaseApp final : public ulre_example::ExampleAppBase
{
    enum class Mode : uint32_t
    {
        SameLength = 0,
        GrowShrink,
        StyleOnly,
        Count
    };

    ECSContext *world = nullptr;
    bool text_domain_ready = false;
    FontSourceLease display_font;
    FontSourceLease hud_font;

    TextComponent *live_text = nullptr;
    TextComponent *stats_hud = nullptr;

    U16String long_text;
    U16String short_text;
    U16String style_text;
    U16String current_text;
    U16String last_hud;

    Mode mode = Mode::SameLength;
    uint32_t tick = 0;
    uint32_t applied_style = UINT32_MAX;
    bool paused = false;

    bool prev_1 = false;
    bool prev_2 = false;
    bool prev_3 = false;
    bool prev_space = false;

    static layout::CharStyle MakeStyle(const uint32_t color,
                                       const float bold_px = 0.0f,
                                       const float outline_px = 0.0f,
                                       const uint32_t outline_color = 0u,
                                       const bool shadow = false)
    {
        layout::CharStyle style{};
        style.text_color = color;
        style.bold_px = bold_px;
        style.outline_px = outline_px;
        style.outline_color = outline_color;
        style.flags = shadow ? 1u : 0u;
        style.shadow_color = PackColor(0, 0, 0, 170);
        style.scale = 1.0f;
        return style;
    }

    void ApplyDisplayStyle(const uint32_t index)
    {
        if (!live_text || index == applied_style)
            return;

        applied_style = index;

        switch (index % 6u)
        {
            case 0:
                live_text->SetCharStyle(MakeStyle(PackColor(235, 245, 255)));
                break;
            case 1:
                live_text->SetCharStyle(MakeStyle(PackColor(90, 220, 255), 1.0f));
                break;
            case 2:
                live_text->SetCharStyle(MakeStyle(PackColor(255, 220, 90), 0.0f, 2.0f,
                                                 PackColor(255, 70, 70)));
                break;
            case 3:
                live_text->SetCharStyle(MakeStyle(PackColor(130, 255, 150), 2.5f));
                break;
            case 4:
                live_text->SetCharStyle(MakeStyle(PackColor(255, 140, 220), 0.0f, 2.5f,
                                                 PackColor(80, 120, 255), true));
                break;
            default:
                live_text->SetCharStyle(MakeStyle(PackColor(255, 170, 80), 1.5f, 1.5f,
                                                 PackColor(255, 255, 255), true));
                break;
        }
    }

    void SetLiveText(const U16String &text)
    {
        if (!live_text || current_text == text)
            return;

        current_text = text;
        live_text->SetText(current_text);
    }

    void ApplyMode(const Mode new_mode)
    {
        mode = new_mode;
        applied_style = UINT32_MAX;

        switch (mode)
        {
            case Mode::SameLength:
                ApplyDisplayStyle(0);
                SetLiveText(U16_TEXT("MODE 1 // 同长度轮换 // [ALPHA] 每帧发布完整新代际，旧命令仍读取完整旧表"));
                break;
            case Mode::GrowShrink:
                ApplyDisplayStyle(1);
                SetLiveText(short_text);
                break;
            case Mode::StyleOnly:
                ApplyDisplayStyle(0);
                SetLiveText(style_text);
                break;
            default:
                break;
        }
    }

    void UpdateLiveText()
    {
        if (!live_text)
            return;

        switch (mode)
        {
            case Mode::SameLength:
            {
                U16String token = U16_TEXT("ALPHA");
                switch (tick & 3u)
                {
                    case 1: token = U16_TEXT("BRAVO"); break;
                    case 2: token = U16_TEXT("CHARL"); break;
                    case 3: token = U16_TEXT("DELTA"); break;
                    default: break;
                }

                U16String text = U16_TEXT("MODE 1 // 同长度轮换 // [");
                text += token;
                text += U16_TEXT("] 每帧发布完整新代际，旧命令仍读取完整旧表");
                SetLiveText(text);
                break;
            }
            case Mode::GrowShrink:
            {
                const bool long_phase = ((tick / 24u) & 1u) != 0u;
                SetLiveText(long_phase ? long_text : short_text);
                break;
            }
            case Mode::StyleOnly:
            {
                SetLiveText(style_text);
                ApplyDisplayStyle(tick % 6u);
                break;
            }
            default:
                break;
        }
    }

    void HandleInput()
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        InputSystem *input = input_holder.get();
        if (!input)
            return;

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::_1), prev_1))
            ApplyMode(Mode::SameLength);
        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::_2), prev_2))
            ApplyMode(Mode::GrowShrink);
        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::_3), prev_3))
            ApplyMode(Mode::StyleOnly);

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::Space), prev_space))
        {
            paused = !paused;
            GLogInfo(u8"[TLE] paused=%d mode=%u", paused ? 1 : 0, static_cast<uint32_t>(mode));
        }
    }

    void UpdateHud()
    {
        if (!stats_hud)
            return;

        U16String mode_name = U16_TEXT("同长度");
        if (mode == Mode::GrowShrink)
            mode_name = U16_TEXT("伸缩");
        else if (mode == Mode::StyleOnly)
            mode_name = U16_TEXT("样式");

        U16String text = U16_TEXT("== TextLiveEditShowcase ==\n");
        text += U16_TEXT("[1] 同长度  [2] 伸缩  [3] 样式   [Space] ");
        text += paused ? U16_TEXT("继续") : U16_TEXT("暂停");
        text += U16_TEXT("   当前模式: ");
        text += mode_name;
        text += U16_TEXT("   tick=");
        text += U16String::numberOf(tick);

        if (text_domain_ready && display_font)
        {
            TextRenderStats stats{};
            if (world->QueryTextResourceStats(display_font.Handle(),
                                              ::hgl::mtl::RenderLayer::UI2D,
                                              stats))
            {
                text += U16_TEXT("\ngeneration=");
                text += U16String::numberOf(static_cast<uint64>(stats.published_generation));
                text += U16_TEXT("   draw_chars=");
                text += U16String::numberOf(stats.draw_char_count);
                text += U16_TEXT("   retiring_ranges=");
                text += U16String::numberOf(stats.range_retiring_count);
                text += U16_TEXT("   blocked=");
                text += U16String::numberOf(stats.range_blocked_count);

                text += U16_TEXT("\nrange_pool: blocks=");
                text += U16String::numberOf(stats.range_block_count);
                text += U16_TEXT(" utilized=");
                text += U16String::numberOf(stats.range_allocated_bytes / 1024ull);
                text += U16_TEXT(" KiB free=");
                text += U16String::numberOf(stats.range_free_bytes / 1024ull);
                text += U16_TEXT(" KiB block_creates=");
                text += U16String::numberOf(stats.range_block_creations);

                text += U16_TEXT("\ntables: info=");
                text += U16String::numberOf(stats.char_info_capacity);
                text += U16_TEXT(" style=");
                text += U16String::numberOf(stats.char_style_capacity);
                text += U16_TEXT(" instance=");
                text += U16String::numberOf(stats.char_instance_capacity);
            }
        }

        text += U16_TEXT("\n同长度/样式变化也会整代替换；旧缓冲保留到 GPU 用途证据收敛后回收。");

        if (text != last_hud)
        {
            last_hud = text;
            stats_hud->SetText(text);
        }
    }

    TextComponent *CreateText(FontSource *font,
                              const U16String &text,
                              const math::Vector2i &position,
                              const layout::CharStyle &style)
    {
        Entity *entity = world ? world->CreateEntity() : nullptr;
        TextComponent *component = entity ? entity->AddComponent<TextComponent>() : nullptr;
        if (!component)
            return nullptr;

        component->SetText(text);
        component->SetFontSource(font);
        component->SetStartPosition(position);
        component->SetCharStyle(style);
        return component;
    }

public:
    TextLiveEditShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "TLE";
        cfg.selfcheck_frame = 20u;
        cfg.dump_frame = 20u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.035f, 0.050f, 0.075f, 1.0f));

        world = GetECSContext();
        if (!world)
            return false;

        const DomainCapabilities caps =
            world->QueryDomainCapabilities(ComponentType::Text);
        text_domain_ready = caps.assembly == DomainAssemblyState::Assembled;
        if (!text_domain_ready)
        {
            GLogError(u8"[TLE] 文字域未装配完成：assembly=%u group=%d pipeline=%d systems=%u/%u",
                      static_cast<uint32_t>(caps.assembly), caps.group_installed ? 1 : 0,
                      caps.pipeline_registered ? 1 : 0, caps.enabled_required_system_count,
                      caps.required_system_count);
            return false;
        }

        display_font = CreateFontSource(OS_TEXT("微软雅黑"), 38);
        hud_font = CreateFontSource(OS_TEXT("微软雅黑"), 20);
        if (!display_font || !hud_font)
        {
            GLogError(u8"[TLE] 测试字体「微软雅黑」不可用");
            return false;
        }

        long_text = U16_TEXT("MODE 2 // 伸缩发布\n长文本增加字符种类与实例数量，触发三表与参数行整体换新。\nABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789 !@#$%^&*()\n第三行：缩回短文本时旧的大容量代际仍由 GPU 用途证据安全退休。");
        short_text = U16_TEXT("MODE 2 // SHORT\n短文本：旧代际由用途证据安全退休。");
        style_text = U16_TEXT("MODE 3 // 样式发布\n同一文本只修改颜色、描边、加粗与阴影，同样发布完整新代际。");

        live_text = CreateText(display_font.Get(),
                               U16_TEXT("TextLiveEditShowcase"),
                               { 80, 170 },
                               MakeStyle(PackColor(235, 245, 255)));
        if (!live_text)
            return false;

        stats_hud = CreateText(hud_font.Get(),
                               U16_TEXT("== TextLiveEditShowcase =="),
                               { 80, 470 },
                               MakeStyle(PackColor(200, 215, 235)));
        if (!stats_hud)
            return false;

        ApplyMode(Mode::SameLength);
        UpdateHud();
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        (void)delta_time;
        HandleInput();

        if (!paused)
        {
            ++tick;
            UpdateLiveText();
        }

        UpdateHud();

        if (tick == 1u || (tick % 60u) == 0u)
        {
            TextRenderStats stats{};
            if (text_domain_ready && display_font
             && world->QueryTextResourceStats(display_font.Handle(),
                                              ::hgl::mtl::RenderLayer::UI2D,
                                              stats))
            {
                GLogInfo(u8"[TLE] stats tick=%u gen=%llu blocks=%u block_creates=%llu retiring=%u blocked=%u alloc_fail=%llu allocated=%llu free=%llu",
                         tick,
                         static_cast<unsigned long long>(stats.published_generation),
                         stats.range_block_count,
                         static_cast<unsigned long long>(stats.range_block_creations),
                         stats.range_retiring_count,
                         stats.range_blocked_count,
                         static_cast<unsigned long long>(stats.range_allocation_failures),
                         static_cast<unsigned long long>(stats.range_allocated_bytes),
                         static_cast<unsigned long long>(stats.range_free_bytes));
            }
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextLiveEditShowcaseApp>(
        OS_TEXT("TextLiveEditShowcase"), argc, argv, 1600, 900);
}
