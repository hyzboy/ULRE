/*
 SunDirectionControlSystem 使用示例

 展示如何使用 SunDirectionControlSystem 控制太阳方向
 通过旋转 Gizmo 实时调整天空光照的太阳方向
*/

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<memory>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>

#include<hgl/world/assembly/gizmo/SunDirectionControlSystem.h>
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::world;

namespace
{
    GeometryVertexFormat CreateSkyMinimalGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
        };
        return gvf;
    }
}

class AtmosphereSkySunGizmoApp:public WorkObject
{
private:
    hgl::ecs::ECSContext *ecs_context = nullptr;
    hgl::ecs::Entity *sky_entity = nullptr;
    hgl::ecs::Entity *camera_entity = nullptr;

    /// T6b：太阳方向写进**世界私有光源行 0**（sky 已不含光源参数）。
    std::shared_ptr<hgl::ecs::LightSystem> light_system;
    std::shared_ptr<hgl::world::SunDirectionControlSystem> sun_gizmo_system;

    Geometry *prim_sky_sphere = nullptr;
    ::hgl::mtl::MaterialRecipe sky_recipe{};
    PrimitiveAsset             sky_asset{};

private:
    bool InitRecipe()
    {
        if (!prim_sky_sphere)
            return false;
        const ::hgl::mtl::MaterialRecipe *loaded_recipe =
            GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Environment/AtmosphereSkySunGizmo.Sky");
        if (!loaded_recipe)
            return false;
        sky_recipe = *loaded_recipe;
        sky_asset = PrimitiveAsset(prim_sky_sphere, &sky_recipe, PrimitiveType::Triangles);
        return true;
    }

    bool CreateRenderObject()
    {
        auto* device = GetDevice();
        if (!device)
            return false;

        using namespace inline_geometry;

        const GeometryVertexFormat geometry_vertex_format = CreateSkyMinimalGeometryVertexFormat();
        prim_sky_sphere = GetGeometry("geo:builtin:hex_sphere_sky", &geometry_vertex_format);
        return prim_sky_sphere != nullptr;
    }

    bool InitECSScene()
    {
        if(!ecs_context || !prim_sky_sphere)
            return false;

        sky_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("SkySphere");
        auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(sky_entity->GetEntityID(), hgl::ecs::Mobility::Movable));
        auto prim_comp = sky_entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(sky_entity);

        transform.SetLocalPosition(glm::vec3(0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(1.0f));
        transform.SetMobility(hgl::ecs::Mobility::Static);

        prim_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(prim_comp->GetOwnerID())->SetPrimitiveAsset(&sky_asset);
        // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = hgl::ecs::CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 64.0f;
        camera->yaw = 45.0f;
        camera->pitch = -20.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;

        camera->viewport_info = GetViewportInfo();

        return true;
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();

        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        light_system = ecs_context->GetSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            light_system = ecs_context->RegisterSystem<hgl::ecs::LightSystem>();

        if (light_system)
        {
            light_system->SetMainLightDirection(math::Vector3f(0.2f, 0.7f, 0.68f));
        }

        sun_gizmo_system = ecs_context->GetSystem<hgl::world::SunDirectionControlSystem>();
        if (!sun_gizmo_system)
            sun_gizmo_system = ecs_context->RegisterSystem<hgl::world::SunDirectionControlSystem>();

        if (!sun_gizmo_system)
            return false;

        sun_gizmo_system->SetLightSystem(light_system.get());
        sun_gizmo_system->SetGizmoPosition(math::Vector3f(0.0f, 0.0f, 0.0f));

        if(!InitECSScene())
            return false;

        if(!InitCamera())
            return false;

        return true;
    }

public:
    bool Init() override
    {
        if(!CreateRenderObject())
            return false;

        if(!InitRecipe())
            return false;

        if(!InitECS())
            return false;

        return true;
    }
};

int os_main(int argc,os_char **argv)
{
    return RunFramework<AtmosphereSkySunGizmoApp>(OS_TEXT("AtmosphereSkySunGizmo"),argc,argv,1280,720);
}
