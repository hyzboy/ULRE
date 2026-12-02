#pragma once

#include <hgl/ecs/systems/render/RenderSystem.h>
#include <hgl/mtl/DebugViewMode.h>

namespace hgl::ecs
{
    class InputSystem;

    /// Alt+数字 调试视图热键。
    class ViewModeSystem final : public RenderSystem
    {
    public:
        /// 键位槽数量，等于主键盘数字键个数（0-9），也必须等于 DebugViewMode 的数量。
        static constexpr uint32 kAltDigitCount = 10;

    private:
        InputSystem *input_system = nullptr;
        bool chord_prev[kAltDigitCount] = {};   // 各槽位组合键的上一帧状态（上升沿判定用）

    public:
        ViewModeSystem();
        void Update(float deltaTime) override;

        /// digit 取键盘上的数字（0..9），返回该键绑定的视图模式；越界返回 Off。
        /// 键位表见 `ViewModeSystem.cpp::kAltBindings`。
        static graph::mtl::DebugViewMode ModeForAltDigit(uint32 digit);
    };
}
