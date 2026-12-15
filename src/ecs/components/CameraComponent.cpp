#include<hgl/ecs/components/CameraComponent.h>

namespace hgl::ecs
{
    CameraComponent::CameraComponent(const AnsiString& name)
        : camera_name(name)
        , position(0.0f, 0.0f, 5.0f)
        , target(0.0f, 0.0f, 0.0f)
        , world_up(0.0f, 0.0f, 1.0f)
        , fov(45.0f)
        , near_plane(0.1f)
        , far_plane(1000.0f)
        , yaw(0.0f)
        , pitch(0.0f)
        , roll(0.0f)
        , forward(1.0f, 0.0f, 0.0f)
        , right(0.0f, 1.0f, 0.0f)
        , up(0.0f, 0.0f, 1.0f)
        , control_mode(CameraControlMode::Free)
        , distance(10.0f)
        , min_distance(1.0f)
        , max_distance(100.0f)
        , rotation_sensitivity(0.2f)
        , zoom_sensitivity(0.1f)
        , move_speed(5.0f)
        , input_invert(1.0f, 1.0f)
        , viewport_info(nullptr)
        , is_main_camera(false)
        , matrix_dirty(true)
        , focus_center(0.0f, 0.0f, 0.0f)
        , focus_radius(0.0f)
        , user_controlled(false)
    {
    }
}//namespace hgl::ecs
