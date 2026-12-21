// PlaneGrid3D

#include<hgl/app/WorkManager.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/ShaderBufferSources.h>

#include<hgl/color/Color.h>

// ECS headers
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<memory>
#include<cstdio>
#include<cstdlib>
#include<string>
#include<vector>
#include<cstring>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 一个行号，材质数值全部在块文件里
    constexpr char   MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/debug_plane_grid_3d";
    constexpr uint32 MATERIAL_DATA_ROW = 0;
}

class PlaneGrid3DApp : public ulre_example::ExampleAppBase
{
public:

    PlaneGrid3DApp()
    {
        SetupExampleConfig({
            "PG",
            "pgdump",
            "PGSELF",
            8,
            8,
            { 1280, 720, 0, 2, 0x4125c3c830cb92d3ull }
        });
    }

private:

    hgl::ecs::ECSContext *ecs_context = nullptr;
    hgl::ecs::Entity *camera_entity = nullptr;
    scene::GlobalSSBOBinding material_data_accessors[3]{};

    Geometry *         geom_plane_grid     =nullptr;
    ::hgl::mtl::MaterialRecipe plane_grid_recipe{};
    PrimitiveAsset             plane_grid_asset{};

    bool InitCull()
    {
        // A6-d T2：**接管已强制**（opt-in 面整体删除）——主帧 mesh 批恒走 GPU 路径。

        auto   gpu_cull = ecs_context->GetSystem<hgl::ecs::GPUCullSystem>();   // shared_ptr（非裸指针）
        if (!gpu_cull)
        {
            printf("[ERROR] InitCull: GPUCullSystem 未注册\n");
            return false;
        }

        printf("[PlaneGrid3D] 台架：接管已强制（A6-d T2）（内容线：3×(32×32, sub 8×8) 网格）\n");
        return true;
    }

    bool CreateRenderObject()
    {
        auto* device = GetDevice();
        if (!device)
            return false;

        // 网格参数（32×32、sub 8×8、亮度 180/255）全在 res/geo/presets/plane_grid_lod.geo.toml 里
        GeometryVertexFormat plane_grid_gvf{
            {VertexSemantic::Position,  VF_V2F},
            {VertexSemantic::Luminance, VF_V1UN8},
        };

        geom_plane_grid=GetGeometry("geo:builtin:plane_grid_lod", &plane_grid_gvf);
        return geom_plane_grid;
    }

    bool Add(
        const char *name,
        const scene::GlobalSSBOBinding &material_ssbo_binding,
        const glm::quat &rotation)
    {
        if (!material_ssbo_binding.IsValid())
            return false;

        auto entity = ecs_context->CreateEntity<hgl::ecs::Entity>(name);
        auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(entity->GetEntityID(), hgl::ecs::Mobility::Movable));
        auto prim_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
        hgl::ecs::MaterialData *material_data_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);

        transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
        transform.SetLocalRotation(rotation);
        transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
        transform.SetMobility(hgl::ecs::Mobility::Static);

        prim_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(prim_comp->GetOwnerID())->SetPrimitiveAsset(&plane_grid_asset);
        hgl::ecs::MaterialData::MaterialDataAuthoringResource named_struct{};
        named_struct = material_ssbo_binding;
        material_data_comp->SetDataResource(named_struct);
        // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

        return true;
    }

    bool InitScene()
    {
        if(!ecs_context)
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe =
            GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Interaction/PlaneGrid3D.VertexLuminance");
        if (!loaded_recipe)
            return false;
        plane_grid_recipe = *loaded_recipe;
        if (!(plane_grid_recipe.material_ssbo_binding = material_data_accessors[0]).IsValid())
            return false;
        plane_grid_asset = PrimitiveAsset(geom_plane_grid, &plane_grid_recipe, PrimitiveType::Lines);

        if(!Add(
                "PlaneXY",
                material_data_accessors[0],
                glm::quat(1.0f, 0.0f, 0.0f, 0.0f)))
            return false;

        const float rot90 = glm::radians(90.0f);
        if(!Add(
                "PlaneYZ",
                material_data_accessors[1],
                glm::angleAxis(rot90, glm::vec3(0.0f, 1.0f, 0.0f))))
            return false;
        if(!Add(
                "PlaneXZ",
                material_data_accessors[2],
                glm::angleAxis(rot90, glm::vec3(1.0f, 0.0f, 0.0f))))
            return false;

        return true;
    }

    bool InitMISSBO()
    {
        if (!ecs_context)
            return false;

        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, material_data_accessors[0]))
            return false;

        for (uint32_t i = 1; i < 3; ++i)
            material_data_accessors[i] = material_data_accessors[0].RowOffset(i);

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

        // 相机 env 门（与其它台架同形：AM_/CV_/PBR_/LS_ 都是这一套 ⇒ 统一情况、可做敏感性对照）。
        // 默认值不动 ⇒ 默认视角不变。原示例只演示「2D 网格转 3D 显示」，无相机控制的特例一并收掉。
        if (const char * v = getenv("PG_YAW"))   camera->yaw      = (float)atof(v);
        if (const char * v = getenv("PG_PITCH")) camera->pitch    = (float)atof(v);
        if (const char * v = getenv("PG_DIST"))  camera->distance = (float)atof(v);
        if (const char * v = getenv("PG_TX"))    camera->target.x = (float)atof(v);
        if (const char * v = getenv("PG_TY"))    camera->target.y = (float)atof(v);
        if (const char * v = getenv("PG_TZ"))    camera->target.z = (float)atof(v);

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

        if(!InitMISSBO())
            return false;

        if(!InitScene())
            return false;

        if(!InitCamera())
            return false;

        return true;
    }

public:
    bool OnInit() override
    {
        if(!CreateRenderObject())
            return(false);

        if(!InitECS())
            return(false);

        if(!InitCull())
            return(false);

        return(true);
    }
};//class PlaneGrid3DApp:public CameraAppFramework

int os_main(int argc,os_char **argv)
{
    return RunFramework<PlaneGrid3DApp>(OS_TEXT("PlaneGrid3D"),argc,argv,1280,720);
}
