#include <hgl/ecs/support/debug/ViewModeSystem.h>
#include <hgl/ecs/support/debug/DebugViewController.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/systems/tick/InputSystem.h>
#include <hgl/io/event/KeyboardEvent.h>
#include <hgl/log/Log.h>

namespace hgl::ecs
{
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
            alt1_chord_prev = false;
            alt2_chord_prev = false;
            return;
        }

        const bool alt_down =
            input_system->IsKeyDown(io::KeyboardButton::LeftAlt)
            || input_system->IsKeyDown(io::KeyboardButton::RightAlt)
            || input_system->WasKeyPressedThisFrame(io::KeyboardButton::LeftAlt)
            || input_system->WasKeyPressedThisFrame(io::KeyboardButton::RightAlt);
        const bool key1_down =
            input_system->IsKeyDown(io::KeyboardButton::_1)
            || input_system->WasKeyPressedThisFrame(io::KeyboardButton::_1)
            || input_system->IsKeyDown(io::KeyboardButton::Num1)
            || input_system->WasKeyPressedThisFrame(io::KeyboardButton::Num1);
        const bool key2_down =
            input_system->IsKeyDown(io::KeyboardButton::_2)
            || input_system->WasKeyPressedThisFrame(io::KeyboardButton::_2)
            || input_system->IsKeyDown(io::KeyboardButton::Num2)
            || input_system->WasKeyPressedThisFrame(io::KeyboardButton::Num2);

        const bool alt1_chord = alt_down && key1_down;
        const bool alt2_chord = alt_down && key2_down;
        const bool alt1_pressed = alt1_chord && !alt1_chord_prev;
        const bool alt2_pressed = alt2_chord && !alt2_chord_prev;

        alt1_chord_prev = alt1_chord;
        alt2_chord_prev = alt2_chord;

        if (alt1_pressed)
        {
            if (!DebugViewController::RequestMode(graph::mtl::DebugViewMode::Off))
            {
                LogWarning(u8"Alt+1 ViewMode request was rejected");
            }
            else
            {
                LogInfo(u8"Alt+1 pressed: Switched ViewMode to Off (Default)");
            }
        }
        else if (alt2_pressed)
        {
            if (!DebugViewController::RequestMode(graph::mtl::DebugViewMode::MeshletID))
            {
                LogWarning(u8"Alt+2 Meshlet ViewMode request was rejected");
            }
            else
            {
                LogInfo(u8"Alt+2 pressed: Switched ViewMode to MeshletID (Palette)");
            }
        }
    }
}
