#include <hgl/world/assembly/gizmo/GizmoTypes.h>
#include <hgl/world/assembly/gizmo/TransformGizmoSystem.h>
#include <hgl/world/assembly/gizmo/SunDirectionControlSystem.h>

int main()
{
    hgl::world::GizmoTransformChange change{};
    change.mode = hgl::world::GizmoMode::MoveWorld;
    hgl::world::GizmoChangedCallback callback =
        [](const hgl::world::GizmoTransformChange &) {};

    const auto current_mode = &hgl::world::TransformGizmoSystem::GetCurrentMode;
    const auto set_visible = &hgl::world::SunDirectionControlSystem::SetGizmoVisible;

    return change.mode == hgl::world::GizmoMode::MoveWorld
        && callback && current_mode && set_visible ? 0 : 2;
}
