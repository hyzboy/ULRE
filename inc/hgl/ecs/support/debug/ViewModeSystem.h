#pragma once

#include <hgl/ecs/systems/render/RenderSystem.h>

namespace hgl::ecs
{
    class InputSystem;

    class ViewModeSystem final : public RenderSystem
    {
    private:
        InputSystem *input_system = nullptr;
        bool alt1_chord_prev = false;
        bool alt2_chord_prev = false;

    public:
        ViewModeSystem();
        void Update(float deltaTime) override;
    };
}
