#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/ecs/systems/render/RenderSystem.h>
#include <hgl/render/contracts/DebugViewMode.h>

namespace hgl::ecs
{
    class InputSystem;

    /// Alt+数字 调试视图热键。
    class ViewModeSystem final : public RenderSystem
    {
    public:
        /// 键位槽数量，等于主键盘数字键个数（0-9）。
        /// 模式数量可以超过它，多出来的模式必须列进 `kUnboundModeMask`。
        static constexpr uint32 kAltDigitCount = 10;

        /// 有意**不**占 Alt+数字 槽位的模式位掩码。
        ///
        /// `Emissive` 通道只有 `tex_emissive` 一个数据来源，而全仓库只有
        /// DamagedHelmet 挂了这张贴图 ⇒ 按下去在几乎所有示例里都是黑屏，作为
        /// 快捷键没有排障价值。它仍然可用：MCP `set_debug_view emissive` 或
        /// 环境变量 `ULRE_DEBUG_VIEW=emissive`。
        ///
        /// `Wireframe` 是独立真实光栅模式；10 个 Alt+数字 槽位已满，因此也不绑
        /// 热键。通过 MCP `set_debug_view wireframe`、环境变量
        /// `ULRE_DEBUG_VIEW=wireframe` 或 DebugViewController API 请求。
        static constexpr uint32 kUnboundModeMask =
            (1u << static_cast<uint32>(::hgl::render::DebugViewMode::Emissive))
            | (1u << static_cast<uint32>(::hgl::render::DebugViewMode::Wireframe));

    private:
        InputSystem *input_system = nullptr;
        bool chord_prev[kAltDigitCount] = {};   // 各槽位组合键的上一帧状态（上升沿判定用）

    public:
        ViewModeSystem();
        void Update(float deltaTime) override;

        /// digit 取键盘上的数字（0..9），返回该键绑定的视图模式；越界返回 Off。
        /// 键位表见 `ViewModeSystem.cpp::kAltBindings`。
        static ::hgl::render::DebugViewMode ModeForAltDigit(uint32 digit);
    };
}
