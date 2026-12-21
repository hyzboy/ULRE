#pragma once

#include<hgl/world/WorldIncludes.h>

#include <hgl/world/assembly/gizmo/GizmoTypes.h>
#include <hgl/render/vulkan/VkFwd.h>
#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<memory>

namespace hgl
{
    namespace ecs
    {
        class Entity;
        class LightSystem;
    }
}

namespace hgl::world{

class SunDirectionControlSystem : public hgl::ecs::RenderSystem
{
private:
    GizmoECS *gizmo = nullptr;
    hgl::ecs::Entity *proxy_entity = nullptr;
    hgl::ecs::TransformAccessor proxy_transform;
    /// 光源域（T6b）：太阳方向住在**世界私有光源行 0**，本 gizmo 是它的编辑入口之一。
    hgl::ecs::LightSystem *light_system = nullptr;

    math::Vector3f gizmo_position = math::Vector3f(0.0f);
    bool auto_find_light = true;

    bool last_left_down = false;
    bool resource_registered = false;

public:
    SunDirectionControlSystem();
    ~SunDirectionControlSystem() override;

    void Initialize() override;
    void Shutdown() override;
    void Update(float deltaTime) override;

    void SetLightSystem(hgl::ecs::LightSystem *sys)
    {
        light_system = sys;
        auto_find_light = (sys == nullptr);
    }

    hgl::ecs::LightSystem *GetLightSystem() const { return light_system; }

    void SetGizmoPosition(const math::Vector3f &position) { gizmo_position = position; }
    const math::Vector3f &GetGizmoPosition() const { return gizmo_position; }

    void SetGizmoVisible(bool visible);

private:
    bool EnsureLightSystem();
    bool EnsureProxyEntity();
    bool EnsureGizmo();
};

}//namespace hgl::world
