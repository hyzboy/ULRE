#include <hgl/ecs/support/debug/ViewModeSystem.h>
#include <hgl/ecs/support/debug/DebugViewController.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/systems/tick/InputSystem.h>
#include <hgl/io/event/KeyboardEvent.h>
#include <hgl/log/Log.h>

namespace hgl::ecs
{
    namespace
    {
        using graph::mtl::DebugViewMode;

        struct AltDigitBinding
        {
            uint32 digit;                 // 键盘上显示的数字
            DebugViewMode mode;
            io::KeyboardButton main_row;  // 主键盘数字键
            io::KeyboardButton numpad;    // 小键盘数字键（与主键盘等价）
        };

        // Alt+数字 → 调试视图模式。
        //
        // Alt+1=Off、Alt+2=MeshletID 是既有键位（文档与肌肉记忆都已固化），保持不变；
        // 其余槽位按排障顺序补齐：先看法线，再看材质属性，然后几何输入，最后是身份图。
        // 10 个模式正好铺满 0-9，因此每个 DebugViewMode 都有热键。
        constexpr AltDigitBinding kAltBindings[] =
        {
            { 1, DebugViewMode::Off,           io::KeyboardButton::_1, io::KeyboardButton::Num1 },
            { 2, DebugViewMode::MeshletID,     io::KeyboardButton::_2, io::KeyboardButton::Num2 },
            { 3, DebugViewMode::WorldNormal,   io::KeyboardButton::_3, io::KeyboardButton::Num3 },
            { 4, DebugViewMode::ShadingNormal, io::KeyboardButton::_4, io::KeyboardButton::Num4 },
            { 5, DebugViewMode::BaseColor,     io::KeyboardButton::_5, io::KeyboardButton::Num5 },
            { 6, DebugViewMode::Surface,       io::KeyboardButton::_6, io::KeyboardButton::Num6 },
            { 7, DebugViewMode::Emissive,      io::KeyboardButton::_7, io::KeyboardButton::Num7 },
            { 8, DebugViewMode::UV0,           io::KeyboardButton::_8, io::KeyboardButton::Num8 },
            { 9, DebugViewMode::WorldPosition, io::KeyboardButton::_9, io::KeyboardButton::Num9 },
            { 0, DebugViewMode::CullIdentity,  io::KeyboardButton::_0, io::KeyboardButton::Num0 },
        };

        constexpr uint32 kAltBindingCount =
            static_cast<uint32>(sizeof(kAltBindings) / sizeof(kAltBindings[0]));

        static_assert(kAltBindingCount == ViewModeSystem::kAltDigitCount,
                      "Alt+数字 键位表必须覆盖主键盘 0-9");
        // 新增 DebugViewMode 却不补键位 ⇒ 编译失败，杜绝模式被静默漏绑。
        static_assert(kAltBindingCount == graph::mtl::DebugViewModeCount,
                      "新增 DebugViewMode 后必须同步补一个 Alt+数字 槽位");

        bool IsKeyHeld(const InputSystem &input, io::KeyboardButton key)
        {
            // 本帧按下或仍处于按下都算命中；「一次按键只切一次」由下面的上升沿判定保证，
            // 按住不放不会逐帧重复请求。
            return input.IsKeyDown(key) || input.WasKeyPressedThisFrame(key);
        }
    }

    graph::mtl::DebugViewMode ViewModeSystem::ModeForAltDigit(uint32 digit)
    {
        for (const AltDigitBinding &binding : kAltBindings)
        {
            if (binding.digit == digit)
                return binding.mode;
        }

        return graph::mtl::DebugViewMode::Off;
    }

    ViewModeSystem::ViewModeSystem()
        : RenderSystem("ViewModeSystem")
    {
        SetExecutionPhase(ExecutionPhase::TickInput);
        AddDependency<InputSystem>();
    }

    void ViewModeSystem::Update(float)
    {
        if (!context)
            return;

        if (!input_system)
            input_system = context->GetSystem<InputSystem>().get();

        if (!input_system)
        {
            for (bool &held : chord_prev)
                held = false;
            return;
        }

        const bool alt_down =
            IsKeyHeld(*input_system, io::KeyboardButton::LeftAlt)
            || IsKeyHeld(*input_system, io::KeyboardButton::RightAlt);

        int32 fired = -1;
        for (uint32 i = 0; i < kAltBindingCount; i++)
        {
            const bool chord_down = alt_down
                && (IsKeyHeld(*input_system, kAltBindings[i].main_row)
                 || IsKeyHeld(*input_system, kAltBindings[i].numpad));

            // 同一帧按住多个数字键时只认键位表里靠前的那个，行为保持确定；
            // 但所有槽位的上一帧状态都要更新，否则漏更新的那个键下一帧会误触发。
            if (chord_down && !chord_prev[i] && fired < 0)
                fired = static_cast<int32>(i);

            chord_prev[i] = chord_down;
        }

        if (fired < 0)
            return;

        const AltDigitBinding &binding = kAltBindings[fired];
        if (!DebugViewController::RequestMode(binding.mode))
        {
            LogWarning(u8"Alt+%d ViewMode request was rejected", static_cast<int>(binding.digit));
        }
        else
        {
            LogInfo(u8"Alt+%d pressed: Switched ViewMode to %s",
                    static_cast<int>(binding.digit),
                    graph::mtl::GetDebugViewModeName(binding.mode));
        }
    }
}
