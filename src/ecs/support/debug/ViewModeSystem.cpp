#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/debug/ViewModeSystem.h>
#include <hgl/ecs/support/debug/DebugViewController.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/InputSystem.h>
#include <hgl/io/event/KeyboardEvent.h>
#include <hgl/log/Log.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    namespace
    {
        using ::hgl::render::DebugViewMode;

        struct AltDigitBinding
        {
            uint32 digit;                 // 键盘上显示的数字
            render::DebugViewMode mode;
            io::KeyboardButton main_row;  // 主键盘数字键
            io::KeyboardButton numpad;    // 小键盘数字键（与主键盘等价）
        };

        // Alt+数字 → 调试视图模式。
        //
        // 排布按排障时的阅读顺序：先确认「这是哪块几何」（2=GeometryID、3=MeshletID），
        // 再看光照输入（4/5 法线、6 基础色、7 表面参数），然后是几何输入与身份图
        // （8 UV0、9 世界坐标、0 剔除身份），1 恒为关闭。
        // 主键盘与小键盘数字键等价。
        //
        // `Emissive` 与 `Wireframe` 有意不占槽位（理由见 ViewModeSystem.h::kUnboundModeMask）。
        constexpr AltDigitBinding kAltBindings[] =
        {
            { 1, render::DebugViewMode::Off,           io::KeyboardButton::_1, io::KeyboardButton::Num1 },
            { 2, render::DebugViewMode::GeometryID,    io::KeyboardButton::_2, io::KeyboardButton::Num2 },
            { 3, render::DebugViewMode::MeshletID,     io::KeyboardButton::_3, io::KeyboardButton::Num3 },
            { 4, render::DebugViewMode::WorldNormal,   io::KeyboardButton::_4, io::KeyboardButton::Num4 },
            { 5, render::DebugViewMode::ShadingNormal, io::KeyboardButton::_5, io::KeyboardButton::Num5 },
            { 6, render::DebugViewMode::BaseColor,     io::KeyboardButton::_6, io::KeyboardButton::Num6 },
            { 7, render::DebugViewMode::Surface,       io::KeyboardButton::_7, io::KeyboardButton::Num7 },
            { 8, render::DebugViewMode::UV0,           io::KeyboardButton::_8, io::KeyboardButton::Num8 },
            { 9, render::DebugViewMode::WorldPosition, io::KeyboardButton::_9, io::KeyboardButton::Num9 },
            { 0, render::DebugViewMode::CullIdentity,  io::KeyboardButton::_0, io::KeyboardButton::Num0 },
        };

        constexpr uint32 kAltBindingCount =
            static_cast<uint32>(sizeof(kAltBindings) / sizeof(kAltBindings[0]));

        constexpr uint32 ModeBit(const render::DebugViewMode mode)
        {
            return 1u << static_cast<uint32>(mode);
        }

        constexpr uint32 BoundModeMask()
        {
            uint32 mask = 0u;
            for (const AltDigitBinding &binding : kAltBindings)
                mask |= ModeBit(binding.mode);
            return mask;
        }

        constexpr uint32 PopCount(uint32 value)
        {
            uint32 count = 0u;
            while (value != 0u)
            {
                count += value & 1u;
                value >>= 1u;
            }
            return count;
        }

        constexpr uint32 kBoundModeMask = BoundModeMask();
        constexpr uint32 kAllModeMask = (1u << ::hgl::render::DebugViewModeCount) - 1u;

        static_assert(kAltBindingCount == ViewModeSystem::kAltDigitCount,
                      "Alt+数字 键位表必须覆盖主键盘 0-9");
        // 一个模式占两个槽位 ⇒ 置位后比特数少于槽位数，编译期即失败。
        static_assert(PopCount(kBoundModeMask) == kAltBindingCount,
                      "键位表里有 DebugViewMode 被绑到多个 Alt+数字 槽位");
        // 新增 DebugViewMode 却不给入口 ⇒ 编译失败：要么补一个槽位，要么显式
        // 记进 kUnboundModeMask（并在那里写清为什么不绑），不允许静默漏绑。
        static_assert((kBoundModeMask | ViewModeSystem::kUnboundModeMask) == kAllModeMask,
                      "每个 DebugViewMode 都要么绑 Alt+数字，要么列进 ViewModeSystem::kUnboundModeMask");
        static_assert((kBoundModeMask & ViewModeSystem::kUnboundModeMask) == 0u,
                      "同一模式不得既绑热键又列在未绑键清单里");

        bool IsKeyHeld(const InputSystem &input, io::KeyboardButton key)
        {
            // 本帧按下或仍处于按下都算命中；「一次按键只切一次」由下面的上升沿判定保证，
            // 按住不放不会逐帧重复请求。
            return input.IsKeyDown(key) || input.WasKeyPressedThisFrame(key);
        }
    }

    ::hgl::render::DebugViewMode ViewModeSystem::ModeForAltDigit(uint32 digit)
    {
        for (const AltDigitBinding &binding : kAltBindings)
        {
            if (binding.digit == digit)
                return binding.mode;
        }

        return ::hgl::render::DebugViewMode::Off;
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
            LogWarningF("Alt+{} ViewMode request was rejected", static_cast<int>(binding.digit));
        }
        else
        {
            LogInfoF("Alt+{} pressed: Switched ViewMode to {}",
                    static_cast<int>(binding.digit),
                    ::hgl::render::GetDebugViewModeName(binding.mode));
        }
    }
}
