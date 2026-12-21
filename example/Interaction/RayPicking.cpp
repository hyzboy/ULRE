// RayPicking (ECS Version)
// 该范例主要演示使用ECS架构实现射线拾取功能
// This example demonstrates ray picking using ECS architecture
//
// 本范例展示了：
// 1. 使用ECS架构创建场景对象（平面网格和射线）
// 2. 使用TransformAccessor管理空间变换
// 3. 使用 GeometryData 管理渲染图元
// 4. 动态更新顶点数据以显示实时射线
// 5. 使用新的 ECS Camera 系统替代旧的 CameraControl

#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleBoundedRun.h"
#include<hgl/filesystem/FileSystem.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryPreset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/camera/Camera.h>
#include<hgl/math/geometry/Ray.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/geo/GeometryBufferPool.h>

#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/log/Log.h>
#include<memory>
#include<cstring>

// 引入ECS相关头文件
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;




using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 一个行号，材质数值全部在块文件里
    constexpr char   MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/ray_picking";
    constexpr uint32 MATERIAL_DATA_ROW = 0;
}

namespace
{
    GeometryVertexFormat CreateVertexLuminance2DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position,  VF_V2F},
            {VertexSemantic::Luminance, VF_V1UN8},
        };
        return gvf;
    }

    GeometryVertexFormat CreateVertexLuminance3DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position,  VF_V3F},
            {VertexSemantic::Luminance, VF_V1UN8},
        };
        return gvf;
    }
}

static float position_data[2][3]=
{
    {100,100,100},
    {0,0,0}
};

static uint8 lumiance_data[2]={255,255};


class RayPickingApp:public WorkObject
{
private:

    // ECS组件
    ECSContext* ecs_world = nullptr;   // 由默认 ECSContext 统一维护
    Entity* plane_grid_entity = nullptr;
    Entity* ray_line_entity = nullptr;

    // 传统渲染资源
    Geometry *          geom_plane_grid     =nullptr;
    ::hgl::mtl::MaterialRecipe plane_recipe{};
    PrimitiveAsset             plane_asset{};
    scene::GlobalSSBOBinding plane_material_data_accessor{};
    scene::GlobalSSBOBinding line_material_data_accessor{};

    Geometry *          geom_line           =nullptr;
    ::hgl::mtl::MaterialRecipe line_recipe{};
    PrimitiveAsset             line_asset{};
    VertexAttribBuffer *               prim_line_vab       =nullptr;

    math::Ray           ray;

private:

    ulre_example::BoundedRun bounded_run_{"RKP"};

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    bool InitMaterialAndPipeline()
    {
        const ::hgl::mtl::MaterialRecipe *plane_loaded = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Interaction/RayPicking.PlaneGrid");
        const ::hgl::mtl::MaterialRecipe *line_loaded = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Interaction/RayPicking.Line");
        if (!plane_loaded || !line_loaded)
            return false;
        plane_recipe = *plane_loaded;
        line_recipe = *line_loaded;
        return(true);
    }

    bool CreateGeometry()
    {
        using namespace inline_geometry;

        // === 创建平面网格几何体（2D 亮度布局 —— 非标准几何格式 ⇒ format_override）===
        {
            const GeometryVertexFormat plane_format = CreateVertexLuminance2DGeometryVertexFormat();
            geom_plane_grid = GetGeometry("geo:builtin:plane_grid_pick", &plane_format);
            if (!geom_plane_grid)
                return false;

            plane_asset = PrimitiveAsset(geom_plane_grid, &plane_recipe, PrimitiveType::Lines);
        }

        // === 创建射线线段几何体 ===
        {
            auto* device = GetDevice();
            auto* buffer_manager = GetManager<BufferManager>();
            auto* geometry_registry = GetGeometryAssetRegistry();
            if (!device || !buffer_manager || !geometry_registry)
                return false;

            GeometryCreater pc(device,
                               CreateVertexLuminance3DGeometryVertexFormat(),
                               buffer_manager);
            pc.Init("RayLine", 2);
            if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V3F, position_data) ||
                !pc.WriteVertexAttribBuffer(VAN::Luminance, VF_V1UN8, lumiance_data))
                return false;

            geom_line = pc.Create();
            if (!geom_line)
                return false;
            geom_line = geometry_registry->AdoptRuntimeGeometry(geom_line, U8String(u8"runtime:RayPicking.Line"), "[RayPicking]");
            if (!geom_line) return false;
            line_asset = PrimitiveAsset(geom_line, &line_recipe, PrimitiveType::Lines);
        }

        return(true);
    }

    bool InitECS()
    {
        // === 步骤1: 获取ECS世界 ===
        ecs_world = GetECSContext();
        if(!ecs_world)
            return false;

        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, 0, plane_material_data_accessor)
         || !GetMaterialDataBinding(MATERIAL_DATA_URI, 1, line_material_data_accessor))
            return false;

        if (!(plane_recipe.material_ssbo_binding = plane_material_data_accessor).IsValid()
         || !(line_recipe.material_ssbo_binding = line_material_data_accessor).IsValid())
            return false;

        // === 步骤2: 创建平面网格实体 ===
        {
            plane_grid_entity = ecs_world->CreateEntity<Entity>("PlaneGrid");

            // 添加变换（Transform）
            auto transform = ecs_world->Spatial().GetTransform(ecs_world->Spatial().CreateTransform(plane_grid_entity->GetEntityID(), Mobility::Static));
            transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));

            // 建几何资产组件 GeometryData
            auto primitive_comp = plane_grid_entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(plane_grid_entity);
            hgl::ecs::MaterialData *material_data_comp = plane_grid_entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(plane_grid_entity);
            primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&plane_asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource plane_struct{};
            plane_struct = plane_material_data_accessor;
            material_data_comp->SetDataResource(plane_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
        }

        // === 步骤3: 创建射线线段实体 ===
        {
            ray_line_entity = ecs_world->CreateEntity<Entity>("RayLine");
            prim_line_vab = geom_line ? geom_line->GetVertexAttribBuffer(VAN::Position) : nullptr;

            // 添加变换（Transform）
            auto transform = ecs_world->Spatial().GetTransform(ecs_world->Spatial().CreateTransform(ray_line_entity->GetEntityID(), Mobility::Static));//线段虽然会动，但我们改的是VertexAttribBuffer不是Transform
            transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));

            // 建几何资产组件 GeometryData
            auto primitive_comp = ray_line_entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(ray_line_entity);
            hgl::ecs::MaterialData *material_data_comp = ray_line_entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(ray_line_entity);
            primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&line_asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource line_struct{};
            line_struct = line_material_data_accessor;
            material_data_comp->SetDataResource(line_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
        }

        return true;
    }

    bool InitScene()
    {
        // === 使用新的 ECS Camera 系统 ===
        // Create camera entity and component
        auto camera_entity = ecs_world->CreateEntity<Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *camera_component = ecs_world->GetOrCreateCamera(camera_entity);

        // 设置纯数据 / Set pure data
        camera_component->position = math::Vector3f(32, 32, 32);
        camera_component->target = math::Vector3f(0, 0, 0);
        camera_component->world_up = math::Vector3f(0, 0, 1);
        camera_component->control_mode = CameraControlMode::ViewModel;
        camera_component->fov = 45.0f;
        camera_component->near_plane = 0.1f;
        camera_component->far_plane = 1000.0f;
        camera_component->distance = 55.4f;
        camera_component->yaw = -135.0f;
        camera_component->pitch = -35.0f;
        camera_component->rotation_sensitivity = 0.2f;
        camera_component->zoom_sensitivity = 1.0f;
        camera_component->move_speed = 10.0f;

        // 连接到渲染系统 / Connect to rendering system
        camera_component->viewport_info = GetViewportInfo();
        camera_component->is_main_camera = true;
        camera_component->matrix_dirty = true;

        return(true);
    }

public:
    ~RayPickingApp()
    {
        // 只清空观察指针：几何由 GeometryAssetRegistry 持有，线几何由 GeometryManager 持有。
        geom_plane_grid = nullptr;
        geom_line = nullptr;
    }

    bool Init() override
    {
        if(!InitMaterialAndPipeline())
            return(false);

        if(!CreateGeometry())
            return(false);

        if(!InitECS())
            return(false);

        if(!InitScene())
            return(false);

        return(true);
    }

    void Tick(double delta) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta);

        // === 射线拾取逻辑 ===
        // 根据鼠标位置计算射线，并找到与原点最近的点
        const math::Vector2i *mouse_position_ptr=GetMouseCoord();
        if(!mouse_position_ptr)
            return;

        const math::Vector2i &mouse_position=*mouse_position_ptr;

        // 从 ECS 获取摄像机信息（本 pass 生效相机）
        ECSContext *ctx = GetECSContext();
        // §3-⑥：只读意图 ⇒ 纯读口（拾取不该改变世界的相机状态；世界无相机 ⇒ nullptr 并提前返回）
        const ::hgl::graph::CameraInfo *ci = ctx ? ctx->ResolveActiveCameraInfo() : nullptr;
        const ViewportInfo *vi = GetViewportInfo();

        if(!ci || !vi)
            return;

        // 设置射线查询的屏幕坐标点
        ray.SetFromViewportPoint(mouse_position,ci,vi->GetViewport());

        // 更新VertexAttribBuffer上射线的起点和方向（画出完整的射线线段）
        // 注意: sizeof(Vector3f)==16 (GLM_FORCE_DEFAULT_ALIGNED_GENTYPES 对齐填充)，
        //       但 VertexAttribBuffer stride==12 (VK_FORMAT_R32G32B32_SFLOAT)，
        //       所以不能直接用 Vector3f[] 数组传给 Write，必须用紧凑 float 数组。
        if(prim_line_vab)
        {
            const math::Vector3f endpoint = ray.origin + ray.direction * 100.0f;
            float ray_pts[2][3];
            ray_pts[0][0] = ray.origin.x;
            ray_pts[0][1] = ray.origin.y;
            ray_pts[0][2] = ray.origin.z;
            ray_pts[1][0] = 0;
            ray_pts[1][1] = 0;
            ray_pts[1][2] = 0;
            prim_line_vab->Write(ray_pts, 2);  // 更新两个顶点
        }
    }
};//class RayPickingApp:public WorkObject

int os_main(int argc,os_char **argv)
{
    return RunFramework<RayPickingApp>(OS_TEXT("RayPicking"),argc,argv,1280,720);
}
