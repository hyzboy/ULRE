// SimplestAxis
// 直接从0,0,0向三个方向画一条直线，用于确认坐标轴方向

#include<hgl/app/WorkManager.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryPreset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/mtl/MaterialResolver.h>

#include<hgl/color/Color.h>

// ECS headers
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<memory>
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;

namespace
{
    GeometryVertexFormat CreateVertexColor3DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Color,    VF_V4F},
        };
        return gvf;
    }
}

class SimplestAxisApp:public WorkObject
{
private:

    hgl::ecs::ECSContext *ecs_context = nullptr;
    hgl::ecs::Entity *camera_entity = nullptr;

    Geometry *          geom_axis           =nullptr;
    ::hgl::mtl::MaterialRecipe axis_recipe{};
    PrimitiveAsset             axis_asset{};

private:

    bool CreateRenderObject()
    {
        auto* device = GetDevice();
        auto* geometry_registry = GetGeometryAssetRegistry();
        if (!device || !geometry_registry)
            return false;

        auto pc = std::make_unique<GeometryCreater>(
            device,
            CreateVertexColor3DGeometryVertexFormat());

        // 形状参数（size 等）在 res/geo/presets/axis.geo.toml 里；
        // 顶点布局仍由这里的 creater 决定（共享 creater 的建法不变）。
        geom_axis=CreateGeometryPreset(pc.get(),"axis");
        if (geom_axis)
        geom_axis = geometry_registry->AdoptRuntimeGeometry(geom_axis, U8String(u8"runtime:SimplestAxis"), "[SimplestAxis]");

        return geom_axis;
    }

    bool InitScene()
    {
        if(!ecs_context)
            return false;

        auto entity = ecs_context->CreateEntity<hgl::ecs::Entity>("Axis");
        auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(entity->GetEntityID(), hgl::ecs::Mobility::Movable));
        auto prim_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);

        transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
        transform.SetMobility(hgl::ecs::Mobility::Static);

        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Debug/SimplestAxis.VertexColor");
        if (!loaded_recipe)
            return false;
        axis_recipe = *loaded_recipe;
        axis_asset = PrimitiveAsset(geom_axis, &axis_recipe, PrimitiveType::Lines);
        prim_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(prim_comp->GetOwnerID())->SetPrimitiveAsset(&axis_asset);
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
        camera->distance = 48.0f;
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

        if(!ecs_context)
            return false;

        if(!InitScene())
            return false;

        if(!InitCamera())
            return false;

        return true;
    }

public:
    ~SimplestAxisApp()
    {
        // geom_axis 已交给 GeometryAssetRegistry（唯一持有者），此处不再 delete。
    }

    bool Init() override
    {
        if(!CreateRenderObject())
            return(false);

        if(!InitECS())
            return(false);

        return(true);
    }
};//class SimplestAxisApp:public CameraAppFramework

int os_main(int argc,os_char **argv)
{
    return RunFramework<SimplestAxisApp>(OS_TEXT("SimplestAxis"),argc,argv,1280,720);
}
